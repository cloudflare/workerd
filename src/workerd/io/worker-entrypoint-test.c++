// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#include "worker-entrypoint.h"

#include <workerd/api/worker-rpc.h>
#include <workerd/io/bench.capnp.h>
#include <workerd/io/hibernation-manager.h>
#include <workerd/io/on-hibernate-event.h>
#include <workerd/io/timer-test-fixture.h>
#include <workerd/jsg/util.h>
#include <workerd/tests/test-fixture.h>
#include <workerd/util/exception.h>

#include <kj/async-io.h>
#include <kj/compat/http.h>
#include <kj/sticky-flag.h>
#include <kj/test.h>
#include <kj/thread.h>
#include <kj/timer.h>

#include <atomic>
#include <chrono>
#include <thread>

namespace workerd {
namespace {

class FailingIoChannelFactory final: public TestFixture::DummyIoChannelFactory {
 public:
  FailingIoChannelFactory(TimerChannel& timer): DummyIoChannelFactory(timer) {}

  kj::Own<WorkerInterface> startSubrequest(uint channel, SubrequestMetadata metadata) override {
    return WorkerInterface::fromException(KJ_EXCEPTION(FAILED, "connect failed"));
  }
};

class ThrowingIoChannelFactory final: public TestFixture::DummyIoChannelFactory {
 public:
  ThrowingIoChannelFactory(TimerChannel& timer): DummyIoChannelFactory(timer) {}

  kj::Own<WorkerInterface> startSubrequest(uint channel, SubrequestMetadata metadata) override {
    kj::throwException(KJ_EXCEPTION(FAILED, "channel creation failed"));
  }
};

class RejectingTimerChannel final: public TimerChannel {
 public:
  void syncTime() override {}

  kj::Date now(kj::Maybe<kj::Date>) override {
    return kj::UNIX_EPOCH;
  }

  kj::Promise<void> atTime(kj::Date) override {
    return KJ_EXCEPTION(FAILED, "alarm scheduling failed");
  }

  kj::Promise<void> afterLimitTimeout(kj::Duration) override {
    return kj::NEVER_DONE;
  }
};

class TestConnectResponse: public kj::HttpService::ConnectResponse {
 public:
  void accept(uint statusCode, kj::StringPtr statusText, const kj::HttpHeaders& headers) override {
    KJ_FAIL_ASSERT("connect unexpectedly succeeded");
  }

  kj::Own<kj::AsyncOutputStream> reject(uint statusCode,
      kj::StringPtr statusText,
      const kj::HttpHeaders& headers,
      kj::Maybe<uint64_t> expectedBodySize) override {
    KJ_FAIL_ASSERT("connect unexpectedly returned an HTTP error");
  }
};

class ThrowingConnectResponse final: public kj::HttpService::ConnectResponse {
 public:
  void accept(uint statusCode, kj::StringPtr statusText, const kj::HttpHeaders& headers) override {
    KJ_FAIL_ASSERT("connect unexpectedly succeeded");
  }

  kj::Own<kj::AsyncOutputStream> reject(uint statusCode,
      kj::StringPtr statusText,
      const kj::HttpHeaders& headers,
      kj::Maybe<uint64_t> expectedBodySize) override {
    kj::throwException(KJ_EXCEPTION(FAILED, "connect rejection failed"));
  }
};

class TestResponse final: public kj::HttpService::Response {
 public:
  explicit TestResponse(kj::Own<kj::WebSocket> webSocket = {}): webSocket(kj::mv(webSocket)) {}

  kj::Own<kj::AsyncOutputStream> send(uint statusCode,
      kj::StringPtr statusText,
      const kj::HttpHeaders& headers,
      kj::Maybe<uint64_t> expectedBodySize) override {
    this->statusCode = statusCode;
    return kj::heap<kj::NullStream>();
  }

  kj::Own<kj::WebSocket> acceptWebSocket(const kj::HttpHeaders& headers) override {
    KJ_REQUIRE(webSocket.get() != nullptr, "request unexpectedly returned a WebSocket");
    statusCode = 101;
    return kj::mv(webSocket);
  }

  uint statusCode = 0;

 private:
  kj::Own<kj::WebSocket> webSocket;
};

// Actor scripts in these tests append to `globalThis.events` from their constructor and handler.
constexpr kj::StringPtr RECORDING_ACTOR_SOURCE = R"SCRIPT(
  import { DurableObject } from "cloudflare:workers";
  globalThis.events = "";
  export default class extends DurableObject {
    constructor(ctx, env) {
      super(ctx, env);
      globalThis.events += "constructor;";
    }
    async fetch() {
      globalThis.events += "fetch;";
      return new Response("OK");
    }
  }
)SCRIPT"_kj;

kj::String getJsEvents(jsg::Lock& js) {
  return js.withinHandleScope([&]() { return js.global().get(js, "events"_kj).toString(js); });
}

kj::String getJsEvents(TestFixture& fixture) {
  kj::String events;
  fixture.enterWorkerLock([&](Worker::Lock& lock) {
    jsg::Lock& js = lock;
    js.withinHandleScope([&]() {
      v8::Context::Scope contextScope(lock.getContext());
      events = getJsEvents(js);
    });
  });
  return events;
}

// Records whether the claim follows delivery, and the script's events when the claim fires.
class RetryClaimObserver final: public RequestObserver {
 public:
  void delivered() override {
    ++deliveredCount;
  }

  void claimRetryTokenBeforeUserCode(IsRetryableHandler retryable) override {
    ++claimCount;
    KJ_EXPECT(deliveredCount == 1);
    retryableAtClaim = retryable;
    jsEventsAtClaim = getJsEvents(jsg::Lock::current());
    KJ_IF_SOME(e, rejection) {
      kj::throwException(e.clone());
    }
  }

  uint deliveredCount = 0;
  uint claimCount = 0;
  IsRetryableHandler retryableAtClaim = IsRetryableHandler::NO;
  kj::String jsEventsAtClaim;
  kj::Maybe<kj::Exception> rejection;
};

kj::Exception makeClaimRejection() {
  auto exception = KJ_EXCEPTION(FAILED, "claim rejected");
  exception.setDetail(jsg::ACTOR_RETRY_CLAIM_REJECTED_DETAIL_ID, kj::heapArray<kj::byte>(0));
  return exception;
}

kj::Exception makePredecessorRejection() {
  auto exception = KJ_EXCEPTION(DISCONNECTED, "request rejected before user code");
  jsg::markActorRequestNotDelivered(exception);
  exception.setDetail(jsg::ACTOR_PREDECESSOR_REJECTED_DETAIL_ID, kj::heapArray<kj::byte>(0));
  return exception;
}

class ThrowingResponse final: public kj::HttpService::Response {
 public:
  kj::Own<kj::AsyncOutputStream> send(uint statusCode,
      kj::StringPtr statusText,
      const kj::HttpHeaders& headers,
      kj::Maybe<uint64_t> expectedBodySize) override {
    kj::throwException(KJ_EXCEPTION(FAILED, "response send failed"));
  }

  kj::Own<kj::WebSocket> acceptWebSocket(const kj::HttpHeaders& headers) override {
    KJ_FAIL_ASSERT("request unexpectedly returned a WebSocket");
  }
};

// Wraps an accepted WebSocket and records its destruction.
class DestructionTrackingWebSocket final: public kj::WebSocket {
 public:
  DestructionTrackingWebSocket(kj::Own<kj::WebSocket> inner, bool& destroyed)
      : inner(kj::mv(inner)),
        destroyed(destroyed) {}

  ~DestructionTrackingWebSocket() noexcept(false) {
    destroyed = true;
  }

  kj::Promise<void> send(kj::ArrayPtr<const kj::byte> message) override {
    return inner->send(message);
  }
  kj::Promise<void> send(kj::ArrayPtr<const char> message) override {
    return inner->send(message);
  }
  kj::Promise<void> close(uint16_t code, kj::StringPtr reason) override {
    return inner->close(code, reason);
  }
  void disconnect() override {
    inner->disconnect();
  }
  void abort() override {
    inner->abort();
  }
  kj::Promise<void> whenAborted() override {
    return inner->whenAborted();
  }
  kj::Promise<Message> receive(size_t maxSize) override {
    return inner->receive(maxSize);
  }
  kj::Maybe<kj::Promise<void>> tryPumpFrom(kj::WebSocket& other) override {
    return inner->tryPumpFrom(other);
  }
  uint64_t sentByteCount() override {
    return inner->sentByteCount();
  }
  uint64_t receivedByteCount() override {
    return inner->receivedByteCount();
  }
  kj::Maybe<kj::String> getPreferredExtensions(ExtensionsContext context) override {
    return inner->getPreferredExtensions(context);
  }

 private:
  kj::Own<kj::WebSocket> inner;
  bool& destroyed;
};

// Fronts a WorkerEntrypoint with a real kj::HttpServer, so that the server's own check that an
// accepted WebSocket is destroyed before the request handler completes is exercised. Records the
// accepted WebSocket's destruction and the IoContext that accepted it.
class EntrypointHttpService final: public kj::HttpService {
 public:
  explicit EntrypointHttpService(TestFixture& fixture): fixture(fixture) {}

  kj::Promise<void> request(kj::HttpMethod method,
      kj::StringPtr url,
      const kj::HttpHeaders& headers,
      kj::AsyncInputStream& requestBody,
      Response& response) override {
    auto entrypoint = fixture.makeWorkerEntrypoint();
    auto wrapped = kj::heap<TrackingResponse>(*this, response);
    return entrypoint->request(method, url, headers, requestBody, *wrapped)
        .attach(kj::mv(entrypoint), kj::mv(wrapped));
  }

  kj::Promise<void> connect(kj::StringPtr host,
      const kj::HttpHeaders& headers,
      kj::AsyncIoStream& connection,
      ConnectResponse& response,
      kj::HttpConnectSettings settings) override {
    KJ_UNIMPLEMENTED();
  }

  // Set once acceptWebSocket() has been called; may be read from another thread.
  std::atomic<bool> accepted{false};
  bool webSocketDestroyed = false;
  kj::Maybe<kj::Own<IoContext::WeakRef>> acceptingContext;

 private:
  class TrackingResponse final: public kj::HttpService::Response {
   public:
    TrackingResponse(EntrypointHttpService& service, kj::HttpService::Response& inner)
        : service(service),
          inner(inner) {}

    kj::Own<kj::AsyncOutputStream> send(uint statusCode,
        kj::StringPtr statusText,
        const kj::HttpHeaders& headers,
        kj::Maybe<uint64_t> expectedBodySize) override {
      return inner.send(statusCode, statusText, headers, expectedBodySize);
    }

    kj::Own<kj::WebSocket> acceptWebSocket(const kj::HttpHeaders& headers) override {
      auto ws = kj::heap<DestructionTrackingWebSocket>(
          inner.acceptWebSocket(headers), service.webSocketDestroyed);
      service.acceptingContext = IoContext::current().getWeakRef();
      service.accepted.store(true, std::memory_order_release);
      // Lets the script observe the acceptance; see CpuLimitKillAfterWebSocketAccept.
      auto& js = jsg::Lock::current();
      js.global().set(js, "accepted"_kj, js.boolean(true));
      return ws;
    }

   private:
    EntrypointHttpService& service;
    kj::HttpService::Response& inner;
  };

  TestFixture& fixture;
};

// A kj::HttpServer serving EntrypointHttpService over an in-memory connection.
struct HttpServerHarness {
  kj::TimerImpl timer{kj::origin<kj::TimePoint>()};
  kj::HttpHeaderTable headerTable;
  EntrypointHttpService service;
  kj::HttpServer server;
  kj::TwoWayPipe pipe = kj::newTwoWayPipe();
  kj::Promise<void> listenTask;

  explicit HttpServerHarness(TestFixture& fixture)
      : service(fixture),
        server(timer, headerTable, service),
        listenTask(server.listenHttp(kj::mv(pipe.ends[0])).eagerlyEvaluate(nullptr)) {}

  void sendUpgrade(kj::WaitScope& ws) {
    static constexpr kj::StringPtr upgradeRequest =
        "GET / HTTP/1.1\r\n"
        "Host: example.com\r\n"
        "Connection: Upgrade\r\n"
        "Upgrade: websocket\r\n"
        "Sec-WebSocket-Key: AAAAAAAAAAAAAAAAAAAAAA==\r\n"
        "Sec-WebSocket-Version: 13\r\n"
        "\r\n"_kj;
    pipe.ends[1]->write(upgradeRequest.asBytes()).wait(ws);
  }
};

class FailingCustomEvent final: public WorkerInterface::CustomEvent {
 public:
  kj::Promise<Result> run(kj::Own<IoContext_IncomingRequest> incomingRequest,
      kj::Maybe<kj::StringPtr> entrypointName,
      kj::Maybe<Worker::VersionInfo> versionInfo,
      Frankenvalue props,
      kj::TaskSet& waitUntilTasks,
      bool isDynamicDispatch) override {
    incomingRequest->delivered();
    incomingRequest->drain(waitUntilTasks, kj::mv(incomingRequest));
    kj::throwException(KJ_EXCEPTION(FAILED, "custom event failed"));
  }

  kj::Promise<Result> sendRpc(capnp::HttpOverCapnpFactory& httpOverCapnpFactory,
      capnp::ByteStreamFactory& byteStreamFactory,
      FrankenvalueHandler& frankenvalueHandler,
      rpc::EventDispatcher::Client dispatcher) override {
    KJ_UNIMPLEMENTED();
  }

  kj::Promise<Result> notSupported() override {
    KJ_UNIMPLEMENTED();
  }

  uint16_t getType() override {
    return 123;
  }

  tracing::EventInfo getEventInfo() const override {
    return tracing::CustomEventInfo();
  }
};

class RecordingObserver final: public RequestObserver, public WorkerInterface {
 public:
  WorkerInterface& wrapWorkerInterface(WorkerInterface& worker) override {
    inner = worker;
    return *this;
  }

  void reportFailure(const kj::Exception& exception, FailureSource source) override {
    ++failureCount;
    if (outcome == kj::none) {
      outcome = outcomeFromException(exception, source);
    }
  }

  kj::Promise<void> request(kj::HttpMethod method,
      kj::StringPtr url,
      const kj::HttpHeaders& headers,
      kj::AsyncInputStream& requestBody,
      kj::HttpService::Response& response) override {
    try {
      co_await KJ_ASSERT_NONNULL(inner).request(method, url, headers, requestBody, response);
    } catch (...) {
      auto exception = kj::getCaughtExceptionAsKj();
      reportFailure(exception, FailureSource::OTHER);
      kj::throwException(kj::mv(exception));
    }
  }

  kj::Promise<void> connect(kj::StringPtr host,
      const kj::HttpHeaders& headers,
      kj::AsyncIoStream& connection,
      ConnectResponse& response,
      kj::HttpConnectSettings settings) override {
    KJ_UNIMPLEMENTED();
  }

  kj::Promise<void> prewarm(kj::StringPtr url) override {
    KJ_UNIMPLEMENTED();
  }

  kj::Promise<ScheduledResult> runScheduled(kj::Date scheduledTime, kj::StringPtr cron) override {
    KJ_UNIMPLEMENTED();
  }

  kj::Promise<AlarmResult> runAlarm(kj::Date scheduledTime, uint32_t retryCount) override {
    KJ_UNIMPLEMENTED();
  }

  kj::Promise<CustomEvent::Result> customEvent(kj::Own<CustomEvent> event) override {
    KJ_UNIMPLEMENTED();
  }

  kj::Maybe<kj::Own<WebSocketObserver>> tryCreateWebSocketObserver() override {
    // Coupling a locally accepted WebSocket asks for its observer while the request's IoContext is
    // current.
    coupledContext = IoContext::current();
    return kj::none;
  }

  kj::Maybe<EventOutcome> outcome;

  uint failureCount = 0;

  // The IoContext of the request that coupled a WebSocket. Valid only while that request is pending.
  kj::Maybe<IoContext&> coupledContext;

 private:
  kj::Maybe<WorkerInterface&> inner;
};

TestFixture::SetupParams recordingActorParams(RetryClaimObserver& observer) {
  return {
    .mainModuleSource = RECORDING_ACTOR_SOURCE,
    .actorId = Worker::Actor::Id(kj::str("retry-claim-test")),
    .actorClassName = "default"_kj,
    .requestObserverFactory = kj::Function<kj::Own<RequestObserver>()>(
        [&observer]() -> kj::Own<RequestObserver> { return kj::addRef(observer); }),
  };
}

kj::Maybe<kj::Exception> sendFetch(TestFixture& fixture, TestResponse& response) {
  auto entrypoint = fixture.makeWorkerEntrypoint();
  kj::HttpHeaderTable headerTable;
  kj::HttpHeaders headers(headerTable);
  kj::NullStream requestBody;
  return kj::runCatchingExceptions([&]() {
    entrypoint->request(kj::HttpMethod::GET, "https://example.com", headers, requestBody, response)
        .wait(fixture.getWaitScope());
  });
}

// Accepts the server end of a WebSocketPair, records its error and close events, and returns the
// client end in a 101. With an X-Close header, the server end also starts closing immediately. A
// "throw" message makes its message listener throw. "throw-retryable" throws a retryable Error,
// which JSG converts to DISCONNECTED, and makes the close listener close the server end.
constexpr kj::StringPtr LOCAL_WEB_SOCKET_SOURCE = R"(
  globalThis.events = "";
  export default {
    fetch(request) {
      const [client, server] = Object.values(new WebSocketPair());
      server.accept();
      let closeOnClose = false;
      server.addEventListener("error", () => {
        globalThis.events += "error;";
      });
      server.addEventListener("close", (event) => {
        globalThis.events += `close:${event.code}:${event.wasClean};`;
        if (closeOnClose) {
          server.close();
        }
      });
      server.addEventListener("message", (event) => {
        if (event.data === "throw") {
          throw new Error("listener failed");
        } else if (event.data === "throw-retryable") {
          closeOnClose = true;
          const error = new Error("listener failed");
          error.retryable = true;
          throw error;
        }
      });
      if (request.headers.get("X-Close") !== null) {
        server.close(1000, "done");
      }
      return new Response(null, { status: 101, webSocket: client });
    }
  };
)"_kj;

// Whether the Worker closes its end of the WebSocket as soon as it accepts it.
enum class WorkerClose { NONE, ON_ACCEPT };

// Whether the Worker runs statelessly or as a Durable Object, which has an output gate.
enum class WorkerHost { STATELESS, ACTOR };

