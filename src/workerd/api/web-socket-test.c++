// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#include <workerd/io/legacy-hibernation-manager.h>
#include <workerd/io/worker-interface.h>
#include <workerd/tests/forwarding-web-socket.h>
#include <workerd/tests/test-fixture.h>

#include <kj/compat/http.h>
#include <kj/test.h>

namespace workerd::api {
namespace {

// Opens a WebSocket to the peer and appends its events to `globalThis.events`. After the close
// event, the request waits for a barrier subrequest, which keeps its IoContext alive while the
// test settles the socket.
constexpr kj::StringPtr OUTBOUND_WEB_SOCKET_SOURCE = R"SCRIPT(
  globalThis.events = "";
  export default {
    async fetch(request) {
      const manualReply = new URL(request.url).searchParams.has("manual-reply");
      const clientClose = new URL(request.url).searchParams.has("client-close");
      const sendOnly = new URL(request.url).searchParams.has("send");
      const response = await fetch("https://peer.example/", {
        headers: { Upgrade: "websocket" },
      });
      const ws = response.webSocket;
      ws.accept({ allowHalfOpen: manualReply });
      ws.addEventListener("error", () => {
        globalThis.events += `error:${ws.readyState};`;
      });
      await new Promise((resolve) => {
        ws.addEventListener("close", (event) => {
          globalThis.events +=
              `close:${event.code}:${event.reason}:${event.wasClean}:${ws.readyState};`;
          if (manualReply && sendOnly) {
            ws.send("half-open data");
          } else if (manualReply) {
            ws.close(event.code, event.reason);
          }
          resolve();
        });
        if (clientClose) {
          ws.close(1000, "normal shutdown");
        } else if (sendOnly && !manualReply) {
          ws.addEventListener("message", () => ws.close(1000, "normal shutdown"));
          ws.send("ready");
        }
      });
      await fetch("https://peer.example/barrier");
      if (sendOnly && !manualReply) {
        globalThis.events += `final:${ws.readyState};`;
      }
      return new Response("OK");
    }
  };
)SCRIPT"_kj;

// The far end of the Worker's outbound WebSocket, and the barrier request.
//
// The upgrade request stays open until the test settles `upgradeDone`. Once Close frames have
// crossed in both directions, kj's HttpClient adapter for an HttpService holds the last operation
// (close() or receive()) until that request completes, so the test controls its completion.
struct Peer {
  kj::Own<kj::WebSocket> socket;
  kj::Own<kj::PromiseFulfiller<void>> upgradeDone;
  kj::Own<kj::PromiseFulfiller<void>> barrier;
};

class PeerWorkerInterface final: public WorkerInterface {
 public:
  explicit PeerWorkerInterface(Peer& peer): peer(peer) {}

  kj::Promise<void> request(kj::HttpMethod method,
      kj::StringPtr url,
      const kj::HttpHeaders& headers,
      kj::AsyncInputStream& requestBody,
      kj::HttpService::Response& response) override {
    // Empty headers bound to the same header table as the request.
    auto responseHeaders = headers.cloneShallow();
    responseHeaders.clear();

    auto paf = kj::newPromiseAndFulfiller<void>();
    if (headers.isWebSocket()) {
      peer.upgradeDone = kj::mv(paf.fulfiller);
      peer.socket = response.acceptWebSocket(responseHeaders);
      co_await paf.promise;
    } else {
      peer.barrier = kj::mv(paf.fulfiller);
      co_await paf.promise;
      response.send(200, "OK"_kj, responseHeaders, static_cast<uint64_t>(0));
    }
  }

