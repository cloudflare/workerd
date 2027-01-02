// Copyright (c) 2017-2022 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#pragma once

#include "io-own.h"
#include "worker.h"

#include <workerd/api/deferred-proxy.h>
#include <workerd/io/access-info.h>
#include <workerd/io/actor-id.h>
#include <workerd/io/async-trace.h>
#include <workerd/io/external-pusher.h>
#include <workerd/io/io-channels.h>
#include <workerd/io/io-gate.h>
#include <workerd/io/io-thread-context.h>
#include <workerd/io/io-timers.h>
#include <workerd/io/limit-enforcer.h>
#include <workerd/io/trace.h>
#include <workerd/io/worker-fs.h>
#include <workerd/jsg/async-context.h>
#include <workerd/jsg/jsg.h>
#include <workerd/util/exception.h>
#include <workerd/util/uncaught-exception-source.h>
#include <workerd/util/weak-refs.h>

// Users of IoContext rely on this for capnp::toDynamic() and DynamicCapability.
// NOLINTNEXTLINE(misc-include-cleaner)
#include <capnp/dynamic.h>
#include <kj/async-io.h>
#include <kj/compat/http.h>
#include <kj/function.h>
#include <kj/mutex.h>
#include <kj/sticky-flag.h>

#include <concepts>

namespace workerd {
class WorkerTracer;
class BaseTracer;
}  // namespace workerd

namespace workerd {
class LimitEnforcer;
}

namespace capnp {
class HttpOverCapnpFactory;
}

namespace workerd {

// Maximum depth to which blockConcurrencyWhile() calls may be nested.
constexpr uint MAX_BLOCK_CONCURRENCY_WHILE_DEPTH = 64;

// Marks the exception IoContext::run() fails with when there is no current IncomingRequest, e.g.
// in an actor between events. Not transient: a retry needs the context to get another request.
constexpr kj::Exception::DetailTypeId NO_CURRENT_INCOMING_REQUEST_DETAIL_ID = 0x68a64a728b1be5c9ull;

// This wishes it were IoContext::Runnable::Exceptional.
WD_STRONG_BOOL(IoContext_Runnable_Exceptional);
// Whether the caller awaits a subrequest with its next awaitIo(), so that the subrequest span's
// async trace operation may be adopted by it. See SubrequestOptions::spanAwaitedNext.
WD_STRONG_BOOL(SpanAwaitedNext);
// Whether IoContext::cancelPendingWork() also clears `tasks`, which in an actor holds the
// abortWhen() watchers.
WD_STRONG_BOOL(ClearTasks);
// Whether IoContext::run() reports a run without a current IncomingRequest as a possible bug.
WD_STRONG_BOOL(ReportRunWithoutRequest);
// Whether IoContext::IncomingRequest::delivered() drops the cross-context actions queued while the
// actor had no request, rather than run them.
WD_STRONG_BOOL(DropQueuedCrossContextActions);
// Whether a warning IoContext logs later deduplicates like logWarningOnce().
WD_STRONG_BOOL(WarnOnce);

[[noreturn]] void throwExceededMemoryLimit(bool isActor);

class IoContext;

// Request-specific user-tracing state captured in an AsyncContextFrame. Durable Object requests
// share an IoContext and may overlap, so ambient IoContext state can refer to a newer request when
// an older continuation resumes. Keeping the span, tracer, and invocation context together ensures
// tracing events remain attributed to the request that created the async context.
class UserTraceAsyncContext final {
 public:
  UserTraceAsyncContext(SpanParent span,
      kj::Maybe<kj::Own<workerd::WeakRef<BaseTracer>>> tracer,
      kj::Maybe<tracing::InvocationSpanContext> invocationSpanContext)
      : span(kj::mv(span)),
        tracer(kj::mv(tracer)),
        invocationSpanContext(kj::mv(invocationSpanContext)) {}

  SpanParent getSpan() {
    return span.addRef();
  }

  kj::Maybe<workerd::WeakRef<BaseTracer>&> getTracer() {
    KJ_IF_SOME(value, tracer) {
      return *value;
    }
    return kj::none;
  }

  kj::Maybe<tracing::InvocationSpanContext&> getInvocationSpanContext() {
    return invocationSpanContext;
  }

 private:
  SpanParent span;
  kj::Maybe<kj::Own<workerd::WeakRef<BaseTracer>>> tracer;
  kj::Maybe<tracing::InvocationSpanContext> invocationSpanContext;
};

// The Cloudflare Access information of one incoming request, with the request's own channels,
// through which `ctx.access.getIdentity()` reaches the identity service, so the embedder can tell
// which request is asking. An event's `ctx` takes it from the event's request when the event
// starts, not from the IoContext when the `ctx` is created: the handler may run in a waitUntil
// task after its request is gone, and an actor's IoContext serves interleaved requests, so its
// current request may be another one.
struct IncomingRequestAccess {
  kj::Own<AccessInfo> info;
  kj::Own<IoChannelFactory> channels;
};

// Represents one incoming request being handled by a IoContext. In non-actor scenarios,
// there is only ever one IncomingRequest per IoContext, but with actors there could be many.
//
// This should normally be referenced as IoContext::IncomingRequest, but it has been pulled
// out of the nested scope to allow forward-declaration.
//
// The purpose of tracking IncomingRequests at all is so that we can perform metrics, logging,
// and tracing on a "per-request basis", e.g. we can log that a particular incoming request
// generated N subrequests, and traces can trace through them. But this concept falls apart
// a bit when actors are in play, because we can't really say which incoming request "caused"
// any particular subrequest, especially when multiple incoming requests overlap. As a
// heuristic approximation, we attribute each subrequest (and all other forms of resource
// usage) to the "current" incoming request, which is defined as the newest request that hasn't
// already completed.
class IoContext_IncomingRequest final: public kj::PtrTarget {
 public:
  IoContext_IncomingRequest(kj::Own<IoContext> context,
      kj::Rc<IoChannelFactory> ioChannelFactory,
      kj::Own<RequestObserver> metrics,
      kj::Maybe<kj::Rc<BaseTracer>> workerTracer,
      kj::Maybe<tracing::InvocationSpanContext> maybeTriggerInvocationSpan,
      kj::Maybe<kj::Own<AccessInfo>> accessInfo = kj::none,
      kj::Maybe<kj::Rc<IoChannelFactory::SelfTokenFactory>> selfTokenFactory = kj::none,
      kj::Maybe<kj::String> clientAddress = kj::none,
      kj::Maybe<SocketTlsInfo> clientTls = kj::none);
  KJ_DISALLOW_COPY_AND_MOVE(IoContext_IncomingRequest);

  kj::Weak<IoContext_IncomingRequest> addWeak() {
    return addWeakToThis();
  }
  kj::Ptr<IoContext_IncomingRequest> addPtr() {
    return addPtrToThis();
  }
  ~IoContext_IncomingRequest() noexcept(false);

  IoContext& getContext() {
    return *context;
  }

  // Dispatching a TCP or UDP connect event consumes this address.
  kj::Maybe<kj::String> clientAddress;
  // Dispatching a TCP connect event consumes this metadata. UDP never supplies it.
  kj::Maybe<SocketTlsInfo> clientTls;

  // Invoked when the request is actually delivered.
  //
  // If, for some reason, this is not invoked before the object is destroyed, this indicate that
  // the event was canceled for some reason before delivery. No JavaScript was invoked.
  //
  // This method invokes metrics->delivered() and also makes this IncomingRequest "current" for
  // the IoContext.
  //
  // If delivered() is never called, then drain() need not be called.
  //
  // If the actor had no current request, this also runs the cross-context actions queued meanwhile
  // (see DeleteQueue::scheduleAction()) as a waitUntil task of this request, or drops them if
  // `dropQueuedActions` is YES.
  void delivered(kj::SourceLocation = kj::SourceLocation());
  // As delivered(), naming the event type (e.g. "fetch", "alarm") for async tracing. Without it,
  // the request's async trace resource is named after the delivering function.
  void delivered(kj::StringPtr eventType,
      DropQueuedCrossContextActions dropQueuedActions = DropQueuedCrossContextActions::NO,
      kj::SourceLocation location = kj::SourceLocation());

  // Continues running the request in the background until it is "done", scheduling the work into
  // `waitUntilTasks` and keeping `self` alive until work is finished.
  //
  // For non-actor requests this means waiting until all "waitUntil" tasks finish, applying the
  // "soft timeout" time limit from WorkerLimits.
  //
  // For actor requests, this means waiting until either all tasks have finished (not just
  // waitUntil, all tasks), or a new incoming request has been received (which then takes over
  // responsibility for waiting for tasks), or the actor is shut down.
  //
  // Note: `self` is declared as an rvalue reference here to ensure that if you write something
  //   like `incomingRequest->drain(tasks, kj::mv(incomingRequest))`, the value of
  //   `incomingRequest` will not be moved away until after the invocation of `drain()`. Otherwise,
  //   the evaluation order would be unspecified and `incomingRequest->drain()` could be
  //   dereferencing a moved-away pointer.
  void drain(kj::TaskSet& waitUntilTasks, kj::Own<IoContext_IncomingRequest>&& self);

  // Waits for all "waitUntil" tasks to finish, up to the time limit for scheduled events, as
  // defined by `scheduledTimeoutMs` in `WorkerLimits`. Returns an enum indicating the event outcome
  // based on whether the given tasks completed successfully, hit a timeout, or were aborted.
  //
  // Note that, while this is similar in some ways to `drain()`, `finishScheduled()` is intended
  // to be called synchronously during request handling, i.e. where a client is waiting for the
  // result, and the operation will be canceled if the client disconnects. `drain()` is intended
  // to be called after the client has received a response or disconnected.
  //
  // This method is also used by some custom event handlers (see WorkerInterface::CustomEvent) that
  // need similar behavior, as well as the test handler. TODO(cleanup): Rename to something more
  // generic?
  //
  // Similar to drain(), the IncomingRequest self-reference needs to be passed into this method.
  // This allows finishScheduled() to arrange for the IncomingRequest to be *synchronously* dropped
  // in certain situations (such as when an Actor is aborted).
  kj::Promise<WorkerInterface::ScheduledResult> finishScheduled(
      kj::Own<IoContext_IncomingRequest>&& self);

  // Cancels all work that could still run JavaScript in this actor: timers, reentry callbacks and
  // wait-until tasks, including those started by other requests. Reentry callbacks invoked
  // afterwards reject, and cross-context promise reactions are dropped. Used by the onHibernate
  // hook (see Worker::Actor::runOnHibernate()), which can't use drain(): for actors, drain() waits
  // for the shutdown that the hook precedes. Also suppresses the destructor's warning that drain()
  // was never called.
  //
  // Never throws: a cancellation failure is logged, since the actor isn't broken and the caller
  // still has to flush storage.
  //
  // `tasks` is left alone. In an actor it holds only abortWhen() watchers, such as the CPU limit
  // and output gate breaks, which must stay armed until the actor shuts down.
  void cancelPendingWorkForHibernation();

  // Access the event loop's current time point. This will remain constant between ticks. This is
  // used to implement IoContext::now(), which should be preferred so that time can be adjusted
  // based on setTimeout() when needed.
  kj::Date now(kj::Maybe<kj::Date> clockClamp = kj::none);

  // Read the time for trace onset information, which is recorded ahead of delivered().
  //
  // Side effect: for actors this forces a clock resync (syncTime()) before reading. Actors reuse
  // an IoContext across requests, so between requests their Spectre-coarsened clock is frozen at
  // whatever value the previous request left it at. delivered() normally resyncs it, but the onset
  // timestamp is read before delivered() runs, so without this the onset would be stale (and could
  // predate its own parent span). This is NOT a cheap read; prefer now() everywhere else.
  kj::Date nowForTraceOnset();

  RequestObserver& getMetrics() {
    return *metrics;
  }

  kj::Maybe<BaseTracer&> getWorkerTracer() {
    return workerTracer.map([](kj::Rc<BaseTracer>& tracer) -> BaseTracer& { return *tracer; });
  }

  // Returns a new reference to the root user trace span for this incoming request, or
  // SpanParent(nullptr) if the request has no user-tracing root span.
  SpanParent getRootUserTraceSpan() {
    return rootUserTraceSpan.addRef();
  }

  // The Cloudflare Access information of this request, if the embedder provided any, which
  // populates the `ctx.access` of the events it delivers. There is deliberately no IoContext-wide
  // equivalent; see IncomingRequestAccess.
  kj::Maybe<IncomingRequestAccess> getAccess() {
    return accessInfo.map([this](kj::Own<AccessInfo>& info) {
      return IncomingRequestAccess{
        .info = kj::addRef(*info),
        .channels = kj::addRef(*ioChannelFactory),
      };
    });
  }

  // The invocation span context is a unique identifier for a specific
  // worker invocation.
  tracing::InvocationSpanContext& getInvocationSpanContext();

  // Returns this request's invocation span context, with the span ID replaced by that of
  // `userSpan` if it has one.
  tracing::InvocationSpanContext getInvocationSpanContextForUserSpan(SpanParent& userSpan);

  // The async trace REQUEST resource for this request, created by delivered(); 0 if the context
  // is not traced.
  AsyncId getAsyncTraceId() const {
    return asyncTraceResource.getId();
  }

 private:
  kj::Own<IoContext> context;
  kj::Own<RequestObserver> metrics;
  kj::Maybe<kj::Rc<BaseTracer>> workerTracer;
  kj::Rc<IoChannelFactory> ioChannelFactory;
  kj::Maybe<kj::Own<AccessInfo>> accessInfo;
  kj::Maybe<kj::Rc<IoChannelFactory::SelfTokenFactory>> selfTokenFactory;

  // Root user trace span for this request. Populated during delivered() via
  // BaseTracer::makeUserRequestSpan(); otherwise a null SpanParent. The tracer it references
  // is owned by workerTracer above; because user-tracing SpanSubmitters hold only a
  // BaseTracer::WeakRef, stale SpanParent references (e.g. in AsyncContextFrame storage via
  // IoOwn, kept alive past ~IncomingRequest by the IoContext's delete queue) cannot extend
  // tracer lifetime.
  SpanParent rootUserTraceSpan = SpanParent(nullptr);

  // The user trace scope value for rootUserTraceSpan, made the first time
  // IoContext::getRootUserTraceScope() needs it. The request's trace frames hold it, and
  // tracing.getActiveSpan() caches the request's root span on it.
  kj::Maybe<jsg::Value> rootUserTraceScope;

  // The invocation span context identifies the trace id, invocation id, and root
  // span for the current request. Every invocation of a worker function always
  // has a root span, even if it is not explicitly traced.
  kj::Maybe<tracing::InvocationSpanContext> maybeTriggerInvocationSpan;
  kj::Maybe<tracing::InvocationSpanContext> invocationSpanContext;

  bool wasDelivered = false;

  AsyncResource asyncTraceResource;

  kj::UnwindDetector unwindDetector;

  // Tracks whether we called drain() or some other mechanism to wait for waitUntil tasks, which
  // happens once the request has returned, or is canceled for hibernation. Used for debugging, and
  // by IoContext::getIncomingRequestForIoChannels() to tell whether the request is still running.
  bool waitedForWaitUntil = false;