// An upgrade request to LOCAL_WEB_SOCKET_SOURCE whose response accepts `transport`. The request
// is started and the event loop polled once on construction.
class LocalWebSocketRequest {
 public:
  explicit LocalWebSocketRequest(kj::Own<kj::WebSocket> transport,
      WorkerClose workerClose = WorkerClose::NONE,
      WorkerHost host = WorkerHost::STATELESS,
      kj::Maybe<CompatibilityFlags::Reader> featureFlags = kj::none)
      : fixture(TestFixture::SetupParams{
          .featureFlags = featureFlags,
          .mainModuleSource = LOCAL_WEB_SOCKET_SOURCE,
          .actorId = host == WorkerHost::ACTOR
              ? kj::Maybe<Worker::Actor::Id>(kj::str("local-web-socket-test"))
              : kj::none,
          .useRealTimers = false,
          .requestObserverFactory = kj::Function<kj::Own<RequestObserver>()>(
              [this]() -> kj::Own<RequestObserver> { return observer.addRef().toOwn(); }),
        }),
        entrypoint(fixture.makeWorkerEntrypoint()),
        headers(headerTable),
        response(kj::mv(transport)) {
    headers.setPtr(kj::HttpHeaderId::UPGRADE, "websocket");
    if (workerClose == WorkerClose::ON_ACCEPT) {
      headers.addPtrPtr("X-Close", "1");
    }
    request =
        entrypoint
            ->request(kj::HttpMethod::GET, "https://example.com", headers, requestBody, response)
            .eagerlyEvaluate(nullptr);
    fixture.pollEventLoop();
  }

  // Waits for the request to complete, then lets its wait-until tasks run.
  void finish() {
    request.wait(fixture.getWaitScope());
    fixture.pollEventLoop();
  }

  EventOutcome outcome() {
    return observer->outcome.orDefault(EventOutcome::OK);
  }

  kj::Rc<RecordingObserver> observer = kj::rc<RecordingObserver>();
  TestFixture fixture;
  kj::Own<WorkerInterface> entrypoint;
  kj::HttpHeaderTable headerTable;
  kj::HttpHeaders headers;
  kj::NullStream requestBody;
  TestResponse response;
  kj::Promise<void> request = nullptr;
};

// A transport whose close() completes when the test settles `closeResult`, and which never
// receives a message.
class ControlledWebSocket final: public kj::WebSocket {
 public:
  explicit ControlledWebSocket(bool& destroyed): destroyed(destroyed) {}
  ~ControlledWebSocket() noexcept(false) {
    destroyed = true;
  }

  kj::Promise<void> send(kj::ArrayPtr<const kj::byte> message) override {
    return kj::READY_NOW;
  }
  kj::Promise<void> send(kj::ArrayPtr<const char> message) override {
    return kj::READY_NOW;
  }
  kj::Promise<void> close(uint16_t code, kj::StringPtr reason) override {
    return closeResult.whenSignaled();
  }
  void disconnect() override {}
  void abort() override {}
  kj::Promise<void> whenAborted() override {
    return kj::NEVER_DONE;
  }
  kj::Promise<Message> receive(size_t maxSize) override {
    return kj::NEVER_DONE;
  }
  uint64_t sentByteCount() override {
    return 0;
  }
  uint64_t receivedByteCount() override {
    return 0;
  }
  kj::Maybe<kj::String> getPreferredExtensions(ExtensionsContext ctx) override {
    return kj::none;
  }

  kj::StickyFlag closeResult;

 private:
  bool& destroyed;
};

// A Durable Object that accepts the server end of a WebSocketPair for hibernation, records close
// events, and echoes the Close.
constexpr kj::StringPtr HIBERNATABLE_WEB_SOCKET_SOURCE = R"SCRIPT(
  import { DurableObject } from "cloudflare:workers";
  globalThis.events = "";
  export default class extends DurableObject {
    fetch() {
      const [client, server] = Object.values(new WebSocketPair());
      this.ctx.acceptWebSocket(server);
      return new Response(null, { status: 101, webSocket: client });
    }
    webSocketClose(ws, code, reason, wasClean) {
      globalThis.events += `close:${code}:${wasClean};`;
      ws.close(code, reason);
    }
  }
)SCRIPT"_kj;

// Delivers hibernation events to the fixture's own actor, as production's loopback does.
class FixtureLoopback final: public Worker::Actor::Loopback, public kj::Refcounted {
 public:
  kj::Own<WorkerInterface> getWorker(IoChannelFactory::SubrequestMetadata metadata) override {
    return KJ_ASSERT_NONNULL(fixture).makeWorkerEntrypoint();
  }

  kj::Own<Worker::Actor::Loopback> addRef() override {
    return kj::addRef(*this);
  }

  kj::Maybe<TestFixture&> fixture;
};

KJ_TEST("actor fetch claims after construction and before the fetch handler") {
  auto observer = kj::refcounted<RetryClaimObserver>();
  TestFixture fixture(recordingActorParams(*observer));
  TestResponse response;

  KJ_EXPECT(sendFetch(fixture, response) == kj::none);

  KJ_EXPECT(response.statusCode == 200);
  KJ_EXPECT(observer->claimCount == 1);
  KJ_EXPECT(observer->retryableAtClaim == IsRetryableHandler::NO);
  KJ_EXPECT(observer->jsEventsAtClaim == "constructor;", observer->jsEventsAtClaim);
  KJ_EXPECT(getJsEvents(fixture) == "constructor;fetch;");
}

constexpr kj::StringPtr RETRYABLE_FETCH_ACTOR_SOURCE = R"SCRIPT(
  import { DurableObject } from "cloudflare:workers";
  import { retryable } from "cloudflare:durable-objects";
  class Actor extends DurableObject {
    static {
      retryable(this.prototype.fetch);
    }
    async fetch() {
      return new Response("OK");
    }
  }
  export default Actor;
)SCRIPT"_kj;

KJ_TEST("a retryable() fetch claims as retryable") {
  auto observer = kj::refcounted<RetryClaimObserver>();
  auto params = recordingActorParams(*observer);
  params.mainModuleSource = RETRYABLE_FETCH_ACTOR_SOURCE;
  TestFixture fixture(kj::mv(params));
  TestResponse response;

  KJ_EXPECT(sendFetch(fixture, response) == kj::none);

  KJ_EXPECT(response.statusCode == 200);
  KJ_EXPECT(observer->claimCount == 1);
  KJ_EXPECT(observer->retryableAtClaim == IsRetryableHandler::YES);
}

KJ_TEST("a rejected actor fetch claim runs the constructor but not the handler") {
  auto observer = kj::refcounted<RetryClaimObserver>();
  observer->rejection = makeClaimRejection();
  TestFixture fixture(recordingActorParams(*observer));
  TestResponse response;

  auto e = KJ_ASSERT_NONNULL(sendFetch(fixture, response));

  KJ_EXPECT(e.getDetail(jsg::ACTOR_RETRY_CLAIM_REJECTED_DETAIL_ID) != kj::none, e);
  KJ_EXPECT(response.statusCode == 0);
  KJ_EXPECT(observer->claimCount == 1);
  KJ_EXPECT(getJsEvents(fixture) == "constructor;");
}

KJ_TEST("a rejected actor fetch claim is not replaced by an output gate failure") {
  auto observer = kj::refcounted<RetryClaimObserver>();
  observer->rejection = makeClaimRejection();
  TestFixture fixture(recordingActorParams(*observer));
  auto gatePaf = kj::newPromiseAndFulfiller<void>();
  auto blocker = fixture.getActor().getOutputGate().lockWhile(kj::mv(gatePaf.promise), nullptr);
  TestResponse response;
  auto entrypoint = fixture.makeWorkerEntrypoint();
  kj::HttpHeaderTable headerTable;
  kj::HttpHeaders headers(headerTable);
  kj::NullStream requestBody;
  auto request =
      entrypoint->request(
                    kj::HttpMethod::GET, "https://example.com", headers, requestBody, response)
          .eagerlyEvaluate(nullptr);

  fixture.pollEventLoop();
  gatePaf.fulfiller->reject(KJ_EXCEPTION(OVERLOADED, "output gate failed"));

  auto e =
      KJ_ASSERT_NONNULL(kj::runCatchingExceptions([&]() { request.wait(fixture.getWaitScope()); }));
  KJ_EXPECT(e.getDetail(jsg::ACTOR_RETRY_CLAIM_REJECTED_DETAIL_ID) != kj::none, e);
  KJ_EXPECT_THROW_MESSAGE("output gate failed", blocker.wait(fixture.getWaitScope()));
}

KJ_TEST("actor fetch preserves not-delivered for a predecessor rejection") {
  // The caller retries a predecessor rejection against the replacement actor, but only while it is
  // marked not delivered. Failures after delivered() are otherwise marked delivered, so this one
  // must be exempt.
  auto observer = kj::refcounted<RetryClaimObserver>();
  observer->rejection = makePredecessorRejection();
  TestFixture fixture(recordingActorParams(*observer));
  TestResponse response;

  auto e = KJ_ASSERT_NONNULL(sendFetch(fixture, response));

  KJ_EXPECT(e.getType() == kj::Exception::Type::DISCONNECTED, e);
  KJ_EXPECT(e.getDetail(jsg::REQUEST_NOT_DELIVERED_TO_ACTOR_DETAIL_ID) != kj::none, e);
  KJ_EXPECT(e.getDetail(jsg::REQUEST_DELIVERED_TO_ACTOR_DETAIL_ID) == kj::none, e);
  KJ_EXPECT(e.getDetail(jsg::ACTOR_PREDECESSOR_REJECTED_DETAIL_ID) != kj::none, e);
  KJ_EXPECT(getJsEvents(fixture) == "constructor;");
}

KJ_TEST("actor fetch marks other not-delivered rejections from the claim as delivered") {
  // The predecessor exemption is keyed on its own detail. By the time of the claim the constructor
  // may have run, so any other not-delivered failure is marked delivered and not retried.
  auto observer = kj::refcounted<RetryClaimObserver>();
  auto rejection = KJ_EXCEPTION(DISCONNECTED, "request rejected");
  jsg::markActorRequestNotDelivered(rejection);
  observer->rejection = kj::mv(rejection);
  TestFixture fixture(recordingActorParams(*observer));
  TestResponse response;

  auto e = KJ_ASSERT_NONNULL(sendFetch(fixture, response));

  KJ_EXPECT(e.getDetail(jsg::REQUEST_NOT_DELIVERED_TO_ACTOR_DETAIL_ID) == kj::none, e);
  KJ_EXPECT(e.getDetail(jsg::REQUEST_DELIVERED_TO_ACTOR_DETAIL_ID) != kj::none, e);
}

KJ_TEST("actor fetch marks retryable failures of any type as delivered") {
  // A retryable failure that passes through the actor must not make its caller retry the actor.
  auto observer = kj::refcounted<RetryClaimObserver>();
  auto rejection = KJ_EXCEPTION(FAILED, "jsg.Error: retryable failure");
  jsg::markTransient(rejection);
  jsg::markActorRequestNotDelivered(rejection);
  observer->rejection = kj::mv(rejection);
  TestFixture fixture(recordingActorParams(*observer));
  TestResponse response;

  auto e = KJ_ASSERT_NONNULL(sendFetch(fixture, response));

  KJ_EXPECT(e.getType() == kj::Exception::Type::FAILED, e);
  KJ_EXPECT(jsg::isRetryable(e), e);
  KJ_EXPECT(e.getDetail(jsg::REQUEST_NOT_DELIVERED_TO_ACTOR_DETAIL_ID) == kj::none, e);
  KJ_EXPECT(e.getDetail(jsg::REQUEST_DELIVERED_TO_ACTOR_DETAIL_ID) != kj::none, e);
}

// A Durable Object whose fetch handler never returns.
constexpr kj::StringPtr HANGING_FETCH_ACTOR_SOURCE = R"SCRIPT(
  import { DurableObject } from "cloudflare:workers";
  globalThis.events = "";
  export default class extends DurableObject {
    fetch() {
      globalThis.events += "fetch;";
      return new Promise(() => {});
    }
  }
)SCRIPT"_kj;

// Aborts an actor with `reason` while its fetch handler is running, and returns the error the
// fetch fails with.
kj::Exception abortActorDuringFetch(kj::Exception reason) {
  TestFixture fixture({
    .mainModuleSource = HANGING_FETCH_ACTOR_SOURCE,
    .actorId = Worker::Actor::Id(kj::str("abort-test")),
    .actorClassName = "default"_kj,
  });
  auto entrypoint = fixture.makeWorkerEntrypoint();
  kj::HttpHeaderTable headerTable;
  kj::HttpHeaders headers(headerTable);
  kj::NullStream requestBody;
  TestResponse response;
  auto request =
      entrypoint->request(
                    kj::HttpMethod::GET, "https://example.com", headers, requestBody, response)
          .eagerlyEvaluate(nullptr);
  fixture.getWaitScope().poll();
  KJ_EXPECT(getJsEvents(fixture) == "fetch;");

  // A position carried by the reason describes some other request, not the canceled one.
  jsg::markActorRequestNotDelivered(reason);
  fixture.getActor().abort(reason);

  return KJ_ASSERT_NONNULL(
      kj::runCatchingExceptions([&]() { request.wait(fixture.getWaitScope()); }));
}

KJ_TEST("aborting an actor fails its in-flight events as delivered") {
  auto e = abortActorDuringFetch(KJ_EXCEPTION(DISCONNECTED, "jsg.Error: superseded"));
  KJ_EXPECT(e.getType() == kj::Exception::Type::DISCONNECTED, e);
  KJ_EXPECT(e.getDescription() == "jsg.Error: superseded", e);
  KJ_EXPECT(e.getDetail(jsg::REQUEST_DELIVERED_TO_ACTOR_DETAIL_ID) != kj::none, e);
  KJ_EXPECT(e.getDetail(jsg::REQUEST_NOT_DELIVERED_TO_ACTOR_DETAIL_ID) == kj::none, e);
}

KJ_TEST("aborting an actor with a transient FAILED reason fails its events as delivered") {
  auto reason = KJ_EXCEPTION(FAILED, "jsg.Error: superseded");
  jsg::markTransient(reason);
  auto e = abortActorDuringFetch(kj::mv(reason));
  KJ_EXPECT(e.getType() == kj::Exception::Type::FAILED, e);
  KJ_EXPECT(jsg::isRetryable(e), e);
  KJ_EXPECT(e.getDetail(jsg::REQUEST_DELIVERED_TO_ACTOR_DETAIL_ID) != kj::none, e);
  KJ_EXPECT(e.getDetail(jsg::REQUEST_NOT_DELIVERED_TO_ACTOR_DETAIL_ID) == kj::none, e);
}

KJ_TEST("a request that starts after its actor was aborted is refused as not delivered") {
  TestFixture fixture({
    .mainModuleSource = HANGING_FETCH_ACTOR_SOURCE,
    .actorId = Worker::Actor::Id(kj::str("abort-test")),
    .actorClassName = "default"_kj,
  });
  // A request starts the actor's IoContext, which abort() then releases.
  auto entrypoint = fixture.makeWorkerEntrypoint();
  kj::HttpHeaderTable headerTable;
  kj::HttpHeaders headers(headerTable);
  kj::NullStream requestBody;
  TestResponse response;
  auto request =
      entrypoint->request(
                    kj::HttpMethod::GET, "https://example.com", headers, requestBody, response)
          .eagerlyEvaluate(nullptr);
  fixture.getWaitScope().poll();
  KJ_EXPECT(getJsEvents(fixture) == "fetch;");

  fixture.getActor().abort(KJ_EXCEPTION(FAILED, "jsg.Error: superseded"));
  KJ_EXPECT(kj::runCatchingExceptions([&]() { request.wait(fixture.getWaitScope()); }) != kj::none);
  KJ_EXPECT(fixture.getActor().getIoContext() == kj::none);

  auto e = KJ_ASSERT_NONNULL(kj::runCatchingExceptions([&]() { fixture.makeWorkerEntrypoint(); }));
  KJ_EXPECT(e.getType() == kj::Exception::Type::DISCONNECTED, e);
  KJ_EXPECT(e.getDescription() == "jsg.Error: superseded", e);
  KJ_EXPECT(e.getDetail(jsg::REQUEST_NOT_DELIVERED_TO_ACTOR_DETAIL_ID) != kj::none, e);
  KJ_EXPECT(e.getDetail(jsg::REQUEST_DELIVERED_TO_ACTOR_DETAIL_ID) == kj::none, e);
  KJ_EXPECT(fixture.getActor().getIoContext() == kj::none);
  KJ_EXPECT(getJsEvents(fixture) == "fetch;");
}

// A Durable Object whose fetch handler aborts the actor's own execution.
constexpr kj::StringPtr SELF_ABORTING_FETCH_ACTOR_SOURCE = R"SCRIPT(
  import { DurableObject } from "cloudflare:workers";
  export default class extends DurableObject {
    fetch() {
      this.ctx.abort(new Error("own abort"));
    }
  }
)SCRIPT"_kj;

KJ_TEST("aborting an actor that already aborted itself keeps its events' own failures") {
  TestFixture fixture({
    .mainModuleSource = SELF_ABORTING_FETCH_ACTOR_SOURCE,
    .actorId = Worker::Actor::Id(kj::str("self-abort-test")),
    .actorClassName = "default"_kj,
  });
  auto entrypoint = fixture.makeWorkerEntrypoint();
  kj::HttpHeaderTable headerTable;
  kj::HttpHeaders headers(headerTable);
  kj::NullStream requestBody;
  TestResponse response;
  auto request =
      entrypoint->request(
                    kj::HttpMethod::GET, "https://example.com", headers, requestBody, response)
          .eagerlyEvaluate(nullptr);
  fixture.getWaitScope().poll();

  auto shutdown = fixture.getActor().onShutdown();
  fixture.getActor().abort(KJ_EXCEPTION(DISCONNECTED, "jsg.Error: superseded"));
  KJ_EXPECT(shutdown.poll(fixture.getWaitScope()));

  auto e =
      KJ_ASSERT_NONNULL(kj::runCatchingExceptions([&]() { request.wait(fixture.getWaitScope()); }));
  KJ_EXPECT(e.getDescription().contains("own abort"_kj), e);
  KJ_EXPECT(!e.getDescription().contains("superseded"_kj), e);
  // WorkerEntrypoint marks the event's own failure as delivered.
  KJ_EXPECT(e.getDetail(jsg::REQUEST_DELIVERED_TO_ACTOR_DETAIL_ID) != kj::none, e);
}

// Expects `e` to refuse an event to an actor that aborted with `description`, as not delivered.
void expectAbortedActorRefusal(const kj::Exception& e, kj::StringPtr description) {
  KJ_EXPECT(e.getType() == kj::Exception::Type::DISCONNECTED, e);
  KJ_EXPECT(e.getDescription().contains(description), e);
  KJ_EXPECT(e.getDetail(jsg::REQUEST_NOT_DELIVERED_TO_ACTOR_DETAIL_ID) != kj::none, e);
  KJ_EXPECT(e.getDetail(jsg::REQUEST_DELIVERED_TO_ACTOR_DETAIL_ID) == kj::none, e);
}

// Sends a GET to `entrypoint`, and returns its promise. The arguments must outlive it.
kj::Promise<void> startFetch(WorkerInterface& entrypoint,
    const kj::HttpHeaders& headers,
    kj::NullStream& requestBody,
    TestResponse& response) {
  return entrypoint
      .request(kj::HttpMethod::GET, "https://example.com", headers, requestBody, response)
      .eagerlyEvaluate(nullptr);
}

