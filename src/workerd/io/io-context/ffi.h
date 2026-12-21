// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#pragma once

#include <workerd/io/external-pusher.h>
#include <workerd/io/io-context.h>
#include <workerd/rust/jsg/ffi.h>

#include <rust/cxx.h>

#include <cstdint>

namespace workerd::rust::worker {
struct ScheduledResult;
enum class EventOutcome : ::std::uint8_t;
}  // namespace workerd::rust::worker

// The IoContext calls `ffi.rs` makes. Code running in the isolate identifies an IoContext by its
// IoContext::Id, as a uint64_t, and holds no reference to it. Each call below that takes an `id`
// uses the current IoContext, and fails unless `id` identifies it: ids are never reused, so a
// stale id cannot reach another request's IoContext, or one that has been destroyed. Code that
// holds no isolate lock holds the IoContext itself, by reference.
namespace workerd::io_context {

// IoContext::IncomingRequest, and the calls on it that Rust makes, as C++ has them.
using IncomingRequest = ::workerd::IoContext_IncomingRequest;

// IoContext::IncomingRequest::delivered(eventType), recording the location in `file`,
// `function`, `line` and `column` as where the request was delivered. `eventType` is copied;
// `file` and `function` are the bytes of static NUL-terminated strings, with their NUL, which the
// request keeps.
void incoming_request_delivered(IncomingRequest& request,
    ::rust::Slice<const kj::byte> eventType,
    ::rust::Slice<const kj::byte> file,
    ::rust::Slice<const kj::byte> function,
    uint32_t line,
    uint32_t column);

// Tells the request's tracer, if it has one, that the event is a scheduled event for
// `scheduledTime` and the cron pattern `cron`.
void incoming_request_set_scheduled_event_info(
    IncomingRequest& request, kj::Date scheduledTime, ::rust::Slice<const kj::byte> cron);

// Tells the request's tracer, if it has one, that the event is a custom event.
void incoming_request_set_custom_event_info(IncomingRequest& request);

// Tells the request's tracer, if it has one, that the event is an alarm for `scheduledTime`.
void incoming_request_set_alarm_event_info(IncomingRequest& request, kj::Date scheduledTime);

// Rust type, defined in ffi.rs.
struct RunInContext;

// The C++ work that a run does in IoContext::run() before it calls Rust, as a
// C++ event's lambda finds the exported handler before it calls it. run() returns the handles that
// the Rust function receives, in the lock's HandleScope. An exception that it throws fails the run
// as one that C++ code run() runs throws: a JavaScript exception, left pending, is logged as
// uncaught. Rust holds no lock while it runs.
class RunPrelude {
 public:
  virtual ~RunPrelude() noexcept(false) = default;
  virtual kj::Array<v8::Local<v8::Value>> run(Worker::Lock& lock, IoContext& context) = 0;