  // If drain() was already called, this is non-null and fulfilling it will cancel the drain.
  // This is used in particular when a new IncomingRequest starts while the drain is being
  // awaited.
  kj::Maybe<kj::Own<kj::PromiseFulfiller<void>>> drainFulfiller;

  // Used by IoContext::incomingRequests.
  kj::ListLink<IoContext_IncomingRequest> link;

  // Tracks the location where delivered() was called for debugging.
  kj::Maybe<kj::SourceLocation> deliveredLocation;

  template <typename T>
  kj::Promise<T> maybeAddGcPassForTest(kj::Promise<T> promise);

  friend class IoContext;
};

// IoContext holds state associated with a single I/O context. For stateless requests, each
// incoming request runs in a unique I/O context. For actors, each actor runs in a unique I/O
// context (but all requests received by that actor run in the same context).
//
// The IoContext serves as a bridge between JavaScript objects and I/O objects. I/O
// objects are strongly tied to the KJ event loop, and thus must live on a single thread. The
// JS isolate, however, can move between threads, bringing all garbage-collected heap objects
// with it. So, when a GC'ed object holds a reference to I/O objects or tasks (KJ promises), it
// needs help from IoContext manage this.
//
// Whenever JavaScript is executing, the current IoContext can be obtained via
// `IoContext::current()`, and this can then be used to manage I/O, such as outgoing
// subrequests. When the IoContext is destroyed, all outstanding I/O objects and tasks
// created through it are destroyed immediately, even if objects on the JS heap still refer to
// them. Any attempt to access an I/O object from the wrong context will throw.
//
// This has an observable side-effect for workers: if a worker saves the request objects
// associated with one request into its global state and then attempts to access those objects
// within callbacks associated with some other request, an exception will be thrown. We actually
// like this. We don't want people leaking heavy objects or allowing simultaneous requests to
// interfere with each other.
class IoContext final: public kj::Refcounted, private kj::TaskSet::ErrorHandler {
 public:
  class TimeoutManagerImpl;

  // Construct a new IoContext. Before using it, you must also create an IncomingRequest.
  IoContext(ThreadContext& thread,
      kj::Own<const Worker> worker,
      kj::Maybe<Worker::Actor&> actor,
      kj::Own<LimitEnforcer> limitEnforcer);

  // On destruction, all outstanding tasks associated with this request are canceled.
  ~IoContext() noexcept(false);

  using IncomingRequest = IoContext_IncomingRequest;

  const Worker& getWorker() {
    return *worker;
  }
  Worker::Lock& getCurrentLock() {
    return KJ_REQUIRE_NONNULL(currentLock);
  }

  // The isolate lock this IoContext is currently running JavaScript under, if any. Code that can
  // be reached both from JavaScript and from KJ-side teardown uses this to decide whether it may
  // touch the isolate.
  kj::Maybe<Worker::Lock&> tryGetCurrentLock() {
    return currentLock;
  }

  kj::Maybe<Worker::Actor&> getActor() {
    return actor;
  }

  // The context's async tracker, if async tracing is enabled for it (see async-trace.h). Every
  // instrumentation site checks this first, so keep it cheap.
  kj::Maybe<const AsyncTracker&> tryGetAsyncTracker() const {
    return asyncTracker.get();
  }

  // The async trace resource of an awaitJs() wait, which the wait settles when the JavaScript
  // promise settles. Inert if the context is not traced. The Rust io-context crate's await_js()
  // creates its resource with this too.
  AsyncResource makeAwaitJsResource() const {
    KJ_IF_SOME(tracker, tryGetAsyncTracker()) {
      return tracker.create(AsyncKind::JS_TO_KJ, "awaitJs"_kj);
    }
    return {};
  }

  // Gets the actor, throwing if there isn't one.
  Worker::Actor& getActorOrThrow();

  RequestObserver& getMetrics() {
    return *getCurrentIncomingRequest().metrics;
  }

  kj::Maybe<BaseTracer&> getWorkerTracer() {
    if (incomingRequests.empty()) return kj::none;
    return getCurrentIncomingRequest().getWorkerTracer();
  }

  // Returns the root user trace span for the current incoming request, if any.
  SpanParent getRootUserTraceSpan() {
    if (incomingRequests.empty()) return SpanParent(nullptr);
    return getCurrentIncomingRequest().getRootUserTraceSpan();
  }

  LimitEnforcer& getLimitEnforcer() {
    return *limitEnforcer;
  }

  // Get the current input lock. Throws an exception if no input lock is held (e.g. because this is
  // not an actor request).
  InputGate::Lock getInputLock();

  // Get the current CriticalSection, if there is one, or returns null if not.
  kj::Maybe<kj::Rc<InputGate::CriticalSection>> getCriticalSection();

  // Runs `callback` within its own critical section, returning its final result. If `callback`
  // throws, the input lock will break, resetting the actor.
  //
  // This can only be called when I/O gates are active, i.e. in an actor.
  //
  // Like run(), the callback can accept either (jsg::Lock&) or (jsg::Lock&, IoContext&).
  template <typename Func>
  auto blockConcurrencyWhile(jsg::Lock& js, Func&& callback) {
    if constexpr (runFuncAcceptsIoContext<Func>) {
      return blockConcurrencyWhileImpl(
          js, [this, callback = kj::fwd<Func>(callback)](jsg::Lock& lock) mutable {
        return callback(lock, *this);
      });
    } else {
      return blockConcurrencyWhileImpl(js, kj::fwd<Func>(callback));
    }
  }

  // Returns true if output lock gating is necessary.
  // Can be used in optimizations to bypass wait* calls altogether.
  bool hasOutputGate();

  // Wait until all outstanding output locks have been unlocked. Does not wait for future output
  // locks, even if they are created before past locks are unlocked.
  //
  // This is used in actors to block output while some storage writes are uncommitted. For
  // non-actor requests, this always completes immediately.
  kj::Promise<void> waitForOutputLocks();

  // Like waitForOutputLocks() but, as an optimization, returns null in (some) cases where no
  // wait is needed, such as when the request is not an actor request.
  //
  // Use the ...IoOwn() overload if you need to store this promise in a JS API object.
  kj::Maybe<kj::Promise<void>> waitForOutputLocksIfNecessary();
  kj::Maybe<IoOwn<kj::Promise<void>>> waitForOutputLocksIfNecessaryIoOwn();

  // Check if the output gate (only used by actors) is currently broken. This indicates that there
  // was a problem with committing storage writes.
  //
  // For non-actor requests, this always returns false.
  bool isOutputGateBroken();

  // Lock output until the given promise completes.
  //
  // It is an error to call this outside of actors.
  template <typename T>
  kj::Promise<T> lockOutputWhile(kj::Promise<T> promise);

  bool isInspectorEnabled();

  // Returns true if there is something listening for warnings — the Chrome DevTools inspector,
  // a streaming tail worker tracer, or --verbose stderr logging. Use this to guard expensive
  // warning-message construction that should be skipped when nobody would see the result.
  bool hasWarningHandler();

  // Log a warning. Emits to the Chrome DevTools inspector (if connected), stderr, and to the
  // streaming tail worker tracer (if active).
  void logWarning(kj::StringPtr description);

  // Log a warning, deduplicating so that each unique message is only logged once for the lifetime
  // of an isolate. Emits to the same destinations as logWarning().
  void logWarningOnce(kj::StringPtr description);

  // Like logWarning() and logWarningOnce(), but logged later, from a task of this context running
  // under its locks (see run()). For callers that must not touch V8 where they detect the problem:
  // a destructor the garbage collector runs on an unreachable API object, for one, since with an
  // inspector attached logging captures a JS stack trace, which allocates on the V8 heap inside a
  // GC callback. The warning is dropped if the context has no current IncomingRequest, as it then
  // can no longer run tasks.
  void logWarningLater(kj::String description);
  void logWarningOnceLater(kj::String description);

  // Log an internal error message. Deduplicates log messages such that a single unique message will
  // only be logged once for the lifetime of an isolate.
  void logErrorOnce(kj::StringPtr description);

  void logUncaughtException(kj::StringPtr description);
  void logUncaughtException(UncaughtExceptionSource source,
      const jsg::JsValue& exception,
      const jsg::JsMessage& message = jsg::JsMessage());

  // Log an uncaught exception from an asynchronous context, i.e. when the IoContext is not
  // "current". The exception is added to the trace of `incomingRequest`, or of the current incoming
  // request as a fallback if none is given. Pass `incomingRequest` whenever the exception is known
  // to belong to a specific request, such as the failure of its event handler: in an actor, the
  // current incoming request may be a newer, unrelated one.
  //
  // Adding the exception to the trace does not take the isolate lock, so this does not wait for
  // another thread that is running JavaScript in the isolate. Only reporting the exception to an
  // attached inspector takes the lock, synchronously.
  //
  // With a tracer or an inspector attached, an internal exception is reported to the isolate's
  // observer and to the observer of the request it is traced under, both without the lock.
  void logUncaughtExceptionAsync(UncaughtExceptionSource source,
      kj::Exception&& e,
      kj::Maybe<IncomingRequest&> incomingRequest);

  // Returns a promise that will reject with an exception if and when the request should be
  // aborted, e.g. because its CPU time expired. This should be joined with any promises for
  // incoming tasks.
  kj::Promise<void> onAbort() {
    return abortFlag.whenSignaled();
  }

  // If this IoContext has been aborted already, return the abort reason.
  kj::Maybe<kj::Exception> getAbortReason() {
    return abortException.clone();
  }

  // Force context abort now.
  //
  // Note that abort() is safe to call while the IoContext is current. Becaues of this, it cannot
  // cancel any tasks synchronously, as this might cancel the current promise, leading to a crash.
  void abort(kj::Exception&& e);

  // The exception ctx.abort() aborts with when called without a reason.
  static kj::Exception abortWithoutReasonException();

  // Await the given promise and, if it throws, call `abort()` with the exception. The promise
  // given here should just be a monitoring promise, it should not represent any sort of background
  // work beyond monitoring. In particular, it must not be a task that attempts to enter the
  // isolate by calling context.run().
  void abortWhen(kj::Promise<void> promise);

  // Has event.passThroughOnException() been called?
  bool isFailOpen() {
    return failOpen;
  }

  // Called by event.passThroughOnException().
  void setFailOpen() {
    failOpen = true;
  }

  // -----------------------------------------------------------------
  // Tracking thread-local request

  // Asynchronously execute a callback inside the context.
  //
  // We don't use a "scope" class because this might actually switch to a larger stack for the
  // duration of the callback.
  //
  // If `inputLock` is not provided, and this is an actor context, an input lock will be obtained
  // before executing the callback.
  //
  // The callback can accept either (Worker::Lock&) or (Worker::Lock&, IoContext&). When the
  // two-argument form is used, *this is passed as the second argument. Existing single-argument
  // call sites are unaffected.
  //
  // Requires a current IncomingRequest: the setup work reaches for per-request state (the
  // IoChannelFactory's timer, the request's metrics) before the callback runs. An IoContext can
  // outlive its last IncomingRequest, so callers reachable from teardown -- destructors and
  // kj::defer cleanups in particular -- must check hasCurrentIncomingRequest() first and skip
  // the work rather than call this and fail.
  //
  // Without a request, the callback doesn't run: run() throws, or rejects if the request ends
  // while it waits for the locks, with NO_CURRENT_INCOMING_REQUEST_DETAIL_ID. An aborted context
  // fails with its abort reason instead.
  template <typename Func>
  auto run(Func&& func, kj::Maybe<InputGate::Lock> inputLock = kj::none) KJ_WARN_UNUSED_RESULT {
    if constexpr (runFuncAcceptsIoContext<Func>) {
      return runSingle([this, func = kj::fwd<Func>(func)](Worker::Lock& lock) mutable {
        return func(lock, *this);
      }, kj::mv(inputLock));
    } else {
      return runSingle(kj::fwd<Func>(func), kj::mv(inputLock));
    }
  }

  // Like run() but executes within the given critical section, if it is non-null. If
  // `criticalSection` is null, then this just forwards to the other run() (with null inputLock).
  template <typename Func>
  auto run(Func&& func,
      kj::Maybe<kj::Rc<InputGate::CriticalSection>> criticalSection) KJ_WARN_UNUSED_RESULT {
    if constexpr (runFuncAcceptsIoContext<Func>) {
      return runSingle([this, func = kj::fwd<Func>(func)](Worker::Lock& lock) mutable {
        return func(lock, *this);
      }, kj::mv(criticalSection));
    } else {
      return runSingle(kj::fwd<Func>(func), kj::mv(criticalSection));
    }
  }

  // Returns the current IoContext for the V8 isolate entered on this thread.
  // Throws an exception if there is no current context (see hasCurrent() below).
  static IoContext& current();

  // The message of the error current() throws when there is no current context.
  static constexpr kj::StringPtr NO_REQUEST_MESSAGE =
      "Disallowed operation called within global scope. Asynchronous I/O "
      "(ex: fetch() or connect()), setting a timeout, and generating random "
      "values are not allowed within global scope. To fix this error, perform this "
      "operation within a handler. "
      "https://developers.cloudflare.com/workers/runtime-apis/handlers/"_kj;

  // The exception with which awaitJs() fails if JavaScript never settles the promise: a FAILED
  // Error whose message is "Promise will never complete.".
  static kj::Exception neverSettledException();

  // The message of memoryLimitException().
  static constexpr kj::StringPtr MEMORY_LIMIT_MESSAGE = "Worker has exceeded memory limit."_kj;

  // The exception with which awaitJs() fails, rather than with neverSettledException(), if
  // JavaScript never settles the promise while the isolate has excessively exceeded its heap
  // limit: an OVERLOADED Error with MEMORY_LIMIT_MESSAGE, carrying MEMORY_LIMIT_DETAIL_ID, which
  // marks it as an out-of-memory outcome.
  static kj::Exception memoryLimitException();

  // Like current(), but returns kj::none if there is no current context.
  static kj::Maybe<IoContext&> tryCurrent();

  // True if there is a current IoContext for the V8 isolate entered on this thread (current() will
  // not throw).
  static bool hasCurrent();

  // True if this is the IoContext for the V8 isolate entered on the current thread (same as
  // `hasCurrent() && tcx == current()`).
  bool isCurrent();

  // A process-unique identifier assigned to each IoContext at construction. IDs are monotonically
  // increasing and never reused, so a captured Id can be compared against the current IoContext's
  // Id to determine whether execution is happening in the same context -- without retaining a
  // (possibly dangling) reference to the IoContext. Prefer this over holding a WeakRef when all
  // that's needed is a "same IoContext" identity check.
  class Id final {
   public:
    // Returns true if this Id identifies the IoContext that is current on this thread. This is
    // false if there is no current IoContext, or if the current IoContext is a different one (e.g.
    // because the IoContext this Id was taken from has since been destroyed -- ids are never
    // reused, so a stale id can never alias a live context).
    bool isCurrent() const;

    bool operator==(const Id& other) const = default;

   private:
    constexpr explicit Id(uint64_t value): value(value) {}
    uint64_t value;
    friend class IoContext;
  };

  Id getId() const {
    return id;
  }

  // Unobserved scopes retain only their context identity. This masks inherited spans while
  // allowing accessors to fall back to the current request when a captured frame is foreign.
  using TraceScopeState = kj::OneOf<Id, IoOwn<SpanParent>>;
  using UserTraceScopeState = kj::OneOf<Id, IoOwn<UserTraceAsyncContext>>;