KJ_TEST("a request that starts after its actor aborted itself is refused as not delivered") {
  TestFixture fixture({
    .mainModuleSource = SELF_ABORTING_FETCH_ACTOR_SOURCE,
    .actorId = Worker::Actor::Id(kj::str("self-abort-test")),
    .actorClassName = "default"_kj,
  });
  auto entrypoint = fixture.makeWorkerEntrypoint();
  kj::HttpHeaderTable headerTable;
  kj::HttpHeaders headers(headerTable);
  kj::NullStream requestBody;
  TestResponse response;
  auto request = startFetch(*entrypoint, headers, requestBody, response);
  auto own =
      KJ_ASSERT_NONNULL(kj::runCatchingExceptions([&]() { request.wait(fixture.getWaitScope()); }));
  KJ_EXPECT(own.getDescription().contains("own abort"_kj), own);
  KJ_EXPECT(own.getDetail(jsg::REQUEST_DELIVERED_TO_ACTOR_DETAIL_ID) != kj::none, own);

  // The aborted IoContext stays with the actor, but a new request can't join it.
  KJ_EXPECT(fixture.getActor().getIoContext() != kj::none);
  auto e = KJ_ASSERT_NONNULL(kj::runCatchingExceptions([&]() { fixture.makeWorkerEntrypoint(); }));
  expectAbortedActorRefusal(e, "own abort"_kj);
}

KJ_TEST("fetch claims once even without a fetch handler") {
  // The claim precedes the handler lookup, so a worker without a fetch handler still claims, once,
  // before the request fails.
  auto observer = kj::refcounted<RetryClaimObserver>();
  TestFixture fixture(TestFixture::SetupParams{
    .mainModuleSource = "export default {};"_kj,
    .requestObserverFactory = kj::Function<kj::Own<RequestObserver>()>(
        [&observer]() -> kj::Own<RequestObserver> { return kj::addRef(*observer); }),
  });
  TestResponse response;

  KJ_EXPECT(sendFetch(fixture, response) == kj::none);

  KJ_EXPECT(response.statusCode == 500);
  KJ_EXPECT(observer->claimCount == 1);
}

KJ_TEST("connect pass-through tags failures after delivery") {
  capnp::MallocMessageBuilder flagsMessage;
  auto flags = flagsMessage.initRoot<CompatibilityFlags>();
  flags.setConnectPassThrough(true);

  TestFixture fixture(TestFixture::SetupParams{
    .featureFlags = flags.asReader(),
    .useRealTimers = false,
    .ioChannelFactory = kj::Function<kj::Rc<IoChannelFactory>(TimerChannel&)>(
        [](TimerChannel& timer) -> kj::Rc<IoChannelFactory> {
    return kj::rc<FailingIoChannelFactory>(timer);
  }),
  });
  auto entrypoint = fixture.makeWorkerEntrypoint();
  kj::HttpHeaderTable headerTable;
  kj::HttpHeaders headers(headerTable);
  kj::NullStream connection;
  TestConnectResponse response;

  auto exception = kj::runCatchingExceptions([&]() {
    entrypoint->connect("example.com", headers, connection, response, {})
        .wait(fixture.getWaitScope());
  });

  auto& e = KJ_ASSERT_NONNULL(exception);
  KJ_EXPECT(e.getDescription().contains("connect failed"));
  KJ_EXPECT(e.getDetail(WORKER_REQUEST_DELIVERED_DETAIL_ID) != kj::none);
}

KJ_TEST("connect pass-through tags channel creation failures after delivery") {
  capnp::MallocMessageBuilder flagsMessage;
  auto flags = flagsMessage.initRoot<CompatibilityFlags>();
  flags.setConnectPassThrough(true);

  TestFixture fixture(TestFixture::SetupParams{
    .featureFlags = flags.asReader(),
    .useRealTimers = false,
    .ioChannelFactory = kj::Function<kj::Rc<IoChannelFactory>(TimerChannel&)>(
        [](TimerChannel& timer) -> kj::Rc<IoChannelFactory> {
    return kj::rc<ThrowingIoChannelFactory>(timer);
  }),
  });
  auto entrypoint = fixture.makeWorkerEntrypoint();
  kj::HttpHeaderTable headerTable;
  kj::HttpHeaders headers(headerTable);
  kj::NullStream connection;
  TestConnectResponse response;

  auto exception = kj::runCatchingExceptions([&]() {
    entrypoint->connect("example.com", headers, connection, response, {})
        .wait(fixture.getWaitScope());
  });

  auto& e = KJ_ASSERT_NONNULL(exception);
  KJ_EXPECT(e.getDescription().contains("channel creation failed"));
  KJ_EXPECT(e.getDetail(WORKER_REQUEST_DELIVERED_DETAIL_ID) != kj::none);
}

KJ_TEST("connect rejection failures stay tagged after delivery") {
  TestFixture fixture;
  auto entrypoint = fixture.makeWorkerEntrypoint();
  kj::HttpHeaderTable headerTable;
  kj::HttpHeaders headers(headerTable);
  kj::NullStream connection;
  ThrowingConnectResponse response;

  auto exception = kj::runCatchingExceptions([&]() {
    entrypoint->connect("example.com", headers, connection, response, {})
        .wait(fixture.getWaitScope());
  });

  auto& e = KJ_ASSERT_NONNULL(exception);
  KJ_EXPECT(e.getDescription().contains("connect rejection failed"));
  KJ_EXPECT(e.getDetail(WORKER_REQUEST_DELIVERED_DETAIL_ID) != kj::none);
}

// Fails an actor CONNECT with `gateFailure`. An output gate failure replaces the handler's, so it
// reaches the entrypoint's catch.
kj::Exception failActorConnectAtOutputGate(kj::Exception gateFailure) {
  TestFixture fixture(TestFixture::SetupParams{
    .mainModuleSource = RECORDING_ACTOR_SOURCE,
    .actorId = Worker::Actor::Id(kj::str("connect-test")),
    .actorClassName = "default"_kj,
  });
  auto gatePaf = kj::newPromiseAndFulfiller<void>();
  auto blocker = fixture.getActor().getOutputGate().lockWhile(kj::mv(gatePaf.promise), nullptr);
  auto entrypoint = fixture.makeWorkerEntrypoint();
  kj::HttpHeaderTable headerTable;
  kj::HttpHeaders headers(headerTable);
  kj::NullStream connection;
  TestConnectResponse response;
  auto connect = entrypoint->connect("example.com", headers, connection, response, {})
                     .eagerlyEvaluate(nullptr);

  fixture.pollEventLoop();
  gatePaf.fulfiller->reject(kj::mv(gateFailure));

  auto e =
      KJ_ASSERT_NONNULL(kj::runCatchingExceptions([&]() { connect.wait(fixture.getWaitScope()); }));
  KJ_EXPECT(kj::runCatchingExceptions([&]() { blocker.wait(fixture.getWaitScope()); }) != kj::none);
  return e;
}

KJ_TEST("actor connect marks a not-delivered disconnect as delivered") {
  auto gateFailure = KJ_EXCEPTION(DISCONNECTED, "output gate failed");
  jsg::markActorRequestNotDelivered(gateFailure);

  auto e = failActorConnectAtOutputGate(kj::mv(gateFailure));

  KJ_EXPECT(e.getDetail(jsg::REQUEST_NOT_DELIVERED_TO_ACTOR_DETAIL_ID) == kj::none, e);
  KJ_EXPECT(e.getDetail(jsg::REQUEST_DELIVERED_TO_ACTOR_DETAIL_ID) != kj::none, e);
}

KJ_TEST("actor connect marks retryable failures of any type as delivered") {
  auto gateFailure = KJ_EXCEPTION(FAILED, "output gate failed");
  jsg::markTransient(gateFailure);
  jsg::markActorRequestNotDelivered(gateFailure);

  auto e = failActorConnectAtOutputGate(kj::mv(gateFailure));

  KJ_EXPECT(e.getType() == kj::Exception::Type::FAILED, e);
  KJ_EXPECT(jsg::isRetryable(e), e);
  KJ_EXPECT(e.getDetail(jsg::REQUEST_NOT_DELIVERED_TO_ACTOR_DETAIL_ID) == kj::none, e);
  KJ_EXPECT(e.getDetail(jsg::REQUEST_DELIVERED_TO_ACTOR_DETAIL_ID) != kj::none, e);
}

KJ_TEST("actor connect preserves not-delivered for a predecessor rejection") {
  auto e = failActorConnectAtOutputGate(makePredecessorRejection());

  KJ_EXPECT(e.getDetail(jsg::REQUEST_NOT_DELIVERED_TO_ACTOR_DETAIL_ID) != kj::none, e);
  KJ_EXPECT(e.getDetail(jsg::REQUEST_DELIVERED_TO_ACTOR_DETAIL_ID) == kj::none, e);
  KJ_EXPECT(e.getDetail(jsg::ACTOR_PREDECESSOR_REJECTED_DETAIL_ID) != kj::none, e);
}

KJ_TEST("alarm scheduling tags failures after delivery") {
  RejectingTimerChannel timer;
  TestFixture fixture(TestFixture::SetupParams{
    .actorId = Worker::Actor::Id(kj::str("alarm-test")),
    .useRealTimers = false,
    .ioChannelFactory = kj::Function<kj::Rc<IoChannelFactory>(TimerChannel&)>(
        [&timer](TimerChannel&) -> kj::Rc<IoChannelFactory> {
    return kj::rc<TestFixture::DummyIoChannelFactory>(timer);
  }),
  });
  auto scheduledTime = kj::UNIX_EPOCH + kj::SECONDS;
  auto entrypoint = fixture.makeWorkerEntrypoint();

  auto exception = kj::runCatchingExceptions(
      [&]() { entrypoint->runAlarm(scheduledTime, 0).wait(fixture.getWaitScope()); });

  auto& e = KJ_ASSERT_NONNULL(exception);
  KJ_EXPECT(e.getDescription().contains("alarm scheduling failed"));
  KJ_EXPECT(e.getDetail(WORKER_REQUEST_DELIVERED_DETAIL_ID) != kj::none);
}

KJ_TEST("an alarm that fails to schedule drains its request") {
  RejectingTimerChannel timer;
  TestFixture fixture(TestFixture::SetupParams{
    .actorId = Worker::Actor::Id(kj::str("alarm-drain-test")),
    .useRealTimers = false,
    .ioChannelFactory = kj::Function<kj::Rc<IoChannelFactory>(TimerChannel&)>(
        [&timer](TimerChannel&) -> kj::Rc<IoChannelFactory> {
    return kj::rc<TestFixture::DummyIoChannelFactory>(timer);
  }),
  });
  auto& waitScope = fixture.getWaitScope();
  auto& actor = fixture.getActor();
  auto context = fixture.newIoContext();
  actor.setIoContext(kj::addRef(*context));

  // Queued on the idle actor, so delivering the alarm starts a run of it as a waitUntil task of the
  // alarm's request. Holding the input lock holds the run up until the alarm has failed.
  uint ran = 0;
  KJ_ASSERT(context->getCrossContextExecutor().tryExecute([&ran](jsg::Lock&) { ++ran; }));
  fixture.pollEventLoop();
  auto inputLock = actor.getInputGate().wait(nullptr).wait(waitScope);
  auto entrypoint = fixture.makeWorkerEntrypoint();
  KJ_EXPECT_THROW_MESSAGE("alarm scheduling failed",
      entrypoint->runAlarm(kj::UNIX_EPOCH + kj::SECONDS, 0).wait(waitScope));
  KJ_EXPECT(ran == 0, ran);

  // The request is still draining, so it is current when the run gets the lock.
  { auto released = kj::mv(inputLock); }
  fixture.pollEventLoop();
  KJ_EXPECT(ran == 1, ran);
  KJ_EXPECT(context->getAbortReason() == kj::none, context->getAbortReason());
}

KJ_TEST("an alarm canceled while it waits for its scheduled time drains its request") {
  TestFixture fixture({.actorId = Worker::Actor::Id(kj::str("alarm-cancel-drain-test"))});
  auto& waitScope = fixture.getWaitScope();
  auto& actor = fixture.getActor();
  auto context = fixture.newIoContext();
  actor.setIoContext(kj::addRef(*context));

  // Queued on the idle actor, so delivering the alarm starts a run of it as a waitUntil task of the
  // alarm's request. Holding the input lock holds the run up until the alarm is canceled.
  uint ran = 0;
  KJ_ASSERT(context->getCrossContextExecutor().tryExecute([&ran](jsg::Lock&) { ++ran; }));
  fixture.pollEventLoop();
  auto inputLock = actor.getInputGate().wait(nullptr).wait(waitScope);
  auto entrypoint = fixture.makeWorkerEntrypoint();
  // The fixture's timers never fire, so the alarm waits for its scheduled time until canceled.
  auto alarm = entrypoint->runAlarm(kj::UNIX_EPOCH + kj::SECONDS, 0);
  KJ_EXPECT(!alarm.poll(waitScope));
  alarm = nullptr;
  KJ_EXPECT(ran == 0, ran);

  // The request is still draining, so it is current when the run gets the lock.
  { auto released = kj::mv(inputLock); }
  fixture.pollEventLoop();
  KJ_EXPECT(ran == 1, ran);
  KJ_EXPECT(context->getAbortReason() == kj::none, context->getAbortReason());
}

// Starts a bench event on an idle actor with an action queued, holds the run up on the input gate,
// lets `cancel` drop the event's promise, and checks that the request drains: the queued action,
// which runs as a waitUntil task of the request, still runs once the gate opens.
template <typename Cancel>
void expectCanceledBenchDrains(kj::StringPtr actorId, Cancel&& cancel) {
  TestFixture fixture({.actorId = Worker::Actor::Id(kj::str(actorId))});
  auto& waitScope = fixture.getWaitScope();
  auto& actor = fixture.getActor();
  auto context = fixture.newIoContext();
  actor.setIoContext(kj::addRef(*context));

  uint ran = 0;
  KJ_ASSERT(context->getCrossContextExecutor().tryExecute([&ran](jsg::Lock&) { ++ran; }));
  fixture.pollEventLoop();
  auto inputLock = actor.getInputGate().wait(nullptr).wait(waitScope);
  auto entrypoint = fixture.makeWorkerEntrypoint();
  capnp::MallocMessageBuilder params;
  capnp::MallocMessageBuilder report;
  auto bench = entrypoint->bench(params.initRoot<bench::BenchParams>().asReader(),
      report.initRoot<bench::BenchReport::Group>());
  cancel(bench, waitScope);
  KJ_EXPECT(ran == 0, ran);

  { auto released = kj::mv(inputLock); }
  fixture.pollEventLoop();
  KJ_EXPECT(ran == 1, ran);
  KJ_EXPECT(context->getAbortReason() == kj::none, context->getAbortReason());
}

KJ_TEST("a bench event dropped before it is polled drains its request") {
  expectCanceledBenchDrains("bench-drop-drain-test"_kj,
      [](kj::Promise<void>& bench, kj::WaitScope&) { bench = nullptr; });
}

KJ_TEST("a bench event canceled while its run waits for the input gate drains its request") {
  expectCanceledBenchDrains(
      "bench-cancel-drain-test"_kj, [](kj::Promise<void>& bench, kj::WaitScope& waitScope) {
    KJ_EXPECT(!bench.poll(waitScope));
    bench = nullptr;
  });
}

// An actor whose alarm handler records that it ran.
constexpr kj::StringPtr ALARM_ACTOR_SOURCE = R"SCRIPT(
  import { DurableObject } from "cloudflare:workers";
  globalThis.events = "";
  export default class extends DurableObject {
    async alarm() {
      globalThis.events += "alarm;";
    }
  }
)SCRIPT"_kj;

// Like ALARM_ACTOR_SOURCE, but the handler then sets the actor's alarm to ALARM_TIME_3, so that
// the alarm for that time runs its handler rather than being canceled by the actor's storage.
constexpr kj::StringPtr REARMING_ALARM_ACTOR_SOURCE = R"SCRIPT(
  import { DurableObject } from "cloudflare:workers";
  globalThis.events = "";
  export default class extends DurableObject {
    async alarm() {
      globalThis.events += "alarm;";
      await this.ctx.storage.setAlarm(3000);
    }
  }
)SCRIPT"_kj;

// Delivers alarms to an actor whose alarm handler records that it ran, on a timer that only the
// test advances.
struct AlarmFixture {
  explicit AlarmFixture(kj::StringPtr actorId, kj::StringPtr source = ALARM_ACTOR_SOURCE)
      : fixture(TestFixture::SetupParams{
          .mainModuleSource = source,
          .actorId = Worker::Actor::Id(kj::str(actorId)),
          .actorClassName = "default"_kj,
          .ioChannelFactory = kj::Function<kj::Rc<IoChannelFactory>(TimerChannel&)>(
              [this](TimerChannel&) -> kj::Rc<IoChannelFactory> {
                return kj::rc<TestFixture::DummyIoChannelFactory>(timer);
              }),
        }) {}

  // The result of an alarm that `entrypoint` delivers for `scheduledTime`, which must be pending.
  struct Alarm {
    kj::Own<WorkerInterface> entrypoint;
    kj::Promise<WorkerInterface::AlarmResult> result;
  };
  Alarm runAlarm(kj::Date scheduledTime) {
    auto entrypoint = fixture.makeWorkerEntrypoint();
    auto result = entrypoint->runAlarm(scheduledTime, 0);
    return Alarm{.entrypoint = kj::mv(entrypoint), .result = kj::mv(result)};
  }

  // Holds the actor's input lock, so that an alarm that has started running waits to call its
  // handler until the lock is released.
  InputGate::Lock lockInput() {
    return fixture.getActor().getInputGate().wait(nullptr).wait(fixture.getWaitScope());
  }

  // Advances the actor's clock to `time`, which fires the alarm timers then due.
  void advanceTo(kj::Date time) {
    timer.advanceTo((time - kj::UNIX_EPOCH) / kj::MILLISECONDS);
  }

  test::TestTimerChannel timer{test::TimerClock::CLAMPED};
  TestFixture fixture;
};

constexpr kj::Date ALARM_TIME_1 = kj::UNIX_EPOCH + 1 * kj::SECONDS;
constexpr kj::Date ALARM_TIME_2 = kj::UNIX_EPOCH + 2 * kj::SECONDS;
constexpr kj::Date ALARM_TIME_3 = kj::UNIX_EPOCH + 3 * kj::SECONDS;

void expectRan(WorkerInterface::AlarmResult result) {
  KJ_EXPECT(result.outcome == EventOutcome::OK, result.outcome);
  KJ_EXPECT(!result.retry);
}

// What an alarm gets when another alarm displaced it or the alarm it waited for was canceled.
void expectCanceled(WorkerInterface::AlarmResult result) {
  KJ_EXPECT(result.outcome == EventOutcome::CANCELED, result.outcome);
  KJ_EXPECT(!result.retry);
}

KJ_TEST("an alarm for the time of a scheduled alarm waits for its result") {
  AlarmFixture test("alarm-dedup-scheduled-test");
  auto& waitScope = test.fixture.getWaitScope();

  auto first = test.runAlarm(ALARM_TIME_1);
  auto second = test.runAlarm(ALARM_TIME_1);
  KJ_EXPECT(!first.result.poll(waitScope));
  KJ_EXPECT(!second.result.poll(waitScope));
  KJ_EXPECT(test.fixture.getActor().getRunningAlarmTime() == kj::none);

  test.advanceTo(ALARM_TIME_1);
  expectRan(first.result.wait(waitScope));
  expectRan(second.result.wait(waitScope));
  KJ_EXPECT(getJsEvents(test.fixture) == "alarm;", getJsEvents(test.fixture));
}