  // The name of the run's Perfetto span, which covers the prelude and the Rust function. Perfetto
  // keeps it, so it must have static storage, as a string literal does.
  virtual kj::StringPtr spanName() const = 0;
};

// context.addWaitUntil(context.run(...)) on the request's IoContext, as C++ starts an event's
// handler: in IoContext::run(), under the Perfetto span that `prelude` names and in the request's
// trace scope, runs `prelude`, then the function of `run` on the handles that `prelude` returned,
// then waits for the future that the function returned. The task fails with the exception that
// `prelude` throws, with the exception that the function leaves pending, which run() logs as
// uncaught, with the KJ exception it fails with, unchanged, or with the exception of its future. If
// the function panics, the task fails with a KJ exception. Like incoming_request_get_context(), it
// takes the request by const reference, since it only reaches the request's IoContext.
void incoming_request_run_in_wait_until(
    const IncomingRequest& request, kj::Own<RunPrelude> prelude, ::rust::Box<RunInContext> run);

// The promise of a run that incoming_request_run() or io_context_weak_ref_run() started, which
// Rust waits for with run_promise_wait().
struct RunPromise {
  kj::Promise<void> promise;
};

// context.run(...) on the request's IoContext, as C++ runs an event's handler whose result it waits
// for: runs `prelude` and the function of `run` as incoming_request_run_in_wait_until() does.
// Returns the run's promise, which resolves once the function's future has and fails as that task
// does. Throws what run() throws when it is called, as when the request is not current.
kj::Own<RunPromise> incoming_request_run(
    const IncomingRequest& request, kj::Own<RunPrelude> prelude, ::rust::Box<RunInContext> run);

// Waits for the run of `promise`.
kj::Promise<void> run_promise_wait(kj::Own<RunPromise> promise);

// IoContext::IncomingRequest::drain(waitUntilTasks, request): the request's waitUntil tasks keep
// running in `waitUntilTasks` until they finish.
void incoming_request_drain(kj::Own<IncomingRequest> request, kj::TaskSet& waitUntilTasks);

// IoContext::IncomingRequest::finishScheduled(request). An exception that it throws rejects the
// promise.
kj::Promise<::workerd::rust::worker::ScheduledResult> incoming_request_finish_scheduled(
    kj::Own<IncomingRequest> request);

// IoContext::IncomingRequest::drain(waitUntilTasks, request) into a task set of its own, then
// waits for the waitUntil tasks it leaves, logging those that fail. Resolves to the IoContext's
// waitUntilStatus() once they are done. An exception that drain() throws rejects the promise.
kj::Promise<::workerd::rust::worker::EventOutcome> incoming_request_drain_and_wait(
    kj::Own<IncomingRequest> request);

// A RunPrelude that does nothing, whose span is named `spanName`: the bytes of a static
// NUL-terminated string, with the NUL.
kj::Own<RunPrelude> run_prelude_empty(::rust::Slice<const kj::byte> spanName);

// The IoContext itself, for Rust code that holds no isolate lock. Rust's `&T` of an opaque type is
// interior-mutable, so the shims take it by const reference and may call non-const methods.
using ::workerd::IoContext;

// IoContext::IncomingRequest::getContext().
const IoContext& incoming_request_get_context(const IncomingRequest& request);

// IoContext::waitForOutputLocks().
kj::Promise<void> io_context_wait_for_output_locks(const IoContext& context);

// What IoContext::registerPendingEvent() returns: the IoContext counts the event as pending until
// it is destroyed.
struct PendingEvent {
  kj::Own<void> event;
};

// IoContext::registerPendingEvent().
kj::Own<PendingEvent> io_context_register_pending_event(const IoContext& context);
using EvictWebSocketMode = IoChannelFactory::EvictWebSocketMode;

// The message of the error IoContext::current() throws outside a request.
::rust::Str io_context_no_request_message();

// IoContext::neverSettledException().
kj::Exception io_context_never_settled_exception();

// IoContext::memoryLimitException().
kj::Exception io_context_memory_limit_exception();

// A weak reference to the Worker::Isolate of an IoContext, from Worker::Isolate::getWeakRef(), as
// IoContext::awaitJs() takes one. It may outlive the isolate, and may be used and destroyed on
// any thread without the isolate lock: AtomicWeakRef's refcount is atomic, and a mutex guards its
// pointer to the isolate, which the isolate clears when it is destroyed. A struct of its own,
// since Rust can't name a kj::Own<const T>.
struct IsolateWeakRef {
  kj::Own<const Worker::Isolate::WeakIsolateRef> ref;
};

// A weak reference to the isolate of the IoContext that `id` identifies.
kj::Own<IsolateWeakRef> io_context_isolate_weak_ref(uint64_t id);

// True if the isolate still exists and IsolateLimitEnforcer::hasExcessivelyExceededHeapLimit()
// says so, which is how IoContext::AwaitJsFulfiller::rejectNeverSettled() decides. Enters no V8
// and needs no isolate lock, so it may be called in a GC finalizer. The caller must keep the
// isolate alive meanwhile, as the IoContext that owns an await_js() wait does through its
// Worker: the strong reference this takes must not be the last one, whose release would destroy
// the isolate.
bool isolate_weak_ref_has_excessively_exceeded_heap_limit(const IsolateWeakRef& weakRef);

// A weak reference to an IoContext, from IoContext::getWeakRef(), for code that holds no isolate
// lock. It may outlive the IoContext. Its refcount is not atomic, so it belongs to the IoContext's
// event loop, as the IoContext does. A struct of its own, as IsolateWeakRef is.
struct IoContextWeakRef {
  kj::Own<IoContext::WeakRef> ref;
};

// A weak reference to the IoContext that `id` identifies.
kj::Own<IoContextWeakRef> io_context_weak_ref(uint64_t id);

// True while the IoContext exists: WeakRef::tryGet() is not null.
bool io_context_weak_ref_is_alive(const IoContextWeakRef& weakRef);

// A wait that io_context_weak_ref_try_wait_for_output_locks() started, which Rust waits for with
// output_locks_wait().
struct OutputLocksWait {
  kj::Promise<void> promise;
};

// If the IoContext of `weakRef` still exists, starts IoContext::waitForOutputLocks(), wrapped in
// IoContext::wrapCanceledWithContext(), so that the wait is canceled with the IoContext's pending
// work: once an aborted request is destroyed, or when the IoContext is destroyed. Returns none if
// the IoContext is gone, as C++ JS RPC's WeakRef::tryGet() is null. Checking and starting in one
// call leaves the caller no gap between them.
kj::Maybe<kj::Own<OutputLocksWait>> io_context_weak_ref_try_wait_for_output_locks(
    const IoContextWeakRef& weakRef);

// Waits for `wait`.
kj::Promise<void> output_locks_wait(kj::Own<OutputLocksWait> wait);

// Defined in ffi.rs.
enum class WaitUntilFailure : uint8_t;

// context.addWaitUntil(context.run(...)) on the IoContext that `id` identifies, running `prelude`
// and the function of `run` as incoming_request_run_in_wait_until() does. With
// WaitUntilFailure::Ignore, the task catches its failure. Throws unless the IoContext is current,
// or what run() throws when it is called.
void io_context_run_in_wait_until(uint64_t id,
    kj::Own<RunPrelude> prelude,
    ::rust::Box<RunInContext> run,
    WaitUntilFailure failure);

// io_context_run_in_wait_until() on the IoContext of `weakRef`, from outside it, as C++ JS RPC
// disposes of a canceled call's stubs: only if the IoContext still exists and has a current
// request, without which run() would throw. Otherwise drops `prelude` and `run`. Returns whether
// it added the task, as IoContext::WeakRef::runIfAlive() returns whether the IoContext was alive.
//
// It doesn't throw, so Rust declares it without a Result: as C++ JS RPC's
// disposeParamStubsOfCanceledCall(), it can fail only if an allocation does, and its callers, such
// as a Rust Drop, could not pass on the error.
bool io_context_weak_ref_run_in_wait_until(const IoContextWeakRef& weakRef,
    kj::Own<RunPrelude> prelude,
    ::rust::Box<RunInContext> run,
    WaitUntilFailure failure);

// context.run(...) on the IoContext of `weakRef`, from outside it, as C++ JS RPC enters an
// entrypoint's IoContext: runs `prelude` and the function of `run` as incoming_request_run() does,
// and returns the run's promise. Throws, having dropped `prelude` and `run`, if the IoContext is
// gone, or what run() throws as it is called, as without a current request.
kj::Own<RunPromise> io_context_weak_ref_run(
    const IoContextWeakRef& weakRef, kj::Own<RunPrelude> prelude, ::rust::Box<RunInContext> run);

// IoContext::hasOutputGate() of the IoContext that `id` identifies.
bool io_context_has_output_gate(uint64_t id);

// The id of the Durable Object of the IoContext that `id` identifies, as C++ JS RPC's
// getCurrentDurableObjectId() finds it: ActorIdFactory::ActorId::toString() of its
// Worker::Actor::Id, or none outside a Durable Object or if that id is a plain string.
kj::Maybe<::rust::String> io_context_actor_id(uint64_t id);

// The ExternalPusherImpl of an IoContext, by a name in this namespace.
using ::workerd::ExternalPusherImpl;

// IoContext::getExternalPusher() of the IoContext that `id` identifies.
kj::Rc<ExternalPusherImpl> io_context_external_pusher(uint64_t id);

// The async trace resource of a new await_js() wait in the IoContext that `id` identifies, from
// IoContext::makeAwaitJsResource(), or kj::none if it would be inert, as when the IoContext is not
// traced, so that an untraced wait allocates nothing for it. The resource may outlive the
// IoContext, and may be settled and destroyed on any thread without the isolate lock:
// AsyncResource holds an atomically refcounted AsyncTracker, whose methods drop a call made off
// its event loop (see AsyncTracker).
kj::Maybe<kj::Own<AsyncResource>> io_context_make_await_js_resource(uint64_t id);

// Rust type, defined in ffi.rs.
struct AbortCallback;

// Watches the abort of an IoContext for an await_js() wait, as the onAbort() branch of the
// exclusiveJoin() in IoContext::awaitJsImpl() does: once IoContext::onAbort() rejects, in a turn
// of the IoContext's event loop, without the isolate lock and with no IoContext current, calls
// `callback` with the exception. Destroying it cancels the watch, and drops `callback`. It must be
// destroyed on the IoContext's thread, while the IoContext's abort exception is alive, which it
// reads: the await_js() sender holds it, which the IoContext owns.
class AbortWatcher final {
 public:
  AbortWatcher(IoContext& context, ::rust::Box<AbortCallback> callback);
  ~AbortWatcher() noexcept(false);
  KJ_DISALLOW_COPY_AND_MOVE(AbortWatcher);