  void setEntrypointHandler(jsg::Lock& js, jsg::JsObject handler);
  jsg::JsObject getEntrypointHandler(jsg::Lock& js);

  // Get the current context's self-token factory, used by ctx.restore() to create extended tokens.
  // Returns null if this is a dynamic worker or facet that was not itself created by ctx.restore()
  // in the parent worker and therefore cannot use ctx.restore() itself, because the runtime does
  // not know how to recreate it.
  kj::Maybe<kj::Rc<IoChannelFactory::SelfTokenFactory>> getSelfTokenFactory();

  // Check if a current request is available. Used to provide better diagnostics when this is
  // unexpectedly absent when reporting a user span.
  // TODO(cleanup): This is a hack, remove after addressing the underlying issue.
  bool hasCurrentIncomingRequest() {
    return !incomingRequests.empty();
  }

  // Like requireCurrent() but throws a JS error if this IoContext is not the current.
  void requireCurrentOrThrowJs();

  // Returns an executor through which other IoContexts (or code running outside any
  // IoContext) can later check whether this context is current, still alive, or defer work
  // into it. Safe to retain beyond this context's lifetime.
  IoCrossContextExecutor getCrossContextExecutor() {
    return IoCrossContextExecutor(deleteQueue.queue.addRef(), actionGeneration);
  }

  // A WeakRef is a weak reference to a IoContext. Note that because IoContext is not
  // itself ref-counted, we cannot follow the usual pattern of a weak reference that potentially
  // converts to a strong reference. Instead, intended usage looks like so:
  // ```
  // auto& context = IoContext::current();
  // return canOutliveContext().then([contextWeakRef = context.getWeakRef()]() mutable {
  //   auto hadContext = contextWeakRef.runIfAlive([&](IoContext& context){
  //     useContextFinally(context);
  //   });
  //   if (!hadContext) {
  //     doWhatMustBeDone();
  //   }
  // });
  // ```
  using WeakRef = workerd::WeakRef<IoContext>;

  kj::Own<WeakRef> getWeakRef() {
    return kj::addRef(*selfRef);
  }

  // If there is a current IoContext, return its WeakRef.
  static kj::Maybe<kj::Own<WeakRef>> tryGetWeakRefForCurrent();

  // If there is a current IoContext, return its Id. Use this when the caller only needs to
  // determine later whether it is running in the same IoContext, rather than access the context.
  // Unlike a WeakRef, an Id is safe to retain in objects that may be destroyed on another thread.
  static kj::Maybe<Id> tryGetCurrentId();

  // Like requireCurrentOrThrowJs() but checks whether the IoContext identified by `id` is the
  // current one. Takes an Id rather than a WeakRef so callers need not retain a reference to the
  // (possibly destroyed) IoContext.
  static void requireCurrentOrThrowJs(Id id);

  // Just throw the error that requireCurrentOrThrowJs() would throw on failure.
  [[noreturn]] static void throwNotCurrentJsError(
      kj::Maybe<const std::type_info&> maybeType = kj::none);

  // -----------------------------------------------------------------
  // Task scheduling and object storage

  // Arrange for the given promise to execute as part of this request. It will be canceled if the
  // request is canceled.
  void addTask(kj::Promise<void> promise);

  // Runs a WebSocket outgoing pump task that does not re-enter JavaScript. Unlike `waitUntilTasks`,
  // these tasks survive `IncomingRequest::cancelPendingWorkForHibernation()` so messages queued by
  // `onHibernate` can be flushed in `Worker::Actor::flushAfterOnHibernate()`. They are still
  // canceled on `abort()` or context destruction.
  void addWebSocketPumpTask(kj::Promise<void> promise);
  bool hasPendingWebSocketPumps() {
    return !webSocketPumpTasks.isEmpty();
  }
  kj::Promise<void> drainWebSocketPumps() {
    return webSocketPumpTasks.onEmpty();
  }

  // Registered by ordinary (non-hibernatable) WebSockets so prepareForOnHibernate() can disconnect
  // them without destroying the IoContext or touching hibernatable WebSockets.
  class OrdinaryWebSocketHook {
   public:
    OrdinaryWebSocketHook() = default;
    ~OrdinaryWebSocketHook() noexcept(false);
    KJ_DISALLOW_COPY_AND_MOVE(OrdinaryWebSocketHook);

    void attach(IoContext& context);
    void detach();

   protected:
    virtual void disconnectForOnHibernate() = 0;

   private:
    kj::Maybe<IoContext&> context;
    kj::ListLink<OrdinaryWebSocketHook> link;
    friend class IoContext;
  };

  // Cancels pending background work, invalidates pre-existing reentry callbacks, drops queued
  // cross-context actions, disconnects non-hibernatable WebSockets, and runs `cancelEvents` to
  // cancel the actor's in-flight events while keeping the context usable for the final onHibernate
  // handler and its subsequent storage/WebSocket flush.
  void prepareForOnHibernate(kj::FunctionParam<void()> cancelEvents);

  template <typename T, typename Func>
  jsg::PromiseForResult<Func, T, true> awaitIo(jsg::Lock& js, kj::Promise<T> promise, Func&& func);

  // Like awaitIo(), for callers that settle no jsg::Promise, such as APIs implemented in Rust:
  // waits for `promise` as a task of this IoContext, holding a pending event, then calls
  // `func(Worker::Lock&, T&&)`, or `func(Worker::Lock&)` if T is void, in run(), in the critical
  // section and async context frame that are current when this is called. If `promise` fails, or
  // the IoContext is destroyed first, `func` is dropped without being called. A failure of
  // `promise`, or an exception `func` throws, fails the task, as it would for addTask().
  template <typename T, typename Func>
  void awaitIoAndRun(kj::Promise<T> promise, Func&& func);

  // Attach the objects to the promise by creating a continuation that holds them.
  // This ensures the attachments stay alive until the promise resolves.
  // This should ONLY be used with TraceContext or SpanBuilder objects.
  //
  // Attached TraceContexts are detached from async trace adoption (TraceContext::detachAsync()):
  // `promise` is typically already the result of the awaitIo() that should adopt them, or is
  // already resolved, and a later awaitIo() must not.
  template <typename T, typename... Attachments>
  jsg::Promise<T> attachSpans(jsg::Lock& js, jsg::Promise<T> promise, Attachments&&... attachments)
    requires(... &&
        (kj::isSameType<Attachments, SpanBuilder>() || kj::isSameType<Attachments, TraceContext>()))
  {
    (detachAsyncTrace(attachments), ...);
    return attachSpansInternalOnly(js, kj::mv(promise), kj::fwd<Attachments>(attachments)...);
  }

  static void detachAsyncTrace(SpanBuilder&) {}
  static void detachAsyncTrace(TraceContext& traceContext) {
    traceContext.detachAsync();
  }

  // public for tests
  template <typename T, typename... Attachments>
  jsg::Promise<T> attachSpansInternalOnly(
      jsg::Lock& js, jsg::Promise<T> promise, Attachments&&... attachments) {
    auto attachmentTuple = addObject(kj::heap(kj::tuple(kj::fwd<Attachments>(attachments)...)));

    if constexpr (kj::isSameType<T, void>()) {
      return promise.then(js, [attachmentTuple = kj::mv(attachmentTuple)](jsg::Lock&) {
        // The attachments are kept alive in this lambda's capture
      });
    } else {
      return promise.then(js, [attachmentTuple = kj::mv(attachmentTuple)](jsg::Lock&, T result) {
        // The attachments are kept alive in this lambda's capture
        return result;
      });
    }
  }

  // Waits for some background I/O to complete, then executes `func` on the result, returning a
  // JavaScript promise for the result of that. If no `func` is provided, no transformation is
  // applied.
  //
  // If the IoContext is canceled, the I/O promise will be canceled, `func` will be destroyed
  // without being called, and the JS promise will never resolve.
  //
  // You might wonder why this function takes a continuation function as a parameter, rather than
  // taking a single `kj::Promise<T>`, returning `jsg::Promise<T>`, and leaving it up to you to
  // call `.then()` on the result. The answer is that `func` provides stronger guarantees about the
  // context where it runs, which avoids the need for `IoOwn`s:
  // - `func` itself can safely capture I/O objects without IoOwn, because the function itself
  //   is attached to the IoContext. (If the IoContext is canceled, `func` is destroyed.)
  // - Similarly, the result of `promise` can be an I/O object without needing to be wrapped in
  //   IoOwn, because `func` is guaranteed to be called in this IoContext.
  //
  // Conversely, you might wonder why you wouldn't use `awaitIo(promise.then(func))` instead, which
  // would also avoid the need for `IoOwn` since `func` would run as part of the KJ event loop.
  // But, in this version, `func` cannot access any JavaScript objects, because it would not run
  // with the isolate lock.
  //
  // Historically, we solved this with something called `capctx`. You would write something like:
  // `awaitIo(promise.then(capctx(func)))`. This provided both properties: `func()` ran both in
  // the KJ event loop and with the isolate lock held. However, this had the problem that it
  // required returning to the KJ event loop between running func() and running whatever
  // JavaScript code was waiting on it. This implies releasing the isolate lock just to
  // immediately acquire it again, which was wasteful. Passing `func` as a parameter to `awaitIo()`
  // allows it to run under the same isolate lock that then runs the awaiting JavaScript.
  //
  // Note that awaitIo() automatically implies registering a pending event while waiting for the
  // promise (no need to call registerPendingEvent()).
  template <typename T>
  jsg::Promise<T> awaitIo(jsg::Lock& js, kj::Promise<T> promise);

  // Waits for the given I/O while holding the input lock, so that all other I/O is blocked from
  // completing in the meantime (unless it is also holding the same input lock).
  template <typename T>
  jsg::Promise<T> awaitIoWithInputLock(jsg::Lock& js, kj::Promise<T> promise);

  template <typename T, typename Func>
  jsg::PromiseForResult<Func, T, true> awaitIoWithInputLock(
      jsg::Lock& js, kj::Promise<T> promise, Func&& func);

  // Like awaitIo(), but holds no pending event while waiting. Streams read and write this way: the
  // other end of a stream may be JavaScript in this same isolate (an IdentityTransformStream's
  // writer, or HTMLRewriter's handlers), so waiting on a stream is not necessarily waiting on
  // external I/O, and a pending event would hide a deadlock with that JavaScript from the hang
  // detection that fails a request nothing can advance any more. Streams backed by external I/O
  // hold their own pending events while their I/O is in flight (see system-streams.c++).
  template <typename T, typename Func>
  jsg::PromiseForResult<Func, T, true> awaitIoWithoutPendingEvent(
      jsg::Lock& js, kj::Promise<T> promise, Func&& func);

  // DEPRECATED: Like awaitIo() but:
  // - Does not have a continuation function, so suffers from the problems described in
  //   `awaitIo()`'s doc comment.
  // - Does not automatically register a pending event.
  //
  // This is used to implement the historical KJ-oriented PromiseWrapper behavior in terms of the
  // new `awaitIo()` implementation. This should go away once all API implementations are
  // refactored to use `awaitIo()`.
  template <typename T>
  jsg::Promise<T> awaitIoLegacy(jsg::Lock& js, kj::Promise<T> promise);

  // Returns a KJ promise that resolves when a particular JavaScript promise completes.
  //
  // The JS promise must complete within this IoContext. The KJ promise will reject
  // immediately if any of these happen:
  // - The JS promise is GC'ed without resolving.
  // - The JS promise is resolved from the wrong context.
  // - The system detects that no further progress will be made in this context (because there is no
  //   more JavaScript to run, and there is no outstanding I/O scheduled with awaitIo()).
  //
  // `T` must not be a top-level KJ/Cap'n Proto owning handle (`kj::Own`, `kj::Rc`, `kj::Arc`,
  // `kj::Promise`, `IoOwn`, or `capnp::Capability::Client`): those must be constructed inside the
  // 3-argument `awaitJs(js, promise, func)` overload so they are never parked on the V8 heap
  // between microtasks. This compile-time guard only checks top-level `T` of `awaitJs()` (not
  // handles nested inside `kj::Maybe`, `kj::Array`, `kj::OneOf`, structs, or `DeferredProxy`);
  // nested thread-bound handles are checked by the `jsg-thread-bound-member` clang-tidy check.
  template <typename T>
  kj::_::ReducePromises<T> awaitJs(jsg::Lock& js, jsg::Promise<T> promise);

  using JsRejectionConverter = kj::Maybe<kj::Exception> (*)(jsg::Lock&, v8::Local<v8::Value>);

  // Like awaitJs(), but `func(js, T&&)` (or `func(js)` if `T` is void) runs when the JS promise
  // resolves, and the KJ promise resolves to `func`'s result. If `func` throws, the KJ promise
  // rejects with the tunneled exception. If the returned KJ promise has already been destroyed,
  // such as when the caller was canceled or this IoContext was aborted, `func` doesn't run, so it
  // may refer to state that the caller owns.
  //
  // Prefer this over `awaitJs(js, promise.then(js, func))` when `func` produces KJ objects whose
  // lifetime must be tied to the returned KJ promise, such as a promise that owns an HTTP response
  // body stream or an accepted WebSocket. Chaining `.then()` first hands `func`'s result to KJ in a
  // second microtask; if the microtask queue is discarded between the two (e.g. execution is
  // terminated for exceeding a limit), the result stays parked in this IoContext, outliving the
  // request that expected to own it. Here, `func` runs and its result is handed to KJ in the same
  // continuation.
  //
  // If `func` is GC-visitable (e.g. `JSG_VISITABLE_LAMBDA`), it is stored in the JS promise
  // handler so V8 GC can trace its captures and collect reference cycles; its captures must
  // therefore be safe to destroy during V8 GC. Otherwise `func` is stored in an `IoOwn` on this
  // `IoContext`, so it may capture `IoContext`-bound state.
  //
  // If the JS promise rejects, `convertRejection` can supply an exception in place of ordinary
  // JS tunneling. The converter is skipped when `func` throws.
  template <typename T, typename Func>
  auto awaitJs(jsg::Lock& js,
      jsg::Promise<T> promise,
      Func&& func,
      JsRejectionConverter convertRejection = nullptr);

 private:
  // Implements both awaitJs() overloads. `func` maps the value `promise` resolves to into a
  // `Result`, which is handed directly to the KJ fulfiller: it's called as `func(js, T&&)`, or
  // `func(js)` if `T` is void. If `Result` is a KJ promise, it's chained into the returned promise.
  // The plain overload passes a `func` that forwards ordinary values and handles void; the other
  // overload passes the caller's `func`. See AwaitJsFulfiller for when `func` runs.
  template <typename Result, typename T, typename Func>
  kj::_::ReducePromises<Result> awaitJsImpl(jsg::Lock& js,
      jsg::Promise<T> promise,
      Func&& func,
      JsRejectionConverter convertRejection = nullptr);

  template <typename Result, typename Func>
  class AwaitJsFulfiller;

  template <typename T>
  struct IsKjOwningHandle_: std::false_type {};
  template <typename T, typename D>
  struct IsKjOwningHandle_<kj::Own<T, D>>: std::true_type {};
  template <typename T>
  struct IsKjOwningHandle_<kj::Rc<T>>: std::true_type {};
  template <typename T>
  struct IsKjOwningHandle_<kj::Arc<T>>: std::true_type {};
  template <typename T>
  struct IsKjOwningHandle_<IoOwn<T>>: std::true_type {};
  template <typename T>
  struct IsKjOwningHandle_<kj::Promise<T>>: std::true_type {};