KJ_TEST("an alarm for the time of a running alarm waits for its result") {
  AlarmFixture test("alarm-dedup-running-test");
  auto& waitScope = test.fixture.getWaitScope();

  auto inputLock = test.lockInput();
  auto first = test.runAlarm(ALARM_TIME_1);
  test.advanceTo(ALARM_TIME_1);
  KJ_EXPECT(!first.result.poll(waitScope));
  KJ_EXPECT(test.fixture.getActor().getRunningAlarmTime() == ALARM_TIME_1);

  auto second = test.runAlarm(ALARM_TIME_1);
  KJ_EXPECT(!second.result.poll(waitScope));

  { auto released = kj::mv(inputLock); }
  auto ran = first.result.wait(waitScope);
  auto waited = second.result.wait(waitScope);
  KJ_EXPECT(!ran.deduplicated);
  KJ_EXPECT(waited.deduplicated);
  expectRan(kj::mv(ran));
  expectRan(kj::mv(waited));
  KJ_EXPECT(getJsEvents(test.fixture) == "alarm;", getJsEvents(test.fixture));
}

KJ_TEST("rescheduling an alarm cancels the scheduled alarm and its waiters") {
  AlarmFixture test("alarm-dedup-reschedule-test");
  auto& waitScope = test.fixture.getWaitScope();

  auto first = test.runAlarm(ALARM_TIME_1);
  auto waiter = test.runAlarm(ALARM_TIME_1);
  KJ_EXPECT(!first.result.poll(waitScope));
  KJ_EXPECT(!waiter.result.poll(waitScope));

  auto second = test.runAlarm(ALARM_TIME_2);
  auto displaced = first.result.wait(waitScope);
  KJ_EXPECT(!displaced.deduplicated);
  expectCanceled(kj::mv(displaced));
  expectCanceled(waiter.result.wait(waitScope));
  KJ_EXPECT(!second.result.poll(waitScope));

  test.advanceTo(ALARM_TIME_2);
  expectRan(second.result.wait(waitScope));
  KJ_EXPECT(getJsEvents(test.fixture) == "alarm;", getJsEvents(test.fixture));
}

KJ_TEST("an alarm for a third time discards the alarm scheduled after the running one") {
  AlarmFixture test("alarm-dedup-third-time-test", REARMING_ALARM_ACTOR_SOURCE);
  auto& waitScope = test.fixture.getWaitScope();

  auto inputLock = test.lockInput();
  auto first = test.runAlarm(ALARM_TIME_1);
  test.advanceTo(ALARM_TIME_1);
  KJ_EXPECT(!first.result.poll(waitScope));
  KJ_EXPECT(test.fixture.getActor().getRunningAlarmTime() == ALARM_TIME_1);

  auto second = test.runAlarm(ALARM_TIME_2);
  KJ_EXPECT(!second.result.poll(waitScope));
  auto third = test.runAlarm(ALARM_TIME_3);
  expectCanceled(second.result.wait(waitScope));
  KJ_EXPECT(!third.result.poll(waitScope));

  { auto released = kj::mv(inputLock); }
  expectRan(first.result.wait(waitScope));
  KJ_EXPECT(!third.result.poll(waitScope));
  test.advanceTo(ALARM_TIME_3);
  expectRan(third.result.wait(waitScope));
  KJ_EXPECT(getJsEvents(test.fixture) == "alarm;alarm;", getJsEvents(test.fixture));
}

KJ_TEST("canceling a running alarm cancels the alarms waiting for it") {
  AlarmFixture test("alarm-dedup-cancel-runner-test");
  auto& waitScope = test.fixture.getWaitScope();

  auto inputLock = test.lockInput();
  auto first = test.runAlarm(ALARM_TIME_1);
  test.advanceTo(ALARM_TIME_1);
  KJ_EXPECT(!first.result.poll(waitScope));
  KJ_EXPECT(test.fixture.getActor().getRunningAlarmTime() == ALARM_TIME_1);

  auto waiter = test.runAlarm(ALARM_TIME_1);
  KJ_EXPECT(!waiter.result.poll(waitScope));

  first.result = nullptr;
  expectCanceled(waiter.result.wait(waitScope));

  { auto released = kj::mv(inputLock); }
  test.fixture.pollEventLoop();
  KJ_EXPECT(test.fixture.getActor().getRunningAlarmTime() == kj::none);
  KJ_EXPECT(getJsEvents(test.fixture) == "", getJsEvents(test.fixture));
}

// Like ALARM_ACTOR_SOURCE, but constructing the actor throws, so that the alarm's run fails rather
// than resolving with the handler's outcome.
constexpr kj::StringPtr THROWING_CONSTRUCTOR_ALARM_ACTOR_SOURCE = R"SCRIPT(
  import { DurableObject } from "cloudflare:workers";
  globalThis.events = "";
  export default class extends DurableObject {
    constructor(ctx, env) {
      super(ctx, env);
      throw new Error("constructor failed");
    }
    async alarm() {
      globalThis.events += "alarm;";
    }
  }
)SCRIPT"_kj;

KJ_TEST("an alarm whose run fails rejects the alarms waiting for it") {
  AlarmFixture test("alarm-run-fails-test", THROWING_CONSTRUCTOR_ALARM_ACTOR_SOURCE);
  auto& waitScope = test.fixture.getWaitScope();

  auto first = test.runAlarm(ALARM_TIME_1);
  auto waiter = test.runAlarm(ALARM_TIME_1);
  test.advanceTo(ALARM_TIME_1);

  auto e = KJ_ASSERT_NONNULL(kj::runCatchingExceptions([&]() { first.result.wait(waitScope); }));
  KJ_EXPECT(e.getDescription().contains("constructor failed"), e);
  KJ_EXPECT(e.getDetail(WORKER_REQUEST_DELIVERED_DETAIL_ID) != kj::none, e);

  // The waiter gets the exception the alarm rejected it with, which was marked first.
  auto waited =
      KJ_ASSERT_NONNULL(kj::runCatchingExceptions([&]() { waiter.result.wait(waitScope); }));
  KJ_EXPECT(waited.getDescription().contains("constructor failed"), waited);
  KJ_EXPECT(waited.getDetail(WORKER_REQUEST_DELIVERED_DETAIL_ID) != kj::none, waited);
  KJ_EXPECT(getJsEvents(test.fixture) == "", getJsEvents(test.fixture));
}

// Queues an action on the idle actor of `test`, so that delivering the next alarm starts a run of
// it as a waitUntil task of the alarm's request, and holds the actor's input lock, so that the run
// waits until the returned lock is released. The run then counts in `ran` only if the request was
// drained, since destroying it undrained cancels the run, unless another request of the actor is
// alive or draining then, which keeps the run going: an alarm that another displaces can't be
// checked this way.
InputGate::Lock queueActionAndLockInput(AlarmFixture& test, uint& ran) {
  auto& actor = test.fixture.getActor();
  auto context = test.fixture.newIoContext();
  actor.setIoContext(kj::addRef(*context));
  KJ_ASSERT(context->getCrossContextExecutor().tryExecute([&ran](jsg::Lock&) { ++ran; }));
  test.fixture.pollEventLoop();
  return test.lockInput();
}

KJ_TEST("canceling a running alarm drains its request") {
  AlarmFixture test("alarm-cancel-running-drain-test");
  auto& waitScope = test.fixture.getWaitScope();
  uint ran = 0;
  auto inputLock = queueActionAndLockInput(test, ran);

  auto first = test.runAlarm(ALARM_TIME_1);
  test.advanceTo(ALARM_TIME_1);
  KJ_EXPECT(!first.result.poll(waitScope));
  KJ_EXPECT(test.fixture.getActor().getRunningAlarmTime() == ALARM_TIME_1);

  first.result = nullptr;
  KJ_EXPECT(ran == 0, ran);

  { auto released = kj::mv(inputLock); }
  test.fixture.pollEventLoop();
  KJ_EXPECT(ran == 1, ran);
  KJ_EXPECT(getJsEvents(test.fixture) == "", getJsEvents(test.fixture));
}

KJ_TEST("custom events tag failures after delivery") {
  TestFixture fixture;
  auto entrypoint = fixture.makeWorkerEntrypoint();

  auto exception = kj::runCatchingExceptions([&]() {
    entrypoint->customEvent(kj::heap<FailingCustomEvent>()).wait(fixture.getWaitScope());
  });

  auto& e = KJ_ASSERT_NONNULL(exception);
  KJ_EXPECT(e.getDescription().contains("custom event failed"));
  KJ_EXPECT(e.getDetail(WORKER_REQUEST_DELIVERED_DETAIL_ID) != kj::none);
}

KJ_TEST("synthetic response failures stay tagged after delivery") {
  static constexpr auto source = R"(
    export default {
      fetch() { throw new Error("handler failed"); }
    };
  )"_kj;

  TestFixture fixture(TestFixture::SetupParams{.mainModuleSource = source});
  auto entrypoint = fixture.makeWorkerEntrypoint();
  kj::HttpHeaderTable headerTable;
  kj::HttpHeaders headers(headerTable);
  kj::NullStream requestBody;
  ThrowingResponse response;

  auto exception = kj::runCatchingExceptions([&]() {
    entrypoint->request(kj::HttpMethod::GET, "https://example.com", headers, requestBody, response)
        .wait(fixture.getWaitScope());
  });

  auto& e = KJ_ASSERT_NONNULL(exception);
  KJ_EXPECT(e.getDescription().contains("response send failed"));
  KJ_EXPECT(e.getDetail(WORKER_REQUEST_DELIVERED_DETAIL_ID) != kj::none);
}

KJ_TEST("local WebSocket clean close is reported as a stream disconnect") {
  auto pipe = kj::newTwoWayPipe();
  LocalWebSocketRequest test(
      kj::newWebSocket(kj::mv(pipe.ends[0]), kj::none), WorkerClose::ON_ACCEPT);
  auto peer = kj::newWebSocket(kj::mv(pipe.ends[1]), kj::none);
  KJ_ASSERT(test.response.statusCode == 101);

  // The Worker closes first and the peer replies. The session still ends with a disconnect, when
  // the Worker releases its end, as for a hibernatable WebSocket.
  auto message = peer->receive().wait(test.fixture.getWaitScope());
  KJ_ASSERT(message.is<kj::WebSocket::Close>());
  peer->close(1000, "done").wait(test.fixture.getWaitScope());
  test.finish();

  KJ_EXPECT(getJsEvents(test.fixture) == "close:1000:true;");
  KJ_EXPECT(test.outcome() == EventOutcome::RESPONSE_STREAM_DISCONNECTED);
}

KJ_TEST("hibernatable WebSocket clean close is reported as a stream disconnect") {
  // Only the upgrade request is recorded. RecordingObserver cannot wrap the custom events that
  // deliver hibernation events, and they are separate invocations with their own outcomes.
  auto observer = kj::rc<RecordingObserver>();
  bool recordRequests = true;
  auto loopback = kj::refcounted<FixtureLoopback>();
  TestFixture fixture(TestFixture::SetupParams{
    .mainModuleSource = HIBERNATABLE_WEB_SOCKET_SOURCE,
    .actorId = Worker::Actor::Id(kj::str("hibernatable-web-socket-test")),
    .actorClassName = "default"_kj,
    .useRealTimers = false,
    .actorLoopback = kj::addRef(*loopback),
    .requestObserverFactory =
        kj::Function<kj::Own<RequestObserver>()>([&]() -> kj::Own<RequestObserver> {
    if (recordRequests) {
      return observer.addRef().toOwn();
    }
    return kj::refcounted<RequestObserver>();
  }),
  });
  loopback->fixture = fixture;
  auto& actor = fixture.getActor();
  actor.setHibernationManager(kj::rc<HibernationManagerImpl>(actor.getLoopback(), /*eventType=*/0));

  auto entrypoint = fixture.makeWorkerEntrypoint();
  recordRequests = false;
  kj::HttpHeaderTable headerTable;
  kj::HttpHeaders headers(headerTable);
  headers.setPtr(kj::HttpHeaderId::UPGRADE, "websocket");
  kj::NullStream requestBody;
  auto pipe = kj::newTwoWayPipe();
  TestResponse response(kj::newWebSocket(kj::mv(pipe.ends[0]), kj::none));
  auto request =
      entrypoint->request(
                    kj::HttpMethod::GET, "https://example.com", headers, requestBody, response)
          .eagerlyEvaluate(nullptr);
  auto peer = kj::newWebSocket(kj::mv(pipe.ends[1]), kj::none);
  fixture.pollEventLoop();
  KJ_ASSERT(response.statusCode == 101);

  // The peer closes and the Durable Object echoes the Close from its webSocketClose() handler.
  peer->close(1000, "done").wait(fixture.getWaitScope());
  auto message = peer->receive().wait(fixture.getWaitScope());
  KJ_ASSERT(message.is<kj::WebSocket::Close>());

  // A Durable Object returns the failure to its caller.
  auto exception = kj::runCatchingExceptions([&]() { request.wait(fixture.getWaitScope()); });
  KJ_EXPECT(KJ_ASSERT_NONNULL(exception).getType() == kj::Exception::Type::DISCONNECTED);
  fixture.pollEventLoop();
  KJ_EXPECT(getJsEvents(fixture) == "close:1000:true;");
  KJ_EXPECT(
      observer->outcome.orDefault(EventOutcome::OK) == EventOutcome::RESPONSE_STREAM_DISCONNECTED);
}

// Like HIBERNATABLE_WEB_SOCKET_SOURCE, but fetch() also creates a promise for another context to
// settle with settle(). Its reaction uses the actor's storage, which needs a current request.
// webSocketMessage() records the message and replies "ack".
constexpr kj::StringPtr PROMISE_WEB_SOCKET_SOURCE = R"SCRIPT(
  import { DurableObject } from "cloudflare:workers";
  globalThis.events = "";
  export default class extends DurableObject {
    fetch() {
      const [client, server] = Object.values(new WebSocketPair());
      this.ctx.acceptWebSocket(server);
      const { promise, resolve } = Promise.withResolvers();
      globalThis.settle = resolve;
      promise.then(async (value) => {
        globalThis.events += "reaction;";
        await this.ctx.storage.put("key", value);
        globalThis.events += `stored:${await this.ctx.storage.get("key")};`;
      });
      return new Response(null, { status: 101, webSocket: client });
    }
    webSocketMessage(ws, message) {
      globalThis.events += `message:${message};`;
      ws.send("ack");
    }
    webSocketClose(ws, code, reason) {
      ws.close(code, reason);
    }
  }
)SCRIPT"_kj;

KJ_TEST("a promise settled from another context while an actor idles with a hibernatable "
        "WebSocket settles in its next WebSocket event") {
  capnp::MallocMessageBuilder flagsMessage;
  auto flags = flagsMessage.initRoot<CompatibilityFlags>();
  flags.setHandleCrossRequestPromiseResolution(true);
  auto loopback = kj::refcounted<FixtureLoopback>();
  TestFixture fixture(TestFixture::SetupParams{
    .featureFlags = flags.asReader(),
    .mainModuleSource = PROMISE_WEB_SOCKET_SOURCE,
    .actorId = Worker::Actor::Id(kj::str("idle-web-socket-promise-test")),
    .actorClassName = "default"_kj,
    .useRealTimers = false,
    .actorLoopback = kj::addRef(*loopback),
  });
  loopback->fixture = fixture;
  auto& waitScope = fixture.getWaitScope();
  auto& actor = fixture.getActor();
  actor.setHibernationManager(kj::rc<HibernationManagerImpl>(actor.getLoopback(), /*eventType=*/0));

  auto entrypoint = fixture.makeWorkerEntrypoint();
  kj::HttpHeaderTable headerTable;
  kj::HttpHeaders headers(headerTable);
  headers.setPtr(kj::HttpHeaderId::UPGRADE, "websocket");
  kj::NullStream requestBody;
  auto pipe = kj::newTwoWayPipe();
  TestResponse response(kj::newWebSocket(kj::mv(pipe.ends[0]), kj::none));
  auto request =
      entrypoint->request(
                    kj::HttpMethod::GET, "https://example.com", headers, requestBody, response)
          .eagerlyEvaluate(nullptr);
  auto peer = kj::newWebSocket(kj::mv(pipe.ends[1]), kj::none);
  fixture.pollEventLoop();
  KJ_ASSERT(response.statusCode == 101);
  auto& context = KJ_ASSERT_NONNULL(actor.getIoContext());
  KJ_ASSERT(!context.hasCurrentIncomingRequest());

  // A stateless request settles the promise, queueing its reaction on the idle actor.
  auto statelessContext = fixture.newStatelessIoContext();
  auto settler = fixture.newIncomingRequest(*statelessContext);
  fixture.enterContext(*settler, [](TestFixture::Environment& env) {
    auto settle =
        KJ_ASSERT_NONNULL(env.js.global().get(env.js, "settle"_kj).tryCast<jsg::JsFunction>());
    settle.call(env.js, env.js.undefined(), env.js.str("value"_kj));
  });
  fixture.drainAndDestroy(kj::mv(settler));
  fixture.pollEventLoop();
  KJ_EXPECT(getJsEvents(fixture) == "", getJsEvents(fixture));
  KJ_EXPECT(context.getAbortReason() == kj::none, context.getAbortReason());

  // The next WebSocket event runs the reaction before its handler.
  peer->send("hi"_kj).wait(waitScope);
  auto reply = peer->receive().wait(waitScope);
  KJ_EXPECT(reply.is<kj::String>() && reply.get<kj::String>() == "ack");
  fixture.pollEventLoop();
  KJ_EXPECT(getJsEvents(fixture) == "reaction;stored:value;message:hi;", getJsEvents(fixture));
  KJ_EXPECT(context.getAbortReason() == kj::none, context.getAbortReason());

  // Closing the WebSocket ends the upgrade request. Its outcome is tested above.
  peer->close(1000, "done").wait(waitScope);
  auto close = peer->receive().wait(waitScope);
  KJ_ASSERT(close.is<kj::WebSocket::Close>());
  KJ_IF_SOME(e, kj::runCatchingExceptions([&]() { request.wait(waitScope); })) {
    KJ_EXPECT(e.getType() == kj::Exception::Type::DISCONNECTED, e);
  }
}

KJ_TEST("local WebSocket disconnect is not a script exception") {
  auto pipe = kj::newTwoWayPipe();
  LocalWebSocketRequest test(kj::newWebSocket(kj::mv(pipe.ends[0]), kj::none));
  auto peer = kj::mv(pipe.ends[1]);
  KJ_ASSERT(test.response.statusCode == 101);
  KJ_EXPECT(!test.request.poll(test.fixture.getWaitScope()));

  // Drop the transport without a WebSocket Close frame, while keeping the request alive.
  peer = nullptr;
  test.finish();

  KJ_EXPECT(getJsEvents(test.fixture) == "close:1006:false;");
  KJ_EXPECT(test.outcome() == EventOutcome::RESPONSE_STREAM_DISCONNECTED);
}