  // The exception the IoContext was aborted with, if it was aborted after the watcher started.
  // See abort_watcher_has_pending_abort().
  kj::Maybe<kj::Exception> abortedSinceStart() const;

 private:
  IoContext& context;
  bool abortedAtStart;
  kj::Promise<void> watch;
};

// Whether the watcher's IoContext was aborted after the watcher started, whether or not the watcher
// has called its callback yet. In C++, such an abort
// wins the exclusiveJoin() in IoContext::awaitJsImpl() over a JavaScript promise that settles
// later, even in the same turn: the abort's events are armed depth-first before the settling's
// are. If the IoContext was aborted before the watcher started, onAbort() returns a broken promise,
// whose event is armed breadth-first, so a promise that settles in the same turn wins instead, as
// a Rust reaction that runs before the watcher's callback does. Call it on the IoContext's thread.
bool abort_watcher_has_pending_abort(const AbortWatcher& watcher);

// The exception the watcher's IoContext was aborted with, which abort_watcher_has_pending_abort()
// must have found. Call it on the IoContext's thread.
kj::Exception abort_watcher_pending_abort(const AbortWatcher& watcher);

// Starts an AbortWatcher in the IoContext that `id` identifies. If the IoContext was already
// aborted, `callback` is called in a later turn, as onAbort() then returns a rejected promise.
kj::Own<AbortWatcher> io_context_watch_abort(uint64_t id, ::rust::Box<AbortCallback> callback);

// IoContext::tryGetCurrentId(), as a uint64_t.
kj::Maybe<uint64_t> io_context_try_current_id();

// IoContext::requireCurrentOrThrowJs(): throws the error for an I/O object used by another
// request unless `id` identifies the current IoContext.
void io_context_require_current(uint64_t id);

// IoContext::now(), in nanoseconds since the Unix epoch.
int64_t io_context_now(uint64_t id);

// IoContext::writeLogfwdr(), for a serialized Cap'n Proto message. In a Durable Object, the
// write waits for the output gate.
void io_context_write_logfwdr(uint64_t id, uint32_t channel, ::rust::Slice<const uint8_t> message);

// Like io_context_write_logfwdr(), but writes at once, also in a Durable Object whose output gate
// is closed, as IoContext::writeLogfwdr() does.
void io_context_write_logfwdr_without_output_gate(
    uint64_t id, uint32_t channel, ::rust::Slice<const uint8_t> message);

// Rust types, defined in ffi.rs.
struct IoFuture;
struct IoCallback;
struct IoOwnedSlot;
struct WaitUntilFuture;
struct LogfwdrMessage;

// Like io_context_write_logfwdr(), but builds the serialized message with `message` only when it
// is written: in a Durable Object, once the output gate opens, in IoContext::run(), so that what
// it reads, such as the time, is read then. A message that fails to build, or is not exactly one
// serialized message, then fails a waitUntil task rather than this call.
void io_context_write_logfwdr_with(
    uint64_t id, uint32_t channel, ::rust::Box<LogfwdrMessage> message);

// LimitEnforcer::newAnalyticsEngineRequest(), which throws a JSG error if the write is over a
// limit.
void io_context_new_analytics_engine_request(uint64_t id);

// IoContext::awaitIoAndRun(): waits for `future` as a task of the IoContext, holding a pending
// event, then runs `callback` with its output in IoContext::run(), in the critical section and
// async context frame that are current when this is called. Both are dropped if the IoContext is
// destroyed first. If `future` panics, or `callback` fails or panics, the task fails.
void io_context_await_io_and_run(
    uint64_t id, ::rust::Box<IoFuture> future, ::rust::Box<IoCallback> callback);

// Holds what IoContext::addObject() returns for a Rust value, which the IoContext then destroys
// when it is destroyed, unless this is destroyed first.
class IoOwnedObject {
 public:
  explicit IoOwnedObject(IoOwn<::rust::Box<IoOwnedSlot>> object): object(kj::mv(object)) {}