  template <typename T>
  static constexpr bool isKjOwningHandle() {
    return IsKjOwningHandle_<kj::Decay<T>>::value ||
        std::is_base_of_v<capnp::Capability::Client, kj::Decay<T>>;
  }

 public:
  enum TopUpFlag { NO_TOP_UP, TOP_UP };

  // Make a kj::Function which, when called, re-enters this IoContext to run some code.
  //
  // `func` is a function with a signature similar to:
  //
  //     template <typename... Params, typename Result>
  //     jsg::Promise<Result> func(jsg::Lock& js, IoContext& ctx, Params&&... params);
  //
  // (Optionally, the `jsg::Promise<Result>` can just be `Result` instead.)
  //
  // Like `ctx.run()`, the callback is passed a reference to the re-entered `IoContext`, so callers
  // do not need to capture a (weak) reference to the context themselves. Capturing the context
  // manually is error-prone: if the returned callback is destroyed on another thread (e.g. during
  // isolate eviction), a captured `WeakRef` would race with the owning thread on its refcount.
  //
  // The returned lambda will a signature like:
  //
  //     kj::Promise<Result> func(Params&&...);
  //
  // This function can be invoked without holding the isolate lock.
  //
  // You might think that all this does is set up a lambda that captures the IoContext and calls
  // ctx.run(). But, it turns out getting this right is a lot more complicated.
  // - What if the IoContext has been canceled / destroyed, or is destroyed during the callback?
  // - What if it still exists, but it's an actor and there's no longer an IncomingRequest?
  // - How do you prevent "the script will never generate a response" if the callback is the
  //   only thing being waited for?
  // - What if the call was made within blockConcurrencyWhile()? The callback will be blocked until
  //   the critical section ends, which could lead to deadlock if the critical section code is
  //   waiting on it?
  //
  // This solves all that:
  // - If the IoContext is destroyed, the callback throws an exception.
  // - However, as long as the callback itself exists, it is treated as if a task were added using
  //   addTask(). In actors, this blocks hibernation and keeps the IncomingRequest live.
  // - Additionally, the calback counts as a PendingEvent.
  // - The callback is allowed to run within the critical section (blockConcurrencyWhile()) from
  //   which it was called.
  //
  // In short, you should almost never use ctx.run() to re-enter an existing context. You almost
  // always want either awaitIo() (to re-enter the context after some KJ promise completes) or
  // makeReentryCallback() (to re-enter the context on a callback).
  //
  // The returned function can be called multiple times.
  //
  // Note that when invoking the returned function, the function object itself must outlive the
  // Promise it returns -- just like a coroutine lambda that has a capture. This should, of course,
  // be assumed of all functions that return promises, but classically kj::Promise's own `.then()`
  // does not keep its input continuation functions live in this way. If you want to pass the
  // callback to `.then()`, you can wrap it in `kj::coCapture()`, but note that this means it can
  // only be called once.
  //
  // Use `makeReentryCallback<IoContext::TOP_UP>(func)` to cause
  // `ctx.getLimitEnforcer().topUpActor()` to be called each time the callback is invoked. This is
  // useful because `topUpActor()` must be called before entering the isolate lock, so it can't be
  // part of the body of the given callback function.
  template <TopUpFlag topUp = NO_TOP_UP, typename Func>
  auto makeReentryCallback(Func func);

  // Like makeReentryCallback(), but the existence of the callback doesn't hold open the IoContext
  // at all, that is, it is NOT "treated as if a task were added using addTask()".
  template <TopUpFlag topUp = NO_TOP_UP, typename Func>
  auto makeReentryCallbackWeak(Func func);

  // Wraps `promise` so that it is canceled, and what it owns destroyed, with this IoContext's
  // pending work, as the promises of makeReentryCallback() callbacks are: once an aborted request
  // is destroyed (abort() alone cancels nothing), or when this IoContext is destroyed.
  template <typename T>
  kj::Promise<T> wrapCanceledWithContext(kj::Promise<T> promise) {
    return canceler.wrap(kj::mv(promise));
  }

  // Returns the number of times addTask() has been called (even if the tasks have completed).
  uint taskCount() {
    return addTaskCounter;
  }

  // Indicates that the script has requested that it stay active until the given promise resolves.
  // drain() waits until all such promises have completed.
  void addWaitUntil(kj::Promise<void> promise);

  // Returns the status of waitUntil promises. If a promise fails, this sets the status to the
  // one corresponding to the exception type.
  EventOutcome waitUntilStatus() const {
    return waitUntilStatusValue;
  }

  // Wraps a reference in a wrapper which:
  // 1. Will throw an exception if dereferenced while the IoContext is not current for the
  //    thread.
  // 2. Can be safely destroyed from any thread.
  // 3. Invalidates itself when the request ends (such that dereferencing throws).
  template <typename T>
  IoOwn<T> addObject(kj::Own<T> obj);

  // Wraps a reference in a wrapper which:
  // 1. Will throw an exception if dereferenced while the IoContext is not current for the
  //    thread.
  // 2. Can be safely destroyed from any thread.
  // 3. Invalidates itself when the request ends (such that dereferencing throws).
  template <typename T>
  IoPtr<T> addObject(T& obj);

  // Wraps a reference in a wrapper which:
  // 1. Will throw an exception if dereferenced while the IoContext is not current for the
  //    thread.
  // 2. Can be safely destroyed from any thread.
  // 3. Invalidates itself when the request ends (such that dereferencing throws).
  template <typename T>
  IoOwn<T> addObject(kj::Rc<T> obj);

  // Shortcut for addObject(kj::heap(...)) to avoid having to write kj::heap() in every call site.
  template <typename T, typename... Params>
  IoOwn<T> createObject(Params&&... params) {
    return addObject(kj::heap<T>(kj::fwd<Params>(params)...));
  }

  // Like addObject() but takes a functor, returning a functor which holds the original functor
  // under an `IoOwn`, and so will stop working if the IoContext is no longer valid. This is
  // particularly useful for passing to `jsg::Promise::then()` when you need the continuation to
  // run in the correct context.
  //
  // The original functor may optionally accept `IoContext&` immediately after `jsg::Lock&`. The
  // wrapper injects the current context after the `IoOwn` has verified that it is the context that
  // owns the functor. Callers therefore do not need to capture an IoContext reference themselves.
  //
  // Rust code registers such continuations with `IoContextRef::then()`, `catch()` and
  // `then_or_catch()` in the `io-context` crate (`io-context/lib.rs`), which check the context and
  // pass it in the same way.
  template <typename Func>
  auto addFunctor(Func&& func);

  // Attach an object to the IoContext such that it will be destroyed when either the returned
  // reference is dropped OR the IoContext itself is destroyed. In the latter case, further
  // attempts to access the returned reference will throw. The reference can only be used and
  // destroyed within the same thread as the IoContext lives.
  template <typename T>
  ReverseIoOwn<T> addObjectReverse(kj::Own<T> obj);

  // Call this to indicate that the caller expects to call into JavaScript in this IoContext
  // at some point in the future, in response to some *external* event that the caller is waiting
  // for. Then, hold on to the returned handle until that time. This prevents finalizers from being
  // called in the meantime.
  kj::Own<void> registerPendingEvent();
  // TODO(cleanup): awaitIo() automatically applies this. Is the public method needed anymore?

  // When you want to perform a task that returns Promise<DeferredProxy<T>> and the application
  // JavaScript is waiting for the result, use `context.waitForDeferredProxy(promise)` to turn it
  // into a regular `Promise<T>`, including registering pending events as needed.
  template <typename T>
  kj::Promise<T> waitForDeferredProxy(kj::Promise<api::DeferredProxy<T>>&& promise) {
    return promise.then([self = addWeakToThis()](api::DeferredProxy<T> deferredProxy) {
      return deferredProxy.proxyTask.attach(self.assertLive().registerPendingEvent());
    });
  }

  // Names the awaitIo() bridge created while it is alive as a binding operation: an OPERATION
  // resource called `name` (a string literal), instead of a generic `awaitIo` bridge, which no
  // other bridge adopts. For I/O that has no trace span, such as stream reads and socket connects.
  // Wrap exactly one awaitIo() call; the first bridge created in the scope takes the name. A scope
  // that ends normally without any bridge taking the name is counted in the context's stats
  // (`unusedOperationNames`). Does nothing if the context is not traced.
  class AwaitIoOperation {
   public:
    AwaitIoOperation(const IoContext& context, kj::StringPtr name)
        : context(context),
          previous(context.awaitIoOperationName) {
      context.awaitIoOperationName = name;
    }
    ~AwaitIoOperation() noexcept(false) {
      if (context.awaitIoOperationName != kj::none && !unwindDetector.isUnwinding()) {
        KJ_IF_SOME(tracker, context.tryGetAsyncTracker()) {
          tracker.countUnusedOperationName();
        }
      }
      context.awaitIoOperationName = previous;
    }
    KJ_DISALLOW_COPY_AND_MOVE(AwaitIoOperation);

   private:
    const IoContext& context;
    kj::Maybe<kj::StringPtr> previous;
    kj::UnwindDetector unwindDetector;
  };

  // Like awaitIo(), but handles the specific case of Promise<DeferredProxy>. This is special
  // because the convention is that the outer promise is NOT treated as a pending I/O event; it
  // may actually be waiting for something to happen in JavaScript land. Once the outer promise
  // resolves, the inner promise (the DeferredProxy<T>) is treated as external I/O.
  template <typename T>
  jsg::Promise<T> awaitDeferredProxy(jsg::Lock& js, kj::Promise<api::DeferredProxy<T>>&& promise) {
    return awaitIoImpl(
        js, waitForDeferredProxy(kj::mv(promise)), getCriticalSection(), IdentityFunc<T>());
  }

  // Called by ScheduledEvent
  void setNoRetryScheduled() {
    retryScheduled = false;
  }

  // Called by ServiceWorkerGlobalScope::runScheduled
  bool shouldRetryScheduled() {
    return retryScheduled;
  }

  // -----------------------------------------------------------------
  // Access to I/O

  // Used to implement setTimeout(). We don't expose the timer directly because the
  // promises it returns need to live in this I/O context, anyway.
  //
  // `asyncTraceName` names the timer's async trace resource; by default "setTimeout" or
  // "setInterval".
  TimeoutId setTimeoutImpl(TimeoutId::Generator& generator,
      bool repeat,
      jsg::Function<void()> function,
      double msDelay,
      kj::Maybe<kj::StringPtr> asyncTraceName = kj::none);

  // Used to implement clearTimeout(). We don't expose the timer directly because the
  // promises it returns need to live in this I/O context, anyway.
  void clearTimeoutImpl(TimeoutId key);

  size_t getTimeoutCount();

  // The number of timers whose state the context still holds, including those canceled while
  // their callback runs. Tests use it to check that cleared timers release their state.
  size_t getTimeoutEntryCountForTest();

  // Access the event loop's current time point. This will remain constant between ticks.
  kj::Date now(IncomingRequest& incomingRequest);

  // Access the event loop's current time point. This will remain constant between ticks.
  kj::Date now();

  TmpDirStoreScope& getTmpDirStoreScope() {
    KJ_IF_SOME(scope, tmpDirStoreScope) {
      return *scope;
    }
    return *tmpDirStoreScope.emplace(TmpDirStoreScope::create());
  }

  // Returns a promise that resolves once `now() >= when`.
  kj::Promise<void> atTime(kj::Date when) {
    return getIoChannelFactory().getTimer().atTime(when);
  }

  // Returns a promise that resolves after some time. This is intended to be used for implementing
  // time limits on some sort of operation, not for implementing application-driven timing, as it
  // does not maintain consistency with the clock as observed through Date.now(), e.g. when it
  // comes to Spectre mitigations.
  kj::Promise<void> afterLimitTimeout(kj::Duration t) {
    return getIoChannelFactory().getTimer().afterLimitTimeout(t);
  }

  // Access the unmitigated event-loop timer for internal housekeeping whose timing is not exposed
  // to JavaScript, such as connection-pool eviction. Do not use this for application-visible
  // clocks or timers -- those must go through the Spectre-mitigated path (now(), atTime(),
  // afterLimitTimeout()), which this deliberately bypasses.
  kj::Timer& getUnsafeTimer() {
    return thread.getUnsafeTimer();
  }

  // Provide access to the system CSPRNG.
  kj::EntropySource& getEntropySource() {
    return thread.getEntropySource();
  }

  capnp::HttpOverCapnpFactory& getHttpOverCapnpFactory() {
    return thread.getHttpOverCapnpFactory();
  }

  capnp::ByteStreamFactory& getByteStreamFactory() {
    return thread.getByteStreamFactory();
  }

  const kj::HttpHeaderTable& getHeaderTable() {
    return thread.getHeaderTable();
  }
  const ThreadContext::HeaderIdBundle& getHeaderIds() {
    return thread.getHeaderIds();
  }

  kj::Rc<ExternalPusherImpl> getExternalPusher();

  // Subrequest channel numbers for the two special channels.
  // NULL = The channel used by global fetch() when the Request has no fetcher attached.
  // NEXT = DEPRECATED: The fetcher attached to Requests delivered by a FetchEvent, so that we can
  //     detect when an incoming request is passed through to `fetch()` (perhaps with rewrites)
  //     and treat that case differently. In practice this has proven too confusing, so we don't
  //     plan to treat NEXT and NULL differently going forward.
  static constexpr uint NULL_CLIENT_CHANNEL = 0;
  static constexpr uint NEXT_CLIENT_CHANNEL = 1;

  // Number of subrequest channels that have special meaning (and so won't appear in any binding).
  static constexpr uint SPECIAL_SUBREQUEST_CHANNEL_COUNT = 2;

  struct SubrequestOptions final {
    // When inHouse is true, the subrequest is to an API provided internally. For example calls
    // to KV. This primarily affects metrics and limits.
    bool inHouse;

    // When true, the client is wrapped by metrics.wrapSubrequestClient() ensuring appropriate
    // metrics collection.
    bool wrapMetrics;

    // The name to use for the request's span if tracing is turned on.
    kj::Maybe<kj::ConstString> operationName;

    // The tracing context to use for the subrequest if tracing is enabled.
    kj::Maybe<TraceContext&> existingTraceContext;

    // The span made for `operationName` is parked on the returned client, which may outlive the
    // call, so its async trace operation is normally detached (not adopted by an awaitIo()). When
    // YES, the caller's next awaitIo() in the turn awaits this subrequest, and adopts the
    // operation.
    SpanAwaitedNext spanAwaitedNext = SpanAwaitedNext::NO;
  };

  // Wraps a WorkerInterface factory with subrequest accounting: tracing, optional metrics wrapping,
  // and an external memory adjustment to pressure V8's GC. All code paths that create HTTP
  // connections (including those built from capnp capabilities via getHttpOverCapnpFactory())
  // should route through this function or getSubrequest().
  kj::Own<WorkerInterface> getSubrequestNoChecks(
      kj::FunctionParam<kj::Own<WorkerInterface>(TraceContext&, IoChannelFactory&)> func,
      SubrequestOptions options,
      CountSubrequest countSubrequest);