KJ_TEST("local WebSocket listener exception is a script exception") {
  auto pipe = kj::newTwoWayPipe();
  LocalWebSocketRequest test(kj::newWebSocket(kj::mv(pipe.ends[0]), kj::none));
  auto peer = kj::newWebSocket(kj::mv(pipe.ends[1]), kj::none);
  KJ_ASSERT(test.response.statusCode == 101);
  KJ_ASSERT(!test.request.poll(test.fixture.getWaitScope()));

  // The listener's exception errors the Worker's WebSocket, which then releases its end of the
  // session. The coupled transport sees that as a disconnect, but the session failed in the Worker.
  peer->send("throw"_kj).wait(test.fixture.getWaitScope());
  test.finish();

  KJ_EXPECT(getJsEvents(test.fixture) == "error;");
  KJ_EXPECT(test.outcome() == EventOutcome::EXCEPTION);
}

KJ_TEST("local WebSocket retryable listener exception is a script exception") {
  auto pipe = kj::newTwoWayPipe();
  LocalWebSocketRequest test(kj::newWebSocket(kj::mv(pipe.ends[0]), kj::none));
  auto peer = kj::newWebSocket(kj::mv(pipe.ends[1]), kj::none);
  KJ_ASSERT(test.response.statusCode == 101);
  KJ_ASSERT(!test.request.poll(test.fixture.getWaitScope()));

  // The retryable exception reaches the read loop as DISCONNECTED, so JavaScript sees a 1006 close
  // even though the peer is still connected. The close listener then closes the Worker's end, which
  // the coupled transport again sees as a disconnect.
  auto peerReceive = peer->receive().eagerlyEvaluate(nullptr);
  peer->send("throw-retryable"_kj).wait(test.fixture.getWaitScope());
  test.finish();

  KJ_EXPECT(getJsEvents(test.fixture) == "close:1006:false;");
  KJ_EXPECT(test.outcome() == EventOutcome::EXCEPTION);
}

KJ_TEST("local WebSocket disconnect waits for pending output locks") {
  auto pipe = kj::newTwoWayPipe();
  LocalWebSocketRequest test(
      kj::newWebSocket(kj::mv(pipe.ends[0]), kj::none), WorkerClose::NONE, WorkerHost::ACTOR);
  auto peer = kj::mv(pipe.ends[1]);
  KJ_ASSERT(test.response.statusCode == 101);

  auto lock = kj::newPromiseAndFulfiller<void>();
  auto blocker = test.fixture.getActor().getOutputGate().lockWhile(kj::mv(lock.promise), nullptr);
  peer = nullptr;
  test.fixture.pollEventLoop();
  KJ_EXPECT(!test.request.poll(test.fixture.getWaitScope()));

  lock.fulfiller->fulfill();
  // A Durable Object returns the failure to its caller.
  auto exception =
      kj::runCatchingExceptions([&]() { test.request.wait(test.fixture.getWaitScope()); });
  KJ_EXPECT(KJ_ASSERT_NONNULL(exception).getType() == kj::Exception::Type::DISCONNECTED);
  KJ_EXPECT(test.outcome() == EventOutcome::RESPONSE_STREAM_DISCONNECTED);
  blocker.wait(test.fixture.getWaitScope());
}

KJ_TEST("output gate failure replaces a local WebSocket disconnect") {
  auto pipe = kj::newTwoWayPipe();
  LocalWebSocketRequest test(
      kj::newWebSocket(kj::mv(pipe.ends[0]), kj::none), WorkerClose::NONE, WorkerHost::ACTOR);
  auto peer = kj::mv(pipe.ends[1]);
  KJ_ASSERT(test.response.statusCode == 101);

  // Storage work started after the 101 holds an output lock when the peer disconnects.
  auto lock = kj::newPromiseAndFulfiller<void>();
  auto blocker = test.fixture.getActor().getOutputGate().lockWhile(kj::mv(lock.promise), nullptr);
  peer = nullptr;
  test.fixture.pollEventLoop();
  KJ_ASSERT(!test.request.poll(test.fixture.getWaitScope()));

  // The gate failure ends the request in place of the disconnect, so the request handler logs it.
  KJ_EXPECT_LOG(ERROR, "output gate failed");
  lock.fulfiller->reject(KJ_EXCEPTION(OVERLOADED, "output gate failed"));
  auto exception =
      kj::runCatchingExceptions([&]() { test.request.wait(test.fixture.getWaitScope()); });
  KJ_EXPECT(KJ_ASSERT_NONNULL(exception).getType() == kj::Exception::Type::OVERLOADED);
  KJ_EXPECT(test.outcome() == EventOutcome::INTERNAL_ERROR);
  KJ_EXPECT_THROW_MESSAGE("output gate failed", blocker.wait(test.fixture.getWaitScope()));
}

KJ_TEST("local WebSocket protocol error is reported as an exception") {
  auto pipe = kj::newTwoWayPipe();
  LocalWebSocketRequest test(kj::newWebSocket(kj::mv(pipe.ends[0]), kj::none));
  auto peer = kj::mv(pipe.ends[1]);
  KJ_ASSERT(test.response.statusCode == 101);
  KJ_EXPECT(!test.request.poll(test.fixture.getWaitScope()));

  // Consume the server's Close reply so that its write can complete.
  auto peerOutput = peer->readAllBytes().eagerlyEvaluate(nullptr);

  // The internal error is logged once when converted for the JavaScript error event, and once as
  // the request handler's uncaught exception.
  KJ_EXPECT_LOG(ERROR, "WebSocket protocol error");
  KJ_EXPECT_LOG(ERROR, "WebSocket protocol error");

  // A masked, empty text frame with the reserved RSV2 bit set violates the protocol.
  static constexpr kj::byte invalidFrame[] = {0xa1, 0x80, 0, 0, 0, 0};
  peer->write(kj::arrayPtr(invalidFrame)).wait(test.fixture.getWaitScope());
  test.finish();

  KJ_EXPECT(getJsEvents(test.fixture) == "error;");
  KJ_EXPECT(test.outcome() == EventOutcome::EXCEPTION);
}

KJ_TEST("local WebSocket protocol error is followed by a close event under "
        "web_socket_close_after_error") {
  capnp::MallocMessageBuilder flagsMessage;
  auto flags = flagsMessage.initRoot<CompatibilityFlags>();
  flags.setWebSocketCloseAfterError(true);
  auto pipe = kj::newTwoWayPipe();
  LocalWebSocketRequest test(kj::newWebSocket(kj::mv(pipe.ends[0]), kj::none), WorkerClose::NONE,
      WorkerHost::STATELESS, flags.asReader());
  auto peer = kj::mv(pipe.ends[1]);
  KJ_ASSERT(test.response.statusCode == 101);
  KJ_EXPECT(!test.request.poll(test.fixture.getWaitScope()));

  auto peerOutput = peer->readAllBytes().eagerlyEvaluate(nullptr);
  KJ_EXPECT_LOG(ERROR, "WebSocket protocol error");
  KJ_EXPECT_LOG(ERROR, "WebSocket protocol error");

  // No Close frame was received, so the close that follows the error carries 1006.
  static constexpr kj::byte invalidFrame[] = {0xa1, 0x80, 0, 0, 0, 0};
  peer->write(kj::arrayPtr(invalidFrame)).wait(test.fixture.getWaitScope());
  test.finish();

  KJ_EXPECT(getJsEvents(test.fixture) == "error;close:1006:false;", getJsEvents(test.fixture));
  KJ_EXPECT(test.outcome() == EventOutcome::EXCEPTION);
}

KJ_TEST("local WebSocket listener exception is followed by a close event under "
        "web_socket_close_after_error") {
  capnp::MallocMessageBuilder flagsMessage;
  auto flags = flagsMessage.initRoot<CompatibilityFlags>();
  flags.setWebSocketCloseAfterError(true);
  auto pipe = kj::newTwoWayPipe();
  LocalWebSocketRequest test(kj::newWebSocket(kj::mv(pipe.ends[0]), kj::none), WorkerClose::NONE,
      WorkerHost::STATELESS, flags.asReader());
  auto peer = kj::newWebSocket(kj::mv(pipe.ends[1]), kj::none);
  KJ_ASSERT(test.response.statusCode == 101);
  KJ_ASSERT(!test.request.poll(test.fixture.getWaitScope()));

  // A message listener that throws fails the WebSocket the same way, so the close follows here too.
  peer->send("throw"_kj).wait(test.fixture.getWaitScope());
  test.finish();

  KJ_EXPECT(getJsEvents(test.fixture) == "error;close:1006:false;", getJsEvents(test.fixture));
  KJ_EXPECT(test.outcome() == EventOutcome::EXCEPTION);
}

KJ_TEST("local WebSocket transport failure ends the request without waiting for the peer") {
  bool transportDestroyed = false;
  auto transportOwn = kj::heap<ControlledWebSocket>(transportDestroyed);
  auto& transport = *transportOwn;
  LocalWebSocketRequest test(kj::mv(transportOwn), WorkerClose::ON_ACCEPT);
  KJ_ASSERT(test.response.statusCode == 101);

  // The Worker's Close reaches the transport, which fails to send it while the incoming pump is
  // still waiting for a message. The failure alone ends the session and releases the transport.
  KJ_EXPECT_LOG(ERROR, "transport close failed");
  KJ_EXPECT_LOG(ERROR, "transport close failed");
  transport.closeResult.reject(KJ_EXCEPTION(FAILED, "transport close failed"));
  test.fixture.pollEventLoop();
  KJ_ASSERT(test.request.poll(test.fixture.getWaitScope()));
  KJ_EXPECT(transportDestroyed);
  test.finish();

  KJ_EXPECT(test.outcome() == EventOutcome::EXCEPTION);
}

// When the peer transport is dropped relative to the abort. Both happen before the event loop
// runs again.
enum class PeerDrop { BEFORE_ABORT, AFTER_ABORT };

// Aborts the IoContext of a live coupled request and returns the request's outcome.
EventOutcome abortCoupledRequest(kj::Exception reason, PeerDrop peerDrop) {
  auto pipe = kj::newTwoWayPipe();
  LocalWebSocketRequest test(kj::newWebSocket(kj::mv(pipe.ends[0]), kj::none));
  auto peer = kj::mv(pipe.ends[1]);
  KJ_ASSERT(test.response.statusCode == 101);
  KJ_ASSERT(!test.request.poll(test.fixture.getWaitScope()));

  auto& context = KJ_ASSERT_NONNULL(test.observer->coupledContext);
  if (peerDrop == PeerDrop::BEFORE_ABORT) {
    peer = nullptr;
  }
  context.abort(kj::mv(reason));
  peer = nullptr;
  test.finish();
  return test.outcome();
}

kj::Exception cpuLimitException() {
  auto exception = KJ_EXCEPTION(OVERLOADED, "worker_do_not_log; script exceeded its CPU limit");
  exception.setDetail(CPU_LIMIT_DETAIL_ID, kj::heapArray<kj::byte>(0));
  return exception;
}

KJ_TEST("aborting a coupled local WebSocket request reports the abort") {
  KJ_EXPECT(abortCoupledRequest(KJ_EXCEPTION(DISCONNECTED, "test abort"), PeerDrop::AFTER_ABORT) ==
      EventOutcome::EXCEPTION);
  KJ_EXPECT(abortCoupledRequest(cpuLimitException(), PeerDrop::AFTER_ABORT) ==
      EventOutcome::EXCEEDED_CPU);
}

KJ_TEST("an abort pending with a peer disconnect reports the abort") {
  KJ_EXPECT(abortCoupledRequest(KJ_EXCEPTION(DISCONNECTED, "test abort"), PeerDrop::BEFORE_ABORT) ==
      EventOutcome::EXCEPTION);
  KJ_EXPECT(abortCoupledRequest(cpuLimitException(), PeerDrop::BEFORE_ABORT) ==
      EventOutcome::EXCEEDED_CPU);
}

// When an actor's output lock is released relative to an abort of its coupled request, which is
// waiting for that lock after a peer disconnect. Both happen before the event loop runs again.
enum class LockRelease { BEFORE_ABORT, AFTER_ABORT };

// Aborts a coupled Durable Object request while its disconnect waits for an output lock, and
// returns the request's outcome.
EventOutcome abortWhileAwaitingOutputLock(kj::Exception reason, LockRelease lockRelease) {
  auto pipe = kj::newTwoWayPipe();
  LocalWebSocketRequest test(
      kj::newWebSocket(kj::mv(pipe.ends[0]), kj::none), WorkerClose::NONE, WorkerHost::ACTOR);
  auto peer = kj::mv(pipe.ends[1]);
  KJ_ASSERT(test.response.statusCode == 101);

  auto lock = kj::newPromiseAndFulfiller<void>();
  auto blocker = test.fixture.getActor().getOutputGate().lockWhile(kj::mv(lock.promise), nullptr);
  peer = nullptr;
  test.fixture.pollEventLoop();
  KJ_ASSERT(!test.request.poll(test.fixture.getWaitScope()));

  auto& context = KJ_ASSERT_NONNULL(test.observer->coupledContext);
  if (lockRelease == LockRelease::BEFORE_ABORT) {
    lock.fulfiller->fulfill();
    context.abort(kj::mv(reason));
  } else {
    context.abort(kj::mv(reason));
    lock.fulfiller->fulfill();
  }

  // A Durable Object returns the failure to its caller.
  KJ_EXPECT(kj::runCatchingExceptions([&]() { test.request.wait(test.fixture.getWaitScope()); }) !=
      kj::none);
  blocker.wait(test.fixture.getWaitScope());
  return test.outcome();
}

KJ_TEST("an abort while a coupled local WebSocket waits for output locks reports the abort") {
  for (auto lockRelease: {LockRelease::BEFORE_ABORT, LockRelease::AFTER_ABORT}) {
    KJ_EXPECT(abortWhileAwaitingOutputLock(KJ_EXCEPTION(DISCONNECTED, "test abort"), lockRelease) ==
        EventOutcome::EXCEPTION);
    KJ_EXPECT(abortWhileAwaitingOutputLock(cpuLimitException(), lockRelease) ==
        EventOutcome::EXCEEDED_CPU);
  }
}

// Accepts a WebSocket from a regular Worker behind a real kj::HttpServer, then kills the isolate
// as a CPU-limit kill lands right after the response was sent. The handler returns a WebSocket
// response while a user microtask that spins is queued behind the continuation that sends the
// response. Once that microtask starts spinning, another thread terminates execution, as the CPU
// limiter does, and V8 discards the rest of the microtask queue.
//
// The script checks whether the WebSocket was accepted in a chain of microtasks, one at a time,
// and spins on the first check after acceptance. A check is always queued ahead of whatever the
// send queues, so the kill lands before any later microtask, such as one that would hand the
// response to KJ, regardless of how many microtasks the runtime takes to send it.
struct CpuLimitKillAfterWebSocketAccept {
  // Spins even if the WebSocket is never accepted, so that the test fails instead of hanging.
  static constexpr auto source = R"(
    globalThis.accepted = false;
    export default {
      async fetch(request, env, ctx) {
        const [client, server] = Object.values(new WebSocketPair());
        server.accept();
        let checks = 0;
        const spinOnceAccepted = () => {
          if (globalThis.accepted || ++checks > 100) {
            signalSpinning();
            for (;;) {}
          } else {
            queueMicrotask(spinOnceAccepted);
          }
        };
        queueMicrotask(spinOnceAccepted);
        return new Response(null, {status: 101, webSocket: client});
      }
    };
  )"_kj;

  // Declared before `fixture`, whose isolate holds a callback that refers to it.
  std::atomic<bool> spinning{false};
  TestFixture fixture{TestFixture::SetupParams{.mainModuleSource = source}};
  HttpServerHarness harness{fixture};
  EntrypointHttpService& service = harness.service;

  // Sends the upgrade request and returns once execution has been terminated. Returns the
  // IoContext that accepted the WebSocket; the IoContext has not been aborted yet.
  IoContext& acceptThenKill() {
    v8::Isolate* isolate;
    fixture.runInIoContext([&](const TestFixture::Environment& environment) {
      isolate = environment.isolate;
      auto& js = environment.js;
      // Once the microtask signals, it is about to spin.
      jsg::JsObject(js.v8Context()->Global())
          .set(js, "signalSpinning"_kj,
              jsg::JsValue(js.wrapSimpleFunction(
                  js.v8Context(), [this](jsg::Lock&, const v8::FunctionCallbackInfo<v8::Value>&) {
        spinning.store(true, std::memory_order_release);
      })));
    });

    {
      kj::Thread killer([isolate, this]() {
        // The deadline only keeps the test from hanging if the microtask never runs.
        auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        while (!spinning.load(std::memory_order_acquire) &&
            std::chrono::steady_clock::now() < deadline) {
          std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        isolate->TerminateExecution();
      });
      harness.sendUpgrade(fixture.getWaitScope());
      fixture.pollEventLoop();
    }

    KJ_ASSERT(service.accepted.load());
    KJ_EXPECT(!service.webSocketDestroyed);
    return KJ_ASSERT_NONNULL(KJ_ASSERT_NONNULL(service.acceptingContext)->tryGet());
  }
};

KJ_TEST("WebSocket accepted before a CPU-limit kill is destroyed before the request completes") {
  // The IoContext is aborted after the kill, as it is when a limit is exceeded. kj::HttpServer
  // aborts the process if the accepted WebSocket is still alive when the request handler
  // completes, so the WebSocket must be owned by the request's promise chain rather than by the
  // IoContext, whose teardown runs later.
  CpuLimitKillAfterWebSocketAccept test;
  auto& context = test.acceptThenKill();

  KJ_EXPECT_LOG(ERROR, "execution limit exceeded");
  KJ_EXPECT_LOG(ERROR, "execution limit exceeded");
  KJ_EXPECT_LOG(ERROR, "execution limit exceeded");
  context.abort(KJ_EXCEPTION(OVERLOADED, "execution limit exceeded"));
  test.harness.listenTask.wait(test.fixture.getWaitScope());
  KJ_EXPECT(test.service.webSocketDestroyed);
}

KJ_TEST("WebSocket accepted before a CPU-limit kill is destroyed when the client disconnects") {
  // The client disconnects before the IoContext is aborted. kj::HttpServer then cancels the
  // request handler and destroys the connection without checking that the WebSocket is gone.
  // The accepted WebSocket refers to that connection, so it must be destroyed by the
  // cancellation, not later when the IoContext, kept alive while it drains, is torn down.
  CpuLimitKillAfterWebSocketAccept test;
  auto& context = test.acceptThenKill();

  test.harness.pipe.ends[1] = nullptr;
  test.harness.listenTask.wait(test.fixture.getWaitScope());
  KJ_EXPECT(test.service.webSocketDestroyed);

  KJ_EXPECT_LOG(ERROR, "execution limit exceeded");
  context.abort(KJ_EXCEPTION(OVERLOADED, "execution limit exceeded"));
  test.fixture.pollEventLoop();
}

