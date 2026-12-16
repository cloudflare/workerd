#include "global-scope.h"
#include "js-streams-bridge.h"
#include "sockets.h"

#include <workerd/io/io-context.h>
#include <workerd/io/worker-interface.h>
#include <workerd/io/worker.h>
#include <workerd/tests/test-fixture.h>

#include <capnp/message.h>
#include <kj/test.h>

#include <cerrno>

namespace workerd::api {
namespace {

// Minimal WorkerInterface that tracks when connect() is called and exposes the pipe.
class MockConnectWorkerInterface final: public WorkerInterface {
 public:
  MockConnectWorkerInterface(
      bool& connectCalled, kj::HttpHeaderTable& headerTable, kj::Maybe<kj::AsyncIoStream&>& pipeEnd)
      : connectCalled(connectCalled),
        headerTable(headerTable),
        pipeEnd(pipeEnd) {}

  kj::Promise<void> connect(kj::StringPtr host,
      const kj::HttpHeaders& headers,
      kj::AsyncIoStream& connection,
      ConnectResponse& response,
      kj::HttpConnectSettings settings) override {
    connectCalled = true;
    pipeEnd = connection;
    kj::HttpHeaders responseHeaders(headerTable);
    response.accept(200, "OK"_kj, responseHeaders);
    return kj::NEVER_DONE;
  }

  kj::Promise<void> request(kj::HttpMethod method,
      kj::StringPtr url,
      const kj::HttpHeaders& headers,
      kj::AsyncInputStream& requestBody,
      kj::HttpService::Response& response) override {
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
  bool& connectCalled;
  kj::HttpHeaderTable& headerTable;
  kj::Maybe<kj::AsyncIoStream&>& pipeEnd;
};

struct ConnectTestIoChannelFactory final: public TestFixture::DummyIoChannelFactory {
  ConnectTestIoChannelFactory(TimerChannel& timer,
      bool& connectCalled,
      kj::HttpHeaderTable& headerTable,
      kj::Maybe<kj::AsyncIoStream&>& pipeEnd)
      : DummyIoChannelFactory(timer),
        connectCalled(connectCalled),
        headerTable(headerTable),
        pipeEnd(pipeEnd) {}

  kj::Own<WorkerInterface> startSubrequest(uint channel, SubrequestMetadata metadata) override {
    return kj::heap<MockConnectWorkerInterface>(connectCalled, headerTable, pipeEnd);
  }

  void abortIsolate(kj::StringPtr reason) override {
    JSG_FAIL_REQUIRE(Error, "abortIsolate() is not implemented for this runtime.");
  }

  bool& connectCalled;
  kj::HttpHeaderTable& headerTable;
  kj::Maybe<kj::AsyncIoStream&>& pipeEnd;
};

// Turn-based timeout: resolves after n event loop turns, returning 0.
kj::Promise<size_t> turnTimeout(int n) {
  for (int i = 0; i < n; i++) {
    co_await kj::evalLater([]() {});
  }
  co_return 0;
}

struct AsyncSendState {
  size_t callCount = 0;
  size_t failOnCall = 0;
  kj::Array<kj::byte> observed;
};

class AsyncObservingDatagramChannel final: public DatagramChannel {
 public:
  explicit AsyncObservingDatagramChannel(kj::Weak<AsyncSendState> state): state(kj::mv(state)) {}

  kj::Promise<kj::Maybe<kj::Array<kj::byte>>> receive() override {
    return kj::Promise<kj::Maybe<kj::Array<kj::byte>>>(kj::NEVER_DONE);
  }

  kj::Promise<void> send(kj::ArrayPtr<const kj::byte> datagram) override {
    auto& sendState = KJ_REQUIRE_NONNULL(state.tryGet(), "test state destroyed");
    sendState.callCount++;
    return kj::evalLater([state = state, datagram]() -> kj::Promise<void> {
      auto& sendState = KJ_REQUIRE_NONNULL(state.tryGet(), "test state destroyed");
      if (sendState.callCount == sendState.failOnCall) {
        return JSG_KJ_EXCEPTION(FAILED, Error, "test UDP send failed");
      }
      sendState.observed = kj::heapArray<kj::byte>(datagram);
      return kj::READY_NOW;
    });
  }