  // If creating a new subrequest is permitted, calls the given factory function synchronously to
  // create one.
  // If operationName is specified within options and tracing is enabled, this will add a child span
  // to the current trace span for both tracing formats.
  // TODO(o11y): In the future we may need to change the interface to support having different span
  // names and enforce that only documented spans can be emitted.
  kj::Own<WorkerInterface> getSubrequest(
      kj::FunctionParam<kj::Own<WorkerInterface>(TraceContext&, IoChannelFactory&)> func,
      SubrequestOptions options);

  // Get WorkerInterface objects to use for subrequests.
  //
  // `channel` specifies which outgoing channel to use. The special channel 0 refers to the "null"
  // binding (used for fetches where `request.fetcher` is not set), and channel 1 refers to the
  // "next" binding (used when request.fetcher is carried over from the incoming request).
  // Named bindings, e.g. Worker2Worker bindings, will have indices starting from 2. Fetcher
  // bindings declared via Worker::Global::Fetcher have a corresponding `channel` property to refer
  // to these outgoing bindings.
  //
  // `isInHouse` is true if this client represents an "in house" endpoint, i.e. some API provided
  // by the Workers platform. For example, KV namespaces are in-house. This primarily affects
  // metrics and limits:
  // - In-house requests do not count as "subrequests" for metrics and logging purposes.
  // - In-house requests are not subject to the same limits on the number of subrequests per
  //   request.
  // - In preview, in-house requests do not show up in the network tab.
  //
  // `operationName` is the name to use for the request's span, if tracing is turned on.
  kj::Own<WorkerInterface> getSubrequestChannel(uint channel,
      bool isInHouse,
      kj::Maybe<kj::String> cfBlobJson,
      kj::ConstString operationName,
      SpanAwaitedNext spanAwaitedNext = SpanAwaitedNext::NO);

  // Get WorkerInterface objects to use for subrequests.
  //
  // `channel` specifies which outgoing channel to use. The special channel 0 refers to the "null"
  // binding (used for fetches where `request.fetcher` is not set), and channel 1 refers to the
  // "next" binding (used when request.fetcher is carried over from the incoming request).
  // Named bindings, e.g. Worker2Worker bindings, will have indices starting from 2. Fetcher
  // bindings declared via Worker::Global::Fetcher have a corresponding `channel` property to refer
  // to these outgoing bindings.
  //
  // `isInHouse` is true if this client represents an "in house" endpoint, i.e. some API provided
  // by the Workers platform. For example, KV namespaces are in-house. This primarily affects
  // metrics and limits:
  // - In-house requests do not count as "subrequests" for metrics and logging purposes.
  // - In-house requests are not subject to the same limits on the number of subrequests per
  //   request.
  // - In preview, in-house requests do not show up in the network tab.
  //
  // `traceContext` is the trace context to use for the subrequest, if tracing is turned on.
  kj::Own<WorkerInterface> getSubrequestChannel(
      uint channel, bool isInHouse, kj::Maybe<kj::String> cfBlobJson, TraceContext& traceContext);

  kj::Own<WorkerInterface> getSubrequestChannel(uint channel,
      bool isInHouse,
      kj::Maybe<kj::String> cfBlobJson,
      TraceContext& traceContext,
      SpanParent userSpanParent);

  // Like getSubrequestChannel() but doesn't enforce limits. Use for trusted paths only.
  kj::Own<WorkerInterface> getSubrequestChannelNoChecks(uint channel,
      bool isInHouse,
      kj::Maybe<kj::String> cfBlobJson,
      kj::Maybe<kj::ConstString> operationName = kj::none);

  // Convenience methods that call getSubrequest*() and adapt the returned WorkerInterface objects
  // to HttpClient.
  kj::Own<kj::HttpClient> getHttpClient(uint channel,
      bool isInHouse,
      kj::Maybe<kj::String> cfBlobJson,
      kj::ConstString operationName,
      SpanAwaitedNext spanAwaitedNext = SpanAwaitedNext::NO);

  kj::Own<kj::HttpClient> getHttpClient(
      uint channel, bool isInHouse, kj::Maybe<kj::String> cfBlobJson, TraceContext& traceContext);
  // TODO(cleanup): Make it the caller's job to call asHttpClient() on the result of
  //   getSubrequest*().

  // Get a raw Cap'n Proto capability for the given channel. This is appropriate for pure RPC use
  // cases (e.g. actor operations, email dispatch) that don't create HTTP connections. If you're
  // converting the capability to an HTTP service via getHttpOverCapnpFactory(), use
  // getSubrequestNoChecks() instead and call channelFactory.getCapability() from the callback,
  // so that the external memory adjustment and other subrequest accounting are applied.
  capnp::Capability::Client getCapnpChannel(uint channel) {
    return getIoChannelFactory().getCapability(channel);
  }

  kj::Rc<IoChannelFactory::ActorChannel> getGlobalActorChannel(uint channel,
      const ActorIdFactory::ActorId& id,
      kj::Maybe<kj::String> locationHint,
      ActorGetMode mode,
      bool enableReplicaRouting,
      ActorRoutingMode routingMode,
      SpanParent parentSpan,
      kj::Maybe<ActorVersion> version,
      Persistent persistent = Persistent::NO) {
    return getIoChannelFactory().getGlobalActor(channel, id, kj::mv(locationHint), mode,
        enableReplicaRouting, routingMode, kj::mv(parentSpan), kj::mv(version), persistent);
  }
  kj::Rc<IoChannelFactory::ActorChannel> getColoLocalActorChannel(
      uint channel, kj::StringPtr id, SpanParent parentSpan) {
    return getIoChannelFactory().getColoLocalActor(channel, id, kj::mv(parentSpan));
  }

  void abortAllActors(kj::Maybe<kj::Exception&> reason) {
    getIoChannelFactory().abortAllActors(reason);
  }

  void deleteAllActors(kj::Maybe<kj::Exception&> reason) {
    getIoChannelFactory().deleteAllActors(reason);
  }

  // Test-only: gracefully evict all currently-running actors. See
  // IoChannelFactory::evictAllActorsForTest().
  kj::Promise<void> evictAllActorsForTest(IoChannelFactory::EvictWebSocketMode webSocketMode) {
    return getIoChannelFactory().evictAllActorsForTest(webSocketMode);
  }

  // Condemn and terminate JS isolate
  void abortIsolate(kj::StringPtr reason = nullptr);

  // Get an HttpClient to use for Cache API subrequests.
  kj::Own<CacheClient> getCacheClient();

  // Returns an object that ensures an async JS operation started in the current scope captures the
  // given trace span, or the current request's trace span, if no span is given.
  jsg::AsyncContextFrame::StorageScope makeAsyncTraceScope(
      Worker::Lock& lock, kj::Maybe<SpanParent> spanParent = kj::none) KJ_WARN_UNUSED_RESULT;

  // Returns an object that ensures an async JS operation started in the current scope captures
  // the given user trace span, or the current incoming request's root user trace span if none is
  // given. The originating tracer and invocation context are captured with the span so that an
  // actor continuation cannot pick up tracing state from a newer overlapping request. Storing this
  // data in the AsyncContextFrame (which on actors outlives individual requests via the IoContext's
  // delete queue) is safe because the tracer reference is weak.
  jsg::AsyncContextFrame::StorageScope makeUserAsyncTraceScope(
      Worker::Lock& lock, kj::Maybe<SpanParent> userSpan = kj::none) KJ_WARN_UNUSED_RESULT;

  // Captures the request's internal and user tracing contexts in a single async frame.
  //
  // A stateless request that starts in the root frame and observes neither span gets no frame:
  // with no entry, readers fall back to the current request's spans, and its IoContext runs no
  // other request. Actors still get a frame, so that a continuation of an unobserved request keeps
  // masking the spans of a newer, observed request in the same IoContext. So does a request that
  // starts inside another frame, whose entries it would otherwise inherit.
  class RequestTraceScope {
   public:
    RequestTraceScope(Worker::Lock& lock, IoContext& context);
    KJ_DISALLOW_COPY_AND_MOVE(RequestTraceScope);

   private:
    kj::Maybe<jsg::AsyncContextFrame::StorageScope> scope;
  };
  [[nodiscard]] RequestTraceScope makeRequestTraceScope(Worker::Lock& lock) {
    return RequestTraceScope(lock, *this);
  }

  // The user trace scope value of the current request's root user span, made once per request.
  // The request's trace frames hold it, and tracing.getActiveSpan() uses it for code that runs
  // outside them, so the request's root span is the same object either way. Returns nothing if the
  // IoContext has no current request.
  kj::Maybe<jsg::Value&> getRootUserTraceScope(Worker::Lock& lock);

  // Returns the current span being recorded.  If called while the JS lock is held, uses the trace
  // information from the current async context, if available.
  SpanParent getCurrentTraceSpan();
  SpanParent getCurrentUserTraceSpan();

  // Returns the invocation's traceId/invocationId paired with the currently-active user
  // span's spanId (as pushed by `ctx.tracing.enterSpan`), falling back to the invocation
  // root's spanId when no user span is active.
  tracing::InvocationSpanContext getInvocationSpanContext() {
    auto userSpan = getCurrentUserTraceSpan();
    return getCurrentIncomingRequest().getInvocationSpanContextForUserSpan(userSpan);
  }

  // Returns a builder for recording tracing spans (or a no-op builder if tracing is inactive).
  // If called while the JS lock is held, uses the trace information from the current async
  // context, if available.
  [[nodiscard]] SpanBuilder makeTraceSpan(kj::ConstString operationName);
  // Returns both an internal and a user tracing span, this ensures that all user spans are
  // available in internal tracing.
  [[nodiscard]] TraceContext makeUserTraceSpan(kj::ConstString operationName);
  // Like makeUserTraceSpan(), but opens only the internal span; the current user span is the
  // user span parent of whatever runs under it.
  [[nodiscard]] TraceContext makeTraceSpanWithoutUserSpan(kj::ConstString operationName);

  // Gets a CapabilityServerSet representing the capnp capabilities hosted by this request or
  // actor context. This allows us to implement the CapnpCapability::unwrap() method on
  // capabilities which allows the application to get at the underlying server object, when the
  // capability points to a local object.
  capnp::CapabilityServerSet<capnp::Capability>& getLocalCapSet() {
    return localCapSet;
  }

  void writeLogfwdr(uint channel, kj::FunctionParam<void(capnp::AnyPointer::Builder)> buildMessage);

  jsg::JsObject getPromiseContextTag(jsg::Lock& js);

  // The IoChannelFactory must be accessed through an IncomingRequest because it has some tracing
  // context built in, and the embedder may stamp outgoing calls with the request's metadata, such
  // as a loop-detection TTL. getIncomingRequestForIoChannels() says which request that is.
  //
  // TODO(later): this is made public for Python Workers. It should be possible to make this private
  // again later.
  IoChannelFactory& getIoChannelFactory() {
    return *getIncomingRequestForIoChannels().ioChannelFactory;
  }

  void pumpMessageLoop();

 private:
  jsg::Value makeTraceScopeValue(Worker::Lock& lock, kj::Maybe<SpanParent> spanParentOverride);
  jsg::Value makeUserTraceScopeValue(Worker::Lock& lock, kj::Maybe<SpanParent> userSpanOverride);

  void logWarningLaterImpl(kj::String description, WarnOnce once);

  ThreadContext& thread;

  kj::Own<WeakRef> selfRef = kj::refcounted<WeakRef>(kj::Badge<IoContext>(), *this);

  kj::Maybe<kj::Own<TmpDirStoreScope>> tmpDirStoreScope;

  kj::Own<const Worker> worker;
  kj::Maybe<Worker::Actor&> actor;
  kj::Own<LimitEnforcer> limitEnforcer;

  // Declared before the task sets and owned objects so it is destroyed after them: async resources
  // they hold report their destruction before the tracker closes.
  OwnedAsyncTracker asyncTracker;

  // List of active IncomingRequests, ordered from most-recently-started to least-recently-started.
  kj::List<IncomingRequest, &IncomingRequest::link> incomingRequests;

  kj::Maybe<kj::SourceLocation> lastDeliveredLocation;

  capnp::CapabilityServerSet<capnp::Capability> localCapSet;

  bool failOpen = false;

  // Allocates the next process-unique IoContext Id. See getId().
  static Id nextId();

  // Process-unique identifier for this IoContext. See getId().
  const Id id;

  // For debug checks.
  void* threadId;

  // For scheduled workers noRetry calls
  bool retryScheduled = true;

  kj::Maybe<Worker::Lock&> currentLock;
  kj::Maybe<InputGate::Lock> currentInputLock;

  DeleteQueuePtr deleteQueue;

  kj::Maybe<kj::Exception> abortException;
  kj::StickyFlag abortFlag;

  class PendingEvent;

  kj::Maybe<PendingEvent&> pendingEvent;
  kj::Maybe<kj::Promise<void>> abortFromHangTask;

  // Non-hibernatable WebSockets attached to this context. Declared before `ownedObjects` so that
  // WebSocket native states owned there unlink themselves while this list is still alive.
  kj::List<OrdinaryWebSocketHook, &OrdinaryWebSocketHook::link> ordinaryWebSockets;

  // Objects pointed to by IoOwn<T>s.
  // NOTE: This must live below `deleteQueue`, as some of these OwnedObjects may own attachctx()'ed
  //   objects which reference `deleteQueue` in their destructors.
  // NOTE: This must also live below `abortException` and `abortFlag`: the half of a Rust
  //   await_js() wait that settles it reads `abortException` when it is destroyed, and destroys a
  //   branch of `abortFlag`.
  OwnedObjectList ownedObjects;

  kj::Maybe<kj::Rc<ExternalPusherImpl>> externalPusher;

  // The timeout manager needs to live below `deleteQueue` because the promises may refer to
  // objects in the queue.
  //
  // ATTENTION: `timeoutManager` MUST be declared before both `waitUntilTasks` and `tasks` so it
  // outlives them. During TaskSet destruction, deferred callbacks (e.g. the one in Scheduler::wait
  // that clears the timer slot via clearTimeoutImpl) still need a live timeoutManager. C++ destroys
  // members in reverse declaration order, so declaring timeoutManager first ensures it is destroyed
  // last among these three.
  kj::Own<TimeoutManagerImpl> timeoutManager;
  // Clock reads and timer delivery advance this floor using the TimerChannel's clock policy.
  // It persists through microtasks and scope changes that expose older pending deadlines.
  kj::Maybe<kj::Date> lastObservedTime;

  kj::Date observeTime(kj::Date time);
  InputGate::Lock finishCriticalSection(InputGate::CriticalSection& section);

  kj::TaskSet waitUntilTasks;
  EventOutcome waitUntilStatusValue = EventOutcome::OK;

  void setTimeoutImpl(TimeoutId timeoutId,
      bool repeat,
      jsg::V8Ref<v8::Function> function,
      double msDelay,
      kj::Array<jsg::Value> args);

  uint addTaskCounter = 0;
  kj::TaskSet tasks;
  kj::TaskSet webSocketPumpTasks;

  // This canceler will be canceled when the IoContext is destroyed. Use it to wrap promises that
  // need to be held externally but which should error if the IoContext is canceled. This is used
  // for `makeReentryCallback()` in particular.
  kj::Canceler canceler;

