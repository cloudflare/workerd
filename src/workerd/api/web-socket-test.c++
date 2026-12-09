// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#include <workerd/io/worker-interface.h>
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
          if (manualReply) {
            ws.close(event.code, event.reason);
          }
          resolve();
        });
        if (clientClose) {
          ws.close(1000, "normal shutdown");
        }
      });
      await fetch("https://peer.example/barrier");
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
// Which end starts closing the WebSocket.
enum class CloseInitiator { PEER, CLIENT };

// The close event that the Worker records for the peer's Close.
kj::String cleanCloseEvent(CloseReply reply) {
  return kj::str("close:1000:normal shutdown:true:", reply == CloseReply::MANUAL ? "2" : "3", ";");
}

// A request whose Worker has opened a WebSocket to `peer`. For a peer-initiated close, both Close
// frames have crossed, but the Worker's close() is still pending. For a client-initiated close,
// the Worker has queued its Close, which the peer has not yet received.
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
        initiator == CloseInitiator::CLIENT ? "client-close" : "");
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

}  // namespace
}  // namespace workerd::api