  kj::Promise<void> connect(kj::StringPtr host,
      const kj::HttpHeaders& headers,
      kj::AsyncIoStream& connection,
      ConnectResponse& response,
      kj::HttpConnectSettings settings) override {
    KJ_UNIMPLEMENTED("not used in this test");
  }
  kj::Promise<void> prewarm(kj::StringPtr url) override {
    KJ_UNIMPLEMENTED("not used in this test");
  }
  kj::Promise<ScheduledResult> runScheduled(kj::Date scheduledTime, kj::StringPtr cron) override {
    KJ_UNIMPLEMENTED("not used in this test");
  }
  kj::Promise<AlarmResult> runAlarm(kj::Date scheduledTime, uint32_t retryCount) override {
    KJ_UNIMPLEMENTED("not used in this test");
  }
  kj::Promise<CustomEvent::Result> customEvent(kj::Own<CustomEvent> event) override {
    return event->notSupported();
  }

 private:
  Peer& peer;
};

struct PeerIoChannelFactory final: public TestFixture::DummyIoChannelFactory {
  PeerIoChannelFactory(TimerChannel& timer, Peer& peer): DummyIoChannelFactory(timer), peer(peer) {}

  kj::Own<WorkerInterface> startSubrequest(uint channel, SubrequestMetadata metadata) override {
    return kj::heap<PeerWorkerInterface>(peer);
  }

  Peer& peer;
};

class NullResponse final: public kj::HttpService::Response {
 public:
  kj::Own<kj::AsyncOutputStream> send(uint statusCode,
      kj::StringPtr statusText,
      const kj::HttpHeaders& headers,
      kj::Maybe<uint64_t> expectedBodySize) override {
    return kj::heap<kj::NullStream>();
  }

  kj::Own<kj::WebSocket> acceptWebSocket(const kj::HttpHeaders& headers) override {
    KJ_FAIL_REQUIRE("request unexpectedly returned a WebSocket");
  }
};

// Returns the events that the Worker has appended to `globalThis.events`.
kj::String getJsEvents(TestFixture& fixture) {
  kj::String result;
  fixture.enterWorkerLock([&](Worker::Lock& lock) {
    jsg::Lock& js = lock;
    js.withinHandleScope([&]() {
      v8::Context::Scope contextScope(lock.getContext());
      result = js.global().get(js, "events"_kj).toString(js);
    });
  });
  return result;
}

// Whether the Worker replies to the peer's Close automatically, or from its close listener.
enum class CloseReply { AUTOMATIC, MANUAL };
// With NONE, the Worker sends a data message, waiting for the peer's Close in manual reply mode.
enum class CloseInitiator { PEER, CLIENT, NONE };

// The close event that the Worker records for the peer's Close.
kj::String cleanCloseEvent(CloseReply reply) {
  return kj::str("close:1000:normal shutdown:true:", reply == CloseReply::MANUAL ? "2" : "3", ";");
}

// A request whose Worker has opened a WebSocket to `peer`. For a peer-initiated close, both Close
// frames have crossed, but the Worker's close() is still pending. For a client-initiated close,
// the Worker has queued its Close, which the peer has not yet received. With NONE, the Worker has
// queued a message or, in manual reply mode, is waiting for the peer's Close before sending it.
class ClosingWebSocket {
 public:
  explicit ClosingWebSocket(CloseReply reply, CloseInitiator initiator = CloseInitiator::PEER)
      : fixture(TestFixture::SetupParams{
          .mainModuleSource = OUTBOUND_WEB_SOCKET_SOURCE,
          .actorId = initiator == CloseInitiator::PEER
              ? kj::none
              : kj::Maybe<Worker::Actor::Id>(Worker::Actor::Id(kj::str("outbound-web-socket"))),
          .useRealTimers = false,
          .ioChannelFactory = kj::Function<kj::Rc<IoChannelFactory>(TimerChannel&)>(
              [this](TimerChannel& timer) -> kj::Rc<IoChannelFactory> {
                return kj::rc<PeerIoChannelFactory>(timer, peer);
              }),
        }),
        entrypoint(fixture.makeWorkerEntrypoint()),
        headers(headerTable) {
    auto url = kj::str("https://example.com/?", reply == CloseReply::MANUAL ? "manual-reply&" : "",
        initiator == CloseInitiator::CLIENT     ? "client-close"
            : initiator == CloseInitiator::NONE ? "send"
                                                : "");
    request = entrypoint->request(kj::HttpMethod::GET, url, headers, requestBody, response)
                  .attach(kj::mv(url))
                  .eagerlyEvaluate(nullptr);
    fixture.pollEventLoop();
    KJ_ASSERT(peer.socket.get() != nullptr);

    if (initiator != CloseInitiator::PEER) {
      return;
    }

    peer.socket->close(1000, "normal shutdown"_kj).wait(fixture.getWaitScope());
    fixture.pollEventLoop();
    // The close event has been dispatched.
    KJ_ASSERT(peer.barrier.get() != nullptr);
    KJ_EXPECT(events() == cleanCloseEvent(reply));

    auto message = peer.socket->receive().wait(fixture.getWaitScope());
    auto& close = KJ_ASSERT_NONNULL(message.tryGet<kj::WebSocket::Close>());
    KJ_EXPECT(close.code == 1000);
    KJ_EXPECT(close.reason == "normal shutdown");
    fixture.pollEventLoop();
  }