 private:
  IoOwn<::rust::Box<IoOwnedSlot>> object;
};

// IoContext::addObject() for `slot`.
kj::Own<IoOwnedObject> io_context_add_object(uint64_t id, ::rust::Box<IoOwnedSlot> slot);

// Span names, tag keys and literal tag values below are passed as `literal` bytes: a
// NUL-terminated string including its NUL, which must outlive the span, as a string literal
// does. They are not copied.
using Literal = ::rust::Slice<const uint8_t>;

// IoContext::makeTraceSpan() and makeUserTraceSpan(), in the current async context frame.
kj::Own<SpanBuilder> io_context_make_trace_span(uint64_t id, Literal name);
kj::Own<TraceContext> io_context_make_user_trace_span(uint64_t id, Literal name);

// SpanBuilder::newChild().
kj::Own<SpanBuilder> span_builder_new_child(SpanBuilder& span, Literal name);

// SpanBuilder::setTag() and TraceContext::setTag(). On a SpanBuilder that is not observed, these
// do nothing. Otherwise, a `::rust::Str` value is copied, since it is not NUL-terminated and may
// not outlive the call; the key and a `Literal` value are not. A TraceContext's tag also annotates
// its async trace operation, if it has one, whether or not its spans are observed, as
// TraceContext::setTag() does.
void span_builder_set_tag_bool(SpanBuilder& span, Literal key, bool value);
void span_builder_set_tag_int(SpanBuilder& span, Literal key, int64_t value);
void span_builder_set_tag_float(SpanBuilder& span, Literal key, double value);
void span_builder_set_tag_str(SpanBuilder& span, Literal key, ::rust::Str value);
void span_builder_set_tag_literal(SpanBuilder& span, Literal key, Literal value);
void trace_context_set_tag_bool(TraceContext& context, Literal key, bool value);
void trace_context_set_tag_int(TraceContext& context, Literal key, int64_t value);
void trace_context_set_tag_float(TraceContext& context, Literal key, double value);
void trace_context_set_tag_str(TraceContext& context, Literal key, ::rust::Str value);
void trace_context_set_tag_literal(TraceContext& context, Literal key, Literal value);

// TraceContext::detachAsync().
void trace_context_detach_async(TraceContext& context);

// IoContext::setFailOpen(), for ctx.passThroughOnException().
void io_context_set_fail_open(uint64_t id);

// Fails unless `id` identifies the current IoContext, as every call here that takes one does.
void io_context_check_current(uint64_t id);

// IoContext::abort() with `reason`, which Rust encoded with jsg::Lock::exception_to_kj(), for
// ctx.abort(reason). Does not terminate execution.
void io_context_abort(uint64_t id, kj::Exception reason);

// IoContext::abort() with IoContext::abortWithoutReasonException(), for ctx.abort() without a
// reason. Does not terminate execution.
void io_context_abort_without_reason(uint64_t id);

// IoContext::addWaitUntil() for `future`, the Rust await_js() of the promise ctx.waitUntil() was
// given.
void io_context_add_wait_until(uint64_t id, ::rust::Box<WaitUntilFuture> future);

// Rust types, defined in ffi.rs.
struct ReentryFn;
struct ReentryCall;
enum class ReentryHold : uint8_t;
enum class ReentryTopUp : uint8_t;

// The callback IoContext::makeReentryCallback() or makeReentryCallbackWeak() returns, for a Rust
// function, as `hold` says, with IoContext::TOP_UP if `topUp` says so. Each call re-enters the
// IoContext that created it, as that callback does, and runs the function there with the
// ReentryCall, which carries the call's argument and receives the future the function returns; the
// promise call() returns waits for it. The callback never keeps the IoContext alive: once the
// IoContext is gone, or its Durable Object is hibernating, call() throws the errors that callback
// throws. It must be called and destroyed on the IoContext's thread.
class ReentryCallback final {
 public:
  ReentryCallback(
      IoContext& context, ReentryHold hold, ReentryTopUp topUp, ::rust::Box<ReentryFn> function);
  KJ_DISALLOW_COPY_AND_MOVE(ReentryCallback);

