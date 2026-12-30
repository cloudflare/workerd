// Copyright (c) 2017-2022 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#include "worker-entrypoint.h"

#include <workerd/api/global-scope.h>
#include <workerd/api/js-abort-signal.h>
#include <workerd/api/util.h>
#include <workerd/io/access-info.h>
#include <workerd/io/entrypoint-invocation.h>
#include <workerd/io/entrypoint/ffi.h>
#include <workerd/io/features.h>
#include <workerd/io/io-context.h>
#include <workerd/io/limit-enforcer.h>
#include <workerd/io/on-hibernate-event.h>
#include <workerd/io/tracer.h>
#include <workerd/jsg/jsg.h>
#include <workerd/util/autogate.h>
#include <workerd/util/sentry.h>
#include <workerd/util/strings.h>
#include <workerd/util/strong-bool.h>
#include <workerd/util/thread-scopes.h>
#include <workerd/util/uncaught-exception-source.h>
#include <workerd/util/use-perfetto-categories.h>

#include <capnp/message.h>
#include <capnp/serialize.h>
#include <kj/compat/http.h>

namespace workerd {

WD_STRONG_BOOL(IsActor);
WD_STRONG_BOOL(AllowRetiring);

namespace {

// Wrapper around a Worker that handles receiving a new event from the outside. In particular,
// this handles:
// - Creating a IoContext and making it current.
// - Executing the worker under lock.
// - Catching exceptions and converting them to HTTP error responses.
//   - Or, falling back to proxying if passThroughOnException() was used.
// - Finish waitUntil() tasks.
class WorkerEntrypoint final: public WorkerInterface, public kj::PtrTarget {
 public:
  // Call this instead of the constructor. It actually adds a wrapper object around the
  // `WorkerEntrypoint`, but the wrapper still implements `WorkerInterface`.
  //
  // WorkerEntrypoint will create a IoContext, and that IoContext may outlive the
  // WorkerEntrypoint by means of a waitUntil() task. Any object(s) which must be kept alive to
  // support the worker for the lifetime of the IoContext (e.g., subsequent pipeline stages)
  // must be passed in via `ioContextDependency`.
  //
  // If this is NOT a zone worker, then `zoneDefaultWorkerLimits` should be a default instance of
  // WorkerLimits::Reader. Hence this is not necessarily the same as
  // topLevelRequest.getZoneDefaultWorkerLimits(), since the top level request may be shared between
  // zone and non-zone workers.
  static kj::Own<WorkerInterface> construct(ThreadContext& threadContext,
      kj::Own<const Worker> worker,
      kj::Maybe<kj::String> entrypointName,
      Frankenvalue props,
      kj::Maybe<kj::Own<Worker::Actor>> actor,
      kj::Own<LimitEnforcer> limitEnforcer,
      kj::Own<void> ioContextDependency,
      kj::Rc<IoChannelFactory> ioChannelFactory,
      kj::Own<RequestObserver> metrics,
      kj::TaskSet& waitUntilTasks,
      bool tunnelExceptions,
      kj::Maybe<kj::Rc<BaseTracer>> workerTracer,
      kj::Maybe<kj::String> cfBlobJson,
      kj::Maybe<Worker::VersionInfo> versionInfo,
      kj::Maybe<tracing::InvocationSpanContext> maybeTriggerInvocationSpan,
      IsDynamicDispatch isDynamicDispatch,
      kj::Maybe<kj::Own<AccessInfo>> accessInfo,
      kj::Maybe<kj::Rc<IoChannelFactory::SelfTokenFactory>> selfTokenFactory,
      Persistent fromPersistentStub,
      kj::Maybe<kj::String> clientAddress,
      kj::Maybe<SocketTlsInfo> clientTls);

  kj::Promise<void> request(kj::HttpMethod method,
      kj::StringPtr url,
      const kj::HttpHeaders& headers,
      kj::AsyncInputStream& requestBody,
      Response& response) override;
  kj::Promise<void> connect(kj::StringPtr host,
      const kj::HttpHeaders& headers,
      kj::AsyncIoStream& connection,
      ConnectResponse& response,
      kj::HttpConnectSettings settings) override;
  kj::Promise<void> prewarm(kj::StringPtr url) override;
  kj::Promise<ScheduledResult> runScheduled(kj::Date scheduledTime, kj::StringPtr cron) override;
  kj::Promise<AlarmResult> runAlarm(kj::Date scheduledTime, uint32_t retryCount) override;
  kj::Promise<kj::Maybe<kj::Date>> abandonAlarm(kj::Date scheduledTime) override;
  kj::Promise<bool> test() override;
  kj::Promise<void> bench(
      bench::BenchParams::Reader params, bench::BenchReport::Group::Builder report) override;
  kj::Promise<CustomEvent::Result> customEvent(kj::Own<CustomEvent> event) override;

 private:
  class ResponseSentTracker;
  class ConnectResponseSentTracker;

  // Members initialized at startup.

  ThreadContext& threadContext;
  kj::TaskSet& waitUntilTasks;
  kj::Maybe<kj::Canceler&> canceler;
  kj::Maybe<kj::Canceler&> deferredProxyCanceler;
  kj::Maybe<kj::Own<IoContext::IncomingRequest>> incomingRequest;
  bool tunnelExceptions;
  bool isDynamicDispatch;
  kj::Maybe<kj::String> entrypointName;
  Frankenvalue props;
  kj::Maybe<kj::String> cfBlobJson;
  kj::Maybe<Worker::VersionInfo> versionInfo;

  // Hacky members used to hold some temporary state while processing a request.
  // See gory details in WorkerEntrypoint::request().

  kj::Maybe<kj::Own<WorkerInterface>> failOpenService;
  bool loggedExceptionEarlier = false;
  kj::Maybe<api::JsAbortSignal> requestSignal;

  void init(kj::Own<const Worker> worker,
      kj::Maybe<kj::Own<Worker::Actor>> actor,
      kj::Own<LimitEnforcer> limitEnforcer,
      kj::Own<void> ioContextDependency,
      kj::Rc<IoChannelFactory> ioChannelFactory,
      kj::Own<RequestObserver> metrics,
      kj::Maybe<kj::Rc<BaseTracer>> workerTracer,
      kj::Maybe<tracing::InvocationSpanContext> maybeTriggerInvocationSpan,
      kj::Maybe<kj::Own<AccessInfo>> accessInfo,
      kj::Maybe<kj::Rc<IoChannelFactory::SelfTokenFactory>> selfTokenFactory,
      kj::Maybe<kj::String> clientAddress,
      kj::Maybe<SocketTlsInfo> clientTls);

  struct HttpRequestParams {
    kj::HttpMethod method;
    kj::StringPtr url;
    const kj::HttpHeaders& headers;
    kj::AsyncInputStream& requestBody;
    ResponseSentTracker& wrappedResponse;
  };

  struct DeferredProxyState {
    kj::Promise<void> task;
    kj::Own<RequestObserver> metrics;
    kj::Maybe<BaseTracer&> workerTracer;
    IsActor isActor;
  };

  kj::Promise<void> requestImpl(kj::Own<IoContext::IncomingRequest> incomingRequest,
      kj::HttpMethod method,
      kj::StringPtr url,
      const kj::HttpHeaders& headers,
      kj::AsyncInputStream& requestBody,
      Response& response);

  kj::Promise<kj::Maybe<DeferredProxyState>> runRequestHandler(
      kj::Own<IoContext::IncomingRequest> incomingRequest, const HttpRequestParams& params);

  kj::Promise<void> handleRequestException(kj::Exception exception,
      IsActor isActor,
      RequestObserver& metrics,
      kj::Maybe<BaseTracer&> workerTracer,
      const HttpRequestParams& params);

  kj::Promise<WorkerEntrypoint::AlarmResult> runAlarmImpl(
      kj::Own<IoContext::IncomingRequest> incomingRequest,
      kj::Date scheduledTime,
      uint32_t retryCount);

  template <typename T>
  static kj::Promise<T> wrapWith(kj::Maybe<kj::Canceler&> target, kj::Promise<T> promise) {
    KJ_IF_SOME(c, target) {
      return c.wrap(kj::mv(promise));
    } else {
      return kj::mv(promise);
    }
  }