 private:
  kj::Weak<AsyncSendState> state;
};

bool socketHasProtocolProperty(CompatibilityFlags::Reader flags) {
  kj::Pin<AsyncSendState> state;
  TestFixture fixture(TestFixture::SetupParams{.featureFlags = flags});
  bool result = false;

  fixture.runInIoContext([&](const TestFixture::Environment& env) {
    auto socket = setupDatagramSocket(
        env.js, kj::heap<AsyncObservingDatagramChannel>(state.addWeak()), kj::none, kj::none);
    auto& handler = KJ_ASSERT_NONNULL(env.js.tryGetTypeHandler<jsg::Ref<Socket>>());
    auto object = KJ_ASSERT_NONNULL(
        jsg::JsValue(handler.wrap(env.js, kj::mv(socket))).tryCast<jsg::JsObject>());
    result = object.has(env.js, "protocol"_kj);
  });

  return result;
}

KJ_TEST("udp_ingress exposes Socket.protocol") {
  capnp::MallocMessageBuilder message;
  auto flags = message.initRoot<CompatibilityFlags>();
  flags.setStreamsJavaScriptControllers(true);
  KJ_EXPECT(!socketHasProtocolProperty(flags.asReader()));

  flags.setUdpIngress(true);
  KJ_EXPECT(socketHasProtocolProperty(flags.asReader()));
}

KJ_TEST("UDP writable stream snapshots bytes before asynchronous send") {
  capnp::MallocMessageBuilder flagsMessage;
  auto flags = flagsMessage.initRoot<CompatibilityFlags>();
  flags.setStreamsJavaScriptControllers(true);
  flags.setUdpIngress(true);
  TestFixture fixture(TestFixture::SetupParams{.featureFlags = flags.asReader()});
  kj::Pin<AsyncSendState> state;

  fixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto socket = setupDatagramSocket(
        env.js, kj::heap<AsyncObservingDatagramChannel>(state.addWeak()), kj::none, kj::none);

    auto data = jsg::JsUint8Array::create(env.js, "before"_kjb);
    auto writePromise = socket->getWritable(env.js).writeForTest(env.js, jsg::JsValue(data));
    env.js.runMicrotasks();
    KJ_REQUIRE(state->callCount == 1);

    data.asArrayPtr().copyFrom("after!"_kjb);
    return env.context.awaitJs(env.js, kj::mv(writePromise));
  });

  KJ_EXPECT(state->observed.asPtr() == "before"_kjb);
}

TestFixture makeUdpCloseFixture(bool useTsStreams) {
  capnp::MallocMessageBuilder flagsMessage;
  auto flags = flagsMessage.initRoot<CompatibilityFlags>();
  flags.setUdpIngress(true);
  flags.setStreamsJavaScriptControllers(true);
  flags.setTypeScriptImplementedStreams(useTsStreams);
  return TestFixture({
    .featureFlags = flags.asReader(),
    .excludedFromAllAutogates = kj::arr(util::AutogateKey::TS_WEB_STREAMS),
  });
}

KJ_TEST("UDP socket close drains queued datagrams") {
  for (bool useTsStreams: {false, true}) {
    KJ_CONTEXT(useTsStreams);
    auto fixture = makeUdpCloseFixture(useTsStreams);
    for (bool startWritableClose: {false, true}) {
      KJ_CONTEXT(startWritableClose);
      kj::Pin<AsyncSendState> state;

      fixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
        KJ_ASSERT(isTypeScriptStreamsEnabled(env.js) == useTsStreams);
        auto socket = setupDatagramSocket(
            env.js, kj::heap<AsyncObservingDatagramChannel>(state.addWeak()), kj::none, kj::none);
        auto& handler = KJ_ASSERT_NONNULL(env.js.tryGetTypeHandler<jsg::Ref<Socket>>());
        auto socketObject = KJ_ASSERT_NONNULL(
            jsg::JsValue(handler.wrap(env.js, socket.addRef())).tryCast<jsg::JsObject>());
        auto readable =
            KJ_ASSERT_NONNULL(JSG_TRY_CAST_OBJECT(socketObject.get(env.js, "readable"_kj)));
        auto reader = KJ_ASSERT_NONNULL(
            JSG_TRY_CAST_OBJECT(webstreams::invokeMethod(env.js, readable, "getReader"_kj)));
        auto readPromise = KJ_ASSERT_NONNULL(
            JSG_TRY_CAST_PROMISE(webstreams::invokeMethod(env.js, reader, "read"_kj)));

        // The channel never delivers a datagram, so socket.close() must settle this read.
        env.js.runMicrotasks();
        KJ_REQUIRE(readPromise.state() == jsg::PromiseState::PENDING);
        auto readDone =
            env.js.toPromise(readPromise).then(env.js, [](jsg::Lock& js, jsg::Value value) {
          auto result = KJ_ASSERT_NONNULL(JSG_TRY_CAST_OBJECT(jsg::JsValue(value.getHandle(js))));
          KJ_EXPECT(result.get(js, "done"_kj).isTrue());
        });

        auto writable = socket->getWritable(env.js);
        writable.writeForTest(env.js, jsg::JsUint8Array::create(env.js, "first"_kjb))
            .markAsHandled(env.js);
        writable.writeForTest(env.js, jsg::JsUint8Array::create(env.js, "second"_kjb))
            .markAsHandled(env.js);
        if (startWritableClose) {
          writable.forceClose(env.js).markAsHandled(env.js);
        }

        auto closeAndExpectDrained = [&] {
          return socket->close(env.js).then(env.js, [&state](jsg::Lock&) {
            KJ_EXPECT(state->callCount == 2);
            KJ_EXPECT(state->observed.asPtr() == "second"_kjb);
          });
        };
        auto closing = closeAndExpectDrained();
        auto closeAgain = closeAndExpectDrained();
        auto socketClosed = env.js.toVoidPromise(socketObject.get(env.js, "closed"_kj));
        return kj::joinPromises(kj::arr(env.context.awaitJs(env.js, kj::mv(closing)),
            env.context.awaitJs(env.js, kj::mv(closeAgain)),
            env.context.awaitJs(env.js, kj::mv(socketClosed)),
            env.context.awaitJs(env.js, kj::mv(readDone))));
      });
    }
  }
}