KJ_TEST("output gate failure replaces an earlier handler failure") {
  static constexpr auto source = R"(
    export default {
      fetch() { throw new Error("handler failed"); }
    };
  )"_kj;

  auto observer = kj::refcounted<RecordingObserver>();
  TestFixture fixture(TestFixture::SetupParams{
    .mainModuleSource = source,
    .actorId = Worker::Actor::Id(kj::str("output-gate-test")),
    .useRealTimers = false,
    .requestObserverFactory = kj::Function<kj::Own<RequestObserver>()>(
        [&observer]() -> kj::Own<RequestObserver> { return kj::addRef(*observer); }),
  });

  auto gatePaf = kj::newPromiseAndFulfiller<void>();
  auto blocker = fixture.getActor().getOutputGate().lockWhile(kj::mv(gatePaf.promise), nullptr);
  auto entrypoint = fixture.makeWorkerEntrypoint();
  kj::HttpHeaderTable headerTable;
  kj::HttpHeaders headers(headerTable);
  kj::NullStream requestBody;
  TestResponse response;
  auto request =
      entrypoint->request(
                    kj::HttpMethod::GET, "https://example.com", headers, requestBody, response)
          .eagerlyEvaluate(nullptr);

  fixture.pollEventLoop();
  gatePaf.fulfiller->reject(KJ_EXCEPTION(OVERLOADED, "output gate failed"));

  auto exception = kj::runCatchingExceptions([&]() { request.wait(fixture.getWaitScope()); });

  auto& e = KJ_ASSERT_NONNULL(exception);
  KJ_EXPECT(e.getType() == kj::Exception::Type::OVERLOADED);
  KJ_EXPECT(e.getDetail(WORKER_REQUEST_DELIVERED_DETAIL_ID) != kj::none);
  KJ_EXPECT(KJ_ASSERT_NONNULL(observer->outcome) == EventOutcome::INTERNAL_ERROR);
  KJ_EXPECT(observer->failureCount == 1);

  KJ_EXPECT_THROW_MESSAGE("output gate failed", blocker.wait(fixture.getWaitScope()));
}

KJ_TEST("abandonAlarm waits for the actor input gate") {
  TestFixture fixture({.actorId = Worker::Actor::Id(kj::str("abandon-alarm-gate-test"))});
  auto& waitScope = fixture.getWaitScope();
  auto& actor = fixture.getActor();
  auto& persistent = KJ_ASSERT_NONNULL(actor.getPersistent());

  const auto scheduledTime = kj::UNIX_EPOCH + 10 * kj::SECONDS;
  persistent.setAlarm(scheduledTime, {}, nullptr);
  KJ_IF_SOME(flush, persistent.onNoPendingFlush(nullptr)) {
    flush.wait(waitScope);
  }

  auto inputLock = actor.getInputGate().wait(nullptr).wait(waitScope);
  auto entrypoint = fixture.makeWorkerEntrypoint();
  auto abandon = entrypoint->abandonAlarm(scheduledTime);
  KJ_EXPECT(!abandon.poll(waitScope));

  // While the input gate is held, abandonAlarm() must not touch storage yet.
  auto beforeRelease = persistent.getAlarm({});
  KJ_ASSERT(beforeRelease.is<kj::Maybe<kj::Date>>());
  KJ_EXPECT(beforeRelease.get<kj::Maybe<kj::Date>>() == scheduledTime);

  // Releasing the input gate lets abandonAlarm() run and clear the cached alarm.
  { auto released = kj::mv(inputLock); }
  KJ_EXPECT(abandon.wait(waitScope) == kj::none);
}

KJ_TEST("abandonAlarm is canceled when the actor is aborted") {
  TestFixture fixture({.actorId = Worker::Actor::Id(kj::str("abandon-alarm-abort-test"))});
  auto& waitScope = fixture.getWaitScope();
  auto& actor = fixture.getActor();

  auto inputLock = actor.getInputGate().wait(nullptr).wait(waitScope);
  auto entrypoint = fixture.makeWorkerEntrypoint();
  auto abandon = entrypoint->abandonAlarm(kj::UNIX_EPOCH + 10 * kj::SECONDS);
  KJ_EXPECT(!abandon.poll(waitScope));

  actor.abort(KJ_EXCEPTION(DISCONNECTED, "actor evicted"));
  KJ_EXPECT_THROW_MESSAGE("actor evicted", abandon.wait(waitScope));
  { auto released = kj::mv(inputLock); }
}

KJ_TEST("abandonAlarm rejects when the actor input gate is broken") {
  TestFixture fixture({.actorId = Worker::Actor::Id(kj::str("abandon-alarm-broken-gate-test"))});
  auto& waitScope = fixture.getWaitScope();
  auto& actor = fixture.getActor();

  kj::Maybe<kj::Own<InputGate::CriticalSection>> cs;
  {
    auto inputLock = actor.getInputGate().wait(nullptr).wait(waitScope);
    cs = inputLock.startCriticalSection();
  }
  {
    auto& section = KJ_ASSERT_NONNULL(cs);
    auto csLock = section->wait(nullptr).wait(waitScope);
    section->failed(KJ_EXCEPTION(FAILED, "input gate broken"));
  }
  cs = kj::none;

  auto entrypoint = fixture.makeWorkerEntrypoint();
  KJ_EXPECT_THROW_MESSAGE("input gate broken",
      entrypoint->abandonAlarm(kj::UNIX_EPOCH + 10 * kj::SECONDS).wait(waitScope));
}

// WorkerInterface whose request() waits on `release` before replying 200 OK.
class ControlledSubrequestWorker final: public WorkerInterface {
 public:
  ControlledSubrequestWorker(kj::StickyFlag& release, uint& startedCount)
      : release(release),
        startedCount(startedCount) {}

  kj::Promise<void> request(kj::HttpMethod,
      kj::StringPtr,
      const kj::HttpHeaders& requestHeaders,
      kj::AsyncInputStream&,
      Response& response) override {
    ++startedCount;
    auto headers = requestHeaders.cloneShallow();
    headers.clear();
    co_await release.whenSignaled();
    auto body = response.send(200, "OK", headers, 2);
    co_await body->write("ok"_kjb);
  }

  kj::Promise<void> connect(kj::StringPtr,
      const kj::HttpHeaders&,
      kj::AsyncIoStream&,
      ConnectResponse&,
      kj::HttpConnectSettings) override {
    KJ_UNIMPLEMENTED();
  }
  kj::Promise<void> prewarm(kj::StringPtr) override {
    KJ_UNIMPLEMENTED();
  }
  kj::Promise<ScheduledResult> runScheduled(kj::Date, kj::StringPtr) override {
    KJ_UNIMPLEMENTED();
  }
  kj::Promise<AlarmResult> runAlarm(kj::Date, uint32_t) override {
    KJ_UNIMPLEMENTED();
  }
  kj::Promise<CustomEvent::Result> customEvent(kj::Own<CustomEvent>) override {
    KJ_UNIMPLEMENTED();
  }

 private:
  kj::StickyFlag& release;
  uint& startedCount;
};

class ControlledSubrequestIoChannelFactory final: public TestFixture::DummyIoChannelFactory {
 public:
  ControlledSubrequestIoChannelFactory(
      TimerChannel& timer, kj::StickyFlag& release, uint& startedCount)
      : DummyIoChannelFactory(timer),
        release(release),
        startedCount(startedCount) {}

  kj::Own<WorkerInterface> startSubrequest(uint, SubrequestMetadata) override {
    return kj::heap<ControlledSubrequestWorker>(release, startedCount);
  }

 private:
  kj::StickyFlag& release;
  uint& startedCount;
};

struct PendingHttpFetch {
  kj::Own<WorkerInterface> entrypoint;
  kj::HttpHeaderTable headerTable;
  kj::HttpHeaders headers{headerTable};
  kj::NullStream requestBody;
  TestResponse response;
  kj::Promise<void> promise = nullptr;
};

struct PendingWebSocketUpgrade {
  PendingWebSocketUpgrade(kj::Own<WorkerInterface> entrypoint,
      kj::Own<kj::WebSocket> peer,
      kj::Own<kj::WebSocket> serverWs)
      : entrypoint(kj::mv(entrypoint)),
        peer(kj::mv(peer)),
        response(kj::mv(serverWs)) {
    headers.setPtr(kj::HttpHeaderId::UPGRADE, "websocket");
  }

  kj::Own<WorkerInterface> entrypoint;
  kj::HttpHeaderTable headerTable;
  kj::HttpHeaders headers{headerTable};
  kj::NullStream requestBody;
  kj::Own<kj::WebSocket> peer;
  TestResponse response;
  kj::Promise<void> promise = nullptr;
};

// Sets up a TestFixture for a Durable Object with experimental flags enabled (for onHibernate).
struct OnHibernateActorFixture {
  explicit OnHibernateActorFixture(
      kj::StringPtr actorId, kj::StringPtr source, TestFixture::SetupParams params = {})
      : fixture(buildParams(flagsMessage, actorId, source, kj::mv(params))) {}

  static TestFixture::SetupParams buildParams(capnp::MallocMessageBuilder& flagsMessage,
      kj::StringPtr actorId,
      kj::StringPtr source,
      TestFixture::SetupParams params) {
    auto flags = flagsMessage.initRoot<CompatibilityFlags>();
    flags.setWorkerdExperimental(true);
    params.mainModuleSource = source;
    params.featureFlags = flags.asReader();
    params.actorId = Worker::Actor::Id(kj::str(actorId));
    params.actorClassName = "default"_kj;
    return params;
  }

  kj::Own<PendingHttpFetch> startHttpFetch() {
    auto req = kj::heap<PendingHttpFetch>();
    req->entrypoint = fixture.makeWorkerEntrypoint();
    req->promise = startFetch(*req->entrypoint, req->headers, req->requestBody, req->response);
    return req;
  }

  kj::Own<PendingWebSocketUpgrade> startWebSocketUpgrade() {
    auto pipe = kj::newTwoWayPipe();
    auto req = kj::heap<PendingWebSocketUpgrade>(fixture.makeWorkerEntrypoint(),
        kj::newWebSocket(kj::mv(pipe.ends[1]), kj::none),
        kj::newWebSocket(kj::mv(pipe.ends[0]), kj::none));
    req->promise = startFetch(*req->entrypoint, req->headers, req->requestBody, req->response);
    fixture.pollEventLoop();
    KJ_ASSERT(req->response.statusCode == 101);
    return req;
  }

  kj::Promise<WorkerInterface::CustomEvent::Result> startOnHibernate(
      Worker::Actor::HibernationReason reason = Worker::Actor::HibernationReason::CODE_UPDATED) {
    auto entrypoint = fixture.makeWorkerEntrypoint();
    auto event = kj::heap<OnHibernateCustomEvent>(reason);
    return entrypoint->customEvent(kj::mv(event)).attach(kj::mv(entrypoint));
  }

  void callGlobalFn(kj::StringPtr name) {
    auto& context = KJ_ASSERT_NONNULL(fixture.getActor().getIoContext());
    context
        .run([name](Worker::Lock& lock) {
      jsg::Lock& js = lock;
      js.withinHandleScope([&]() {
        KJ_ASSERT_NONNULL(js.global().get(js, name).tryCast<jsg::JsFunction>())
            .call(js, js.undefined());
      });
    }).wait(fixture.getWaitScope());
  }

  capnp::MallocMessageBuilder flagsMessage;
  TestFixture fixture;
};

KJ_TEST(
    "prepareForOnHibernate cancels in-flight HTTP, subrequest, timer, waitUntil and runs onHibernate") {
  constexpr kj::StringPtr source = R"SCRIPT(
    import { DurableObject } from "cloudflare:workers";
    import { onHibernate } from "cloudflare:durable-objects";
    globalThis.events = "";
    export default class extends DurableObject {
      async fetch() {
        globalThis.events += "fetch-start;";
        setTimeout(() => { globalThis.events += "old-timer;"; }, 100);
        this.ctx.waitUntil((async () => {
          await new Promise((resolve) => setTimeout(resolve, 50));
          globalThis.events += "old-waitUntil;";
        })());
        const res = await fetch("https://sub.example/");
        globalThis.events += `fetch-res:${await res.text()};`;
        return new Response("OK");
      }
      async [onHibernate](info) {
        globalThis.events += `onHibernate-start:${info.reason};`;
        await new Promise((resolve) => { globalThis.finishHook = resolve; });
        await this.ctx.storage.put("saved", "from-hook");
        globalThis.events += "onHibernate-end;";
      }
    }
  )SCRIPT"_kj;

  test::TestTimerChannel timer{test::TimerClock::CLAMPED};
  kj::StickyFlag releaseSubrequest;
  uint subrequestCount = 0;

  OnHibernateActorFixture test("prepare-http-test"_kj, source,
      TestFixture::SetupParams{
        .ioChannelFactory = kj::Function<kj::Rc<IoChannelFactory>(TimerChannel&)>(
            [&](TimerChannel&) -> kj::Rc<IoChannelFactory> {
    return kj::rc<ControlledSubrequestIoChannelFactory>(timer, releaseSubrequest, subrequestCount);
  }),
      });
  auto& fixture = test.fixture;
  auto& waitScope = fixture.getWaitScope();
  auto& actor = fixture.getActor();

  auto request = test.startHttpFetch();
  fixture.pollEventLoop();
  KJ_EXPECT(subrequestCount == 1);
  KJ_EXPECT(getJsEvents(fixture) == "fetch-start;");

  auto reason = KJ_EXCEPTION(DISCONNECTED, "jsg.Error: superseded");
  jsg::markActorRequestNotDelivered(reason);
  KJ_ASSERT(actor.prepareForOnHibernate(reason));
  // Calling prepareForOnHibernate() a second time returns false.
  KJ_EXPECT(!actor.prepareForOnHibernate(reason));

  // The suspended HTTP request fails as delivered (MAY_HAVE_RUN_USER_CODE).
  auto canceled =
      KJ_ASSERT_NONNULL(kj::runCatchingExceptions([&]() { request->promise.wait(waitScope); }));
  KJ_EXPECT(canceled.getType() == kj::Exception::Type::DISCONNECTED, canceled);
  KJ_EXPECT(canceled.getDescription() == "jsg.Error: superseded", canceled);
  KJ_EXPECT(canceled.getDetail(jsg::REQUEST_DELIVERED_TO_ACTOR_DETAIL_ID) != kj::none, canceled);
  KJ_EXPECT(
      canceled.getDetail(jsg::REQUEST_NOT_DELIVERED_TO_ACTOR_DETAIL_ID) == kj::none, canceled);

  // Late non-onHibernate events are refused as DISCONNECTED + NOT_DELIVERED.
  {
    auto late = test.startHttpFetch();
    auto e = KJ_ASSERT_NONNULL(kj::runCatchingExceptions([&]() { late->promise.wait(waitScope); }));
    expectAbortedActorRefusal(e, "superseded"_kj);
  }
  {
    auto lateEp = fixture.makeWorkerEntrypoint();
    auto lateAlarm = lateEp->runAlarm(kj::UNIX_EPOCH + 1 * kj::SECONDS, 0);
    auto e = KJ_ASSERT_NONNULL(kj::runCatchingExceptions([&]() { lateAlarm.wait(waitScope); }));
    expectAbortedActorRefusal(e, "superseded"_kj);
  }
  {
    auto lateEp = fixture.makeWorkerEntrypoint();
    auto lateAbandon = lateEp->abandonAlarm(kj::UNIX_EPOCH + 1 * kj::SECONDS);
    auto e = KJ_ASSERT_NONNULL(kj::runCatchingExceptions([&]() { lateAbandon.wait(waitScope); }));
    expectAbortedActorRefusal(e, "superseded"_kj);
  }
  {
    auto lateEp = fixture.makeWorkerEntrypoint();
    auto lateCustom = lateEp->customEvent(kj::heap<FailingCustomEvent>());
    auto e = KJ_ASSERT_NONNULL(kj::runCatchingExceptions([&]() { lateCustom.wait(waitScope); }));
    expectAbortedActorRefusal(e, "superseded"_kj);
  }

  // OnHibernateCustomEvent is admitted and runs with reason "codeUpdated".
  auto hookPromise = test.startOnHibernate();
  KJ_EXPECT(!hookPromise.poll(waitScope));
  KJ_EXPECT(getJsEvents(fixture) == "fetch-start;onHibernate-start:codeUpdated;");

  // While onHibernate is suspended, resolve the old subrequest and advance past old timers:
  // none of the pre-retirement continuations may run.
  releaseSubrequest.signal();
  timer.advanceTo(1000);
  fixture.pollEventLoop();
  KJ_EXPECT(getJsEvents(fixture) == "fetch-start;onHibernate-start:codeUpdated;");

  // Let onHibernate finish and flush storage.
  test.callGlobalFn("finishHook"_kj);
  auto hookResult = hookPromise.wait(waitScope);
  KJ_EXPECT(hookResult.outcome == EventOutcome::OK);
  KJ_EXPECT(getJsEvents(fixture) == "fetch-start;onHibernate-start:codeUpdated;onHibernate-end;");

  actor.flushAfterOnHibernate().wait(waitScope);
  auto& persistent = KJ_ASSERT_NONNULL(actor.getPersistent());
  auto stored = persistent.get(kj::str("saved"), {});
  KJ_ASSERT(stored.is<kj::Maybe<ActorCacheOps::Value>>());
  KJ_EXPECT(stored.get<kj::Maybe<ActorCacheOps::Value>>() != kj::none);

  // A refused late request left unpolled until abort() must retain NOT_DELIVERED.
  auto lateEp = fixture.makeWorkerEntrypoint();
  TestResponse lateResp;
  auto unpolledLate = lateEp->request(
      kj::HttpMethod::GET, "https://example.com", request->headers, request->requestBody, lateResp);
  actor.abort(KJ_EXCEPTION(DISCONNECTED, "final teardown"));
  auto e = KJ_ASSERT_NONNULL(kj::runCatchingExceptions([&]() { unpolledLate.wait(waitScope); }));
  expectAbortedActorRefusal(e, "superseded"_kj);
}

KJ_TEST(
    "prepareForOnHibernate drains a suspended CONNECT before the caller observes cancellation") {
  constexpr kj::StringPtr source = R"SCRIPT(
    import { DurableObject } from "cloudflare:workers";
    import { onHibernate } from "cloudflare:durable-objects";
    globalThis.events = "";
    export default class extends DurableObject {
      async connect() {
        globalThis.events += "connect;";
        await new Promise(() => {});
      }
      [onHibernate](info) {
        globalThis.events += `onHibernate:${info.reason};`;
      }
    }
  )SCRIPT"_kj;

  OnHibernateActorFixture test("prepare-connect-test"_kj, source);
  auto& fixture = test.fixture;
  auto& actor = fixture.getActor();
  auto& waitScope = fixture.getWaitScope();
  auto entrypoint = fixture.makeWorkerEntrypoint();
  kj::HttpHeaderTable headerTable;
  kj::HttpHeaders headers(headerTable);
  kj::NullStream connection;
  class AcceptedConnectResponse final: public TestConnectResponse {
   public:
    void accept(uint statusCode, kj::StringPtr, const kj::HttpHeaders&) override {
      KJ_EXPECT(statusCode == 200);
    }
  } response;
  auto connect = entrypoint->connect("example.com", headers, connection, response, {});
  KJ_ASSERT(!connect.poll(waitScope));
  KJ_ASSERT(getJsEvents(fixture) == "connect;");

  // The drain must release the request synchronously, before the caller polls CONNECT again.
  KJ_ASSERT(actor.prepareForOnHibernate(KJ_EXCEPTION(DISCONNECTED, "jsg.Error: superseded")));
  KJ_EXPECT(!KJ_ASSERT_NONNULL(actor.getIoContext()).hasCurrentIncomingRequest());
  KJ_EXPECT(test.startOnHibernate().wait(waitScope).outcome == EventOutcome::OK);
  KJ_EXPECT(getJsEvents(fixture) == "connect;onHibernate:codeUpdated;");

  auto e = KJ_ASSERT_NONNULL(kj::runCatchingExceptions([&]() { connect.wait(waitScope); }));
  KJ_EXPECT(e.getType() == kj::Exception::Type::DISCONNECTED, e);
  KJ_EXPECT(e.getDetail(jsg::REQUEST_DELIVERED_TO_ACTOR_DETAIL_ID) != kj::none, e);
}