  // Ends the request and returns the events that its WebSocket dispatched.
  kj::String finish() {
    peer.barrier->fulfill();
    request.wait(fixture.getWaitScope());
    fixture.pollEventLoop();
    return events();
  }

  kj::String events() {
    return getJsEvents(fixture);
  }

  Peer peer;
  TestFixture fixture;
  kj::Own<WorkerInterface> entrypoint;
  kj::HttpHeaderTable headerTable;
  kj::HttpHeaders headers;
  kj::NullStream requestBody;
  NullResponse response;
  kj::Promise<void> request = nullptr;
};

KJ_TEST("outbound WebSocket reports no error when the peer disconnects after a clean close") {
  for (auto reply: {CloseReply::AUTOMATIC, CloseReply::MANUAL}) {
    ClosingWebSocket test(reply);

    // The peer disconnects while the Worker's close() is still pending, and then the close()
    // completes. Both Close frames were exchanged, so the disconnect is not an error.
    test.peer.socket = nullptr;
    test.fixture.pollEventLoop();
    test.peer.upgradeDone->fulfill();
    test.fixture.pollEventLoop();

    KJ_EXPECT(test.finish() == cleanCloseEvent(reply));
  }
}

KJ_TEST("outbound WebSocket reports no error when the peer disconnects after its close completes") {
  for (auto reply: {CloseReply::AUTOMATIC, CloseReply::MANUAL}) {
    ClosingWebSocket test(reply);

    test.peer.upgradeDone->fulfill();
    test.fixture.pollEventLoop();
    test.peer.socket = nullptr;
    test.fixture.pollEventLoop();

    KJ_EXPECT(test.finish() == cleanCloseEvent(reply));
  }
}

KJ_TEST("outbound WebSocket reports an error when its reciprocal Close fails") {
  for (auto reply: {CloseReply::AUTOMATIC, CloseReply::MANUAL}) {
    ClosingWebSocket test(reply);

    // The peer disconnects while the Worker's close() is still pending, and then the close() fails.
    test.peer.socket = nullptr;
    test.fixture.pollEventLoop();
    test.peer.upgradeDone->reject(KJ_EXCEPTION(DISCONNECTED, "peer reset"));
    test.fixture.pollEventLoop();

    KJ_EXPECT(test.finish() == kj::str(cleanCloseEvent(reply), "error:3;"));
  }
}

KJ_TEST(
    "client-initiated WebSocket close reports no error when the peer disconnects before dispatch") {
  for (bool disconnectBeforeDispatch: {false, true}) {
    ClosingWebSocket test(CloseReply::AUTOMATIC, CloseInitiator::CLIENT);

    {
      // Block JavaScript delivery while native I/O continues. Completing the outgoing Close first
      // queues its success continuation ahead of delivery of the peer's reply Close.
      auto inputLock =
          test.fixture.getActor().getInputGate().wait(nullptr).wait(test.fixture.getWaitScope());
      auto message = test.peer.socket->receive().wait(test.fixture.getWaitScope());
      auto& close = KJ_ASSERT_NONNULL(message.tryGet<kj::WebSocket::Close>());
      KJ_EXPECT(close.code == 1000);
      KJ_EXPECT(close.reason == "normal shutdown");
      test.fixture.pollEventLoop();

      test.peer.socket->close(close.code, close.reason).wait(test.fixture.getWaitScope());
      // For a client-initiated Close, the HttpClient adapter holds receive() until the upgrade
      // request completes. Let the read loop reach the input gate before ending the transport.
      test.peer.upgradeDone->fulfill();
      test.fixture.pollEventLoop();
      if (disconnectBeforeDispatch) {
        test.peer.socket = nullptr;
        test.fixture.pollEventLoop();
      }
      KJ_ASSERT(test.events() == "");
    }

    test.fixture.pollEventLoop();
    // The control leaves the transport open until the clean Close has been dispatched.
    KJ_ASSERT(test.peer.barrier.get() != nullptr);
    test.peer.socket = nullptr;
    test.fixture.pollEventLoop();
    KJ_EXPECT(test.finish() == cleanCloseEvent(CloseReply::AUTOMATIC), disconnectBeforeDispatch);
  }
}

KJ_TEST("a delayed data pump callback leaves disconnect reporting to the pump writing Close") {
  for (bool closeSucceeds: {false, true}) {
    ClosingWebSocket test(CloseReply::AUTOMATIC, CloseInitiator::NONE);
    auto& waitScope = test.fixture.getWaitScope();
    auto& gate = test.fixture.getActor().getInputGate();

    // Queue the message handler, a second input lock, then the data pump's success callback.
    // The handler calls close() after the data pump exits, so Close starts a new pump.
    kj::Maybe<InputGate::Lock> firstLock = gate.wait(nullptr).wait(waitScope);
    test.peer.socket->send("please close"_kj).wait(waitScope);
    test.fixture.pollEventLoop();
    auto secondLock = gate.wait(nullptr);
    auto message = test.peer.socket->receive().wait(waitScope);
    KJ_ASSERT(KJ_ASSERT_NONNULL(message.tryGet<kj::String>()) == "ready");
    test.fixture.pollEventLoop();
    firstLock = kj::none;

    {
      auto lock = secondLock.wait(waitScope);
      // Send the peer's Close before reading the Worker's Close. The HTTP adapter then holds
      // the Worker's Close write on upgradeDone while the peer disconnects.
      test.peer.socket->close(1000, "normal shutdown").wait(waitScope);
      test.fixture.pollEventLoop();
      auto reply = test.peer.socket->receive().wait(waitScope);
      KJ_ASSERT(reply.is<kj::WebSocket::Close>());
      test.peer.socket = nullptr;
      test.fixture.pollEventLoop();
    }

    // The data callback runs before JavaScript receives the peer's Close.
    test.fixture.pollEventLoop();
    auto closeEvent = cleanCloseEvent(CloseReply::AUTOMATIC);
    KJ_EXPECT(test.events() == closeEvent, closeSucceeds);
    if (closeSucceeds) {
      test.peer.upgradeDone->fulfill();
    } else {
      test.peer.upgradeDone->reject(KJ_EXCEPTION(DISCONNECTED, "peer reset"));
    }
    test.fixture.pollEventLoop();
    KJ_EXPECT(test.finish() == kj::str(closeEvent, closeSucceeds ? "" : "error:3;", "final:3;"));
  }
}

KJ_TEST("half-open WebSocket reports losing its write side after receiving the peer's Close") {
  for (bool receiveData: {false, true}) {
    ClosingWebSocket test(CloseReply::MANUAL, CloseInitiator::NONE);
    auto& waitScope = test.fixture.getWaitScope();
    test.peer.socket->close(1000, "normal shutdown").wait(waitScope);
    test.fixture.pollEventLoop();
    auto closeEvent = cleanCloseEvent(CloseReply::MANUAL);
    KJ_ASSERT(test.peer.barrier.get() != nullptr);
    KJ_ASSERT(test.events() == closeEvent);

    {
      // Keep the pump's JavaScript continuation pending until the peer disconnects. Reading
      // the data lets the write complete successfully. Otherwise the write itself fails.
      auto inputLock = test.fixture.getActor().getInputGate().wait(nullptr).wait(waitScope);
      if (receiveData) {
        auto message = test.peer.socket->receive().wait(waitScope);
        KJ_ASSERT(KJ_ASSERT_NONNULL(message.tryGet<kj::String>()) == "half-open data");
        test.fixture.pollEventLoop();
      }
      test.peer.socket = nullptr;
      test.fixture.pollEventLoop();
    }
    test.fixture.pollEventLoop();
    KJ_EXPECT(test.finish() == kj::str(closeEvent, "error:3;"), receiveData);
  }
}

KJ_TEST("outbound WebSocket emits no further events when a data write succeeds after read loss") {
  for (bool disconnectBeforeDispatch: {false, true}) {
    ClosingWebSocket test(CloseReply::AUTOMATIC, CloseInitiator::NONE);

    // The peer ends its sending direction, but can still receive the Worker's pending write.
    test.peer.socket->disconnect();
    test.fixture.pollEventLoop();
    KJ_ASSERT(test.peer.barrier.get() != nullptr);
    auto terminalEvents = test.events();

    {
      kj::Maybe<InputGate::Lock> inputLock;
      if (disconnectBeforeDispatch) {
        // Hold the write's success callback until the peer stops accepting writes.
        inputLock =
            test.fixture.getActor().getInputGate().wait(nullptr).wait(test.fixture.getWaitScope());
      }
      auto message = test.peer.socket->receive().wait(test.fixture.getWaitScope());
      KJ_ASSERT(KJ_ASSERT_NONNULL(message.tryGet<kj::String>()) == "ready");
      if (disconnectBeforeDispatch) {
        test.fixture.pollEventLoop();
        test.peer.socket = nullptr;
        test.fixture.pollEventLoop();
      }
    }
    test.fixture.pollEventLoop();
    test.peer.socket = nullptr;
    test.fixture.pollEventLoop();
    KJ_EXPECT(test.finish() == kj::str(terminalEvents, "final:3;"), disconnectBeforeDispatch);
  }
}

// A Durable Object that accepts the server end of a WebSocketPair for hibernation, records that
// end's error events and its close events, and replies to the peer's Close. With an X-Close
// header, the server end instead starts closing immediately. A message precedes each Close, so
// the peer decides when the Close leaves the outgoing pump by reading that message.
constexpr kj::StringPtr HIBERNATABLE_WEB_SOCKET_SOURCE = R"SCRIPT(
  import { DurableObject } from "cloudflare:workers";
  globalThis.events = "";
  export default class extends DurableObject {
    fetch(request) {
      const [client, server] = Object.values(new WebSocketPair());
      this.ctx.acceptWebSocket(server);
      server.addEventListener("error", (event) => {
        globalThis.events += `error:${event.message};`;
      });
      if (request.headers.get("X-Close") !== null) {
        this.clientClosed = true;
        server.send("last");
        server.close(1000, "normal shutdown");
      }
      return new Response(null, { status: 101, webSocket: client });
    }
    webSocketClose(ws, code, reason, wasClean) {
      globalThis.events += `close:${code}:${reason}:${wasClean};`;
      if (!this.clientClosed) {
        ws.send("last");
        ws.close(code, reason);
      }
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

class WebSocketResponse final: public kj::HttpService::Response {
 public:
  explicit WebSocketResponse(kj::Own<kj::WebSocket> webSocket): webSocket(kj::mv(webSocket)) {}

  kj::Own<kj::AsyncOutputStream> send(uint statusCode,
      kj::StringPtr statusText,
      const kj::HttpHeaders& headers,
      kj::Maybe<uint64_t> expectedBodySize) override {
    KJ_FAIL_REQUIRE("request unexpectedly did not return a WebSocket", statusCode);
  }

  kj::Own<kj::WebSocket> acceptWebSocket(const kj::HttpHeaders& headers) override {
    return kj::mv(webSocket);
  }

 private:
  kj::Own<kj::WebSocket> webSocket;
};

// An upgrade request to HIBERNATABLE_WEB_SOCKET_SOURCE whose client end is coupled to `peer`.
class HibernatableWebSocketRequest {
 public:
  explicit HibernatableWebSocketRequest(CloseInitiator initiator)
      : loopback(kj::refcounted<FixtureLoopback>()),
        fixture(TestFixture::SetupParams{
          .mainModuleSource = HIBERNATABLE_WEB_SOCKET_SOURCE,
          .actorId = Worker::Actor::Id(kj::str("hibernatable-close")),
          .actorClassName = "default"_kj,
          .useRealTimers = false,
          .actorLoopback = kj::addRef(*loopback),
        }),
        headers(headerTable),
        pipe(kj::newTwoWayPipe()),
        response(kj::newWebSocket(kj::mv(pipe.ends[0]), kj::none)),
        peer(kj::newWebSocket(kj::mv(pipe.ends[1]), kj::none)) {
    loopback->fixture = fixture;
    auto& actor = fixture.getActor();
    actor.setHibernationManager(
        kj::rc<LegacyHibernationManagerImpl>(actor.getLoopback(), /*eventType=*/0));
    entrypoint = fixture.makeWorkerEntrypoint();

    headers.setPtr(kj::HttpHeaderId::UPGRADE, "websocket");
    if (initiator == CloseInitiator::CLIENT) {
      headers.addPtrPtr("X-Close", "1");
    }
    request =
        entrypoint
            ->request(kj::HttpMethod::GET, "https://example.com", headers, requestBody, response)
            .eagerlyEvaluate(nullptr);
    fixture.pollEventLoop();

    // The coupling delivers the peer's first message through a different path from later ones,
    // one which does not end the pump at a Close. Send a message first, as most peers do.
    peer->send("hello"_kj).wait(fixture.getWaitScope());
    fixture.pollEventLoop();
  }

  kj::Promise<InputGate::Lock> waitForInputGate() {
    return fixture.getActor().getInputGate().wait(nullptr);
  }

  // Receives the server end's last message and then its Close, which leaves the server's outgoing
  // pump only once the message has been read.
  void receiveClose() {
    auto message = peer->receive().wait(fixture.getWaitScope());
    KJ_ASSERT(KJ_ASSERT_NONNULL(message.tryGet<kj::String>()) == "last");
    message = peer->receive().wait(fixture.getWaitScope());
    auto& close = KJ_ASSERT_NONNULL(message.tryGet<kj::WebSocket::Close>());
    KJ_EXPECT(close.code == 1000);
    KJ_EXPECT(close.reason == "normal shutdown");
    fixture.pollEventLoop();
  }

  // Ends the request, which can fail with the disconnect, and returns the events that its
  // WebSocket dispatched.
  kj::String finish() {
    peer = nullptr;
    fixture.pollEventLoop();
    KJ_IF_SOME(exception,
        kj::runCatchingExceptions([&]() { request.wait(fixture.getWaitScope()); })) {
      KJ_EXPECT(exception.getType() == kj::Exception::Type::DISCONNECTED, exception);
    }
    fixture.pollEventLoop();
    return getJsEvents(fixture);
  }

  kj::Own<FixtureLoopback> loopback;
  TestFixture fixture;
  kj::Own<WorkerInterface> entrypoint;
  kj::HttpHeaderTable headerTable;
  kj::HttpHeaders headers;
  kj::NullStream requestBody;
  kj::TwoWayPipe pipe;
  WebSocketResponse response;
  kj::Own<kj::WebSocket> peer;
  kj::Promise<void> request = nullptr;
};

// Fail the pending text send independently of receive() and whenAborted().
class WebSocketWithFailingWrite final: public ForwardingWebSocket {
 public:
  WebSocketWithFailingWrite(kj::Own<kj::WebSocket> inner, kj::Canceler& writeCanceler)
      : ForwardingWebSocket(kj::mv(inner)),
        writeCanceler(writeCanceler) {}

  using ForwardingWebSocket::send;
  kj::Promise<void> send(kj::ArrayPtr<const char> message) override {
    return writeCanceler.wrap(ForwardingWebSocket::send(message));
  }

  kj::Promise<void> whenAborted() override {
    return kj::NEVER_DONE;
  }

 private:
  kj::Canceler& writeCanceler;
};

enum class DisconnectCase { PEER_ABORT, HALF_CLOSE, WRITE_FAILURE };

void checkDisconnect(DisconnectCase scenario) {
  kj::Canceler writeCanceler;
  auto loopback = kj::refcounted<FixtureLoopback>();
  TestFixture fixture(TestFixture::SetupParams{
    .mainModuleSource = R"SCRIPT(
      import { DurableObject } from "cloudflare:workers";
      globalThis.events = "";
      export default class extends DurableObject {
        webSocketClose(ws, code) {
          globalThis.events += code + "/" + ws.readyState;
          ws.close(1000, "reply");
          globalThis.events += "/" + ws.readyState;
        }
      }
    )SCRIPT"_kj,
    .actorId = Worker::Actor::Id(kj::str("abort-state")),
    .actorClassName = "default"_kj,
    .useRealTimers = false,
    .actorLoopback = kj::addRef(*loopback),
  });
  loopback->fixture = fixture;
  auto& actor = fixture.getActor();
  auto hm = kj::rc<LegacyHibernationManagerImpl>(actor.getLoopback(), 0);
  actor.setHibernationManager(hm.addRef());
  auto context = fixture.newIoContext();
  actor.setIoContext(kj::addRef(*context));
  auto request = fixture.newIncomingRequest(*context);
  auto pipe = kj::newWebSocketPipe();
  bool pending = scenario == DisconnectCase::WRITE_FAILURE;
  fixture.enterContext(*request, [&](const TestFixture::Environment& env) {
    auto endpoint = kj::mv(pipe.ends[1]);
    if (scenario == DisconnectCase::WRITE_FAILURE) {
      endpoint = kj::heap<WebSocketWithFailingWrite>(kj::mv(endpoint), writeCanceler);
    }
    auto ws = env.js.alloc<WebSocket>(env.js, kj::mv(endpoint));
    hm->acceptWebSocket(ws.addRef(), nullptr);
    if (pending) ws->send(env.js, env.js.str("pending"_kj));
  });

  fixture.pollEventLoop();
  KJ_ASSERT(context->hasPendingWebSocketPumps() == pending);
  if (scenario == DisconnectCase::HALF_CLOSE) {
    // The manager's receive() reports DISCONNECTED, but the peer can still receive the reply.
    pipe.ends[0]->disconnect();
    fixture.pollEventLoop();
    KJ_EXPECT(getJsEvents(fixture) == "1006/2/3");
    auto reply = pipe.ends[0]->receive();
    KJ_ASSERT(reply.poll(fixture.getWaitScope()));
    KJ_EXPECT(reply.wait(fixture.getWaitScope()).get<kj::WebSocket::Close>().reason == "reply");
  } else {
    if (scenario == DisconnectCase::WRITE_FAILURE) {
      // Let the pump observe the write failure before the peer ends the read loop.
      KJ_ASSERT(!writeCanceler.isEmpty());
      writeCanceler.cancel(KJ_EXCEPTION(DISCONNECTED, "test write failure"));
      fixture.pollEventLoop();
      KJ_ASSERT(!context->hasPendingWebSocketPumps());
      pipe.ends[0]->disconnect();
    } else {
      pipe.ends[0]->abort();
    }
    fixture.pollEventLoop();
    KJ_EXPECT(getJsEvents(fixture) == "1006/3/3");
  }
  fixture.drainAndDestroy(kj::mv(request));
}

KJ_TEST("hibernatable WebSocket is CLOSED on peer abort without a pending write") {
  checkDisconnect(DisconnectCase::PEER_ABORT);
}

KJ_TEST("hibernatable WebSocket can reply after the peer half-closes") {
  checkDisconnect(DisconnectCase::HALF_CLOSE);
}

KJ_TEST("hibernatable WebSocket is CLOSED in the Close handler after a pending write fails") {
  checkDisconnect(DisconnectCase::WRITE_FAILURE);
}

KJ_TEST("a retained hibernatable WebSocket keeps its attachment after terminal release") {
  HibernatableWebSocketRequest test(CloseInitiator::PEER);
  auto& actor = test.fixture.getActor();
  auto hm = KJ_ASSERT_NONNULL(actor.getHibernationManager());
  auto request = test.fixture.newIncomingRequest(KJ_ASSERT_NONNULL(actor.getIoContext()));
  kj::Maybe<jsg::Ref<WebSocket>> retained;
  test.fixture.enterContext(*request, [&](const TestFixture::Environment& env) {
    auto sockets = hm->getWebSockets(env.js, kj::none);
    KJ_ASSERT(sockets.size() == 1);
    sockets[0]->serializeAttachment(env.js, env.js.str("retained"_kj));
    retained = kj::mv(sockets[0]);
  });

  test.peer->close(1000, "normal shutdown").wait(test.fixture.getWaitScope());
  test.receiveClose();
  KJ_ASSERT(test.finish() == "close:1000:normal shutdown:true;");
  KJ_ASSERT(hm->getWebSocketCount() == 0);
  test.fixture.enterContext(*request, [&](const TestFixture::Environment& env) {
    auto& ws = KJ_ASSERT_NONNULL(retained);
    KJ_ASSERT(ws->isReleased());
    auto value = KJ_ASSERT_NONNULL(ws->deserializeAttachment(env.js));
    KJ_EXPECT(value.strictEquals(env.js.str("retained"_kj)));
    retained = kj::none;
  });
  test.fixture.drainAndDestroy(kj::mv(request));
}

KJ_TEST("hibernatable WebSocket reports no error when the peer disconnects after a clean close") {
  HibernatableWebSocketRequest test(CloseInitiator::PEER);
  test.peer->close(1000, "normal shutdown").wait(test.fixture.getWaitScope());
  test.fixture.pollEventLoop();
  KJ_ASSERT(getJsEvents(test.fixture) == "close:1000:normal shutdown:true;");

  {
    // Once the server's reply Close has crossed the coupling in both directions, the coupling ends
    // and the server end observes the disconnect. The input gate holds the outgoing pump's success
    // continuation until then.
    auto inputLock = test.waitForInputGate().wait(test.fixture.getWaitScope());
    test.receiveClose();
  }

  test.fixture.pollEventLoop();
  KJ_EXPECT(test.finish() == "close:1000:normal shutdown:true;");
}

KJ_TEST("client-initiated hibernatable WebSocket close reports no error when the peer disconnects "
        "before dispatch") {
  HibernatableWebSocketRequest test(CloseInitiator::CLIENT);

  {
    // The server's Close completes its outgoing pump, and then the peer's reply ends the coupling,
    // so the server end observes the disconnect. The input gate holds both the pump's success
    // continuation and the webSocketClose() event meanwhile.
    auto inputLock = test.waitForInputGate().wait(test.fixture.getWaitScope());
    test.receiveClose();
    test.peer->close(1000, "normal shutdown").wait(test.fixture.getWaitScope());
    test.fixture.pollEventLoop();
    KJ_ASSERT(getJsEvents(test.fixture) == "");
  }

  test.fixture.pollEventLoop();
  KJ_EXPECT(test.finish() == "close:1000:normal shutdown:true;");
}

}  // namespace
}  // namespace workerd::api