  static constexpr kj::StringPtr HIBERNATING_ERROR_MESSAGE =
      "The Durable Object is hibernating."_kj;

  // Cancels the work that could still run JavaScript: reentry callbacks, timers, wait-until tasks
  // and, if `clearTasks`, `tasks` and `webSocketPumpTasks`. A canceled promise's destructor may
  // throw; this keeps canceling and returns the first exception, so the caller decides whether to
  // rethrow, log or ignore it. `makeReason` is only called if there are reentry callbacks to
  // cancel, so that the common case doesn't allocate an exception.
  kj::Maybe<kj::Exception> cancelPendingWork(
      kj::FunctionParam<kj::Exception()> makeReason, ClearTasks clearTasks);

  // Cancels pending work for hibernation/retirement (with `HIBERNATING_ERROR_MESSAGE` and
  // `ClearTasks::NO`).
  kj::Maybe<kj::Exception> cancelPendingWorkForHibernation();

  // Incremented by prepareForOnHibernate() and IncomingRequest::cancelPendingWorkForHibernation()
  // to reject reentry callbacks created earlier, while still allowing onHibernate itself to create
  // and use new callbacks before final hibernation cleanup.
  uint64_t reentryGeneration = 0;

  // Mirrors DeleteQueue::State::actionGeneration on this thread so getCrossContextExecutor() and
  // getPromiseContextTag() tag new executors with the current generation without taking a lock.
  // Kept separate from `reentryGeneration` because `DeleteQueue` guards its counter with a mutex
  // for cross-thread `tryScheduleAction()`, and only `prepareForOnHibernate()` needs to advance it
  // (since it restarts `deleteQueueSignalTask`, whereas `cancelPendingWorkForHibernation()` stops
  // the signal task permanently before context teardown).
  uint64_t actionGeneration = 0;

  // True while prepareForOnHibernate() is canceling in-flight events so ~IncomingRequest() clears
  // any cleanup tasks queued during cancellation before unlinking the request.
  bool cancelingForOnHibernate = false;

  kj::Own<WorkerInterface> getSubrequestChannelImpl(uint channel,
      bool isInHouse,
      kj::Maybe<kj::String> cfBlobJson,
      TraceContext& tracing,
      IoChannelFactory& channelFactory,
      kj::Maybe<SpanParent> userSpanParent = kj::none);

  friend class IoContext_IncomingRequest;
  template <typename T>
  friend class IoOwn;
  template <typename T>
  friend class IoPtr;

  void taskFailed(kj::Exception&& exception) override;
  void requireCurrent();
  void checkFarGet(const DeleteQueue& expectedQueue, const std::type_info& type);

  kj::Maybe<jsg::JsRef<jsg::JsObject>> promiseContextTag;
  kj::Maybe<jsg::JsRef<jsg::JsObject>> entrypointHandler;

  class Runnable {
   public:
    using Exceptional = IoContext_Runnable_Exceptional;
    virtual void run(Worker::Lock& lock) = 0;
  };
  void runImpl(Runnable& runnable,
      Worker::LockType lockType,
      kj::Maybe<InputGate::Lock> inputLock,
      Runnable::Exceptional exceptional);

  // Detect whether a callback accepts IoContext& as a second argument.
  // Used by run() and blockConcurrencyWhile() to optionally pass *this.
  template <typename Func>
  static constexpr bool runFuncAcceptsIoContext =
      std::invocable<std::decay_t<Func>&, Worker::Lock&, IoContext&>;

  // Throws a JavaScript Error carrying NO_CURRENT_INCOMING_REQUEST_DETAIL_ID if there is no
  // current IncomingRequest. If `report` is YES, also logs the miss, at most once an hour, as a
  // possible bug. An aborted context throws its abort exception instead, without logging.
  void requireCurrentIncomingRequestForRun(ReportRunWithoutRequest report);

  // Internal implementation of run(), always invoked with a single-arg callback. `report` is
  // passed to requireCurrentIncomingRequestForRun() for the check made when called. The checks
  // made after waiting for a lock never report: the request can end during any wait, so losing
  // it there is no sign of a bug.
  template <typename Func>
  kj::PromiseForResult<Func, Worker::Lock&> runSingle(Func&& func,
      kj::Maybe<InputGate::Lock> inputLock = kj::none,
      ReportRunWithoutRequest report = ReportRunWithoutRequest::YES);

  template <typename Func>
  kj::PromiseForResult<Func, Worker::Lock&> runSingle(
      Func&& func, kj::Maybe<kj::Rc<InputGate::CriticalSection>> criticalSection);

  // Internal implementation of blockConcurrencyWhile(), always invoked with a single-arg callback.
  template <typename Func>
  jsg::PromiseForResult<Func, void, true> blockConcurrencyWhileImpl(jsg::Lock& js, Func&& callback);

  void abortFromHang(Worker::AsyncLock& asyncLock);

  template <typename T>
  struct IdentityFunc {
    inline T operator()(jsg::Lock&, T&& value) const {
      return kj::mv(value);
    }
  };
  template <>
  struct IdentityFunc<void> {
    inline void operator()(jsg::Lock&) const {}
  };

  template <typename T>
  struct ExceptionOr_ {
    using Type = kj::OneOf<T, kj::Exception>;
  };
  template <>
  struct ExceptionOr_<void> {
    using Type = kj::Maybe<kj::Exception>;
  };
  template <typename T>
  using ExceptionOr = ExceptionOr_<T>::Type;

  template <typename T, typename InputLockOrMaybeCriticalSection, typename Func>
  jsg::PromiseForResult<Func, T, true> awaitIoImpl(
      jsg::Lock& js, kj::Promise<T> promise, InputLockOrMaybeCriticalSection ilOrCs, Func&& func);

  // The I/O half of awaitIoImpl() and awaitIoAndRun(): waits for `promise` as a task of this
  // IoContext, then calls `func(Worker::Lock&, ExceptionOr<T>&&)` in run(), under `ilOrCs`, in the
  // async context frame that is current when this is called, with an async trace resource as the
  // turn's cause. The caller checks that this IoContext is current.
  template <typename T, typename InputLockOrMaybeCriticalSection, typename Func>
  void resumeAfterIo(
      jsg::Lock& js, kj::Promise<T> promise, InputLockOrMaybeCriticalSection ilOrCs, Func&& func);

  // The async trace resource for the awaitIo() bridge. Inert if the context is not traced.
  // awaitJs()'s is makeAwaitJsResource().
  AsyncResource makeAwaitIoResource() const {
    KJ_IF_SOME(tracker, tryGetAsyncTracker()) {
      KJ_IF_SOME(name, awaitIoOperationName) {
        awaitIoOperationName = kj::none;
        auto resource = tracker.create(AsyncKind::OPERATION, name);
        resource.markBound();
        return resource;
      }
      return tracker.adoptOrCreate(AsyncKind::KJ_TO_JS, "awaitIo"_kj);
    }
    return {};
  }

  // Set by AwaitIoOperation.
  mutable kj::Maybe<kj::StringPtr> awaitIoOperationName;

  // The IncomingRequest that is currently considered "current". This is always the
  // latest-starting request that hasn't yet completed.
  //
  // For stateless requests, there is only ever one IncomingRequest per IoContext. For
  // actors, there is one IoContext per actor, and each incoming request to the actor
  // creates a new  IncomingRequest.
  //
  // The current request is tracked for metrics, logging, and tracing purposes. Any resource
  // usage on the part of the actor, including outgoing subrequests, is attributed to the current
  // request for logging and tracing. This is a hack, we don't actually know which request
  // "caused" any particular resource usage, so this is merely our best guess.
  IncomingRequest& getCurrentIncomingRequest() {
    KJ_REQUIRE(!incomingRequests.empty(), "the IoContext has no current IncomingRequest",
        lastDeliveredLocation);
    return incomingRequests.front();
  }

  // The request whose IoChannelFactory getIoChannelFactory() returns: the newest request that is
  // still running, or the current request if every request has returned.
  //
  // An actor's newest request stays current after it returns, while it waits for background work,
  // so picking the newest running request stops a long-returned request from governing calls that
  // still-running requests make (such as calls through a long-lived JS RPC session). Work left
  // running after a request returns also uses the newest running request's channels, since we
  // don't know which request started that work.
  IncomingRequest& getIncomingRequestForIoChannels();

  // Run the given callback within the scope of this IoContext. This encapsulates the
  // setup of a number of scopes that must be entered prior to running within the
  // context, including entering the V8StackScope and acquiring the Worker::Lock.
  void runInContextScope(Worker::LockType lockType,
      kj::Maybe<InputGate::Lock> inputLock,
      kj::Function<void(Worker::Lock&)> func);

  kj::Promise<void> deleteQueueSignalTask;
  static kj::Promise<void> startDeleteQueueSignalTask(IoContext* context);

  // Runs the actions queued on deleteQueue under the input lock and current IncomingRequest. If
  // the run loses its request while waiting for a lock, they stay queued; other failures abort.
  kj::Promise<void> runQueuedActions();

  // Called by IncomingRequest::delivered() when an actor gets a request after having none. Runs
  // the cross-context actions queued meanwhile as a waitUntil task of the request, or drops them.
  void handleActionsQueuedWhileIdle(kj::StringPtr eventType, DropQueuedCrossContextActions drop);

  friend class Finalizeable;
  friend class DeleteQueue;
  template <typename T>
  friend kj::Promise<ExceptionOr<T>> promiseForExceptionOrT(kj::Promise<T> promise);
  template <typename Result>
  friend Result throwOrReturnResult(
      jsg::Lock& js, IoContext::ExceptionOr<Result>&& exceptionOrResult);
  template <typename T>
  friend AsyncOutcome asyncOutcomeOf(const IoContext::ExceptionOr<T>& exceptionOrT);