KJ_TEST("UDP socket close callers see the same send failure") {
  for (bool useTsStreams: {false, true}) {
    KJ_CONTEXT(useTsStreams);
    auto fixture = makeUdpCloseFixture(useTsStreams);
    kj::Pin<AsyncSendState> state;
    state->failOnCall = 2;

    fixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
      KJ_ASSERT(isTypeScriptStreamsEnabled(env.js) == useTsStreams);
      auto socket = setupDatagramSocket(
          env.js, kj::heap<AsyncObservingDatagramChannel>(state.addWeak()), kj::none, kj::none);
      auto writable = socket->getWritable(env.js);
      writable.writeForTest(env.js, jsg::JsUint8Array::create(env.js, "first"_kjb))
          .markAsHandled(env.js);
      writable.writeForTest(env.js, jsg::JsUint8Array::create(env.js, "second"_kjb))
          .markAsHandled(env.js);

      auto expectFailure = [&](jsg::Promise<void> promise) {
        return env.context.awaitJs(env.js, kj::mv(promise)).then([] {
          KJ_FAIL_EXPECT("UDP close fulfilled despite a failed send");
        }, [](kj::Exception&& error) {
          KJ_EXPECT(error.getDescription().contains("test UDP send failed"));
        });
      };
      auto first = expectFailure(socket->close(env.js));
      auto second = expectFailure(socket->close(env.js));
      return kj::joinPromises(kj::arr(kj::mv(first), kj::mv(second)));
    });

    KJ_EXPECT(state->callCount == 2);
    KJ_EXPECT(state->observed.asPtr() == "first"_kjb);
  }
}