KJ_TEST("prepareForOnHibernate cancels suspended RPC session and revokes its capability") {
  constexpr kj::StringPtr source = R"SCRIPT(
    import { DurableObject } from "cloudflare:workers";
    import { onHibernate } from "cloudflare:durable-objects";
    globalThis.events = "";
    export default class extends DurableObject {
      hang() {
        globalThis.events += "rpc-hang;";
        return new Promise(() => {});
      }
      ping() {
        globalThis.events += "rpc-ping;";
        return "pong";
      }
      async [onHibernate](info) {
        globalThis.events += `onHibernate:${info.reason};`;
      }
    }
  )SCRIPT"_kj;

  OnHibernateActorFixture test("prepare-rpc-test"_kj, source);
  auto& fixture = test.fixture;
  auto& waitScope = fixture.getWaitScope();
  auto& actor = fixture.getActor();

  auto entrypoint = fixture.makeWorkerEntrypoint();
  auto rpcEvent = kj::refcounted<api::JsRpcSessionCustomEvent>(
      api::JsRpcSessionCustomEvent::WORKER_RPC_EVENT_TYPE);
  auto session = entrypoint->customEvent(kj::addRef(*rpcEvent)).eagerlyEvaluate(nullptr);
  auto cap = rpcEvent->getCap();

  auto hangReq = cap.callRequest();
  hangReq.setMethodName("hang");
  auto hangCall = hangReq.send();

  fixture.pollEventLoop();
  KJ_EXPECT(getJsEvents(fixture) == "rpc-hang;");

  KJ_ASSERT(actor.prepareForOnHibernate(KJ_EXCEPTION(DISCONNECTED, "jsg.Error: superseded")));

  auto callErr = KJ_ASSERT_NONNULL(kj::runCatchingExceptions([&]() { hangCall.wait(waitScope); }));
  KJ_EXPECT(callErr.getType() == kj::Exception::Type::DISCONNECTED, callErr);
  KJ_EXPECT(callErr.getDescription().contains("superseded"_kj), callErr);
  KJ_EXPECT(callErr.getDetail(jsg::REQUEST_DELIVERED_TO_ACTOR_DETAIL_ID) != kj::none, callErr);

  auto sessionErr =
      KJ_ASSERT_NONNULL(kj::runCatchingExceptions([&]() { session.wait(waitScope); }));
  KJ_EXPECT(sessionErr.getType() == kj::Exception::Type::DISCONNECTED, sessionErr);
  KJ_EXPECT(
      sessionErr.getDetail(jsg::REQUEST_DELIVERED_TO_ACTOR_DETAIL_ID) != kj::none, sessionErr);

  // Subsequent calls on the revoked RPC capability must fail without entering JS.
  auto pingReq = cap.callRequest();
  pingReq.setMethodName("ping");
  auto pingErr =
      KJ_ASSERT_NONNULL(kj::runCatchingExceptions([&]() { pingReq.send().wait(waitScope); }));
  KJ_EXPECT(pingErr.getType() == kj::Exception::Type::DISCONNECTED, pingErr);
  KJ_EXPECT(getJsEvents(fixture) == "rpc-hang;");

  auto hookResult = test.startOnHibernate().wait(waitScope);
  KJ_EXPECT(hookResult.outcome == EventOutcome::OK);
  KJ_EXPECT(getJsEvents(fixture) == "rpc-hang;onHibernate:codeUpdated;");
}

KJ_TEST("prepareForOnHibernate cancels suspended alarm and runs onHibernate") {
  constexpr kj::StringPtr source = R"SCRIPT(
    import { DurableObject } from "cloudflare:workers";
    import { onHibernate } from "cloudflare:durable-objects";
    globalThis.events = "";
    export default class extends DurableObject {
      alarm() {
        globalThis.events += "alarm;";
        return new Promise(() => {});
      }
      async [onHibernate](info) {
        globalThis.events += `onHibernate:${info.reason};`;
      }
    }
  )SCRIPT"_kj;

  test::TestTimerChannel timer{test::TimerClock::CLAMPED};
  OnHibernateActorFixture test("prepare-alarm-test"_kj, source,
      TestFixture::SetupParams{
        .ioChannelFactory = kj::Function<kj::Rc<IoChannelFactory>(TimerChannel&)>(
            [&](TimerChannel&) -> kj::Rc<IoChannelFactory> {
    return kj::rc<TestFixture::DummyIoChannelFactory>(timer);
  }),
      });
  auto& fixture = test.fixture;
  auto& waitScope = fixture.getWaitScope();
  auto& actor = fixture.getActor();

  auto entrypoint = fixture.makeWorkerEntrypoint();
  auto alarm = entrypoint->runAlarm(ALARM_TIME_1, 0).eagerlyEvaluate(nullptr);
  timer.advanceTo((ALARM_TIME_1 - kj::UNIX_EPOCH) / kj::MILLISECONDS);
  fixture.pollEventLoop();
  KJ_EXPECT(getJsEvents(fixture) == "alarm;");
  auto alarmObserver = KJ_ASSERT_NONNULL(actor.getAlarm(ALARM_TIME_1));

  KJ_ASSERT(actor.prepareForOnHibernate(KJ_EXCEPTION(DISCONNECTED, "jsg.Error: superseded")));
  auto e = KJ_ASSERT_NONNULL(kj::runCatchingExceptions([&]() { alarm.wait(waitScope); }));
  KJ_EXPECT(e.getType() == kj::Exception::Type::DISCONNECTED, e);
  KJ_EXPECT(e.getDetail(jsg::REQUEST_DELIVERED_TO_ACTOR_DETAIL_ID) != kj::none, e);
  KJ_EXPECT(e.getDetail(jsg::REQUEST_NOT_DELIVERED_TO_ACTOR_DETAIL_ID) == kj::none, e);

  auto alarmOutcome = alarmObserver.wait(waitScope);
  KJ_EXPECT(alarmOutcome.outcome == EventOutcome::CANCELED, alarmOutcome.outcome);
  KJ_EXPECT(!alarmOutcome.retry);
  fixture.pollEventLoop();
  KJ_EXPECT(actor.getRunningAlarmTime() == kj::none);

  auto hookResult = test.startOnHibernate().wait(waitScope);
  KJ_EXPECT(hookResult.outcome == EventOutcome::OK);
  KJ_EXPECT(getJsEvents(fixture) == "alarm;onHibernate:codeUpdated;");
}

KJ_TEST("prepareForOnHibernate returns false when blockConcurrencyWhile or transaction is active") {
  constexpr kj::StringPtr blockSource = R"SCRIPT(
    import { DurableObject } from "cloudflare:workers";
    import { onHibernate } from "cloudflare:durable-objects";
    globalThis.events = "";
    export default class extends DurableObject {
      fetch() {
        return this.ctx.blockConcurrencyWhile(() => {
          globalThis.events += "in-bcw;";
          return new Promise(() => {});
        });
      }
      async [onHibernate]() {
        globalThis.events += "onHibernate;";
      }
    }
  )SCRIPT"_kj;

  constexpr kj::StringPtr txnSource = R"SCRIPT(
    import { DurableObject } from "cloudflare:workers";
    import { onHibernate } from "cloudflare:durable-objects";
    globalThis.events = "";
    export default class extends DurableObject {
      fetch() {
        return this.ctx.storage.transaction(async (txn) => {
          await txn.put("a", 1);
          globalThis.events += "in-txn;";
          await new Promise(() => {});
        });
      }
      async [onHibernate]() {
        globalThis.events += "onHibernate;";
      }
    }
  )SCRIPT"_kj;

  for (auto [name, source, expectedEvent]:
      std::initializer_list<std::tuple<kj::StringPtr, kj::StringPtr, kj::StringPtr>>{
        {"prepare-bcw-test"_kj, blockSource, "in-bcw;"_kj},
        {"prepare-txn-test"_kj, txnSource, "in-txn;"_kj},
      }) {
    OnHibernateActorFixture test(name, source);
    auto& fixture = test.fixture;
    auto& actor = fixture.getActor();

    auto request = test.startHttpFetch();
    fixture.pollEventLoop();
    KJ_EXPECT(getJsEvents(fixture) == expectedEvent);

    KJ_EXPECT(!actor.prepareForOnHibernate(KJ_EXCEPTION(DISCONNECTED, "jsg.Error: superseded")));
    KJ_EXPECT(actor.getInputGate().isBroken() || actor.getInputGate().isLocked());
    KJ_EXPECT(kj::runCatchingExceptions([&]() { request->promise.wait(fixture.getWaitScope()); }) !=
        kj::none);
  }
}

KJ_TEST("prepareForOnHibernate succeeds with non-transactional storage writes") {
  constexpr kj::StringPtr source = R"SCRIPT(
    import { DurableObject } from "cloudflare:workers";
    import { onHibernate } from "cloudflare:durable-objects";
    globalThis.events = "";
    export default class extends DurableObject {
      async fetch() {
        this.ctx.storage.put("a", 1);
        globalThis.events += "put-started;";
        await new Promise(() => {});
      }
      async [onHibernate]() {
        await this.ctx.storage.put("b", 2);
        globalThis.events += "onHibernate;";
      }
    }
  )SCRIPT"_kj;

  OnHibernateActorFixture test("prepare-storage-test"_kj, source);
  auto& fixture = test.fixture;
  auto& waitScope = fixture.getWaitScope();
  auto& actor = fixture.getActor();

  auto request = test.startHttpFetch();
  fixture.pollEventLoop();
  KJ_EXPECT(getJsEvents(fixture) == "put-started;");

  KJ_ASSERT(actor.prepareForOnHibernate(KJ_EXCEPTION(DISCONNECTED, "jsg.Error: superseded")));
  KJ_EXPECT(kj::runCatchingExceptions([&]() { request->promise.wait(waitScope); }) != kj::none);

  auto hookResult = test.startOnHibernate().wait(waitScope);
  KJ_EXPECT(hookResult.outcome == EventOutcome::OK);
  KJ_EXPECT(getJsEvents(fixture) == "put-started;onHibernate;");
  actor.flushAfterOnHibernate().wait(waitScope);
}

KJ_TEST("prepareForOnHibernate returns false without canceling work if no handler or aborted") {
  {
    TestFixture fixture({
      .mainModuleSource = HANGING_FETCH_ACTOR_SOURCE,
      .actorId = Worker::Actor::Id(kj::str("prepare-no-handler-test")),
      .actorClassName = "default"_kj,
    });
    auto req = kj::heap<PendingHttpFetch>();
    req->entrypoint = fixture.makeWorkerEntrypoint();
    req->promise = startFetch(*req->entrypoint, req->headers, req->requestBody, req->response);
    fixture.pollEventLoop();
    KJ_EXPECT(getJsEvents(fixture) == "fetch;");

    // No onHibernate handler: prepareForOnHibernate() must return false without canceling work.
    KJ_EXPECT(!fixture.getActor().prepareForOnHibernate(KJ_EXCEPTION(DISCONNECTED, "superseded")));
    KJ_EXPECT(!req->promise.poll(fixture.getWaitScope()));
  }

  {
    constexpr kj::StringPtr source = R"SCRIPT(
      import { DurableObject } from "cloudflare:workers";
      import { onHibernate } from "cloudflare:durable-objects";
      export default class extends DurableObject {
        fetch() { return new Response("ok"); }
        async [onHibernate]() {}
      }
    )SCRIPT"_kj;
    OnHibernateActorFixture test("prepare-already-aborted-test"_kj, source);
    TestResponse response;
    KJ_EXPECT(sendFetch(test.fixture, response) == kj::none);
    auto preCreatedEp = test.fixture.makeWorkerEntrypoint();
    test.fixture.getActor().abort(KJ_EXCEPTION(DISCONNECTED, "aborted"));
    KJ_EXPECT(
        !test.fixture.getActor().prepareForOnHibernate(KJ_EXCEPTION(DISCONNECTED, "superseded")));

    // An entrypoint created before abort() must fail as DISCONNECTED + NOT_DELIVERED when invoked.
    kj::HttpHeaderTable headerTable;
    kj::HttpHeaders headers(headerTable);
    kj::NullStream requestBody;
    TestResponse lateResponse;
    auto lateReq = startFetch(*preCreatedEp, headers, requestBody, lateResponse);
    auto e = KJ_ASSERT_NONNULL(
        kj::runCatchingExceptions([&]() { lateReq.wait(test.fixture.getWaitScope()); }));
    expectAbortedActorRefusal(e, "aborted"_kj);
  }
}

KJ_TEST(
    "prepareForOnHibernate disconnects ordinary WebSockets without firing close or error events") {
  constexpr kj::StringPtr source = R"SCRIPT(
    import { DurableObject } from "cloudflare:workers";
    import { onHibernate } from "cloudflare:durable-objects";
    globalThis.events = "";
    export default class extends DurableObject {
      fetch() {
        const pair = new WebSocketPair();
        pair[1].accept();
        pair[1].addEventListener("close", () => { globalThis.events += "ws-close;"; });
        pair[1].addEventListener("error", () => { globalThis.events += "ws-error;"; });
        // Queue an outbound message so the pump continuation is also pending on disconnect.
        pair[1].send("queued");
        this.ws = pair[1];
        globalThis.events += "accepted;";
        return new Response(null, { status: 101, webSocket: pair[0] });
      }
      async [onHibernate](info) {
        await new Promise((resolve) => { globalThis.finishHook = resolve; });
        globalThis.events += `onHibernate:${info.reason}:state=${this.ws.readyState};`;
      }
    }
  )SCRIPT"_kj;

  OnHibernateActorFixture test("prepare-ordinary-ws-test"_kj, source);
  auto& fixture = test.fixture;
  auto& waitScope = fixture.getWaitScope();
  auto& actor = fixture.getActor();

  auto upgrade = test.startWebSocketUpgrade();
  KJ_EXPECT(getJsEvents(fixture) == "accepted;");

  KJ_ASSERT(actor.prepareForOnHibernate(KJ_EXCEPTION(DISCONNECTED, "jsg.Error: superseded")));
  // Start onHibernate immediately without draining the event loop first, so any pending read-loop
  // or pump continuations run while onHibernate's IncomingRequest is current.
  auto hookPromise = test.startOnHibernate();
  fixture.pollEventLoop();
  KJ_EXPECT(!hookPromise.poll(waitScope));
  KJ_EXPECT(getJsEvents(fixture) == "accepted;");

  test.callGlobalFn("finishHook"_kj);
  auto hookResult = hookPromise.wait(waitScope);
  KJ_EXPECT(hookResult.outcome == EventOutcome::OK);
  // WebSocket.CLOSED === 3, and neither close nor error listeners fired.
  KJ_EXPECT(getJsEvents(fixture) == "accepted;onHibernate:codeUpdated:state=3;");

  // Peer sees transport disconnect.
  auto peerErr = KJ_ASSERT_NONNULL(
      kj::runCatchingExceptions([&]() { upgrade->peer->receive().wait(waitScope); }));
  KJ_EXPECT(peerErr.getType() == kj::Exception::Type::DISCONNECTED, peerErr);
}

KJ_TEST(
    "prepareForOnHibernate stops inbound hibernatable WebSocket events and keeps sockets usable") {
  constexpr kj::StringPtr source = R"SCRIPT(
    import { DurableObject } from "cloudflare:workers";
    import { onHibernate } from "cloudflare:durable-objects";
    globalThis.events = "";
    export default class extends DurableObject {
      fetch() {
        const pair = new WebSocketPair();
        this.ctx.acceptWebSocket(pair[1], ["tag1"]);
        globalThis.events += "accepted;";
        return new Response(null, { status: 101, webSocket: pair[0] });
      }
      async webSocketMessage(ws, msg) {
        globalThis.events += `msg:${msg};`;
        const res = await fetch("https://sub.example/");
        globalThis.events += `sub:${await res.text()};`;
      }
      async [onHibernate](info) {
        const sockets = this.ctx.getWebSockets("tag1");
        globalThis.events += `onHibernate:${info.reason}:${sockets.length};`;
        sockets[0].send("bye");
        sockets[0].close(1001, "updating");
      }
    }
  )SCRIPT"_kj;

  test::TestTimerChannel timer{test::TimerClock::CLAMPED};
  kj::StickyFlag releaseSubrequest;
  uint subrequestCount = 0;

  auto loopback = kj::refcounted<FixtureLoopback>();
  OnHibernateActorFixture test("prepare-hibernatable-ws-test"_kj, source,
      TestFixture::SetupParams{
        .ioChannelFactory = kj::Function<kj::Rc<IoChannelFactory>(TimerChannel&)>(
            [&](TimerChannel&) -> kj::Rc<IoChannelFactory> {
    return kj::rc<ControlledSubrequestIoChannelFactory>(timer, releaseSubrequest, subrequestCount);
  }),
        .actorLoopback = kj::addRef(*loopback),
      });
  auto& fixture = test.fixture;
  loopback->fixture = fixture;
  auto& waitScope = fixture.getWaitScope();
  auto& actor = fixture.getActor();
  auto hm = kj::rc<HibernationManagerImpl>(actor.getLoopback(), /*eventType=*/0);
  actor.setHibernationManager(hm.addRef());

  auto upgrade = test.startWebSocketUpgrade();
  KJ_EXPECT(hm->getWebSocketCount() == 1);

  // Send a message so webSocketMessage() is actively suspended on a subrequest when
  // prepareForOnHibernate() runs (verifying span-safe ordering before stopInboundEvents()).
  upgrade->peer->send("hang"_kj).wait(waitScope);
  fixture.pollEventLoop();
  KJ_EXPECT(subrequestCount == 1);
  KJ_EXPECT(getJsEvents(fixture) == "accepted;msg:hang;");

  KJ_ASSERT(actor.prepareForOnHibernate(KJ_EXCEPTION(DISCONNECTED, "jsg.Error: superseded")));
  // Canceling the suspended webSocketMessage() must not drop the hibernatable WebSocket.
  KJ_EXPECT(hm->getWebSocketCount() == 1);
  // A stopped hibernation manager cannot be handed off or attached to a successor actor.
  KJ_EXPECT_THROW_MESSAGE("stopInboundEvents", hm->beginLoopbackHandoff());
  KJ_EXPECT_THROW_MESSAGE("stopInboundEvents", hm->setOwningActor(actor));

  // Resolving the canceled subrequest must not resume webSocketMessage().
  releaseSubrequest.signal();
  fixture.pollEventLoop();
  KJ_EXPECT(getJsEvents(fixture) == "accepted;msg:hang;");

  // Further inbound messages from the peer must not dispatch webSocketMessage(). Do not wait()
  // on the send: with inbound reads stopped, the in-memory pipe does not drain it.
  auto lateSend = upgrade->peer->send("after-prepare"_kj).eagerlyEvaluate(nullptr);
  fixture.pollEventLoop();
  KJ_EXPECT(getJsEvents(fixture) == "accepted;msg:hang;");

  // onHibernate can still access the hibernatable WebSocket, send, and close it.
  auto hookResult = test.startOnHibernate().wait(waitScope);
  KJ_EXPECT(hookResult.outcome == EventOutcome::OK);
  KJ_EXPECT(getJsEvents(fixture) == "accepted;msg:hang;onHibernate:codeUpdated:1;");

  auto flush = actor.flushAfterOnHibernate().eagerlyEvaluate(nullptr);
  auto msg = upgrade->peer->receive().wait(waitScope);
  KJ_ASSERT(msg.is<kj::String>() && msg.get<kj::String>() == "bye"_kj);
  auto closeMsg = upgrade->peer->receive().wait(waitScope);
  KJ_ASSERT(closeMsg.is<kj::WebSocket::Close>());
  auto& close = closeMsg.get<kj::WebSocket::Close>();
  KJ_EXPECT(close.code == 1001, close.code);
  KJ_EXPECT(close.reason == "updating"_kj, close.reason);
  flush.wait(waitScope);

  // Terminal abort cancels the deferred proxy pipe after onHibernate finishes flushing.
  actor.abort(KJ_EXCEPTION(DISCONNECTED, "jsg.Error: superseded"));
  auto upgradeErr =
      KJ_ASSERT_NONNULL(kj::runCatchingExceptions([&]() { upgrade->promise.wait(waitScope); }));
  KJ_EXPECT(upgradeErr.getType() == kj::Exception::Type::DISCONNECTED, upgradeErr);
}