  template <TopUpFlag topUp, typename Func>
  auto makeReentryCallbackImpl(Func func, kj::Own<void> attachment);
};

// The SuppressIoContextScope utility is used to temporarily suppress the active IoContext
// on the current thread while it is in scope.
struct SuppressIoContextScope {
  IoContext* cached;
  SuppressIoContextScope();
  ~SuppressIoContextScope() noexcept(false);
  KJ_DISALLOW_COPY_AND_MOVE(SuppressIoContextScope);
};

// =======================================================================================
// inline implementation details

template <typename T>
kj::Promise<T> IoContext::lockOutputWhile(kj::Promise<T> promise) {
  return getActorOrThrow().getOutputGate().lockWhile(kj::mv(promise), getCurrentTraceSpan());
}

template <typename Func>
kj::PromiseForResult<Func, Worker::Lock&> IoContext::runSingle(
    Func&& func, kj::Maybe<kj::Rc<InputGate::CriticalSection>> criticalSection) {
  // See the other runSingle().
  KJ_DASSERT(!jsg::isInGcDestructor(), "IoContext::run() called from a destructor the GC runs");
  KJ_IF_SOME(cs, criticalSection) {
    requireCurrentIncomingRequestForRun(ReportRunWithoutRequest::YES);
    return cs.get()
        ->wait(getCurrentTraceSpan())
        .then([self = addWeakToThis(), func = kj::fwd<Func>(func)](
                  InputGate::Lock&& inputLock) mutable {
      return self.assertLive().runSingle(
          kj::fwd<Func>(func), kj::mv(inputLock), ReportRunWithoutRequest::NO);
    });
  } else {
    return runSingle(kj::fwd<Func>(func));
  }
}

template <typename Func>
kj::PromiseForResult<Func, Worker::Lock&> IoContext::runSingle(
    Func&& func, kj::Maybe<InputGate::Lock> inputLock, ReportRunWithoutRequest report) {
  // run() reads the current async context from V8, which code that the GC runs must not touch.
  // A destructor that the GC may run defers its work instead (see logWarningLater()).
  KJ_DASSERT(!jsg::isInGcDestructor(), "IoContext::run() called from a destructor the GC runs");
  // Before we try running anything, let's make sure our IoContext hasn't been aborted. If it has
  // been aborted, there's likely not an active request so later operations will fail anyway.
  KJ_IF_SOME(ex, abortException) {
    return ex.clone();
  }
  // The setup below needs the current request. Re-entry with the input lock checks again.
  requireCurrentIncomingRequestForRun(report);

  kj::Promise<Worker::AsyncLock> asyncLockPromise = nullptr;
  KJ_IF_SOME(a, actor) {
    if (inputLock == kj::none) {
      return a.getInputGate()
          .wait(getCurrentTraceSpan())
          .then([self = addWeakToThis(), func = kj::fwd<Func>(func)](
                    InputGate::Lock&& inputLock) mutable {
        return self.assertLive().runSingle(
            kj::fwd<Func>(func), kj::mv(inputLock), ReportRunWithoutRequest::NO);
      });
    }

    asyncLockPromise = worker->takeAsyncLockWhenActorCacheReady(now(), a, getMetrics());
  } else {
    asyncLockPromise = worker->takeAsyncLock(getMetrics());
  }

  return asyncLockPromise.then([self = addWeakToThis(), inputLock = kj::mv(inputLock),
                                   func = kj::fwd<Func>(func)](Worker::AsyncLock lock) mutable {
    auto& context = self.assertLive();
    // Re-check if the context was aborted or lost its request while we waited for the lock.
    KJ_IF_SOME(ex, context.abortException) {
      kj::throwException(ex.clone());
    }
    context.requireCurrentIncomingRequestForRun(ReportRunWithoutRequest::NO);

    using Result = decltype(func(kj::instance<Worker::Lock&>()));

    if constexpr (kj::isSameType<Result, void>()) {
      struct RunnableImpl: public Runnable {
        Func func;

        RunnableImpl(Func&& func): func(kj::fwd<Func>(func)) {}
        void run(Worker::Lock& lock) override {
          func(lock);
        }
      };

      RunnableImpl runnable(kj::fwd<Func>(func));
      context.runImpl(runnable, lock, kj::mv(inputLock), Runnable::Exceptional(false));
    } else {
      struct RunnableImpl: public Runnable {
        Func func;
        kj::Maybe<Result> result;

        RunnableImpl(Func&& func): func(kj::fwd<Func>(func)) {}
        void run(Worker::Lock& lock) override {
          result = func(lock);
        }
      };

      RunnableImpl runnable{kj::fwd<Func>(func)};
      context.runImpl(runnable, lock, kj::mv(inputLock), Runnable::Exceptional(false));
      KJ_IF_SOME(r, runnable.result) {
        return kj::mv(r);
      } else {
        KJ_UNREACHABLE;
      }
    }
  });
}

template <typename T, typename Func>
jsg::PromiseForResult<Func, T, true> IoContext::awaitIo(
    jsg::Lock& js, kj::Promise<T> promise, Func&& func) {
  return awaitIoImpl(
      js, promise.attach(registerPendingEvent()), getCriticalSection(), kj::fwd<Func>(func));
}

template <typename T>
jsg::Promise<T> IoContext::awaitIo(jsg::Lock& js, kj::Promise<T> promise) {
  return awaitIoImpl(
      js, promise.attach(registerPendingEvent()), getCriticalSection(), IdentityFunc<T>());
}

template <typename T, typename Func>
jsg::PromiseForResult<Func, T, true> IoContext::awaitIoWithInputLock(
    jsg::Lock& js, kj::Promise<T> promise, Func&& func) {
  return awaitIoImpl(
      js, promise.attach(registerPendingEvent()), getInputLock(), kj::fwd<Func>(func));
}

template <typename T>
jsg::Promise<T> IoContext::awaitIoWithInputLock(jsg::Lock& js, kj::Promise<T> promise) {
  return awaitIoImpl(js, promise.attach(registerPendingEvent()), getInputLock(), IdentityFunc<T>());
}

template <typename T, typename Func>
jsg::PromiseForResult<Func, T, true> IoContext::awaitIoWithoutPendingEvent(
    jsg::Lock& js, kj::Promise<T> promise, Func&& func) {
  return awaitIoImpl(js, kj::mv(promise), getCriticalSection(), kj::fwd<Func>(func));
}

template <typename T>
jsg::Promise<T> IoContext::awaitIoLegacy(jsg::Lock& js, kj::Promise<T> promise) {
  return awaitIoImpl(js, kj::mv(promise), getCriticalSection(), IdentityFunc<T>());
}

// To reduce the code size impact of awaitIoImpl, move promise continuation code out of
// awaitIoImpl() where possible. This way, the then() parameters are only templated based on one
// type each.
template <typename T>
kj::Promise<IoContext::ExceptionOr<T>> promiseForExceptionOrT(kj::Promise<T> promise) {
  if constexpr (jsg::isVoid<T>()) {
    return promise.then([]() -> IoContext::ExceptionOr<T> { return kj::none; },
        [](kj::Exception&& exception) -> IoContext::ExceptionOr<T> { return kj::mv(exception); });
  } else {
    return promise.then([](T&& result) -> IoContext::ExceptionOr<T> { return kj::mv(result); },
        [](kj::Exception&& exception) -> IoContext::ExceptionOr<T> { return kj::mv(exception); });
  }
};

template <typename T>
AsyncOutcome asyncOutcomeOf(const IoContext::ExceptionOr<T>& exceptionOrT) {
  if constexpr (jsg::isVoid<T>()) {
    return exceptionOrT == kj::none ? AsyncOutcome::OK : AsyncOutcome::ERROR;
  } else {
    return exceptionOrT.template is<kj::Exception>() ? AsyncOutcome::ERROR : AsyncOutcome::OK;
  }
}

template <typename Result>
Result throwOrReturnResult(jsg::Lock& js, IoContext::ExceptionOr<Result>&& exceptionOrResult) {
  if constexpr (jsg::isVoid<Result>()) {
    KJ_IF_SOME(e, exceptionOrResult) {
      // Now that we're in a promise continuation, we can convert the error and get a good stack
      // trace.
      js.throwException(kj::mv(e));
    }
  } else {
    KJ_SWITCH_ONEOF(exceptionOrResult) {
      KJ_CASE_ONEOF(e, kj::Exception) {
        // Now that we're in a promise continuation, we can convert the error and get a good stack
        // trace.
        js.throwException(kj::mv(e));
      }
      KJ_CASE_ONEOF(result, Result) {
        return kj::mv(result);
      }
    }
    KJ_UNREACHABLE;
  }
};

template <typename T, typename InputLockOrMaybeCriticalSection, typename Func>
void IoContext::resumeAfterIo(
    jsg::Lock& js, kj::Promise<T> promise, InputLockOrMaybeCriticalSection ilOrCs, Func&& func) {
  // WARNING: The fact that `promise` has been passed by value whereas `func` is by reference is
  // actually important, because this means that if we throw an exception here in the function
  // body, `promise` will be destroyed first, before `func`. That's important as often `func`
  // holds ownership of objects that `promise` depends on.

  // `func` gets what the KJ promise failed with, rather than the task failing, so that it can
  // handle it.
  kj::Promise<ExceptionOr<T>> promiseExceptionOrT = promiseForExceptionOrT(kj::mv(promise));

  // Settled when the KJ promise completes; causes the turn that resumes JavaScript.
  AsyncResource asyncTraceResource = makeAwaitIoResource();

  addTask(promiseExceptionOrT.then(
      // The frame current now is the one the I/O was started in, which `func` runs in, rather
      // than whichever is current when the promise completes.
      [this, ilOrCs = kj::mv(ilOrCs), maybeAsyncContext = jsg::AsyncContextFrame::currentRef(js),
          asyncTraceResource = kj::mv(asyncTraceResource),
          // Reminder: It's important that `func` gets attached to the promise before the whole
          // thing is passed to `addTask()`, so that it's impossible for `func` to be destroyed
          // before the inner promise.
          func = kj::fwd<Func>(func)](ExceptionOr<T>&& exceptionOrT) mutable {
    asyncTraceResource.settle(asyncOutcomeOf<T>(exceptionOrT));

    struct FuncResultPair {
      // It's important that `exceptionOrT` is destroyed before `Func`. Lambda captures are
      // destroyed in unspecified order, so we wrap them in a struct to make it explicit.
      Func func;
      ExceptionOr<T> exceptionOrT;
    };

    return run(
        [funcResultPair = FuncResultPair{kj::fwd<Func>(func), kj::mv(exceptionOrT)},
            maybeAsyncContext = kj::mv(maybeAsyncContext),
            asyncTraceResource = kj::mv(asyncTraceResource)](Worker::Lock& lock) mutable {
      asyncTraceResource.enterAsTurnCause();
      jsg::AsyncContextFrame::Scope asyncScope(lock, maybeAsyncContext);
      funcResultPair.func(lock, kj::mv(funcResultPair.exceptionOrT));
    },
        kj::mv(ilOrCs));
  }));
}

template <typename T, typename InputLockOrMaybeCriticalSection, typename Func>
jsg::PromiseForResult<Func, T, true> IoContext::awaitIoImpl(
    jsg::Lock& js, kj::Promise<T> promise, InputLockOrMaybeCriticalSection ilOrCs, Func&& func) {
  // WARNING: As in resumeAfterIo(), `promise` is passed by value and `func` by reference, and
  // `promise` is moved into a local, so that if we throw an exception here, `promise` is destroyed
  // before `func`.
  kj::Promise<T> ownedPromise = kj::mv(promise);

  requireCurrent();

  // `T` is the type produced by the input promise. `Result` is the type of the final output
  // promise. `Func` transforms from `T` to `Result`.
  using Result = jsg::ReturnType<Func, T, true>;

  // Reminder: This can throw JsExceptionThrown if the execution context has been terminated.
  // it's important in that case that `ownedPromise` will be destroyed before `func`.
  auto [jsPromise, resolver] = js.newPromiseAndResolver<ExceptionOr<Result>>();

  // resumeAfterIo() passes `func` what the KJ promise failed with, so that it can propagate to
  // JavaScript. It runs `func` in the async context frame that is current now: if the promise is
  // rejected, and there is no rejection handler attached to it, an unhandledrejection event will
  // be scheduled, and scheduling that event needs to be done within the appropriate frame to
  // propagate the correct context.
  resumeAfterIo<T>(js, kj::mv(ownedPromise), kj::mv(ilOrCs),
      [resolver = kj::mv(resolver), func = kj::fwd<Func>(func)](
          Worker::Lock& lock, ExceptionOr<T>&& exceptionOrT) mutable {
    jsg::Lock& js = lock;

    if constexpr (jsg::isVoid<T>()) {
      KJ_IF_SOME(e, exceptionOrT) {
        // We don't use `resolver.reject()` here because if we convert the kj::Exception into
        // a JS Error here, it won't have a useful stack trace. V8 can generate a good stack
        // trace as long as we construct the Error inside of a promise continuation, so we use
        // a `.then()` below that actually extracts the kj::Exception and turn it into a JS
        // Error.
        resolver.resolve(js, kj::mv(e));
      } else {
        try {
          js.tryCatch([&]() {
            if constexpr (jsg::isVoid<Result>()) {
              func(js);
              resolver.resolve(js, kj::none);
            } else {
              resolver.resolve(js, func(js));
            }
          }, [&](jsg::Value error) {
            // Here we can just `resolver.reject` because we already have a JS exception.
            resolver.reject(js, error.getHandle(js));
          });
        } catch (jsg::JsExceptionThrown&) {
          // An uncatchable JS exception -- presumably, the isolate has been terminated. We
          // can't convert this into a promise rejection, we need to just propagate it up.
          throw;
        } catch (...) {
          // Again, pass along the KJ exception so we can convert it later in the right context.
          resolver.resolve(js, kj::getCaughtExceptionAsKj());
        }
      }
    } else {
      // T is not void.
      KJ_SWITCH_ONEOF(exceptionOrT) {
        KJ_CASE_ONEOF(exception, kj::Exception) {
          // Again, pass along the KJ exception so we can convert it later in the right context.
          resolver.resolve(js, kj::mv(exception));
        }
        KJ_CASE_ONEOF(result, T) {
          try {
            js.tryCatch([&]() {
              if constexpr (jsg::isVoid<Result>()) {
                func(js, kj::mv(result));
                resolver.resolve(js, kj::none);
              } else {
                resolver.resolve(js, func(js, kj::mv(result)));
              }
            }, [&](jsg::Value error) {
              // Here we can just `resolver.reject` because we already have a JS exception.
              resolver.reject(js, error.getHandle(js));
            });
          } catch (jsg::JsExceptionThrown&) {
            // An uncatchable JS exception -- presumably, the isolate has been terminated. We
            // can't convert this into a promise rejection, we need to just propagate it up.
            throw;
          } catch (...) {
            // Again, pass along the KJ exception so we can convert it later in the right context.
            resolver.resolve(js, kj::getCaughtExceptionAsKj());
          }
        }
      }
    }
  });

  // Reminder: This can throw JsExceptionThrown if the execution context has been terminated. We
  // have already disowned `promise` and `func` by this point, though, so teardown order is no
  // longer our concern.
  return jsPromise.then(js, throwOrReturnResult<Result>);
}

template <typename T, typename Func>
void IoContext::awaitIoAndRun(kj::Promise<T> promise, Func&& func) {
  // Takes no jsg::Lock, unlike awaitIo(), because its Rust callers' C++ shims don't use C++ JSG.
  requireCurrent();
  resumeAfterIo<T>(getCurrentLock(), promise.attach(registerPendingEvent()), getCriticalSection(),
      [func = kj::fwd<Func>(func)](Worker::Lock& lock, ExceptionOr<T>&& exceptionOrT) mutable {
    // Rethrowing what `promise` failed with, rather than handing it to `func`, fails the task.
    if constexpr (jsg::isVoid<T>()) {
      KJ_IF_SOME(exception, exceptionOrT) {
        kj::throwFatalException(kj::mv(exception));
      }
      func(lock);
    } else {
      KJ_SWITCH_ONEOF(exceptionOrT) {
        KJ_CASE_ONEOF(exception, kj::Exception) {
          kj::throwFatalException(kj::mv(exception));
        }
        KJ_CASE_ONEOF(result, T) {
          func(lock, kj::mv(result));
        }
      }
    }
  });
}

template <typename T>
kj::_::ReducePromises<T> IoContext::awaitJs(jsg::Lock& js, jsg::Promise<T> jsPromise) {
  if constexpr (jsg::isVoid<T>()) {
    return awaitJsImpl<void>(js, kj::mv(jsPromise), [](jsg::Lock&) {});
  } else {
    return awaitJsImpl<T>(
        js, kj::mv(jsPromise), [](jsg::Lock&, T&& result) -> T { return kj::mv(result); });
  }
}

template <typename T, typename Func>
auto IoContext::awaitJs(
    jsg::Lock& js, jsg::Promise<T> jsPromise, Func&& func, JsRejectionConverter convertRejection) {
  if constexpr (jsg::isVoid<T>()) {
    using Result = decltype(func(js));
    return awaitJsImpl<Result>(js, kj::mv(jsPromise), kj::fwd<Func>(func), convertRejection);
  } else {
    using Result = decltype(func(js, kj::instance<T&&>()));
    return awaitJsImpl<Result>(js, kj::mv(jsPromise), kj::fwd<Func>(func), convertRejection);
  }
}

// Settles the KJ promise returned by awaitJsImpl() when the JavaScript promise settles. Both of
// the JavaScript promise's handlers hold it through an IoOwn, so it's used only in the IoContext
// that started the wait and is destroyed with that IoContext at the latest. If the JavaScript
// promise never settles and its handlers are garbage-collected, it rejects the KJ promise.
template <typename Result, typename Func>
class IoContext::AwaitJsFulfiller final: public kj::Refcounted {
 public:
  AwaitJsFulfiller(kj::Own<const AtomicWeakRef<Worker::Isolate>> maybeIsolate,
      kj::Own<kj::PromiseFulfiller<Result>> fulfiller,
      Func func,
      AsyncResource asyncTraceResource)
      : fulfiller(kj::mv(fulfiller)),
        maybeIsolate(kj::mv(maybeIsolate)),
        asyncTraceResource(kj::mv(asyncTraceResource)),
        func(kj::mv(func)) {}

  ~AwaitJsFulfiller() noexcept(false) {
    if (!isDone) {
      rejectNeverSettled();
    }
  }

  // Called when the JavaScript promise resolves to `result` (nothing, if it's void). Fulfills the
  // KJ promise with `fn(js, result...)`, or rejects it if `fn` throws.
  //
  // `fn` runs and its result is handed to KJ within this one continuation, so no further
  // microtask is needed to transfer the result to the KJ promise chain.
  //
  // If the KJ promise has been destroyed, such as when the wait was canceled or the IoContext's
  // abort won, `fn` doesn't run, since it may refer to state owned by a caller that no longer
  // exists. This decides whether to run `fn`; it isn't a guard for fulfill(), which is
  // idempotent.
  void fulfillWith(jsg::Lock& js, auto&& fn, auto&&... result) {
    if (!fulfiller->isWaiting()) {
      // The trace still reports how the JavaScript promise settled, as it does when the promise
      // rejects.
      settle(AsyncOutcome::OK);
      return;
    }

    js.tryCatch([&]() {
      if constexpr (jsg::isVoid<Result>()) {
        fn(js, kj::fwd<decltype(result)>(result)...);
        fulfiller->fulfill();
      } else {
        fulfiller->fulfill(fn(js, kj::fwd<decltype(result)>(result)...));
      }
      settle(AsyncOutcome::OK);
    }, [&](jsg::Value jsException) { rejectWithJsException(js, jsException.getHandle(js)); });
  }

  void fulfill(jsg::Lock& js, auto&&... result) {
    fulfillWith(js, func, kj::fwd<decltype(result)>(result)...);
  }

  // Called when the JavaScript promise rejects with `jsException`, or `fn` throws it.
  void rejectWithJsException(jsg::Lock& js,
      v8::Local<v8::Value> jsException,
      JsRejectionConverter convertRejection = nullptr) {
    auto& context = IoContext::current();

    auto isolate = context.getCurrentLock().getIsolate();

    // TODO(someday): We log an "uncaught exception" here whenever a promise returned from JS to
    //   C++ rejects. However, the C++ code waiting on the promise may do its own logging (e.g.
    //   event.respondWith() does), in which case this is redundant. But, it's difficult to be
    //   sure that all C++ consumers log properly, and even if they do, the stack trace is lost
    //   once the exception has been tunneled into a KJ exception, so the later logging won't be
    //   as useful. We should improve the tunneling to include stack traces and ensure that all
    //   consumers do in fact log exceptions, then we can remove this.
    context.logUncaughtException(
        UncaughtExceptionSource::INTERNAL_ASYNC, jsg::JsValue(jsException));

    auto exception = convertRejection != nullptr ? convertRejection(js, jsException) : kj::none;
    fulfiller->reject(kj::mv(exception).orDefault(
        [&] { return jsg::createTunneledException(isolate, jsException); }));
    settle(AsyncOutcome::ERROR);
  }