KJ_TEST("UDP writable stream accepts BufferSource and rejects other chunks") {
  capnp::MallocMessageBuilder flagsMessage;
  auto flags = flagsMessage.initRoot<CompatibilityFlags>();
  flags.setStreamsJavaScriptControllers(true);
  flags.setUdpIngress(true);
  TestFixture fixture(TestFixture::SetupParams{.featureFlags = flags.asReader()});

  auto runWrite = [&](auto makeChunk, kj::Maybe<kj::StringPtr> expectedError = kj::none) {
    kj::Pin<AsyncSendState> state;
    bool rejected = false;
    fixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
      auto socket = setupDatagramSocket(
          env.js, kj::heap<AsyncObservingDatagramChannel>(state.addWeak()), kj::none, kj::none);
      auto writePromise = socket->getWritable(env.js).writeForTest(env.js, makeChunk(env.js));
      return env.context.awaitJs(env.js, kj::mv(writePromise)).catch_([&](kj::Exception&& e) {
        KJ_IF_SOME(expected, expectedError) {
          rejected = true;
          KJ_EXPECT(e.getDescription().contains(expected));
        } else {
          kj::throwFatalException(kj::mv(e));
        }
      });
    });
    KJ_EXPECT(rejected == (expectedError != kj::none));
    return kj::mv(*state);
  };

  {
    auto result = runWrite(
        [](jsg::Lock& js) { return jsg::JsValue(jsg::JsArrayBuffer::create(js, "ab-data"_kjb)); });
    KJ_EXPECT(result.observed.asPtr() == "ab-data"_kjb);
  }
  {
    auto result = runWrite([](jsg::Lock& js) {
      auto ab = jsg::JsArrayBuffer::create(js, "ab-data"_kjb);
      return jsg::JsValue(ab.newUint8View(3, 4));
    });
    KJ_EXPECT(result.observed.asPtr() == "data"_kjb);
  }
  {
    auto result =
        runWrite([](jsg::Lock& js) { return jsg::JsValue(jsg::JsUint8Array::create(js, 0)); });
    KJ_EXPECT(result.callCount == 1);
    KJ_EXPECT(result.observed.size() == 0);
  }
  {
    auto result = runWrite([](jsg::Lock& js) { return jsg::JsValue(js.str("nope"_kj)); },
        "ArrayBuffer or ArrayBufferView"_kj);
    KJ_EXPECT(result.callCount == 0);
  }
  {
    auto result = runWrite(
        [](jsg::Lock& js) { return jsg::JsValue(js.obj()); }, "ArrayBuffer or ArrayBufferView"_kj);
    KJ_EXPECT(result.callCount == 0);
  }
}

// The output-gate write test body, run against both stream backends: with useTsStreams
// the typescript_implemented_streams compat flag is enabled and the socket's streams are
// TypeScript-implemented.
void runSocketWriteOutputGateTest(bool useTsStreams) {
  bool connectCalled = false;
  kj::HttpHeaderTable headerTable;
  kj::Maybe<kj::AsyncIoStream&> pipeEnd;

  capnp::MallocMessageBuilder flagsMessage;
  auto flags = flagsMessage.initRoot<CompatibilityFlags>();
  flags.setUdpIngress(true);
  flags.setTypeScriptImplementedStreams(useTsStreams);

  Worker::Actor::Id actorId = kj::str("test-actor-write");
  TestFixture fixture(TestFixture::SetupParams{
    .featureFlags = flags.asReader(),
    .actorId = kj::mv(actorId),
    .useRealTimers = false,
    .ioChannelFactory = kj::Function<kj::Rc<IoChannelFactory>(TimerChannel&)>(
        [&](TimerChannel& timer) -> kj::Rc<IoChannelFactory> {
    return kj::rc<ConnectTestIoChannelFactory>(timer, connectCalled, headerTable, pipeEnd);
  }),
  });

  static constexpr kj::StringPtr errorsToIgnore[] = {
    "failed to invoke drain()"_kj,
    "no subrequests"_kj,
  };

  fixture.runInIoContext(kj::Function<kj::Promise<void>(const TestFixture::Environment&)>(
                             [&](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto& actor = env.context.getActorOrThrow();

    // Step 1: Connect before locking the gate so the pipe is established.
    auto socket = connectImpl(env.js, kj::none, kj::str("localhost:1234"), kj::none);
    {
      auto& handler = KJ_ASSERT_NONNULL(env.js.tryGetTypeHandler<jsg::Ref<Socket>>());
      auto object = KJ_ASSERT_NONNULL(
          jsg::JsValue(handler.wrap(env.js, socket.addRef())).tryCast<jsg::JsObject>());
      KJ_EXPECT(object.get(env.js, "protocol"_kj).toString(env.js) == "tcp"_kj);
      KJ_EXPECT(!object.has(env.js, "proxyTo"_kj));
    }
    env.js.runMicrotasks();

    // Prepare write data and lock gate BEFORE any co_await (Worker lock still held).
    auto paf = kj::newPromiseAndFulfiller<void>();
    auto blocker = actor.getOutputGate().lockWhile(kj::mv(paf.promise), nullptr);
    jsg::JsValue jsBuffer = jsg::JsUint8Array::create(env.js, "hi"_kjb);
    socket->getWritable(env.js).writeForTest(env.js, jsBuffer).markAsHandled(env.js);

    // Connect can be deferred by other pending output locks. Wait for it.
    // After co_await, Worker lock is released -- no V8 calls allowed.
    for (int i = 0; i < 10 && pipeEnd == kj::none; i++) {
      co_await kj::evalLater([]() {});
    }
    KJ_ASSERT(connectCalled);
    auto& pipe = KJ_ASSERT_NONNULL(pipeEnd);

    // Step 4: Race tryRead against a turn-based timeout. The output gate is locked,
    // so the write drain is stuck on outputLock — data cannot reach the pipe.
    auto buf = kj::heapArray<kj::byte>(2);
    auto bytesRead =
        co_await pipe.tryRead(buf.begin(), 1, buf.size()).exclusiveJoin(turnTimeout(20));
    KJ_EXPECT(bytesRead == 0, "read must time out while output gate is locked");

    // Step 5: Release the gate.
    paf.fulfiller->fulfill();

    // Step 6: Read again — data should arrive now.
    bytesRead = co_await pipe.tryRead(buf.begin(), 1, buf.size());
    KJ_EXPECT(bytesRead == 2, "read must succeed after output gate releases");
    KJ_EXPECT(buf[0] == 'h');
    KJ_EXPECT(buf[1] == 'i');
  }),
      errorsToIgnore);
}