KJ_TEST("prepareForOnHibernate drops cross-context resolution of pre-retirement promises") {
  constexpr kj::StringPtr source = R"SCRIPT(
    import { DurableObject } from "cloudflare:workers";
    import { onHibernate } from "cloudflare:durable-objects";
    globalThis.events = "";
    export default class extends DurableObject {
      async fetch() {
        globalThis.events += "fetch-start;";
        const { promise, resolve } = Promise.withResolvers();
        globalThis.settleOld = resolve;
        promise.then(async (value) => {
          globalThis.events += `stale:${value};`;
          await this.ctx.storage.put("stale", value);
        });
        this.sameContextDeferred = Promise.withResolvers();
        await new Promise(() => {});
      }
      async [onHibernate](info) {
        globalThis.events += `onHibernate-start:${info.reason};`;
        // onHibernate must still be able to await and settle a pre-retirement promise from the
        // same IoContext even though prepareForOnHibernate() rotated promiseContextTag.
        queueMicrotask(() => this.sameContextDeferred.resolve("local"));
        const localVal = await this.sameContextDeferred.promise;
        globalThis.events += `local:${localVal};`;
        const { promise, resolve } = Promise.withResolvers();
        globalThis.settleHook = resolve;
        const v = await promise;
        globalThis.events += `onHibernate-end:${v};`;
      }
    }
  )SCRIPT"_kj;

  capnp::MallocMessageBuilder flagsMessage;
  auto flags = flagsMessage.initRoot<CompatibilityFlags>();
  flags.setWorkerdExperimental(true);
  flags.setHandleCrossRequestPromiseResolution(true);
  TestFixture fixture(TestFixture::SetupParams{
    .featureFlags = flags.asReader(),
    .mainModuleSource = source,
    .actorId = Worker::Actor::Id(kj::str("prepare-cross-context-promise-test")),
    .actorClassName = "default"_kj,
  });
  auto& waitScope = fixture.getWaitScope();
  auto& actor = fixture.getActor();

  auto req = kj::heap<PendingHttpFetch>();
  req->entrypoint = fixture.makeWorkerEntrypoint();
  req->promise = startFetch(*req->entrypoint, req->headers, req->requestBody, req->response);
  fixture.pollEventLoop();
  KJ_EXPECT(getJsEvents(fixture) == "fetch-start;");

  KJ_ASSERT(actor.prepareForOnHibernate(KJ_EXCEPTION(DISCONNECTED, "jsg.Error: superseded")));
  KJ_EXPECT(kj::runCatchingExceptions([&]() { req->promise.wait(waitScope); }) != kj::none);

  auto hookEp = fixture.makeWorkerEntrypoint();
  auto hookPromise = hookEp
                         ->customEvent(kj::heap<OnHibernateCustomEvent>(
                             Worker::Actor::HibernationReason::CODE_UPDATED))
                         .attach(kj::mv(hookEp));
  KJ_EXPECT(!hookPromise.poll(waitScope));
  KJ_EXPECT(getJsEvents(fixture) == "fetch-start;onHibernate-start:codeUpdated;local:local;");

  auto settleFromOtherContext = [&](kj::StringPtr fnName, kj::StringPtr arg) {
    auto statelessContext = fixture.newStatelessIoContext();
    auto settler = fixture.newIncomingRequest(*statelessContext);
    fixture.enterContext(*settler, [&](TestFixture::Environment& env) {
      auto fn = KJ_ASSERT_NONNULL(env.js.global().get(env.js, fnName).tryCast<jsg::JsFunction>());
      fn.call(env.js, env.js.undefined(), env.js.str(arg));
    });
    fixture.drainAndDestroy(kj::mv(settler));
    fixture.pollEventLoop();
  };

  // Settling the pre-retirement promise from another context while onHibernate is suspended must
  // be dropped and must not mutate actor state or storage.
  settleFromOtherContext("settleOld"_kj, "bad"_kj);
  KJ_EXPECT(getJsEvents(fixture) == "fetch-start;onHibernate-start:codeUpdated;local:local;");
  KJ_EXPECT(KJ_ASSERT_NONNULL(actor.getIoContext()).getAbortReason() == kj::none);

  // Settling a promise created inside onHibernate from another context must still deliver.
  settleFromOtherContext("settleHook"_kj, "ok"_kj);
  auto hookResult = hookPromise.wait(waitScope);
  KJ_EXPECT(hookResult.outcome == EventOutcome::OK);
  KJ_EXPECT(getJsEvents(fixture) ==
      "fetch-start;onHibernate-start:codeUpdated;local:local;onHibernate-end:ok;");

  auto& persistent = KJ_ASSERT_NONNULL(actor.getPersistent());
  auto stored = persistent.get(kj::str("stale"), {});
  auto value = stored.is<kj::Maybe<ActorCacheOps::Value>>()
      ? kj::mv(stored.get<kj::Maybe<ActorCacheOps::Value>>())
      : stored.get<kj::Promise<kj::Maybe<ActorCacheOps::Value>>>().wait(waitScope);
  KJ_EXPECT(value == kj::none);
}

TestFixture::SetupParams withWebSocketUpstream(kj::Maybe<kj::Own<kj::WebSocket>>& upstreamPeer) {
  class WebSocketUpgradeSubrequestWorker final: public WorkerInterface {
   public:
    explicit WebSocketUpgradeSubrequestWorker(kj::Maybe<kj::Own<kj::WebSocket>>& serverWs)
        : serverWs(serverWs) {}

    kj::Promise<void> request(kj::HttpMethod,
        kj::StringPtr,
        const kj::HttpHeaders&,
        kj::AsyncInputStream&,
        Response& response) override {
      kj::HttpHeaderTable table;
      kj::HttpHeaders headers(table);
      serverWs = response.acceptWebSocket(headers);
      return kj::READY_NOW;
    }

    kj::Promise<void> connect(kj::StringPtr,
        const kj::HttpHeaders&,
        kj::AsyncIoStream&,
        ConnectResponse&,
        kj::HttpConnectSettings) override {
      KJ_UNIMPLEMENTED();
    }
    kj::Promise<void> prewarm(kj::StringPtr) override {
      KJ_UNIMPLEMENTED();
    }
    kj::Promise<ScheduledResult> runScheduled(kj::Date, kj::StringPtr) override {
      KJ_UNIMPLEMENTED();
    }
    kj::Promise<AlarmResult> runAlarm(kj::Date, uint32_t) override {
      KJ_UNIMPLEMENTED();
    }
    kj::Promise<CustomEvent::Result> customEvent(kj::Own<CustomEvent>) override {
      KJ_UNIMPLEMENTED();
    }

   private:
    kj::Maybe<kj::Own<kj::WebSocket>>& serverWs;
  };

  class WebSocketUpgradeIoChannelFactory final: public TestFixture::DummyIoChannelFactory {
   public:
    WebSocketUpgradeIoChannelFactory(
        TimerChannel& timer, kj::Maybe<kj::Own<kj::WebSocket>>& serverWs)
        : DummyIoChannelFactory(timer),
          serverWs(serverWs) {}

    kj::Own<WorkerInterface> startSubrequest(uint, SubrequestMetadata) override {
      return kj::heap<WebSocketUpgradeSubrequestWorker>(serverWs);
    }

   private:
    kj::Maybe<kj::Own<kj::WebSocket>>& serverWs;
  };

  return {
    .ioChannelFactory = kj::Function<kj::Rc<IoChannelFactory>(TimerChannel&)>(
        [&upstreamPeer](TimerChannel& timer) -> kj::Rc<IoChannelFactory> {
    return kj::rc<WebSocketUpgradeIoChannelFactory>(timer, upstreamPeer);
  }),
  };
}

KJ_TEST("terminal abort stops a coupled WebSocket even when onHibernate aborts the actor") {
  constexpr kj::StringPtr source = R"SCRIPT(
    import { DurableObject } from "cloudflare:workers";
    import { onHibernate } from "cloudflare:durable-objects";
    export default class extends DurableObject {
      fetch(request) {
        return fetch("https://upstream.example/", { headers: request.headers });
      }
      [onHibernate]() {
        this.ctx.abort("hook aborted");
      }
    }
  )SCRIPT"_kj;

  kj::Maybe<kj::Own<kj::WebSocket>> upstreamPeer;
  OnHibernateActorFixture test(
      "prepare-coupled-ws-test"_kj, source, withWebSocketUpstream(upstreamPeer));
  auto& actor = test.fixture.getActor();
  auto& waitScope = test.fixture.getWaitScope();
  auto upgrade = test.startWebSocketUpgrade();
  KJ_ASSERT(actor.prepareForOnHibernate(KJ_EXCEPTION(DISCONNECTED, "jsg.Error: superseded")));

  // The proxy no longer needs the actor to relay messages.
  auto send = upgrade->peer->send("through"_kj).eagerlyEvaluate(nullptr);
  auto msg = KJ_ASSERT_NONNULL(upstreamPeer)->receive().wait(waitScope);
  KJ_EXPECT(msg.is<kj::String>() && msg.get<kj::String>() == "through"_kj);
  send.wait(waitScope);

  KJ_EXPECT(test.startOnHibernate().wait(waitScope).outcome == EventOutcome::EXCEPTION);
  actor.abort(KJ_EXCEPTION(DISCONNECTED, "final teardown"));
  KJ_ASSERT(upgrade->promise.poll(waitScope));
  auto e =
      KJ_ASSERT_NONNULL(kj::runCatchingExceptions([&]() { upgrade->promise.wait(waitScope); }));
  KJ_EXPECT(e.getDescription().contains("hook aborted"_kj), e);
  KJ_EXPECT(e.getDetail(jsg::REQUEST_DELIVERED_TO_ACTOR_DETAIL_ID) != kj::none, e);
}

KJ_TEST("prepareForOnHibernate disconnects unaccepted outbound WebSocket upgrades") {
  constexpr kj::StringPtr source = R"SCRIPT(
    import { DurableObject } from "cloudflare:workers";
    import { onHibernate } from "cloudflare:durable-objects";
    globalThis.events = "";
    export default class extends DurableObject {
      async fetch() {
        const res = await fetch("https://upstream.example/", {
          headers: { Upgrade: "websocket" },
        });
        // Retain the upgraded socket without calling accept().
        this.ws = res.webSocket;
        globalThis.events += `upgraded:state=${this.ws.readyState};`;
        await new Promise(() => {});
      }
      async [onHibernate](info) {
        let acceptThrew = false;
        try {
          this.ws.accept();
        } catch {
          acceptThrew = true;
        }
        globalThis.events += `onHibernate:${info.reason}:state=${this.ws.readyState}:acceptThrew=${acceptThrew};`;
      }
    }
  )SCRIPT"_kj;

  kj::Maybe<kj::Own<kj::WebSocket>> upstreamPeer;
  OnHibernateActorFixture test(
      "prepare-unaccepted-ws-test"_kj, source, withWebSocketUpstream(upstreamPeer));
  auto& fixture = test.fixture;
  auto& waitScope = fixture.getWaitScope();
  auto& actor = fixture.getActor();

  auto req = test.startHttpFetch();
  fixture.pollEventLoop();
  KJ_ASSERT(upstreamPeer != kj::none);
  KJ_EXPECT(getJsEvents(fixture) == "upgraded:state=1;");

  KJ_ASSERT(actor.prepareForOnHibernate(KJ_EXCEPTION(DISCONNECTED, "jsg.Error: superseded")));
  KJ_EXPECT(kj::runCatchingExceptions([&]() { req->promise.wait(waitScope); }) != kj::none);

  auto hookResult = test.startOnHibernate().wait(waitScope);
  KJ_EXPECT(hookResult.outcome == EventOutcome::OK);
  KJ_EXPECT(
      getJsEvents(fixture) == "upgraded:state=1;onHibernate:codeUpdated:state=3:acceptThrew=true;");

  // Upstream peer sees transport disconnect.
  auto peerErr = KJ_ASSERT_NONNULL(kj::runCatchingExceptions(
      [&]() { KJ_ASSERT_NONNULL(upstreamPeer)->receive().wait(waitScope); }));
  KJ_EXPECT(peerErr.getType() == kj::Exception::Type::DISCONNECTED, peerErr);
}

KJ_TEST("prepareForOnHibernate disconnects pending new WebSocket() connections") {
  constexpr kj::StringPtr source = R"SCRIPT(
    import { DurableObject } from "cloudflare:workers";
    import { onHibernate } from "cloudflare:durable-objects";
    globalThis.events = "";
    export default class extends DurableObject {
      async fetch() {
        const ws = new WebSocket("wss://upstream.example/");
        ws.addEventListener("open", () => { globalThis.events += "open;"; });
        ws.addEventListener("error", () => { globalThis.events += "error;"; });
        ws.addEventListener("close", () => { globalThis.events += "close;"; });
        this.ws = ws;
        globalThis.events += `connecting:state=${ws.readyState};`;
        await new Promise(() => {});
      }
      async [onHibernate](info) {
        globalThis.events += `onHibernate:${info.reason}:state=${this.ws.readyState};`;
      }
    }
  )SCRIPT"_kj;

  kj::StickyFlag releaseSubrequest;
  uint subrequestCount = 0;
  OnHibernateActorFixture test("prepare-connecting-ws-test"_kj, source,
      TestFixture::SetupParams{
        .ioChannelFactory = kj::Function<kj::Rc<IoChannelFactory>(TimerChannel&)>(
            [&](TimerChannel& timer) -> kj::Rc<IoChannelFactory> {
    return kj::rc<ControlledSubrequestIoChannelFactory>(timer, releaseSubrequest, subrequestCount);
  }),
      });
  auto& fixture = test.fixture;
  auto& waitScope = fixture.getWaitScope();
  auto& actor = fixture.getActor();

  auto req = test.startHttpFetch();
  fixture.pollEventLoop();
  KJ_EXPECT(subrequestCount == 1);
  KJ_EXPECT(getJsEvents(fixture) == "connecting:state=0;");

  KJ_ASSERT(actor.prepareForOnHibernate(KJ_EXCEPTION(DISCONNECTED, "jsg.Error: superseded")));
  KJ_EXPECT(kj::runCatchingExceptions([&]() { req->promise.wait(waitScope); }) != kj::none);

  // Start onHibernate immediately without polling first so any suppressed connect rejection
  // continuation would run while onHibernate's IncomingRequest is current.
  releaseSubrequest.signal();
  auto hookResult = test.startOnHibernate().wait(waitScope);
  KJ_EXPECT(hookResult.outcome == EventOutcome::OK);
  KJ_EXPECT(getJsEvents(fixture) == "connecting:state=0;onHibernate:codeUpdated:state=3;");
}

KJ_TEST("prepareForOnHibernate returns false without canceling a running onHibernate hook") {
  constexpr kj::StringPtr source = R"SCRIPT(
    import { DurableObject } from "cloudflare:workers";
    import { onHibernate } from "cloudflare:durable-objects";
    globalThis.events = "";
    export default class extends DurableObject {
      async fetch() {
        return new Response("ok");
      }
      async [onHibernate](info) {
        globalThis.events += `start:${info.reason};`;
        await fetch("https://example.com/hook-hold");
        globalThis.events += `end:${info.reason};`;
      }
    }
  )SCRIPT"_kj;

  kj::StickyFlag releaseSubrequest;
  uint subrequestCount = 0;
  OnHibernateActorFixture test("prepare-during-running-hook-test"_kj, source,
      TestFixture::SetupParams{
        .ioChannelFactory = kj::Function<kj::Rc<IoChannelFactory>(TimerChannel&)>(
            [&](TimerChannel& timer) -> kj::Rc<IoChannelFactory> {
    return kj::rc<ControlledSubrequestIoChannelFactory>(timer, releaseSubrequest, subrequestCount);
  }),
      });
  auto& fixture = test.fixture;
  auto& waitScope = fixture.getWaitScope();
  auto& actor = fixture.getActor();

  // Construct the actor instance.
  test.startHttpFetch()->promise.wait(waitScope);
  KJ_ASSERT(actor.hasOnHibernateHandler());

  // Start an idle onHibernate hook and let it suspend on its subrequest.
  auto idleHook =
      test.startOnHibernate(Worker::Actor::HibernationReason::INACTIVE).eagerlyEvaluate(nullptr);
  fixture.pollEventLoop();
  KJ_EXPECT(subrequestCount == 1);
  KJ_EXPECT(getJsEvents(fixture) == "start:inactive;");
  KJ_EXPECT(!actor.hasOnHibernateHandler());

  // prepareForOnHibernate() must return false and leave the running hook intact.
  KJ_EXPECT(!actor.prepareForOnHibernate(KJ_EXCEPTION(DISCONNECTED, "jsg.Error: superseded")));
  KJ_EXPECT(actor.getRetireReason() == kj::none);

  releaseSubrequest.signal();
  auto hookResult = kj::mv(idleHook).wait(waitScope);
  KJ_EXPECT(hookResult.outcome == EventOutcome::OK);
  KJ_EXPECT(getJsEvents(fixture) == "start:inactive;end:inactive;");
}

}  // namespace
}  // namespace workerd