 private:
  kj::Own<kj::PromiseFulfiller<Result>> fulfiller;
  kj::Own<const AtomicWeakRef<Worker::Isolate>> maybeIsolate;
  // Settled when the JavaScript promise settles.
  AsyncResource asyncTraceResource;
  bool isDone = false;
  // Stored here rather than in its own allocation when `Func` is not GC-visitable. It may outlive
  // the KJ wait, although fulfill() won't invoke it after cancellation, so its captures must remain
  // safe to destroy later. When `Func` is GC-visitable, the JS handler owns it instead and this
  // member is an empty placeholder.
  Func func;

  void settle(AsyncOutcome outcome) {
    isDone = true;
    asyncTraceResource.settle(outcome);
  }

  void rejectNeverSettled() {
    // We use a weak isolate reference here in case the isolate gets dropped before this code
    // is executed. In that case we default to `false` as we cannot access the original isolate.
    auto hasExcessivelyExceededHeapLimit = maybeIsolate->tryAddStrongRef()
                                               .map([](kj::Own<const Worker::Isolate> isolate) {
      return isolate->getLimitEnforcer().hasExcessivelyExceededHeapLimit();
    }).orDefault(false);
    if (hasExcessivelyExceededHeapLimit) {
      fulfiller->reject(memoryLimitException());
    } else {
      // The JavaScript resolver was garbage collected, i.e. JavaScript will never resolve
      // this promise.
      fulfiller->reject(neverSettledException());
    }
  }
};

template <typename Result, typename T, typename Func>
kj::_::ReducePromises<Result> IoContext::awaitJsImpl(
    jsg::Lock& js, jsg::Promise<T> jsPromise, Func&& func, JsRejectionConverter convertRejection) {
  static_assert(!isKjOwningHandle<T>(),
      "awaitJs() must not await a JS promise resolving to a KJ/Cap'n Proto owning handle or IoOwn "
      "(if execution terminates between .then() and awaitJs(), the handle is stranded on the V8 "
      "heap or in the IoContext). Have the JS promise resolve to plain data and construct the "
      "handle inside `func` of the 3-argument awaitJs(js, promise, func) overload.");

  auto paf = kj::newPromiseAndFulfiller<Result>();
  auto& isolate = Worker::Isolate::from(js);

  struct NoStoredFunc {};
  constexpr bool kVisitable = jsg::isGcVisitable<kj::Decay<Func>>();
  using StoredFunc = std::conditional_t<kVisitable, NoStoredFunc, kj::Decay<Func>>;

  auto makeStoredFunc = [&]() -> StoredFunc {
    if constexpr (kVisitable) {
      return NoStoredFunc{};
    } else {
      return kj::fwd<Func>(func);
    }
  };

  auto fulfiller = kj::rc<AwaitJsFulfiller<Result, StoredFunc>>(
      isolate.getWeakRef(), kj::mv(paf.fulfiller), makeStoredFunc(), makeAwaitJsResource());
  auto errorHandler = [fulfiller = addObject(fulfiller.addRef()), convertRejection](
                          jsg::Lock& js, jsg::Value jsException) mutable {
    fulfiller->rejectWithJsException(js, jsException.getHandle(js), convertRejection);
  };

  if constexpr (kVisitable) {
    if constexpr (jsg::isVoid<T>()) {
      jsPromise.then(js,
          JSG_VISITABLE_LAMBDA(
              (fulfiller = addObject(kj::mv(fulfiller)), func = kj::fwd<Func>(func)), (func),
              (jsg::Lock & js) mutable { fulfiller->fulfillWith(js, func); }),
          kj::mv(errorHandler));
    } else {
      jsPromise.then(js,
          JSG_VISITABLE_LAMBDA(
              (fulfiller = addObject(kj::mv(fulfiller)), func = kj::fwd<Func>(func)), (func),
              (jsg::Lock & js, T&& result) mutable {
                fulfiller->fulfillWith(js, func, kj::mv(result));
              }),
          kj::mv(errorHandler));
    }
  } else {
    if constexpr (jsg::isVoid<T>()) {
      jsPromise.then(js, [fulfiller = addObject(kj::mv(fulfiller))](jsg::Lock& js) mutable {
        fulfiller->fulfill(js);
      }, kj::mv(errorHandler));
    } else {
      jsPromise.then(
          js, [fulfiller = addObject(kj::mv(fulfiller))](jsg::Lock& js, T&& result) mutable {
        fulfiller->fulfill(js, kj::mv(result));
      }, kj::mv(errorHandler));
    }
  }

  return paf.promise.exclusiveJoin(onAbort().then([]() -> Result { KJ_UNREACHABLE; }));
}

template <IoContext::TopUpFlag topUp, typename Func>
auto IoContext::makeReentryCallback(Func func) {
  // A reentry callback is meant for *re-*entry, so should only be created while already inside
  // the IoContext. Initial entry into the IoContext should just use run().
  requireCurrent();

  // We need to:
  // - Use addTask() to make sure that, if we're in an actor, the IncomingEvent stays alive while
  //   the callback exists (and hibernation is blocked).
  // - Call registerPendingEvent() to make sure that, if we're NOT in an actor, we don't conclude
  //   that there's nothing left to wait for while the callback exists.
  // TODO(perf): Probably both of these things could be done in simpler ways involving less
  //   allocation, but it would require some refactoring.
  auto [promise, fulfiller] = kj::newPromiseAndFulfiller<void>();
  addTask(kj::mv(promise));
  auto releaseNotifier =
      kj::defer([fulfiller = kj::mv(fulfiller), pe = registerPendingEvent()]() mutable {
    fulfiller->fulfill();
  });

  return makeReentryCallbackImpl<topUp>(kj::mv(func), kj::heap(kj::mv(releaseNotifier)));
}

template <IoContext::TopUpFlag topUp, typename Func>
auto IoContext::makeReentryCallbackWeak(Func func) {
  requireCurrent();

  // Skip the addTask stuff but still do attach a pending event.
  return makeReentryCallbackImpl<topUp>(kj::mv(func), registerPendingEvent());
}

template <IoContext::TopUpFlag topUp, typename Func>
auto IoContext::makeReentryCallbackImpl(Func func, kj::Own<void> attachment) {
  // The critical section belongs to this IoContext along with the function, so destroying the
  // IoContext releases the section's input lock even while something outside the IoContext holds
  // the callback. The actor destroys its InputGate after its IoContext, and the InputGate must
  // have no locks left.
  struct Reentry {
    Func func;
    kj::Maybe<kj::Rc<InputGate::CriticalSection>> cs;
  };
  // Refcounted so that a run() still in flight keeps the function alive after the callback is
  // dropped.
  auto reentry = kj::refcountedWrapper<ReverseIoOwn<Reentry>>(
      addObjectReverse(kj::heap(Reentry{kj::fwd<Func>(func), getCriticalSection()})));

  return [self = getWeakRef(), attachment = kj::mv(attachment), reentry = kj::mv(reentry),
             generation = reentryGeneration, isActor = actor != kj::none](
             auto&&... params) mutable {
    auto maybeCtx = self->tryGet();
    if (maybeCtx == kj::none) {
      auto e = JSG_KJ_EXCEPTION(FAILED, Error,
          "The execution context which hosts this callback is no longer running.");
      if (isActor) {
        // The callback was hosted by a Durable Object that has since reset, so mark the error
        // the same way other actor-reset errors are marked. This is what gives the JavaScript
        // error its `durableObjectReset` property; without it, a call on a stale RpcTarget
        // could only be recognized by comparing the message. The call never entered user code,
        // but the error is not marked retryable, matching an in-flight call that an abort
        // interrupts.
        jsg::annotateBroken(e, "broken.dropped");
      }
      kj::throwException(kj::mv(e));
    }
    auto& ctx = KJ_ASSERT_NONNULL(maybeCtx);
    JSG_REQUIRE(generation == ctx.reentryGeneration, Error, HIBERNATING_ERROR_MESSAGE);

    if constexpr (topUp == TOP_UP) {
      ctx.getLimitEnforcer().topUpActor();
    }

    auto cs = reentry->getWrapped()->cs.map(
        [](kj::Rc<InputGate::CriticalSection>& c) { return c.addRef(); });
    return ctx.canceler.wrap(ctx.run(
        [reentry = kj::addRef(*reentry), ... params = kj::fwd<decltype(params)>(params)](
            Worker::Lock& lock, IoContext& ctx) mutable {
      using ResultType = kj::Decay<decltype(func(lock, ctx, kj::fwd<decltype(params)>(params)...))>;

      auto& func = reentry->getWrapped()->func;

      if constexpr (kj::isSameType<ResultType, void>()) {
        func(lock, ctx, kj::fwd<decltype(params)>(params)...);
      } else if constexpr (jsg::isPromise<ResultType>()) {
        return ctx.awaitJs(lock, func(lock, ctx, kj::fwd<decltype(params)>(params)...));
      } else {
        return func(lock, ctx, kj::fwd<decltype(params)>(params)...);
      }
    },
        kj::mv(cs)));
  };
}

template <typename T>
inline IoOwn<T> IoContext::addObject(kj::Own<T> obj) {
  requireCurrent();
  return deleteQueue.queue->addObject(kj::mv(obj), ownedObjects);
}

template <typename T>
inline IoPtr<T> IoContext::addObject(T& obj) {
  requireCurrent();
  return IoPtr<T>(deleteQueue.queue.addRef(), &obj);
}

template <typename T>
inline IoOwn<T> IoContext::addObject(kj::Rc<T> obj) {
  return addObject(obj.toOwn());
}

namespace _ {
template <typename R, typename C, typename First, typename Second, typename... Rest>
constexpr bool functorTakesIoContext(R (C::*)(First, Second, Rest...)) {
  return kj::isSameType<Second, IoContext&>();
}

template <typename R, typename C, typename First, typename Second, typename... Rest>
constexpr bool functorTakesIoContext(R (C::*)(First, Second, Rest...) const) {
  return kj::isSameType<Second, IoContext&>();
}

template <typename T>
constexpr bool functorTakesIoContext(T) {
  return false;
}

template <typename Func>
constexpr bool functorTakesIoContext() {
  if constexpr (requires { &Func::operator(); }) {
    return functorTakesIoContext(&Func::operator());
  } else {
    return false;
  }
}
}  // namespace _

template <typename Func>
auto IoContext::addFunctor(Func&& func) {
  constexpr bool injectIoContext = _::functorTakesIoContext<kj::Decay<Func>>();

  if constexpr (kj::isReference<Func>()) {
    return [func = addObject(func)](jsg::Lock& js, auto&&... params) mutable -> decltype(auto) {
      auto& inner = *func;
      if constexpr (injectIoContext) {
        return inner(js, IoContext::current(), kj::fwd<decltype(params)>(params)...);
      } else {
        return inner(js, kj::fwd<decltype(params)>(params)...);
      }
    };
  } else {
    return [func = addObject(kj::heap(kj::mv(func)))](
               jsg::Lock& js, auto&&... params) mutable -> decltype(auto) {
      auto& inner = *func;
      if constexpr (injectIoContext) {
        return inner(js, IoContext::current(), kj::fwd<decltype(params)>(params)...);
      } else {
        return inner(js, kj::fwd<decltype(params)>(params)...);
      }
    };
  }
}

template <typename T>
inline ReverseIoOwn<T> IoContext::addObjectReverse(kj::Own<T> obj) {
  // We intentionally don't requireCurrent() -- the only requirement is that the caller is in the
  // same thread.
  return deleteQueue.queue->addObjectReverse(kj::mv(obj), ownedObjects);
}

template <typename Func>
jsg::PromiseForResult<Func, void, true> IoContext::blockConcurrencyWhileImpl(
    jsg::Lock& js, Func&& callback) {
  auto lock = getInputLock();
  auto cs = lock.startCriticalSection();

  JSG_REQUIRE(cs->getDepth() <= MAX_BLOCK_CONCURRENCY_WHILE_DEPTH, Error,
      "blockConcurrencyWhile() calls are nested too deeply.");

  auto cs2 = kj::addRef(*cs);

  using T = jsg::RemovePromise<jsg::ReturnType<Func, void, true>>;
  auto [result, resolver] = js.newPromiseAndResolver<T>();

  addTask(
      cs->wait(getCurrentTraceSpan())
          .then([this, callback = kj::mv(callback),
                    maybeAsyncContext = jsg::AsyncContextFrame::currentRef(js)](
                    InputGate::Lock inputLock) mutable {
    return run(
        [self = addWeakToThis(), callback = kj::mv(callback),
            maybeAsyncContext = kj::mv(maybeAsyncContext)](Worker::Lock& lock) mutable {
      jsg::AsyncContextFrame::Scope scope(lock, maybeAsyncContext);
      auto cb = kj::mv(callback);

      // Remember that this can throw synchronously, and it's important that we catch such throws
      // and call cs->failed().
      auto promise = cb(lock);
      auto& context = self.assertLive();

      // Arrange to time out if the critical section runs too long (default 30s, see
      // IsolateLimitEnforcer::getInputGateTimeout()), so that objects won't be hung forever if they
      // have a critical section that deadlocks.
      auto inputGateTimeout =
          lock.getWorker().getIsolate().getLimitEnforcer().getInputGateTimeout();
      auto timeout = context.afterLimitTimeout(inputGateTimeout).then([]() -> T {
        auto e = JSG_KJ_EXCEPTION(OVERLOADED, Error,
            "A call to blockConcurrencyWhile() in a Durable Object waited for "
            "too long. The call was canceled and the Durable Object was reset.");
        e.setDetail(WALL_TIME_LIMIT_DETAIL_ID, kj::heapArray<kj::byte>(0));
        kj::throwException(kj::mv(e));
      });

      return context.awaitJs(lock, kj::mv(promise)).exclusiveJoin(kj::mv(timeout));
    },
        kj::mv(inputLock));
  })
          .then(
              [this, cs = kj::mv(cs), resolver = kj::mv(resolver),
                  maybeAsyncContext = jsg::AsyncContextFrame::currentRef(js)](T&& value) mutable {
    auto inputLock = finishCriticalSection(*cs);
    return run(
        [value = kj::mv(value), resolver = kj::mv(resolver),
            maybeAsyncContext = kj::mv(maybeAsyncContext)](Worker::Lock& lock) mutable {
      jsg::AsyncContextFrame::Scope scope(lock, maybeAsyncContext);
      resolver.resolve(lock, kj::mv(value));
    },
        kj::mv(inputLock));
  },
              [cs = kj::mv(cs2)](kj::Exception&& e) mutable {
    // Annotate as broken for periodic metrics.
    jsg::annotateBroken(e, "broken.inputGateBroken");

    // Note that on failure, no further InputLocks will be obtainable and the actor will
    // shut down, so don't worry about holding a lock until we get back to application code --
    // we won't! In fact, we don't even bother calling resolver.reject() because it's meaningless
    // at this point.
    cs->failed(e);

    kj::throwException(kj::mv(e));
  }));

  return kj::mv(result);
}

}  // namespace workerd