KJ_TEST("socket writes are blocked by output gate") {
  runSocketWriteOutputGateTest(false);
}

KJ_TEST("socket writes are blocked by output gate (TypeScript streams)") {
  runSocketWriteOutputGateTest(true);
}

// Connect deferral test runs last -- its drain errors fire during process exit.
KJ_TEST("connectImpl defers connect until output gate clears") {
  bool connectCalled = false;
  kj::HttpHeaderTable headerTable;
  kj::Maybe<kj::AsyncIoStream&> pipeEnd;

  Worker::Actor::Id actorId = kj::str("test-actor");
  TestFixture fixture(TestFixture::SetupParams{
    .actorId = kj::mv(actorId),
    .useRealTimers = false,
    .ioChannelFactory = kj::Function<kj::Rc<IoChannelFactory>(TimerChannel&)>(
        [&](TimerChannel& timer) -> kj::Rc<IoChannelFactory> {
    return kj::rc<ConnectTestIoChannelFactory>(timer, connectCalled, headerTable, pipeEnd);
  }),
  });

  static constexpr kj::StringPtr errorsToIgnore[] = {
    "failed to invoke drain()"_kj,
    "no subrequests"_kj,
  };

  fixture.runInIoContext(kj::Function<kj::Promise<void>(const TestFixture::Environment&)>(
                             [&](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto& actor = env.context.getActorOrThrow();
    auto paf = kj::newPromiseAndFulfiller<void>();
    auto blocker = actor.getOutputGate().lockWhile(kj::mv(paf.promise), nullptr);

    auto socket = connectImpl(env.js, kj::none, kj::str("localhost:1234"), kj::none);

    co_await kj::evalLater([]() {});
    KJ_EXPECT(!connectCalled, "connect must not happen while output gate is locked");
    paf.fulfiller->fulfill();
    co_await kj::evalLater([]() {});
    KJ_EXPECT(connectCalled, "connect must happen after output gate releases");
  }),
      errorsToIgnore);
}

kj::StringPtr errnoFor(kj::StringPtr description) {
  return KJ_ASSERT_NONNULL(connectErrnoName(KJ_EXCEPTION(DISCONNECTED, description)));
}

KJ_TEST("os error codes map to errno names") {
#if _WIN32
  constexpr int refused = 10061, reset = 10054, timedOut = 10060, hostUnreach = 10065,
                netUnreach = 10051;
  KJ_EXPECT(errnoFor("No such host is known. (os error 11001)") == "ENOTFOUND");
  KJ_EXPECT(errnoFor("The requested name is valid, but no data of the requested type was found. "
                     "(os error 11004)") == "ENOTFOUND");
  KJ_EXPECT(errnoFor("This is usually a temporary error. (os error 11002)") == "EAI_AGAIN");
#else
  constexpr int refused = ECONNREFUSED, reset = ECONNRESET, timedOut = ETIMEDOUT,
                hostUnreach = EHOSTUNREACH, netUnreach = ENETUNREACH;
  KJ_EXPECT(errnoFor(kj::str("whatever text (os error ", EPIPE, ")")) == "EPIPE");
#endif
  KJ_EXPECT(errnoFor(kj::str("whatever text (os error ", refused, ")")) == "ECONNREFUSED");
  KJ_EXPECT(errnoFor(kj::str("whatever text (os error ", reset, ")")) == "ECONNRESET");
  KJ_EXPECT(errnoFor(kj::str("whatever text (os error ", timedOut, ")")) == "ETIMEDOUT");
  KJ_EXPECT(errnoFor(kj::str("whatever text (os error ", hostUnreach, ")")) == "EHOSTUNREACH");
  KJ_EXPECT(errnoFor(kj::str("whatever text (os error ", netUnreach, ")")) == "ENETUNREACH");
  KJ_EXPECT(connectErrnoName(KJ_EXCEPTION(FAILED, "Permission denied (os error 13)")) == kj::none);
  KJ_EXPECT(connectErrnoName(KJ_EXCEPTION(FAILED, "(os error )")) == kj::none);
  // Congruent to `refused` modulo 2^32, so wrapping instead of rejecting would misclassify it.
  auto wrapped = kj::str("(os error ", 4294967296ull + refused, ")");
  KJ_EXPECT(connectErrnoName(KJ_EXCEPTION(FAILED, wrapped)) == kj::none);
}