  template <typename T>
  kj::Promise<T> wrapWithCanceler(kj::Promise<T> promise) {
    return wrapWith(canceler, kj::mv(promise));
  }

  template <typename T>
  kj::Promise<T> wrapWithDeferredProxyCanceler(kj::Promise<T> promise) {
    return wrapWith(deferredProxyCanceler, kj::mv(promise));
  }

  void requireActorAdmitting(
      Worker::Actor& actor, AllowRetiring allowRetiring = AllowRetiring::NO) {
    actor.requireNotAborted();
    if (!allowRetiring) {
      actor.requireNotRetiring();
    }
  }

  // Takes the one-shot IncomingRequest and checks actor admission before wrapping with a canceler,
  // so refused events fail as NOT_DELIVERED even if abort() runs before the caller polls them.
  // Not used by prewarm() (which doesn't run user code) or runScheduled() (which asserts non-actor).
  kj::Own<IoContext::IncomingRequest> takeIncomingRequest(
      kj::StringPtr methodName, AllowRetiring allowRetiring = AllowRetiring::NO) {
    auto req = kj::mv(KJ_REQUIRE_NONNULL(incomingRequest, methodName, " can only be called once"));
    incomingRequest = kj::none;
    KJ_IF_SOME(actor, req->getContext().getActor()) {
      requireActorAdmitting(actor, allowRetiring);
    }
    return req;
  }

 public:  // For kj::heap() only; pretend this is private.
  WorkerEntrypoint(kj::Badge<WorkerEntrypoint> badge,
      ThreadContext& threadContext,
      kj::TaskSet& waitUntilTasks,
      bool tunnelExceptions,
      IsDynamicDispatch isDynamicDispatch,
      kj::Maybe<kj::String> entrypointName,
      Frankenvalue props,
      kj::Maybe<kj::String> cfBlobJson,
      kj::Maybe<Worker::VersionInfo> versionInfo);
};

// Simple wrapper around `HttpService::Response` to let us know if the response was sent
// already.
class WorkerEntrypoint::ResponseSentTracker final: public kj::HttpService::Response {
 public:
  ResponseSentTracker(kj::HttpService::Response& inner): inner(inner) {}
  KJ_DISALLOW_COPY_AND_MOVE(ResponseSentTracker);

  bool isSent() const {
    return sent;
  }
  uint getHttpResponseStatus() const {
    return httpResponseStatus;
  }

  kj::Own<kj::AsyncOutputStream> send(uint statusCode,
      kj::StringPtr statusText,
      const kj::HttpHeaders& headers,
      kj::Maybe<uint64_t> expectedBodySize = kj::none) override {
    TRACE_EVENT(
        "workerd", "WorkerEntrypoint::ResponseSentTracker::send()", "statusCode", statusCode);
    sent = true;
    httpResponseStatus = statusCode;
    return inner.send(statusCode, statusText, headers, expectedBodySize);
  }

  kj::Own<kj::WebSocket> acceptWebSocket(const kj::HttpHeaders& headers) override {
    TRACE_EVENT("workerd", "WorkerEntrypoint::ResponseSentTracker::acceptWebSocket()");
    sent = true;
    return inner.acceptWebSocket(headers);
  }