  // Const, so that Rust can call it through a shared reference. The callback that
  // makeReentryCallback() returns is not reentrant: it only schedules IoContext::run(), which runs
  // the function in a later turn.
  kj::Promise<void> call(::rust::Box<ReentryCall> call) const;

 private:
  mutable kj::Function<kj::Promise<void>(::rust::Box<ReentryCall>)> callback;
};

// The promise of one call of a ReentryCallback. A struct of its own, since a kj::Promise crosses
// to Rust only as the result of an `async` function.
struct ReentryPromise {
  kj::Promise<void> promise;
};

// A ReentryCallback for `function`, in the IoContext that `id` identifies.
kj::Own<ReentryCallback> io_context_make_reentry_callback(
    uint64_t id, ReentryHold hold, ReentryTopUp topUp, ::rust::Box<ReentryFn> function);

// ReentryCallback::call(). Throws what the callback throws, having destroyed `call`: if the
// IoContext is gone or hibernating, what the top-up throws, or what IoContext::run() throws as it
// is called, as without a current request.
kj::Own<ReentryPromise> reentry_callback_call(
    const ReentryCallback& callback, ::rust::Box<ReentryCall> call);

// The promise of `promise`.
kj::Promise<void> reentry_promise_wait(kj::Own<ReentryPromise> promise);

// Logs `message` as an error, as KJ_LOG(ERROR) does.
void io_context_log_error(::rust::Str message);

// The parts of Worker::Lock::logUncaughtException(source, exception, message) that need C++, for
// a JavaScript value and without a v8::Message. Rust reads the value's `stack` itself.

// Whether KJ logs at INFO level (workerd --verbose), at which uncaught exceptions are logged.
bool io_context_should_log_uncaught_exceptions();

// KJ_LOG(INFO, "uncaught exception", source, stack), as an uncaught exception that is an object
// whose `stack` is not undefined is logged.
void io_context_log_uncaught_exception_stack(UncaughtExceptionSource source, ::rust::Str stack);

// KJ_LOG(INFO, "uncaught exception", source, exception), as any other uncaught exception is logged.
void io_context_log_uncaught_exception_value(UncaughtExceptionSource source, ::rust::Str exception);

// If the isolate of the current IoContext has an inspector, reports `exception` to it as thrown,
// as jsg::sendExceptionToInspector() does with no v8::Message: with a message V8 creates for the
// value, and `source` as its text. If it has one, returns false, and reports nothing, if an
// exception or a termination is pending, or if V8 fails to describe the message, leaving an
// exception pending. Takes a handle in the scope of the caller's lock.
bool io_context_send_exception_to_inspector(uint64_t id,
    ::workerd::rust::jsg::Isolate* isolate,
    UncaughtExceptionSource source,
    ::workerd::rust::jsg::Local exception);

}  // namespace workerd::io_context