KJ_TEST("connect failure exceptions map to errno names") {
  KJ_EXPECT(errnoFor("connect(): Connection refused; address = 127.0.0.1:1") == "ECONNREFUSED");
  KJ_EXPECT(errnoFor("read(fd, buffer, maxBytes): Connection reset by peer") == "ECONNRESET");
  KJ_EXPECT(errnoFor("write(fd, buffer, size): Broken pipe") == "EPIPE");
  KJ_EXPECT(errnoFor("connect(): Connection timed out") == "ETIMEDOUT");
  KJ_EXPECT(errnoFor("connect(): Operation timed out") == "ETIMEDOUT");
  KJ_EXPECT(errnoFor("connect(): No route to host") == "EHOSTUNREACH");
  KJ_EXPECT(errnoFor("connect(): Network is unreachable") == "ENETUNREACH");
  KJ_EXPECT(errnoFor("DNS lookup failed.; params.host = nope.invalid; "
                     "gai_strerror(status) = Name or service not known") == "ENOTFOUND");
  KJ_EXPECT(
      errnoFor("failed to lookup address information: Name or service not known") == "ENOTFOUND");
  KJ_EXPECT(
      errnoFor("failed to lookup address information: Temporary failure in name resolution") ==
      "EAI_AGAIN");
  KJ_EXPECT(errnoFor("DNS lookup failed.; gai_strerror(status) = Try again") == "EAI_AGAIN");
  KJ_EXPECT(connectErrnoName(KJ_EXCEPTION(FAILED, "something else went wrong")) == kj::none);
  KJ_EXPECT(connectErrnoName(KJ_EXCEPTION(FAILED, "TLS handshake timed out")) == kj::none);
}

kj::Maybe<kj::StringPtr> errnoForProxyStatus(kj::StringPtr proxyStatus) {
  kj::HttpHeaderTable table;
  kj::HttpHeaders headers(table);
  headers.addPtrPtr("Proxy-Status", proxyStatus);
  return connectErrnoName(headers);
}