 private:
  uint httpResponseStatus = 0;
  kj::HttpService::Response& inner;
  bool sent = false;
};

// Like ResponseSentTracker, for the response to a CONNECT request.
class WorkerEntrypoint::ConnectResponseSentTracker final: public kj::HttpService::ConnectResponse,
                                                          public kj::PtrTarget {
 public:
  ConnectResponseSentTracker(kj::HttpService::ConnectResponse& inner): inner(inner) {}
  KJ_DISALLOW_COPY_AND_MOVE(ConnectResponseSentTracker);

  kj::Weak<ConnectResponseSentTracker> addWeak() {
    return addWeakToThis();
  }

  bool isSent() const {
    return sent;
  }

  void accept(uint statusCode, kj::StringPtr statusText, const kj::HttpHeaders& headers) override {
    sent = true;
    inner.accept(statusCode, statusText, headers);
  }

  kj::Own<kj::AsyncOutputStream> reject(uint statusCode,
      kj::StringPtr statusText,
      const kj::HttpHeaders& headers,
      kj::Maybe<uint64_t> expectedBodySize = kj::none) override {
    sent = true;
    return inner.reject(statusCode, statusText, headers, expectedBodySize);
  }

 private:
  kj::HttpService::ConnectResponse& inner;
  bool sent = false;
};

kj::Own<WorkerInterface> WorkerEntrypoint::construct(ThreadContext& threadContext,
    kj::Own<const Worker> worker,
    kj::Maybe<kj::String> entrypointName,
    Frankenvalue props,
    kj::Maybe<kj::Own<Worker::Actor>> actor,
    kj::Own<LimitEnforcer> limitEnforcer,
    kj::Own<void> ioContextDependency,
    kj::Rc<IoChannelFactory> ioChannelFactory,
    kj::Own<RequestObserver> metrics,
    kj::TaskSet& waitUntilTasks,
    bool tunnelExceptions,
    kj::Maybe<kj::Rc<BaseTracer>> workerTracer,
    kj::Maybe<kj::String> cfBlobJson,
    kj::Maybe<Worker::VersionInfo> versionInfo,
    kj::Maybe<tracing::InvocationSpanContext> maybeTriggerInvocationSpan,
    IsDynamicDispatch isDynamicDispatch,
    kj::Maybe<kj::Own<AccessInfo>> accessInfo,
    kj::Maybe<kj::Rc<IoChannelFactory::SelfTokenFactory>> selfTokenFactory,
    Persistent fromPersistentStub,
    kj::Maybe<kj::String> clientAddress,
    kj::Maybe<SocketTlsInfo> clientTls) {
  TRACE_EVENT("workerd", "WorkerEntrypoint::construct()");

  // If this request came from a stored ("persistent") stub, re-verify that the target worker still
  // has the `allow_irrevocable_stub_storage` compat flag enabled. The flag may have been removed
  // since the stub was stored, in which case we must reject the request rather than silently
  // honoring a stub that should no longer be reachable. This is the single choke point through
  // which every event type funnels.
  if (fromPersistentStub &&
      !worker->getIsolate().getApi().getFeatureFlags().getAllowIrrevocableStubStorage()) {
    return WorkerInterface::fromException(JSG_KJ_EXCEPTION(FAILED, Error,
        "Invoked a Worker from a stored stub, but the target worker no longer has the "
        "allow_irrevocable_stub_storage compatibility flag enabled."));
  }

  auto obj = kj::heap<WorkerEntrypoint>(kj::Badge<WorkerEntrypoint>(), threadContext,
      waitUntilTasks, tunnelExceptions, isDynamicDispatch, kj::mv(entrypointName), kj::mv(props),
      kj::mv(cfBlobJson), kj::mv(versionInfo));
  obj->init(kj::mv(worker), kj::mv(actor), kj::mv(limitEnforcer), kj::mv(ioContextDependency),
      kj::mv(ioChannelFactory), kj::addRef(*metrics), kj::mv(workerTracer),
      kj::mv(maybeTriggerInvocationSpan), kj::mv(accessInfo), kj::mv(selfTokenFactory),
      kj::mv(clientAddress), kj::mv(clientTls));
  auto& wrapper = metrics->wrapWorkerInterface(*obj);
  return kj::attachRef(wrapper, kj::mv(obj), kj::mv(metrics));
}

WorkerEntrypoint::WorkerEntrypoint(kj::Badge<WorkerEntrypoint> badge,
    ThreadContext& threadContext,
    kj::TaskSet& waitUntilTasks,
    bool tunnelExceptions,
    IsDynamicDispatch isDynamicDispatch,
    kj::Maybe<kj::String> entrypointName,
    Frankenvalue props,
    kj::Maybe<kj::String> cfBlobJson,
    kj::Maybe<Worker::VersionInfo> versionInfo)
    : threadContext(threadContext),
      waitUntilTasks(waitUntilTasks),
      tunnelExceptions(tunnelExceptions),
      isDynamicDispatch(isDynamicDispatch.toBool()),
      entrypointName(kj::mv(entrypointName)),
      props(kj::mv(props)),
      cfBlobJson(kj::mv(cfBlobJson)),
      versionInfo(kj::mv(versionInfo)) {}

void WorkerEntrypoint::init(kj::Own<const Worker> worker,
    kj::Maybe<kj::Own<Worker::Actor>> actor,
    kj::Own<LimitEnforcer> limitEnforcer,
    kj::Own<void> ioContextDependency,
    kj::Rc<IoChannelFactory> ioChannelFactory,
    kj::Own<RequestObserver> metrics,
    kj::Maybe<kj::Rc<BaseTracer>> workerTracer,
    kj::Maybe<tracing::InvocationSpanContext> maybeTriggerInvocationSpan,
    kj::Maybe<kj::Own<AccessInfo>> accessInfo,
    kj::Maybe<kj::Rc<IoChannelFactory::SelfTokenFactory>> selfTokenFactory,
    kj::Maybe<kj::String> clientAddress,
    kj::Maybe<SocketTlsInfo> clientTls) {
  TRACE_EVENT("workerd", "WorkerEntrypoint::init()");
  // We need to construct the IoContext -- unless this is an actor and it already has a
  // IoContext, in which case we reuse it.

  auto newContext = [&]() {
    TRACE_EVENT("workerd", "WorkerEntrypoint::init() create new IoContext");
    auto actorRef = actor.map([](kj::Own<Worker::Actor>& ptr) -> Worker::Actor& { return *ptr; });

    // Attaching to refcount instance is safe here since this instance stays alive for the lifetime
    // of the associated WorkerInterface, other references may be created below for actors requests
    // in separate init() calls but this ioContextDependency does not need to live as long as those
    // instances.
    return kj::refcounted<IoContext>(threadContext, kj::mv(worker), actorRef, kj::mv(limitEnforcer))
        .attachToThisReference(kj::mv(ioContextDependency));
  };

  kj::Own<IoContext> context;
  KJ_IF_SOME(a, actor) {
    // A request that got the actor before it aborted mustn't join its aborted IoContext, or create
    // a new one after abort() released it, which would run the aborted actor's code again.
    a.get()->requireNotAborted();
    canceler = a.get()->getAbortCanceler();
    deferredProxyCanceler = a.get()->getDeferredProxyCanceler();
    KJ_IF_SOME(rc, a.get()->getIoContext()) {
      context = kj::addRef(rc);
    } else {
      context = newContext();
      a.get()->setIoContext(kj::addRef(*context));
    }
  } else {
    context = newContext();
  }

  incomingRequest = kj::heap<IoContext::IncomingRequest>(kj::mv(context), kj::mv(ioChannelFactory),
      kj::mv(metrics), kj::mv(workerTracer), kj::mv(maybeTriggerInvocationSpan), kj::mv(accessInfo),
      kj::mv(selfTokenFactory), kj::mv(clientAddress), kj::mv(clientTls))
                        .attach(kj::mv(actor));
}

// To match our historical behavior (when we used to pull the headers from the JavaScript object
// later on), headers are canonicalized: names are lower-cased and values with the same name are
// combined into a comma-delimited list. (This explicitly breaks the Set-Cookie header,
// incidentally, but should be equivalent for all other headers.)
tracing::FetchEventInfo buildFetchEventInfo(kj::HttpMethod method,
    kj::StringPtr url,
    const kj::HttpHeaders& headers,
    kj::Maybe<kj::StringPtr> cfBlobJson) {
  kj::String cfJson;
  KJ_IF_SOME(c, cfBlobJson) {
    cfJson = kj::str(c);
  }

  kj::TreeMap<kj::String, kj::Vector<kj::StringPtr>> traceHeaders;
  headers.forEach([&](kj::StringPtr name, kj::StringPtr value) {
    kj::String lower = toLower(name);
    auto& slot = traceHeaders.findOrCreate(
        lower, [&]() { return decltype(traceHeaders)::Entry{kj::mv(lower), {}}; });
    slot.add(value);
  });
  auto traceHeadersArray = KJ_MAP(entry, traceHeaders) {
    return tracing::FetchEventInfo::Header(kj::mv(entry.key), kj::strArray(entry.value, ", "));
  };

  return tracing::FetchEventInfo(method, kj::str(url), kj::mv(cfJson), kj::mv(traceHeadersArray));
}

kj::Exception exceptionToPropagate(bool isInternalException, kj::Exception&& exception) {
  if (isInternalException) {
    jsg::redactInternalRequestError(exception);
    return kj::mv(exception);
  } else {
    // We do not care how many remote capnp servers this went through since we are returning
    // it to the worker via jsg.
    // TODO(someday) We also do this stripping when making the tunneled exception for
    // `jsg::isTunneledException(...)`. It would be lovely if we could simply store some type
    // instead of `loggedExceptionEarlier`. It would save use some work.
    //
    // Not addRemoteExceptionPrefixIfTunneled(): an exception that isn't internal but isn't
    // tunneled either, being marked as not worth logging, is marked as remote too.
    jsg::addRemoteExceptionPrefix(exception);
    return kj::mv(exception);
  }
}

// Adds an exception that failed the deferred proxy task to the Worker's trace, if it is a user
// error. The task can fail after the request is done, when IoContext::logUncaughtExceptionAsync(),
// which reports the handler's exceptions, can no longer run. An internal error is skipped, as
// describing it would log it to Sentry a second time, and so is one marked not to be logged.
void addDeferredProxyExceptionToTrace(BaseTracer& tracer,
    const tracing::InvocationSpanContext& spanContext,
    kj::Date timestamp,
    const kj::Exception& exception) {
  auto description = exception.getDescription();
  if (!jsg::isTunneledException(description) || jsg::isDoNotLogException(description)) {
    return;
  }
  auto error = jsg::describeAsJsError(exception, kj::none);
  auto errorInfo = tracing::ErrorInfo::fromErrorProperties(
      kj::mv(error.name), kj::mv(error.message), error.stack);
  tracer.addException(spanContext, timestamp, kj::mv(errorInfo.name), kj::mv(errorInfo.message),
      kj::mv(errorInfo.stack));
}

// True for a retry-claim or predecessor rejection, which the runtime raises before the fetch
// handler runs. The sender classifies it by its details, so it must propagate unchanged.
bool isActorDispatchRejection(const kj::Exception& exception) {
  return exception.getDetail(jsg::ACTOR_RETRY_CLAIM_REJECTED_DETAIL_ID) != kj::none ||
      exception.getDetail(jsg::ACTOR_PREDECESSOR_REJECTED_DETAIL_ID) != kj::none;
}

kj::Promise<void> WorkerEntrypoint::request(kj::HttpMethod method,
    kj::StringPtr url,
    const kj::HttpHeaders& headers,
    kj::AsyncInputStream& requestBody,
    Response& response) {
  kj::Own<IoContext::IncomingRequest> incomingRequest;
  KJ_TRY {
    incomingRequest = takeIncomingRequest("request()"_kj);
  }
  KJ_CATCH(exception) {
    return kj::mv(exception);
  }
  // Wrap the whole requestImpl() promise in deferredProxyCanceler before returning to the event
  // loop (with the actor ref held inside the wrapped promise), and wrap Stage 1+2 separately in
  // abortCanceler inside requestImpl(). This ensures Stage 3 deferred proxies (such as
  // hibernatable WebSocket pipes) are covered continuously with no handoff gap and survive
  // prepareForOnHibernate(), while abort() cancels both.
  return wrapWithDeferredProxyCanceler(
      requestImpl(kj::mv(incomingRequest), method, url, headers, requestBody, response));
}

kj::Promise<void> WorkerEntrypoint::requestImpl(kj::Own<IoContext::IncomingRequest> incomingRequest,
    kj::HttpMethod method,
    kj::StringPtr url,
    const kj::HttpHeaders& headers,
    kj::AsyncInputStream& requestBody,
    Response& response) {
  TRACE_EVENT("workerd", "WorkerEntrypoint::request()", "url", url.cStr(),
      PERFETTO_FLOW_FROM_POINTER(this));

  auto wrappedResponse = kj::heap<ResponseSentTracker>(response);
  HttpRequestParams params{
    .method = method,
    .url = url,
    .headers = headers,
    .requestBody = requestBody,
    .wrappedResponse = *wrappedResponse,
  };
  auto deferred = co_await wrapWithCanceler(runRequestHandler(kj::mv(incomingRequest), params));
  auto& state = KJ_UNWRAP_OR(deferred, co_return);

  // ----- Stage 3: Wait for the deferred-proxy task. -----

  TRACE_EVENT("workerd", "WorkerEntrypoint::request() finish proxying",
      PERFETTO_TERMINATING_FLOW_FROM_POINTER(this));
  // Now that the IoContext is dropped (unless it had waitUntil()s), we can finish proxying
  // without pinning it or the isolate into memory.
  KJ_TRY {
    KJ_TRY {
      co_await state.task;
      // Let the completed awaiter's WebSocket ownership unwind before the HTTP request completes.
      co_await kj::yield();
    }
    KJ_CATCH(e) {
      state.metrics->reportFailure(e, RequestObserver::FailureSource::DEFERRED_PROXY);
      // See the matching yield in stage 2's catch.
      co_await kj::yield();
      kj::throwException(kj::mv(e));
    }
  }
  KJ_CATCH(exception) {
    co_await handleRequestException(
        kj::mv(exception), state.isActor, *state.metrics, state.workerTracer, params);
  }
}

kj::Promise<kj::Maybe<WorkerEntrypoint::DeferredProxyState>> WorkerEntrypoint::runRequestHandler(
    kj::Own<IoContext::IncomingRequest> incomingRequest, const HttpRequestParams& params) {
  // ----- Stage 1: Set up per-request state. -----

  auto& context = incomingRequest->getContext();
  auto isActor = IsActor(context.getActor() != kj::none);

  // HACK: Capture workerTracer directly, it's unclear how to acquire the right tracer from context
  // when we need it (for DOs, IoContext may point to a different WorkerTracer by the time we use
  // it). The tracer lives as long or longer than the IoContext (based on being co-owned
  // by IncomingRequest and PipelineTracer) so long enough.
  kj::Maybe<BaseTracer&> workerTracer;
  KJ_IF_SOME(t, incomingRequest->getWorkerTracer()) {
    t.setEventInfo(*incomingRequest,
        buildFetchEventInfo(params.method, params.url, params.headers, cfBlobJson));
    workerTracer = t;
  }

  incomingRequest->delivered("fetch"_kj);

  auto metricsForCatch = kj::addRef(incomingRequest->getMetrics());
  auto metricsForProxyTask = kj::addRef(incomingRequest->getMetrics());

  TRACE_EVENT_BEGIN("workerd", "WorkerEntrypoint::request() waiting on context",
      PERFETTO_TRACK_FROM_POINTER(&context), PERFETTO_FLOW_FROM_POINTER(this));

  KJ_TRY {
    // Declared outside the drain scope so its destructor cancels any deferred-proxy task on
    // failure or cancellation (after draining and before the outer catch / fail-open fallback).
    kj::Maybe<kj::Promise<void>> proxyTask;

    // ----- Stage 2: Run the JS request handler. -----

    {
      // Drain the incoming request and trigger the client-disconnect abort signal on scope exit
      // (success, failure, or cancellation). This must run regardless of outcome so that the
      // incoming request is always drained and its signal is released; it must also run
      // before final error handling so that `failOpenService` is populated when needed.
      KJ_DEFER({
        // The request has been canceled, but allow it to continue executing in the background.
        if (context.isFailOpen()) {
          // Fail-open behavior has been chosen, we'd better save an interface that we can use for
          // that purpose later.
          //
          // Opening the channel can throw, as a null global outbound does. This runs in a
          // destructor, usually while the handler's exception unwinds, so it must not throw.
          // Instead the fail-open request fails with the exception, as it would have had the
          // channel opened lazily, as a channel to another process does.
          KJ_TRY {
            failOpenService = context.getSubrequestChannelNoChecks(
                IoContext::NEXT_CLIENT_CHANNEL, false, kj::mv(cfBlobJson));
          }
          KJ_CATCH(exception) {
            failOpenService = WorkerInterface::fromException(kj::mv(exception));
          }
        }

        // When the client disconnects, trigger an abort on request.signal, unless the request has
        // already completed normally, or failed with an exception.
        // TODO(perf): Don't add a task to trigger the abort unless we know it has at least one
        // listener.
        if (proxyTask == kj::none && !loggedExceptionEarlier && requestSignal != kj::none) {
          auto signal = kj::mv(KJ_ASSERT_NONNULL(requestSignal));
          context.addWaitUntil(context.run([signal = kj::mv(signal)](Worker::Lock& lock) mutable {
            signal.triggerAbort(
                lock, JSG_KJ_EXCEPTION(DISCONNECTED, DOMAbortError, "The client has disconnected"));
          }));
        }

        // Release reference to the signal.
        // Either the waitUntilTask holds a reference to it, or it will never be triggered at all.
        requestSignal = kj::none;

        incomingRequest->drain(waitUntilTasks, kj::mv(incomingRequest));
      });

      KJ_TRY {
        api::DeferredProxy<void> deferredProxy = co_await context.run(
            [this, method = params.method, url = params.url, &headers = params.headers,
                &requestBody = params.requestBody, &wrappedResponse = params.wrappedResponse,
                entrypointName = entrypointName.clone(), access = incomingRequest->getAccess(),
                metrics = kj::addRef(incomingRequest->getMetrics())](
                Worker::Lock& lock, IoContext& context) mutable {
          TRACE_EVENT_END("workerd", PERFETTO_TRACK_FROM_POINTER(&context));
          TRACE_EVENT(
              "workerd", "WorkerEntrypoint::request() run", PERFETTO_FLOW_FROM_POINTER(this));
          auto traceScope = context.makeRequestTraceScope(lock);

          kj::Maybe<api::JsAbortSignal> signal;
          auto featureFlags = FeatureFlags::get(lock);
          if (featureFlags.getEnableRequestSignal()) {
            auto abortSignalFlag = featureFlags.getRequestSignalPassthrough()
                ? api::JsAbortSignal::Flag::NONE
                : api::JsAbortSignal::Flag::IGNORE_FOR_SUBREQUESTS;
            jsg::Lock& js = lock;
            signal.emplace(
                requestSignal.emplace(api::JsAbortSignal::create(js, abortSignalFlag)).addRef(js));
          }

          // Getting the handler finishes actor construction, so the claim sees a constructed actor
          // but still precedes the choice and invocation of the fetch handler.
          auto handler = lock.getExportedHandler(entrypointName, kj::mv(versionInfo), kj::mv(props),
              context.getActor(), kj::mv(access), isDynamicDispatch);
          auto retryable = IsRetryableHandler::NO;
          KJ_IF_SOME(h, handler) {
            retryable = h->isFetchRetryable(lock);
          }
          metrics->claimRetryTokenBeforeUserCode(retryable);
          return lock.getGlobalScope().request(method, url, headers, requestBody, wrappedResponse,
              cfBlobJson, lock, handler, kj::mv(signal));
        });

        // Record the proxy task and the tracer return time on the success path.
        TRACE_EVENT("workerd", "WorkerEntrypoint::request() deferred proxy step",
            PERFETTO_FLOW_FROM_POINTER(this));
        auto task = kj::mv(deferredProxy.proxyTask);
        KJ_IF_SOME(t, workerTracer) {
          auto returnTime = context.now();
          auto httpResponseStatus = params.wrappedResponse.getHttpResponseStatus();
          if (httpResponseStatus != 0) {
            t.setReturn(returnTime, tracing::FetchResponseInfo(httpResponseStatus));
          } else {
            t.setReturn(returnTime);
          }
          // The task may fail after the IoContext and the request's Spectre-safe clock are gone, so
          // capture what the trace needs now, and report the failure at the time the handler
          // returned.
          auto userSpan = incomingRequest->getRootUserTraceSpan();
          task = task.catch_(
              [tracer = t.clone(),
                  spanContext = incomingRequest->getInvocationSpanContextForUserSpan(userSpan),
                  returnTime](kj::Exception&& e) mutable -> kj::Promise<void> {
            addDeferredProxyExceptionToTrace(*tracer, spanContext, returnTime, e);
            return kj::mv(e);
          });
        }
        proxyTask = kj::mv(task);
      }
      KJ_CATCH(exception) {
        TRACE_EVENT(
            "workerd", "WorkerEntrypoint::request() catch", PERFETTO_FLOW_FROM_POINTER(this));
        // Log JS exceptions to the JS console, if inspector is attached. This also has the effect
        // of logging internal errors to syslog. A dispatch rejection is a runtime decision rather
        // than an uncaught exception, so it is not logged.
        loggedExceptionEarlier = true;
        bool dispatchRejected = isActorDispatchRejection(exception);
        if (!dispatchRejected) {
          context.logUncaughtExceptionAsync(
              UncaughtExceptionSource::REQUEST_HANDLER, exception.clone(), *incomingRequest);
        }

        // Record a failure if cancellation interrupts either wait. Otherwise the WorkerInterface
        // wrapper reports it. An output-gate failure takes precedence over the handler failure.
        kj::Maybe<kj::Exception> outputGateException;
        auto reportFailure = kj::defer([&]() {
          KJ_IF_SOME(e, outputGateException) {
            metricsForCatch->reportFailure(e);
          } else {
            metricsForCatch->reportFailure(exception);
          }
        });

        // Do not allow the exception to escape the isolate without waiting for the output gate to
        // open. Note that in the success path, this is taken care of in `FetchEvent::respondWith()`.
        // If the gate is broken, that exception propagates and replaces the original, unless the
        // original is a dispatch rejection.
        KJ_TRY {
          co_await context.waitForOutputLocks();
        }
        KJ_CATCH(e) {
          if (!dispatchRejected) {
            outputGateException.emplace(kj::mv(e));
          }
        }
        TRACE_EVENT("workerd", "WorkerEntrypoint::request() after output lock wait",
            PERFETTO_TERMINATING_FLOW_FROM_POINTER(this));
        // Yield to give a pending cancellation (e.g., the caller dropping our promise because
        // the upstream WebSocket was torn down) a chance to take effect before propagating to
        // the final catch. The original `.then()` chain had an implicit yield point here where
        // the chain crossed into the next `.then` after this catch; without it, downstream
        // observers can mistake a canceled request for one that threw.
        co_await kj::yield();
        KJ_IF_SOME(e, outputGateException) {
          reportFailure.cancel();
          kj::throwException(kj::mv(e));
        }
        reportFailure.cancel();
        kj::throwException(kj::mv(exception));
      }
    }  // Above KJ_DEFER fires here: abort signal + drain.

    KJ_IF_SOME(p, proxyTask) {
      co_return DeferredProxyState{
        .task = kj::mv(p),
        .metrics = kj::mv(metricsForProxyTask),
        .workerTracer = workerTracer,
        .isActor = isActor,
      };
    }
    co_return kj::none;
  }
  KJ_CATCH(exception) {
    co_await handleRequestException(
        kj::mv(exception), isActor, *metricsForCatch, workerTracer, params);
    co_return kj::none;
  }
}

kj::Promise<void> WorkerEntrypoint::handleRequestException(kj::Exception exception,
    IsActor isActor,
    RequestObserver& metricsForCatch,
    kj::Maybe<BaseTracer&> workerTracer,
    const HttpRequestParams& params) {
  // ----- Stage 4: Handle whatever exception escaped the stages above. -----

  TRACE_EVENT("workerd", "WorkerEntrypoint::request() exception",
      PERFETTO_TERMINATING_FLOW_FROM_POINTER(this));

  // Stage 1 called `delivered()`, so exceptions reaching this catch are post-delivery failures.
  markExceptionAsDelivered(exception);

  auto isInternalException = !jsg::isTunneledException(exception.getDescription()) &&
      !jsg::isDoNotLogException(exception.getDescription());
  if (!loggedExceptionEarlier) {
    // This exception seems to have originated during the deferred proxy task, so it was not
    // logged to the IoContext earlier.
    if (exception.getType() != kj::Exception::Type::DISCONNECTED && isInternalException) {
      LOG_EXCEPTION("workerEntrypoint", exception);
    } else {
      KJ_LOG(INFO, exception);  // Run with --verbose to see exception logs.
    }
  }

  if (params.wrappedResponse.isSent()) {
    // Can't fail open if a response was already started.
    failOpenService = kj::none;
  }

  auto sendSyntheticStatus = [&](uint statusCode, kj::StringPtr statusText) {
    KJ_TRY {
      if (params.wrappedResponse.isSent()) return;
      kj::HttpHeaders errorHeaders(threadContext.getHeaderTable());
      params.wrappedResponse.send(statusCode, statusText, errorHeaders, static_cast<uint64_t>(0));
      KJ_IF_SOME(t, workerTracer) {
        t.setReturn(
            kj::none, tracing::FetchResponseInfo(params.wrappedResponse.getHttpResponseStatus()));
      }
    }
    KJ_CATCH(e) {
      markExceptionAsDelivered(e);
      kj::throwException(kj::mv(e));
    }
  };

  // Decide what to do with the exception. Exactly one of these branches runs:
  //   1. Actor -> tunnel exception back to the caller.
  //   2. Fail-open service configured -> retry the request through it.
  //   3. `tunnelExceptions` set (worker-to-worker) -> tunnel exception back to the caller.
  //   4. Otherwise -> synthesize a 5xx response.

  if (isActor) {
    // Reaching this catch means the request reached the actor (we are past
    // `delivered()` in Stage 1), so user code may have run. Annotate every failure, whatever its
    // type, so the caller-side actor-call classifier knows it must not be retried, even if it is
    // retryable. Preserve not-delivered only for a predecessor rejection, which occurs before the
    // fetch handler runs, though possibly after the actor constructor. Set before
    // exceptionToPropagate() so the detail survives the internal-exception description rewrite
    // and serializes back across the RPC boundary.
    if (!jsg::isActorPredecessorRejection(exception)) {
      exception.releaseDetail(jsg::REQUEST_NOT_DELIVERED_TO_ACTOR_DETAIL_ID);
      exception.setDetail(jsg::REQUEST_DELIVERED_TO_ACTOR_DETAIL_ID, kj::heapArray<kj::byte>(0));
    }
    // TODO(cleanup): We'd really like to tunnel exceptions any time a worker is calling another
    // worker, not just for actors (and W2W below), but getting that right will require cleaning
    // up error handling more generally.
    auto propagated = exceptionToPropagate(isInternalException, kj::mv(exception));
    // See the matching yield in stage 2's catch.
    co_await kj::yield();
    kj::throwException(kj::mv(propagated));
  }

  KJ_IF_SOME(service, failOpenService) {
    // We're catching the exception, but metrics should still indicate an exception.
    metricsForCatch.reportFailure(exception);

    auto serviceOwn = kj::mv(service);
    metricsForCatch.setFailedOpen(true);
    KJ_TRY {
      co_await serviceOwn->request(
          params.method, params.url, params.headers, params.requestBody, params.wrappedResponse);
    }
    KJ_CATCH(e) {
      metricsForCatch.setFailedOpen(false);
      // Avoid logging recognized external errors here, such as invalid headers returned from
      // the server.
      if (e.getType() != kj::Exception::Type::DISCONNECTED &&
          !jsg::isTunneledException(e.getDescription()) &&
          !jsg::isDoNotLogException(e.getDescription())) {
        LOG_EXCEPTION("failOpenFallback", e);
      }
      sendSyntheticStatus(500, "Internal Server Error"_kj);
    }
    co_return;
  }

  if (tunnelExceptions) {
    // Like with the isActor check, we want to return exceptions back to the caller. This case
    // must happen after fail-open handling so that fail-open continues to operate normally.
    auto propagated = exceptionToPropagate(isInternalException, kj::mv(exception));
    // See the matching yield in stage 2's catch.
    co_await kj::yield();
    kj::throwException(kj::mv(propagated));
  }

  // We're catching the exception and replacing it with 5xx, but metrics should still indicate
  // an exception.
  metricsForCatch.reportFailure(exception);
  if (exception.getType() == kj::Exception::Type::OVERLOADED) {
    sendSyntheticStatus(503, "Service Unavailable"_kj);
  } else {
    sendSyntheticStatus(500, "Internal Server Error"_kj);
  }
}

kj::Promise<void> WorkerEntrypoint::connect(kj::StringPtr host,
    const kj::HttpHeaders& headers,
    kj::AsyncIoStream& connection,
    ConnectResponse& response,
    kj::HttpConnectSettings settings) {
  TRACE_EVENT("workerd", "WorkerEntrypoint::connect()");
  kj::Own<IoContext::IncomingRequest> incomingRequest;
  KJ_TRY {
    incomingRequest = takeIncomingRequest("connect()"_kj);
  }
  KJ_CATCH(exception) {
    return kj::mv(exception);
  }
  auto& context = incomingRequest->getContext();
  auto featureFlags = context.getWorker().getIsolate().getApi().getFeatureFlags();

  if (featureFlags.getConnectPassThrough()) {
    incomingRequest->delivered("connect"_kj);

    KJ_DEFER({
      // Since we called incomingRequest->delivered, we are obliged to call `drain()`.
      incomingRequest->drain(waitUntilTasks, kj::mv(incomingRequest));
    });
    // connect_pass_through feature flag means we should just forward the connect request on to
    // the global outbound.

    // Note: Intentionally return without co_await so that the `incomingRequest` is destroyed,
    //   because we don't have any need to keep the context around.
    return kj::evalNow([&]() {
      auto next = context.getSubrequestChannelNoChecks(
          IoContext::NEXT_CLIENT_CHANNEL, false, kj::mv(cfBlobJson));
      return next->connect(host, headers, connection, response, kj::mv(settings))
          .attach(kj::mv(next));
    }).catch_([](kj::Exception&& exception) -> kj::Promise<void> {
      markExceptionAsDelivered(exception);
      return kj::mv(exception);
    });
  }

  // The handler can't run a handshake on this connection, so a peer that wants TLS from the start
  // is served only by a handler that has opted in to making it secure further along. See
  // ServiceWorkerGlobalScope::connect().
  JSG_REQUIRE(!settings.useTls || featureFlags.getConnectHandlerImmediateTls(), Error,
      "Incoming CONNECT with TLS not supported");
  // Capture workerTracer, see request() for rationale.
  kj::Maybe<BaseTracer&> workerTracer;

  bool isActor = context.getActor() != kj::none;

  KJ_IF_SOME(t, incomingRequest->getWorkerTracer()) {
    t.setEventInfo(*incomingRequest, tracing::ConnectEventInfo());
    workerTracer = t;
  }
  incomingRequest->delivered("connect"_kj);

  auto metricsForCatch = kj::addRef(incomingRequest->getMetrics());
  auto wrappedResponse = kj::heap<ConnectResponseSentTracker>(response);

  // `incomingRequest` is moved into the attachment below, which keeps it alive until the
  // continuations the attachment wraps have run.
  auto& incomingRequestRef = *incomingRequest;

  return wrapWithCanceler(
      context
          .run([weakThis = addWeakToThis(), &headers, &connection,
                   weakResponse = wrappedResponse->addWeak(),
                   entrypointName = entrypointName.clone(), versionInfo = kj::mv(versionInfo),
                   host = kj::str(host), clientAddress = kj::mv(incomingRequestRef.clientAddress),
                   clientTls = kj::mv(incomingRequestRef.clientTls),
                   access = incomingRequestRef.getAccess(),
                   settings = kj::mv(settings)](Worker::Lock& lock, IoContext& context) mutable {
    auto traceScope = context.makeRequestTraceScope(lock);

    auto& self = KJ_REQUIRE_NONNULL(weakThis.tryGet(), "WorkerEntrypoint destroyed before connect");
    auto& response = KJ_REQUIRE_NONNULL(weakResponse.tryGet(), "response destroyed before connect");
    return lock.getGlobalScope().connect(kj::mv(host), kj::mv(clientAddress), kj::mv(clientTls),
        headers, connection, response, kj::mv(settings), lock,
        lock.getExportedHandler(entrypointName, kj::mv(versionInfo), kj::mv(self.props),
            context.getActor(), kj::mv(access), self.isDynamicDispatch));
  })
          .then([weakContext = context.getWeakRef(), workerTracer]() {
    KJ_IF_SOME(t, workerTracer) {
      t.setReturn(
          KJ_REQUIRE_NONNULL(weakContext->tryGet(), "IoContext destroyed before connect returned")
              .now());
    }
  })
          .catch_([weakThis = addWeakToThis(), weakContext = context.getWeakRef(),
                      weakIncomingRequest = incomingRequestRef.addWeak()](
                      kj::Exception&& exception) mutable -> kj::Promise<void> {
    auto& self = KJ_REQUIRE_NONNULL(weakThis.tryGet(), "WorkerEntrypoint destroyed during connect");
    auto& context = KJ_REQUIRE_NONNULL(weakContext->tryGet(), "IoContext destroyed during connect");
    auto& incomingRequestRef = KJ_REQUIRE_NONNULL(
        weakIncomingRequest.tryGet(), "IncomingRequest destroyed during connect");

    // Log JS exceptions to the JS console, if inspector is attached. This also has the effect of
    // logging internal errors to syslog.
    self.loggedExceptionEarlier = true;
    context.logUncaughtExceptionAsync(
        UncaughtExceptionSource::REQUEST_HANDLER, exception.clone(), incomingRequestRef);

    // Do not allow the exception to escape the isolate without waiting for the output gate to
    // open. Note that in the success path, this is taken care of in `FetchEvent::respondWith()`.
    return context.waitForOutputLocks().then(
        [exception = kj::mv(exception)]() mutable -> kj::Promise<void> {
      return kj::mv(exception);
    });
  })
          .attach(kj::defer([this, incomingRequest = kj::mv(incomingRequest)]() mutable {
    // The request has been canceled, but allow it to continue executing in the background.
    incomingRequest->drain(waitUntilTasks, kj::mv(incomingRequest));
  }))
          .catch_([weakThis = addWeakToThis(), isActor, weakResponse = wrappedResponse->addWeak(),
                      metrics = kj::mv(metricsForCatch),
                      workerTracer](kj::Exception&& exception) mutable -> kj::Promise<void> {
    markExceptionAsDelivered(exception);

    // Don't return errors to end user.
    auto isInternalException = !jsg::isTunneledException(exception.getDescription()) &&
        !jsg::isDoNotLogException(exception.getDescription());
    auto& self = KJ_REQUIRE_NONNULL(weakThis.tryGet(), "WorkerEntrypoint destroyed during connect");
    if (!self.loggedExceptionEarlier) {
      // This exception seems to have originated during the deferred proxy task, so it was not
      // logged to the IoContext earlier.
      if (exception.getType() != kj::Exception::Type::DISCONNECTED && isInternalException) {
        LOG_EXCEPTION("workerEntrypoint", exception);
      } else {
        KJ_LOG(INFO, exception);  // Run with --verbose to see exception logs.
      }
    }

    if (isActor || self.tunnelExceptions) {
      if (isActor) {
        // Reaching this catch means the request reached the actor (we are past
        // `delivered()` above), so user code may have run. Annotate every failure, whatever its
        // type, so the caller-side actor-call classifier knows it must not be retried, even if it is
        // retryable. Preserve not-delivered only for a predecessor rejection, as fetch does. Set
        // before exceptionToPropagate() so it survives the internal-exception description rewrite;
        // the detail serializes back across the RPC boundary.
        if (!jsg::isActorPredecessorRejection(exception)) {
          exception.releaseDetail(jsg::REQUEST_NOT_DELIVERED_TO_ACTOR_DETAIL_ID);
          exception.setDetail(
              jsg::REQUEST_DELIVERED_TO_ACTOR_DETAIL_ID, kj::heapArray<kj::byte>(0));
        }
      }
      // We want to tunnel exceptions from actors back to the caller.
      // TODO(cleanup): We'd really like to tunnel exceptions any time a worker is calling another
      // worker, not just for actors (and W2W below), but getting that right will require cleaning
      // up error handling more generally.
      return exceptionToPropagate(isInternalException, kj::mv(exception));
    } else {
      // Return error.

      // We're catching the exception and replacing it with 5xx, but metrics should still indicate
      // an exception.
      metrics->reportFailure(exception);

      auto& response = KJ_REQUIRE_NONNULL(
          weakResponse.tryGet(), "response destroyed before connect error was reported");

      // Once the tunnel is answered, there is no status left to replace with an error, and ending
      // it is all that remains.
      if (response.isSent()) return kj::READY_NOW;

      KJ_TRY {
        kj::HttpHeaders headers(self.threadContext.getHeaderTable());
        if (exception.getType() == kj::Exception::Type::OVERLOADED) {
          // Overloaded-type exceptions generally represent some resource exhaustion (i.e. not
          // necessarily an internal error) and correspond to HTTP error 503.
          response.reject(503, "Service Unavailable", headers, static_cast<uint64_t>(0));
        } else {
          response.reject(500, "Internal Server Error", headers, static_cast<uint64_t>(0));
        }
        KJ_IF_SOME(t, workerTracer) {
          t.setReturn(kj::none,
              tracing::FetchResponseInfo(
                  exception.getType() == kj::Exception::Type::OVERLOADED ? 503 : 500));
        }
      }
      KJ_CATCH(e) {
        markExceptionAsDelivered(e);
        return kj::mv(e);
      }

      return kj::READY_NOW;
    }
  })).attach(kj::mv(wrappedResponse));
}

kj::Promise<void> WorkerEntrypoint::prewarm(kj::StringPtr url) {
  // Nothing to do, the worker is already loaded.
  TRACE_EVENT("workerd", "WorkerEntrypoint::prewarm()", "url", url.cStr());
  auto incomingRequest =
      kj::mv(KJ_REQUIRE_NONNULL(this->incomingRequest, "prewarm() can only be called once"));
  incomingRequest->getMetrics().setIsPrewarm();

  // Intentionally don't call incomingRequest->delivered() for prewarm requests and do not create
  // an Onset event, prewarm is not being traced.

  // TODO(someday): Ideally, middleware workers would forward prewarm() to the next stage. At
  //   present we don't have a good way to decide what stage that is, especially given that we'll
  //   be switching to `next` being a binding in the future.
  return kj::READY_NOW;
}

kj::Promise<WorkerInterface::ScheduledResult> WorkerEntrypoint::runScheduled(
    kj::Date scheduledTime, kj::StringPtr cron) {
  TRACE_EVENT("workerd", "WorkerEntrypoint::runScheduled()");
  auto incomingRequest =
      kj::mv(KJ_REQUIRE_NONNULL(this->incomingRequest, "runScheduled() can only be called once"));
  this->incomingRequest = kj::none;
  auto& context = incomingRequest->getContext();

  KJ_ASSERT(context.getActor() == kj::none);
  // This code currently doesn't work with actors because cancellations occur immediately, without
  // calling context->drain(). We don't ever send scheduled events to actors. If we do, we'll have
  // to think more about this.

  // Not wrapped with the canceler, which is set only for an actor's events. The event is
  // cancelled by dropping the promise: that drops the Rust future, then the promise of
  // finishScheduled(), which owns the IncomingRequest.
  return entrypoint::runScheduled(
      kj::heap(entrypoint::Invocation{
        .request = kj::mv(incomingRequest),
        .waitUntilTasks = waitUntilTasks,
        .entrypointName = entrypointName.map([](kj::String& name) { return kj::str(name); }),
        .versionInfo = kj::mv(versionInfo),
        .props = kj::mv(props),
      }),
      scheduledTime, cron);
}

kj::Promise<WorkerInterface::AlarmResult> WorkerEntrypoint::runAlarmImpl(
    kj::Own<IoContext::IncomingRequest> incomingRequest,
    kj::Date scheduledTime,
    uint32_t retryCount) {
  // We want to de-duplicate alarm requests as follows:
  // - An alarm must not be canceled once it is running, UNLESS the whole actor is shut down.
  // - If multiple alarm invocations arrive with the same scheduled time, we only run one.
  // - If we are asked to schedule an alarm while one is running, we wait for the running alarm to
  //   finish.
  // - However, we schedule no more than one alarm. If another one (with yet another different
  //   scheduled time) arrives while we still have one running and one scheduled, we discard the
  //   previous scheduled alarm.

  TRACE_EVENT("workerd", "WorkerEntrypoint::runAlarmImpl()");

  if (util::Autogate::isEnabled(util::AutogateKey::RUST_ENTRYPOINT_ALARM)) {
    // WorkerEntrypoint::runAlarm() still wraps the promise with the canceler and reports the
    // return event.
    co_return co_await entrypoint::runAlarm(
        kj::heap(entrypoint::Invocation{
          .request = kj::mv(incomingRequest),
          .waitUntilTasks = waitUntilTasks,
          .entrypointName = entrypointName.map([](kj::String& name) { return kj::str(name); }),
          .versionInfo = kj::mv(versionInfo),
          .props = kj::mv(props),
        }),
        scheduledTime, retryCount);
  }

  auto& context = incomingRequest->getContext();
  auto& actor = KJ_REQUIRE_NONNULL(context.getActor(), "alarm() should only work with actors");

  KJ_IF_SOME(promise, actor.getAlarm(scheduledTime)) {
    // There is a pre-existing alarm for `scheduledTime`, we can just wait for its result.
    // TODO(someday) If the request responsible for fulfilling this alarm were to be cancelled, then
    // we could probably take over and try to fulfill it ourselves. Maybe we'd want to loop on
    // `actor.getAlarm()`? We'd have to distinguish between rescheduling and request cancellation.
    auto outcome = co_await promise;
    co_return AlarmResult{.retry = outcome.retry,
      .retryCountsAgainstLimit = outcome.retryCountsAgainstLimit,
      .outcome = outcome.outcome,
      .deduplicated = true};
  }

  // There isn't a pre-existing alarm, we can set event info and call `delivered()` (which emits
  // metrics events).
  KJ_IF_SOME(t, incomingRequest->getWorkerTracer()) {
    t.setEventInfo(*incomingRequest, tracing::AlarmEventInfo(scheduledTime));
  }

  incomingRequest->delivered("alarm"_kj);

  KJ_DEFER({
    // delivered() can start a waitUntil task to run the cross-context actions queued while the
    // actor was idle. Drain the request even if the alarm is canceled or fails, so the task can
    // finish. The AlarmFulfiller case drains it itself.
    if (incomingRequest.get() != nullptr) {
      incomingRequest->drain(waitUntilTasks, kj::mv(incomingRequest));
    }
  });

  auto scheduleAlarmResult = co_await kj::evalNow([&]() {
    return actor.scheduleAlarm(scheduledTime);
  }).catch_([](kj::Exception&& exception) -> kj::Promise<WorkerInterface::ScheduleAlarmResult> {
    markExceptionAsDelivered(exception);
    return kj::mv(exception);
  });
  KJ_SWITCH_ONEOF(scheduleAlarmResult) {
    KJ_CASE_ONEOF(af, WorkerInterface::AlarmFulfiller) {
      // We're now in charge of running this alarm!
      auto cancellationGuard = kj::defer([&af]() {
        // Our promise chain was cancelled, let's cancel our fulfiller for any other requests
        // that were waiting on us.
        af.cancel();
      });

      KJ_DEFER({
        // The alarm has finished but allow the request to continue executing in the background.
        incomingRequest->drain(waitUntilTasks, kj::mv(incomingRequest));
      });

      KJ_TRY {
        auto result =
            co_await entrypoint::runAlarmHandler(*incomingRequest, scheduledTime, retryCount,
                entrypoint::HandlerLookup{
                  .entrypointName = entrypointName.clone(),
                  .versionInfo = kj::mv(versionInfo),
                  .props = kj::mv(props),
                  .access = incomingRequest->getAccess(),
                });

        // The alarm handler was successfully complete. We must guarantee this same alarm does not
        // run again.
        if (result.outcome == EventOutcome::OK) {
          // When an alarm handler completes its execution, the alarm is marked ready for deletion in
          // actor-cache. This alarm change will only be reflected in the alarmsXX table, once cache
          // flushes and changes are written to storage.
          // If there are any pending flushes, they are locked with the actor output gate until
          // they complete. We should wait until the output gate locks are released.
          // If we don't wait, it's possible for alarm manager to pull the wrong alarm value (the
          // same alarm that just completed) from storage before these changes are actually made,
          // rerunning it, when it shouldn't.
          co_await actor.getOutputGate().wait(context.getCurrentTraceSpan());
        }

        // We succeeded, inform any other entrypoints that may be waiting upon us.
        af.fulfill(result.asOutcome());
        cancellationGuard.cancel();
        co_return kj::mv(result);
      }
      KJ_CATCH(e) {
        markExceptionAsDelivered(e);
        // We failed, inform any other entrypoints that may be waiting upon us.
        af.reject(e);
        cancellationGuard.cancel();
        kj::throwException(kj::mv(e));
      }
    }
    KJ_CASE_ONEOF(outcome, WorkerInterface::AlarmOutcome) {
      // The alarm was cancelled while we were waiting to run, go ahead and return the result.
      co_return AlarmResult{.retry = outcome.retry,
        .retryCountsAgainstLimit = outcome.retryCountsAgainstLimit,
        .outcome = outcome.outcome};
    }
  }

  KJ_UNREACHABLE;
}

kj::Promise<WorkerInterface::AlarmResult> WorkerEntrypoint::runAlarm(
    kj::Date scheduledTime, uint32_t retryCount) {
  TRACE_EVENT("workerd", "WorkerEntrypoint::runAlarm()");
  auto incomingRequest = takeIncomingRequest("runAlarm()"_kj);

  auto& context = incomingRequest->getContext();
  auto result =
      co_await wrapWithCanceler(runAlarmImpl(kj::mv(incomingRequest), scheduledTime, retryCount));
  KJ_IF_SOME(t, context.getWorkerTracer()) {
    t.setReturn(context.now());
  }
  co_return result;
}

kj::Promise<kj::Maybe<kj::Date>> abandonAlarmImpl(
    kj::Own<Worker::Actor> actor, SpanParent span, kj::Date scheduledTime) {
  auto& persistent = KJ_ASSERT_NONNULL(actor->getPersistent());
  auto inputLock = co_await actor->getInputGate().wait(kj::mv(span));
  co_return co_await persistent.abandonAlarm(scheduledTime);
}

kj::Promise<kj::Maybe<kj::Date>> WorkerEntrypoint::abandonAlarm(kj::Date scheduledTime) {
  TRACE_EVENT("workerd", "WorkerEntrypoint::abandonAlarm()");
  // This does not require running the user's alarm handler -- it's a pure actor-state cleanup.
  // Access the actor directly from the IoContext without going through the JS dispatch machinery,
  // while still serializing on the actor's InputGate and canceling if the actor is aborted.
  auto& req =
      KJ_REQUIRE_NONNULL(incomingRequest, "abandonAlarm() called without an incoming request");
  auto& context = req->getContext();
  auto& actor =
      KJ_REQUIRE_NONNULL(context.getActor(), "abandonAlarm() should only work with actors");
  KJ_TRY {
    requireActorAdmitting(actor);
  }
  KJ_CATCH(exception) {
    return kj::mv(exception);
  }
  KJ_REQUIRE(
      actor.getPersistent() != kj::none, "abandonAlarm() requires actor with persistent storage");
  return wrapWithCanceler(
      abandonAlarmImpl(kj::addRef(actor), context.getCurrentTraceSpan(), scheduledTime));
}

kj::Promise<void> WorkerEntrypoint::bench(
    bench::BenchParams::Reader params, bench::BenchReport::Group::Builder report) {
  TRACE_EVENT("workerd", "WorkerEntrypoint::bench()");
  auto incomingRequest = takeIncomingRequest("bench()"_kj);

  // Rust reports the event to the tracer, delivers it, calls the handler's bench() in
  // IoContext::run() and waits for its group, then drains the request (see entrypoint/bench.rs).
  // Background work that the cases leave behind may continue; it isn't waited for.
  capnp::MallocMessageBuilder paramsMessage;
  paramsMessage.setRoot(params);
  auto result = co_await entrypoint::runBench(
      kj::heap(entrypoint::Invocation{
        .request = kj::mv(incomingRequest),
        .waitUntilTasks = waitUntilTasks,
        .entrypointName = entrypointName.map([](kj::String& name) { return kj::str(name); }),
        .versionInfo = kj::mv(versionInfo),
        .props = kj::mv(props),
      }),
      capnp::messageToFlatArray(paramsMessage));
  // A group holds up to MAX_SAMPLES wall and CPU samples per case, which can be more than the
  // default traversal limit.
  capnp::FlatArrayMessageReader message(
      result, capnp::ReaderOptions{.traversalLimitInWords = kj::maxValue});
  auto group = message.getRoot<bench::BenchReport::Group>();
  if (group.hasError()) {
    report.setError(group.getError());
  }
  if (group.hasOverhead()) {
    report.setOverhead(group.getOverhead());
  }
  report.setCases(group.getCases());
}

kj::Promise<bool> WorkerEntrypoint::test() {
  TRACE_EVENT("workerd", "WorkerEntrypoint::test()");
  kj::Own<IoContext::IncomingRequest> incomingRequest;
  KJ_TRY {
    incomingRequest = takeIncomingRequest("test()"_kj);
  }
  KJ_CATCH(exception) {
    return kj::mv(exception);
  }

  // Rust reports the event to the tracer, delivers it, calls the handler's test() in a waitUntil
  // task and waits for the request to finish (see entrypoint/test.rs).
  return wrapWithCanceler(entrypoint::runTest(kj::heap(entrypoint::Invocation{
    .request = kj::mv(incomingRequest),
    .waitUntilTasks = waitUntilTasks,
    .entrypointName = entrypointName.map([](kj::String& name) { return kj::str(name); }),
    .versionInfo = kj::mv(versionInfo),
    .props = kj::mv(props),
  })));
}

kj::Promise<WorkerInterface::CustomEvent::Result> WorkerEntrypoint::customEvent(
    kj::Own<CustomEvent> event) {
  TRACE_EVENT("workerd", "WorkerEntrypoint::customEvent()", "type", event->getType());
  kj::Own<IoContext::IncomingRequest> incomingRequest;
  KJ_TRY {
    incomingRequest = takeIncomingRequest(
        "customEvent()"_kj, AllowRetiring(event->getType() == OnHibernateCustomEvent::TYPE));
  }
  KJ_CATCH(exception) {
    return kj::mv(exception);
  }

  // Set event info BEFORE calling run() to ensure onset event is reported before
  // any user code executes (particularly important for actors whose constructors may run
  // during delivered()).
  KJ_IF_SOME(t, incomingRequest->getWorkerTracer()) {
    t.setEventInfo(*incomingRequest, event->getEventInfo());
  }

  KJ_TRY {
    return wrapWithCanceler(event
                                ->run(kj::mv(incomingRequest), entrypointName, kj::mv(versionInfo),
                                    kj::mv(props), waitUntilTasks, isDynamicDispatch)
                                .attach(kj::mv(event)));
  }
  KJ_CATCH(exception) {
    markExceptionAsDelivered(exception);
    return kj::mv(exception);
  }
}

}  // namespace

kj::Own<WorkerInterface> newWorkerEntrypoint(ThreadContext& threadContext,
    kj::Own<const Worker> worker,
    kj::Maybe<kj::String> entrypointName,
    Frankenvalue props,
    kj::Maybe<kj::Own<Worker::Actor>> actor,
    kj::Own<LimitEnforcer> limitEnforcer,
    kj::Own<void> ioContextDependency,
    kj::Rc<IoChannelFactory> ioChannelFactory,
    kj::Own<RequestObserver> metrics,
    kj::TaskSet& waitUntilTasks,
    bool tunnelExceptions,
    kj::Maybe<kj::Rc<BaseTracer>> workerTracer,
    kj::Maybe<kj::String> cfBlobJson,
    kj::Maybe<Worker::VersionInfo> versionInfo,
    kj::Maybe<tracing::InvocationSpanContext> maybeTriggerInvocationSpan,
    IsDynamicDispatch isDynamicDispatch,
    kj::Maybe<kj::Own<AccessInfo>> accessInfo,
    kj::Maybe<kj::Rc<IoChannelFactory::SelfTokenFactory>> selfTokenFactory,
    Persistent fromPersistentStub,
    kj::Maybe<kj::String> clientAddress,
    kj::Maybe<SocketTlsInfo> clientTls) {
  return WorkerEntrypoint::construct(threadContext, kj::mv(worker), kj::mv(entrypointName),
      kj::mv(props), kj::mv(actor), kj::mv(limitEnforcer), kj::mv(ioContextDependency),
      kj::mv(ioChannelFactory), kj::mv(metrics), waitUntilTasks, tunnelExceptions,
      kj::mv(workerTracer), kj::mv(cfBlobJson), kj::mv(versionInfo),
      kj::mv(maybeTriggerInvocationSpan), isDynamicDispatch, kj::mv(accessInfo),
      kj::mv(selfTokenFactory), fromPersistentStub, kj::mv(clientAddress), kj::mv(clientTls));
}

}  // namespace workerd