KJ_TEST("Proxy-Status error types map to errno names") {
  KJ_EXPECT(KJ_ASSERT_NONNULL(errnoForProxyStatus("Cloudflare-Proxy;error=connection_refused")) ==
      "ECONNREFUSED");
  KJ_EXPECT(KJ_ASSERT_NONNULL(errnoForProxyStatus(
                "proxy; error=\"connection_timeout\"; details=x")) == "ETIMEDOUT");
  KJ_EXPECT(KJ_ASSERT_NONNULL(errnoForProxyStatus("a, b;error=dns_error")) == "ENOTFOUND");
  KJ_EXPECT(KJ_ASSERT_NONNULL(errnoForProxyStatus("p;error=dns_timeout")) == "ENOTFOUND");
  KJ_EXPECT(
      KJ_ASSERT_NONNULL(errnoForProxyStatus("p;error=destination_unavailable")) == "EHOSTUNREACH");
  KJ_EXPECT(KJ_ASSERT_NONNULL(errnoForProxyStatus("p;error=destination_ip_unroutable")) ==
      "EHOSTUNREACH");
  KJ_EXPECT(KJ_ASSERT_NONNULL(errnoForProxyStatus(
                "p;details=\"x; error=dns_error\";error=connection_refused")) == "ECONNREFUSED");
  KJ_EXPECT(KJ_ASSERT_NONNULL(errnoForProxyStatus(
                "p;details=\"upstream error=connection_timeout\";error=connection_refused")) ==
      "ECONNREFUSED");
  KJ_EXPECT(errnoForProxyStatus("Cloudflare-Proxy;error=connection_limit_reached") == kj::none);
  KJ_EXPECT(errnoForProxyStatus("Cloudflare-Proxy") == kj::none);
  KJ_EXPECT(errnoForProxyStatus("p;noterror=connection_refused") == kj::none);
  KJ_EXPECT(errnoForProxyStatus("p;details=\"error=connection_refused\"") == kj::none);
  KJ_EXPECT(errnoForProxyStatus("p;details=\"x;error=connection_refused\"") == kj::none);
  KJ_EXPECT(errnoForProxyStatus("p;details=\"a\\\"b;error=connection_refused\"") == kj::none);
  KJ_EXPECT(errnoForProxyStatus("p;rcode=error=connection_refused") == kj::none);

  kj::HttpHeaderTable table;
  kj::HttpHeaders headers(table);
  headers.addPtrPtr("proxy-status", "p;error=connection_refused");
  KJ_EXPECT(KJ_ASSERT_NONNULL(connectErrnoName(headers)) == "ECONNREFUSED");
  kj::HttpHeaders none(table);
  KJ_EXPECT(connectErrnoName(none) == kj::none);
}

// A connection whose every write fails with `description`, and whose reads never complete.
class FailingWriteStream final: public kj::AsyncIoStream {
 public:
  explicit FailingWriteStream(kj::StringPtr description): description(description) {}

  kj::Promise<size_t> tryRead(void* buffer, size_t minBytes, size_t maxBytes) override {
    return kj::NEVER_DONE;
  }
  kj::Promise<void> write(kj::ArrayPtr<const kj::byte> buffer) override {
    return KJ_EXCEPTION(DISCONNECTED, description);
  }
  kj::Promise<void> write(kj::ArrayPtr<const kj::ArrayPtr<const kj::byte>> pieces) override {
    return KJ_EXCEPTION(DISCONNECTED, description);
  }
  kj::Promise<void> whenWriteDisconnected() override {
    return kj::NEVER_DONE;
  }
  void shutdownWrite() override {}
  void abortRead() override {}

 private:
  kj::StringPtr description;
};

struct StreamErrnos {
  kj::Maybe<kj::StringPtr> read;
  kj::Maybe<kj::StringPtr> write;
};

// The errnos a Socket reports once one write to its connection has failed with `description`.
StreamErrnos errnosAfterFailedWrite(kj::StringPtr description) {
  TestFixture fixture;
  StreamErrnos result;
  fixture.runInIoContext(kj::Function<kj::Promise<void>(const TestFixture::Environment&)>(
      [&](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto socket = setupSocket(env.js, kj::heap<FailingWriteStream>(description), kj::none, kj::none,
        kj::none, kj::heap<kj::TlsStarterCallback>(), SecureTransportKind::OFF, kj::none,
        false /* isDefaultFetchPort */, kj::none);
    // The connection is already open, as for an inbound socket, so writes go out at once.
    socket->handleProxyStatus(env.js, kj::Promise<kj::Maybe<kj::Exception>>(kj::none));
    socket->trackOpenedState(env.js);

    auto written = socket->getWritable(env.js).writeForTest(
        env.js, jsg::JsUint8Array::create(env.js, "hi"_kjb));
    bool failed = co_await env.context.awaitJs(env.js, kj::mv(written)).then([]() {
      return false;
    }, [](kj::Exception&&) { return true; });
    KJ_EXPECT(failed, "the write must fail");
    result = {.read = socket->getReadErrno(), .write = socket->getWriteErrno()};
  }));
  return result;
}

KJ_TEST("a failed write records its errno name") {
  auto errnos = errnosAfterFailedWrite("write(): Broken pipe"_kj);
  KJ_EXPECT(KJ_ASSERT_NONNULL(errnos.write) == "EPIPE"_kj);
  KJ_EXPECT(errnos.read == kj::none);
}

KJ_TEST("a failed write with an unrecognized cause records no errno name") {
  auto errnos = errnosAfterFailedWrite("the peer went away"_kj);
  KJ_EXPECT(errnos.write == kj::none);
  KJ_EXPECT(errnos.read == kj::none);
}

}  // namespace
}  // namespace workerd::api
