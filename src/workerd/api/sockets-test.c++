#include "global-scope.h"
#include "sockets.h"

#include <workerd/io/features.h>
#include <workerd/io/frankenvalue.h>
#include <workerd/io/io-context.h>
#include <workerd/io/worker-interface.h>
#include <workerd/io/worker.h>
#include <workerd/jsg/script.h>
#include <workerd/tests/test-fixture.h>
#include <workerd/util/strong-bool.h>

#include <capnp/message.h>
#include <capnp/rpc-twoparty.h>
#include <kj/test.h>

#include <cerrno>

namespace workerd::api {

WD_STRONG_BOOL(ReadClientEof);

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
  bool called = false;
  size_t callCount = 0;
  bool closed = false;
  bool receiving = false;
  uint sent = 0;
  uint ends = 0;
  kj::Array<kj::byte> observed;
};

class AsyncObservingDatagramChannel final: public DatagramChannel {
 public:
  explicit AsyncObservingDatagramChannel(kj::Weak<AsyncSendState> state): state(kj::mv(state)) {}

  void close() override {
    KJ_REQUIRE_NONNULL(state.tryGet(), "test state destroyed").closed = true;
    canceler.cancel("UDP test channel closed");
  }

  kj::Promise<kj::Maybe<kj::Array<kj::byte>>> receive() override {
    KJ_REQUIRE_NONNULL(state.tryGet(), "test state destroyed").receiving = true;
    return canceler.wrap(kj::Promise<kj::Maybe<kj::Array<kj::byte>>>(kj::NEVER_DONE))
        .attach(kj::defer([state = state] {
      KJ_REQUIRE_NONNULL(state.tryGet(), "test state destroyed").receiving = false;
    }));
  }

  kj::Promise<void> send(kj::ArrayPtr<const kj::byte> datagram) override {
    auto& sendState = KJ_REQUIRE_NONNULL(state.tryGet(), "test state destroyed");
    sendState.called = true;
    sendState.callCount++;
    return kj::evalLater([state = state, datagram]() {
      auto& live = KJ_REQUIRE_NONNULL(state.tryGet(), "test state destroyed");
      ++live.sent;
      live.observed = kj::heapArray<kj::byte>(datagram);
    });
  }

  kj::Promise<void> end() override {
    ++KJ_REQUIRE_NONNULL(state.tryGet(), "test state destroyed").ends;
    return kj::READY_NOW;
  }

 private:
  kj::Weak<AsyncSendState> state;
  kj::Canceler canceler;
};

class EndingDatagramChannel final: public DatagramChannel {
 public:
  explicit EndingDatagramChannel(bool fail): fail(fail) {}

  kj::Promise<kj::Maybe<kj::Array<kj::byte>>> receive() override {
    if (fail) return KJ_EXCEPTION(DISCONNECTED, "jsg.Error: UDP test transport disconnected");
    return kj::Maybe<kj::Array<kj::byte>>(kj::none);
  }

  kj::Promise<void> send(kj::ArrayPtr<const kj::byte>) override {
    return kj::READY_NOW;
  }

 private:
  bool fail;
};

class DelayedUdpSendStream final: public rpc::DatagramStream::Server {
 public:
  DelayedUdpSendStream(kj::Own<kj::PromiseFulfiller<void>> called, kj::Promise<void> result)
      : called(kj::mv(called)),
        result(result.fork()) {}

 private:
  kj::Promise<void> end(EndContext) override {
    return kj::READY_NOW;
  }
  kj::Promise<void> send(SendContext) override {
    called->fulfill();
    return result.addBranch();
  }

  kj::Own<kj::PromiseFulfiller<void>> called;
  kj::ForkedPromise<void> result;
};

class UdpSendTestDispatcher final: public rpc::EventDispatcher::Server {
 public:
  explicit UdpSendTestDispatcher(
      rpc::DatagramStream::Client stream, uint32_t maxDatagramSize = 65507)
      : stream(kj::mv(stream)),
        maxDatagramSize(maxDatagramSize) {}

  rpc::DatagramStream::Client received = nullptr;

 private:
  kj::Promise<void> openUdp(OpenUdpContext context) override {
    received = context.getParams().getReceived();
    context.getResults().setSend(stream);
    context.getResults().setMaxDatagramSize(maxDatagramSize);
    return kj::READY_NOW;
  }

  rpc::DatagramStream::Client stream;
  uint32_t maxDatagramSize;
};

kj::Own<DatagramChannel> openTestUdpChannel(
    rpc::EventDispatcher::Client dispatcher, kj::WaitScope& waitScope) {
  capnp::ByteStreamFactory byteStreamFactory;
  kj::HttpHeaderTable::Builder headerTableBuilder;
  capnp::HttpOverCapnpFactory httpOverCapnpFactory(
      byteStreamFactory, headerTableBuilder, capnp::HttpOverCapnpFactory::LEVEL_2);
  auto headerTable = headerTableBuilder.build();
  auto opened = kj::newPromiseAndFulfiller<kj::Own<DatagramChannel>>();
  auto event =
      kj::refcounted<UdpEgressCustomEvent>(kj::str("example.com:8125"), kj::mv(opened.fulfiller));
  event
      ->sendRpc(httpOverCapnpFactory, byteStreamFactory, getUnsupportedFrankenvalueHandler(),
          kj::mv(dispatcher))
      .wait(waitScope);
  return opened.promise.wait(waitScope);
}

KJ_TEST("Outbound UDP RPC pipelines sends before the backend completes them") {
  kj::EventLoop loop;
  kj::WaitScope waitScope(loop);
  auto called = kj::newPromiseAndFulfiller<void>();
  auto result = kj::newPromiseAndFulfiller<void>();
  rpc::DatagramStream::Client stream =
      kj::heap<DelayedUdpSendStream>(kj::mv(called.fulfiller), kj::mv(result.promise));
  auto pipe = kj::newTwoWayPipe();
  capnp::TwoPartyClient server(*pipe.ends[1],
      rpc::EventDispatcher::Client(kj::heap<UdpSendTestDispatcher>(kj::mv(stream))),
      capnp::rpc::twoparty::Side::SERVER);
  capnp::TwoPartyClient client(*pipe.ends[0]);
  auto channel = openTestUdpChannel(client.bootstrap().castAs<rpc::EventDispatcher>(), waitScope);
  channel->send("packet"_kjb).wait(waitScope);
  called.promise.wait(waitScope);
  // A second send fits in the flow-control window while the backend's first send is blocked.
  auto second = channel->send("packet"_kjb).eagerlyEvaluate(nullptr);
  KJ_REQUIRE(second.poll(waitScope));
  second.wait(waitScope);
  auto ended = channel->end().eagerlyEvaluate(nullptr);
  KJ_EXPECT(!ended.poll(waitScope));
  result.fulfiller->fulfill();
  ended.wait(waitScope);
}

KJ_TEST("Outbound UDP RPC applies backpressure and reports delayed send failures") {
  for (bool fail: {false, true}) {
    kj::EventLoop loop;
    kj::WaitScope waitScope(loop);
    auto called = kj::newPromiseAndFulfiller<void>();
    auto result = kj::newPromiseAndFulfiller<void>();
    rpc::DatagramStream::Client stream =
        kj::heap<DelayedUdpSendStream>(kj::mv(called.fulfiller), kj::mv(result.promise));
    auto pipe = kj::newTwoWayPipe();
    capnp::TwoPartyClient server(*pipe.ends[1],
        rpc::EventDispatcher::Client(kj::heap<UdpSendTestDispatcher>(kj::mv(stream), 1500)),
        capnp::rpc::twoparty::Side::SERVER);
    capnp::TwoPartyClient client(*pipe.ends[0]);
    auto channel = openTestUdpChannel(client.bootstrap().castAs<rpc::EventDispatcher>(), waitScope);
    auto packet = kj::heapArray<kj::byte>(1500);
    uint accepted = 0;
    kj::Promise<void> blocked = nullptr;
    // No backend sends have completed, so the finite RPC window must eventually fill.
    for (; accepted < 512; ++accepted) {
      auto sent = channel->send(packet).eagerlyEvaluate(nullptr);
      if (!sent.poll(waitScope)) {
        blocked = kj::mv(sent);
        break;
      }
      sent.wait(waitScope);
    }
    KJ_REQUIRE(accepted > 1 && accepted < 512, accepted);
    called.promise.wait(waitScope);
    if (fail) {
      result.fulfiller->reject(KJ_EXCEPTION(FAILED, "synthetic UDP send failure"));
      KJ_EXPECT_THROW_MESSAGE("synthetic UDP send failure", blocked.wait(waitScope));
      KJ_EXPECT_THROW_MESSAGE("synthetic UDP send failure", channel->end().wait(waitScope));
    } else {
      result.fulfiller->fulfill();
      blocked.wait(waitScope);
      channel->end().wait(waitScope);
    }
  }
}

KJ_TEST("Outbound UDP RPC rejects a packet above the advertised limit before sending it") {
  kj::EventLoop loop;
  kj::WaitScope waitScope(loop);
  // A broken send capability would fail every RPC. A size error must be raised locally instead.
  rpc::EventDispatcher::Client dispatcher = kj::heap<UdpSendTestDispatcher>(nullptr, 1500);
  auto channel = openTestUdpChannel(dispatcher, waitScope);
  auto packet = kj::heapArray<kj::byte>(1501);
  KJ_EXPECT(channel->getMaxDatagramSize() == 1500);
  KJ_EXPECT_THROW_MESSAGE(
      "UDP payload exceeds the 1500-byte limit.", channel->send(packet).wait(waitScope));
}

KJ_TEST("Outbound UDP RPC receive observes reverse capability release and orderly EOF") {
  kj::EventLoop loop;
  kj::WaitScope waitScope(loop);
  for (bool orderlyEnd: {false, true}) {
    auto server = kj::heap<UdpSendTestDispatcher>(nullptr);
    auto& serverRef = *server;
    rpc::EventDispatcher::Client dispatcher(kj::mv(server));
    auto channel = openTestUdpChannel(dispatcher, waitScope);
    auto received = channel->receive().eagerlyEvaluate(nullptr);
    KJ_EXPECT(!received.poll(waitScope));
    if (orderlyEnd) {
      serverRef.received.endRequest().sendIgnoringResult().wait(waitScope);
    }
    serverRef.received = nullptr;
    KJ_REQUIRE(received.poll(waitScope), "UDP receive did not observe reverse capability release");
    if (orderlyEnd) {
      KJ_EXPECT(received.wait(waitScope) == kj::none);
      KJ_EXPECT(channel->receive().wait(waitScope) == kj::none);
    } else {
      KJ_EXPECT_THROW_MESSAGE("UDP RPC session disconnected", received.wait(waitScope));
      KJ_EXPECT_THROW_MESSAGE("UDP RPC session disconnected", channel->receive().wait(waitScope));
      KJ_EXPECT_THROW_MESSAGE("UDP RPC session disconnected", channel->end().wait(waitScope));
    }
  }
}

KJ_TEST("Outbound UDP RPC transport loss rejects a pending receive without a send") {
  kj::EventLoop loop;
  kj::WaitScope waitScope(loop);
  auto pipe = kj::newTwoWayPipe();
  auto server = kj::heap<capnp::TwoPartyClient>(*pipe.ends[1],
      rpc::EventDispatcher::Client(kj::heap<UdpSendTestDispatcher>(nullptr)),
      capnp::rpc::twoparty::Side::SERVER);
  capnp::TwoPartyClient client(*pipe.ends[0]);
  auto dispatcher = client.bootstrap().castAs<rpc::EventDispatcher>();
  auto channel = openTestUdpChannel(dispatcher, waitScope);
  auto received = channel->receive().eagerlyEvaluate(nullptr);
  KJ_EXPECT(!received.poll(waitScope));
  server = nullptr;
  pipe.ends[1] = nullptr;
  KJ_REQUIRE(received.poll(waitScope), "UDP receive did not observe RPC transport loss");
  KJ_EXPECT_THROW_MESSAGE("UDP RPC session disconnected", received.wait(waitScope));
  KJ_EXPECT_THROW_MESSAGE("UDP RPC session disconnected", channel->receive().wait(waitScope));
  KJ_EXPECT_THROW_MESSAGE(
      "UDP RPC session disconnected", channel->send("packet"_kjb).wait(waitScope));
}

KJ_TEST("UDP reverse-path abort rejects reads while sends remain usable") {
  kj::EventLoop loop;
  kj::WaitScope waitScope(loop);
  auto called = kj::newPromiseAndFulfiller<void>();
  auto server = kj::heap<UdpSendTestDispatcher>(
      kj::heap<DelayedUdpSendStream>(kj::mv(called.fulfiller), kj::READY_NOW));
  auto& peer = *server;
  rpc::EventDispatcher::Client dispatcher(kj::mv(server));
  auto channel = openTestUdpChannel(dispatcher, waitScope);
  auto read = channel->receive().eagerlyEvaluate(nullptr);
  peer.received.abortRequest().sendIgnoringResult().wait(waitScope);
  KJ_EXPECT_THROW_MESSAGE("UDP receive failed", read.wait(waitScope));
  channel->send("after receive failure"_kjb).wait(waitScope);
  called.promise.wait(waitScope);
  channel->end().wait(waitScope);
}

KJ_TEST("Outbound UDP ignores reverse callbacks after the channel is closed") {
  kj::EventLoop loop;
  kj::WaitScope waitScope(loop);
  auto server = kj::heap<UdpSendTestDispatcher>(nullptr);
  auto& peer = *server;
  rpc::EventDispatcher::Client dispatcher(kj::mv(server));
  auto channel = openTestUdpChannel(dispatcher, waitScope);
  channel = nullptr;
  auto send = peer.received.sendRequest();
  send.setDatagram("late"_kjb);
  send.send().wait(waitScope);
  peer.received.endRequest().sendIgnoringResult().wait(waitScope);
  peer.received.abortRequest().sendIgnoringResult().wait(waitScope);
}

jsg::Ref<Socket> setupTestDatagramSocket(jsg::Lock& js,
    kj::Own<DatagramChannel> channel,
    kj::Maybe<kj::String> remoteAddress,
    kj::Maybe<kj::String> localAddress,
    kj::Promise<kj::Maybe<kj::Exception>> status = kj::Maybe<kj::Exception>(kj::none)) {
  return setupDatagramSocket(
      js, kj::mv(channel), kj::mv(remoteAddress), kj::mv(localAddress), kj::mv(status));
}

bool socketHasProtocolProperty(CompatibilityFlags::Reader flags) {
  kj::Pin<AsyncSendState> state;
  TestFixture fixture(TestFixture::SetupParams{.featureFlags = flags});
  bool result = false;

  fixture.runInIoContext([&](const TestFixture::Environment& env) {
    auto socket = setupTestDatagramSocket(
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

  flags.setUdpIngress(false);
  flags.setWorkerdExperimental(true);
  KJ_EXPECT(socketHasProtocolProperty(flags.asReader()));

  flags.setWorkerdExperimental(false);
  flags.setUdpEgress(true);
  KJ_EXPECT(socketHasProtocolProperty(flags.asReader()));
}

void runDatagramSnapshotTest(TestFixture& fixture, bool arrayBuffer) {
  kj::Pin<AsyncSendState> state;

  fixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto socket = setupTestDatagramSocket(
        env.js, kj::heap<AsyncObservingDatagramChannel>(state.addWeak()), kj::none, kj::none);

    auto data = jsg::JsArrayBuffer::create(env.js, "before"_kjb);
    auto chunk = arrayBuffer ? jsg::JsValue(data) : jsg::JsValue(data.newUint8View(0, 6));
    auto writePromise = socket->getWritable(env.js).writeForTest(env.js, chunk);
    env.js.runMicrotasks();
    KJ_REQUIRE(state->called);

    data.asArrayPtr().copyFrom("after!"_kjb);
    return env.context.awaitJs(env.js, kj::mv(writePromise));
  });

  KJ_EXPECT(state->observed.asPtr() == "before"_kjb);
}

KJ_TEST("UDP writable stream accepts BufferSource and rejects other chunks") {
  for (bool outboundEnabled: {false, true}) {
    for (bool tsStreams: {false, true}) {
      capnp::MallocMessageBuilder flagsMessage;
      auto flags = flagsMessage.initRoot<CompatibilityFlags>();
      flags.setStreamsJavaScriptControllers(false);
      flags.setUdpIngress(true);
      flags.setUdpEgress(outboundEnabled);
      flags.setTypeScriptImplementedStreams(tsStreams);
      TestFixture fixture(TestFixture::SetupParams{.featureFlags = flags.asReader()});

      auto runWrite = [&](auto makeChunk, kj::Maybe<kj::StringPtr> expectedError = kj::none) {
        kj::Pin<AsyncSendState> state;
        bool rejected = false;
        fixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
          auto socket = setupTestDatagramSocket(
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
        auto result = runWrite([](jsg::Lock& js) {
          return jsg::JsValue(jsg::JsArrayBuffer::create(js, "ab-data"_kjb));
        });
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
        auto result = runWrite([](jsg::Lock& js) {
          return jsg::JsValue(jsg::JsUint8Array::create(js, 65528));
        }, "65527-byte protocol limit"_kj);
        KJ_EXPECT(result.callCount == 0);
      }
      {
        auto result = runWrite(
            [](jsg::Lock& js) { return jsg::JsValue(jsg::JsArrayBuffer::create(js, size_t{0})); });
        KJ_EXPECT(result.callCount == 1);
        KJ_EXPECT(result.observed.size() == 0);
      }
      {
        auto result = runWrite(
            [](jsg::Lock& js) { return jsg::JsValue(jsg::JsArrayBuffer::create(js, 65527)); });
        KJ_EXPECT(result.callCount == 1);
        KJ_EXPECT(result.observed.size() == 65527);
      }
      {
        auto result = runWrite([](jsg::Lock& js) { return jsg::JsValue(js.str("nope"_kj)); },
            "ArrayBuffer or ArrayBufferView"_kj);
        KJ_EXPECT(result.callCount == 0);
      }
      {
        auto result = runWrite([](jsg::Lock& js) { return jsg::JsValue(js.obj()); },
            "ArrayBuffer or ArrayBufferView"_kj);
        KJ_EXPECT(result.callCount == 0);
      }
    }
  }
}

KJ_TEST("UDP writable stream snapshots bytes before asynchronous send") {
  for (bool outboundEnabled: {false, true}) {
    for (bool tsStreams: {false, true}) {
      capnp::MallocMessageBuilder flagsMessage;
      auto flags = flagsMessage.initRoot<CompatibilityFlags>();
      flags.setStreamsJavaScriptControllers(true);
      flags.setUdpIngress(true);
      flags.setUdpEgress(outboundEnabled);
      flags.setTypeScriptImplementedStreams(tsStreams);
      TestFixture fixture(TestFixture::SetupParams{.featureFlags = flags.asReader()});
      for (bool arrayBuffer: {false, true}) {
        runDatagramSnapshotTest(fixture, arrayBuffer);
      }
    }
  }
}

KJ_TEST("UDP socket close drains queued writes with or without a queued writable close") {
  for (bool tsStreams: {false, true}) {
    capnp::MallocMessageBuilder flagsMessage;
    auto flags = flagsMessage.initRoot<CompatibilityFlags>();
    flags.setStreamsJavaScriptControllers(true);
    flags.setUdpEgress(true);
    flags.setTypeScriptImplementedStreams(tsStreams);
    TestFixture fixture(TestFixture::SetupParams{.featureFlags = flags.asReader()});
    for (bool writerClose: {false, true}) {
      kj::Pin<AsyncSendState> state;
      fixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
        auto socket = setupTestDatagramSocket(
            env.js, kj::heap<AsyncObservingDatagramChannel>(state.addWeak()), kj::none, kj::none);
        auto writable = socket->getWritable(env.js);
        writable.writeForTest(env.js, jsg::JsUint8Array::create(env.js, "first"_kjb))
            .markAsHandled(env.js);
        writable.writeForTest(env.js, jsg::JsUint8Array::create(env.js, "second"_kjb))
            .markAsHandled(env.js);
        if (writerClose) writable.forceClose(env.js).markAsHandled(env.js);
        env.js.runMicrotasks();
        return env.context.awaitJs(env.js, socket->close(env.js));
      });
      KJ_EXPECT(state->sent == 2, tsStreams, writerClose);
      KJ_EXPECT(state->ends == 1, tsStreams, writerClose);
      KJ_EXPECT(state->observed.asPtr() == "second"_kjb, tsStreams, writerClose);
      KJ_EXPECT(state->closed, tsStreams, writerClose);
    }
  }
}

KJ_TEST("UDP closed settles after explicit close following read EOF or on read failure") {
  for (bool tsStreams: {false, true}) {
    capnp::MallocMessageBuilder flagsMessage;
    auto flags = flagsMessage.initRoot<CompatibilityFlags>();
    flags.setStreamsJavaScriptControllers(true);
    flags.setUdpEgress(true);
    flags.setTypeScriptImplementedStreams(tsStreams);
    TestFixture fixture(TestFixture::SetupParams{.featureFlags = flags.asReader()});
    for (bool fail: {false, true}) {
      fixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
        auto socket = setupTestDatagramSocket(
            env.js, kj::heap<EndingDatagramChannel>(fail), kj::none, kj::none);
        auto closeSocket = socket.addRef();
        auto& handler = KJ_ASSERT_NONNULL(env.js.tryGetTypeHandler<jsg::Ref<Socket>>());
        auto object = KJ_ASSERT_NONNULL(
            jsg::JsValue(handler.wrap(env.js, kj::mv(socket))).tryCast<jsg::JsObject>());
        auto closed = KJ_ASSERT_NONNULL(object.get(env.js, "closed"_kj).tryCast<jsg::JsPromise>());
        auto readable =
            KJ_ASSERT_NONNULL(object.get(env.js, "readable"_kj).tryCast<jsg::JsObject>());
        auto getReader =
            KJ_ASSERT_NONNULL(readable.get(env.js, "getReader"_kj).tryCast<jsg::JsFunction>());
        auto reader = KJ_ASSERT_NONNULL(getReader.call(env.js, readable).tryCast<jsg::JsObject>());
        auto read = KJ_ASSERT_NONNULL(reader.get(env.js, "read"_kj).tryCast<jsg::JsFunction>());
        auto pendingRead = KJ_ASSERT_NONNULL(read.call(env.js, reader).tryCast<jsg::JsPromise>());
        pendingRead.markAsHandled(env.js);
        if (!fail) {
          env.js.toVoidPromise(pendingRead)
              .then(env.js,
                JSG_VISITABLE_LAMBDA((socket = kj::mv(closeSocket)), (socket),
                    (jsg::Lock & js) mutable { return socket->close(js); }))
              .markAsHandled(env.js);
        }
        auto settled = env.context.awaitJs(env.js, env.js.toVoidPromise(closed)).then([fail]() {
          KJ_EXPECT(!fail);
          return true;
        }, [fail](kj::Exception&& e) {
          KJ_EXPECT(fail);
          KJ_EXPECT(e.getDescription().contains("UDP test transport disconnected"), e);
          return true;
        });
        return settled.exclusiveJoin(turnTimeout(100).then([](size_t) {
          return false;
        })).then([](bool completed) { KJ_EXPECT(completed, "UDP socket.closed stayed pending"); });
      });
    }
  }
}

KJ_TEST("Canceling a UDP read cancels native receive and leaves writes usable") {
  for (bool tsStreams: {false, true}) {
    capnp::MallocMessageBuilder flagsMessage;
    auto flags = flagsMessage.initRoot<CompatibilityFlags>();
    flags.setStreamsJavaScriptControllers(true);
    flags.setUdpEgress(true);
    flags.setTypeScriptImplementedStreams(tsStreams);
    TestFixture fixture(TestFixture::SetupParams{.featureFlags = flags.asReader()});
    kj::Pin<AsyncSendState> state;
    auto context = fixture.newStatelessIoContext();
    auto request = fixture.newIncomingRequest(*context);
    kj::Own<void> pendingEvent;
    kj::Promise<void> completed = nullptr;
    kj::Promise<void> closed = nullptr;
    jsg::WeakRef<Socket> weak = nullptr;
    fixture.enterContext(*request, [&](const TestFixture::Environment& env) {
      pendingEvent = env.context.registerPendingEvent();
      auto socket = setupTestDatagramSocket(
          env.js, kj::heap<AsyncObservingDatagramChannel>(state.addWeak()), kj::none, kj::none);
      weak = socket.getWeakRef(env.js);
      auto& handler = KJ_ASSERT_NONNULL(env.js.tryGetTypeHandler<jsg::Ref<Socket>>());
      auto object = KJ_ASSERT_NONNULL(
          jsg::JsValue(handler.wrap(env.js, kj::mv(socket))).tryCast<jsg::JsObject>());
      env.js.global().set(env.js, "cancelTestSocket"_kj, object);
      auto closedPromise =
          KJ_ASSERT_NONNULL(object.get(env.js, "closed"_kj).tryCast<jsg::JsPromise>());
      closed = env.context.awaitJs(env.js, env.js.toVoidPromise(closedPromise));
      auto readable = KJ_ASSERT_NONNULL(object.get(env.js, "readable"_kj).tryCast<jsg::JsObject>());
      auto getReader =
          KJ_ASSERT_NONNULL(readable.get(env.js, "getReader"_kj).tryCast<jsg::JsFunction>());
      auto reader = KJ_ASSERT_NONNULL(getReader.call(env.js, readable).tryCast<jsg::JsObject>());
      auto read = KJ_ASSERT_NONNULL(reader.get(env.js, "read"_kj).tryCast<jsg::JsFunction>());
      KJ_ASSERT_NONNULL(read.call(env.js, reader).tryCast<jsg::JsPromise>()).markAsHandled(env.js);
      env.js.runMicrotasks();
      KJ_REQUIRE(state->receiving);
      auto cancel = KJ_ASSERT_NONNULL(reader.get(env.js, "cancel"_kj).tryCast<jsg::JsFunction>());
      auto canceled = KJ_ASSERT_NONNULL(cancel.call(env.js, reader).tryCast<jsg::JsPromise>());
      completed = env.context.awaitJs(env.js, env.js.toVoidPromise(canceled));
    });
    completed.wait(fixture.getWaitScope());
    fixture.pollEventLoop();
    KJ_EXPECT(!state->receiving, tsStreams);
    KJ_EXPECT(!state->closed, tsStreams);
    KJ_EXPECT(!closed.poll(fixture.getWaitScope()), tsStreams);
    fixture.enterContext(*request, [&](const TestFixture::Environment& env) {
      auto socket = KJ_ASSERT_NONNULL(weak.tryAddRef(env.js));
      auto sent = socket->getWritable(env.js).writeForTest(
          env.js, jsg::JsUint8Array::create(env.js, "after cancellation"_kjb));
      completed =
          env.context.awaitJs(env.js, sent.then(env.js, JSG_VISITABLE_LAMBDA((socket = kj::mv(socket)), (socket), (jsg::Lock& js) {
            return socket->close(js);
          })));
    });
    completed.wait(fixture.getWaitScope());
    closed.wait(fixture.getWaitScope());
    KJ_EXPECT(state->sent == 1);
    KJ_EXPECT(state->observed.asPtr() == "after cancellation"_kjb);
    pendingEvent = nullptr;
    fixture.drainAndDestroy(kj::mv(request));
  }
}

KJ_TEST("UDP ingress echo pipe completes on normal EOF") {
  class EchoChannel final: public DatagramChannel {
   public:
    kj::Promise<kj::Maybe<kj::Array<kj::byte>>> receive() override {
      if (received) return kj::Maybe<kj::Array<kj::byte>>(kj::none);
      received = true;
      return kj::Maybe<kj::Array<kj::byte>>(kj::heapArray<kj::byte>("echo"_kjb));
    }
    kj::Promise<void> send(kj::ArrayPtr<const kj::byte> bytes) override {
      KJ_EXPECT(bytes == "echo"_kjb);
      return kj::READY_NOW;
    }

   private:
    bool received = false;
  };
  for (bool tsStreams: {false, true}) {
    capnp::MallocMessageBuilder flagsMessage;
    auto flags = flagsMessage.initRoot<CompatibilityFlags>();
    flags.setUdpIngress(true);
    flags.setStreamsJavaScriptControllers(true);
    flags.setPipeToBackwardPropagation(true);
    flags.setTypeScriptImplementedStreams(tsStreams);
    TestFixture fixture(TestFixture::SetupParams{.featureFlags = flags.asReader()});
    fixture.runInIoContext([&](const TestFixture::Environment& env) {
      auto socket = setupTestDatagramSocket(env.js, kj::heap<EchoChannel>(), kj::none, kj::none);
      auto destination = socket->getWritable(env.js);
      return env.context.awaitJs(env.js, socket->getReadable(env.js).pipeTo(env.js, destination));
    });
  }
}

KJ_TEST("UDP read EOF preserves writes owned by a loop, relay, transform or tee") {
  class EchoChannel final: public DatagramChannel {
   public:
    explicit EchoChannel(uint& sent): sent(sent) {}
    kj::Promise<kj::Maybe<kj::Array<kj::byte>>> receive() override {
      if (received) return kj::Maybe<kj::Array<kj::byte>>(kj::none);
      received = true;
      return kj::Maybe<kj::Array<kj::byte>>(kj::heapArray<kj::byte>("echo"_kjb));
    }
    kj::Promise<void> send(kj::ArrayPtr<const kj::byte> bytes) override {
      KJ_EXPECT(bytes == "echo"_kjb);
      ++sent;
      return kj::READY_NOW;
    }

   private:
    uint& sent;
    bool received = false;
  };
  struct Case {
    kj::StringPtr name;
    kj::StringPtr body;
    uint packets;
  };
  for (bool tsStreams: {false, true}) {
    capnp::MallocMessageBuilder flagsMessage;
    auto flags = flagsMessage.initRoot<CompatibilityFlags>();
    flags.setUdpIngress(true);
    flags.setStreamsJavaScriptControllers(true);
    flags.setTransformStreamJavaScriptControllers(true);
    flags.setPipeToBackwardPropagation(true);
    flags.setTypeScriptImplementedStreams(tsStreams);
    TestFixture fixture(TestFixture::SetupParams{.featureFlags = flags.asReader()});
    for (auto test: kj::arr(Case{"read loop", R"js(
        const writer = socket.writable.getWriter();
        for await (const packet of socket.readable) await writer.write(packet);
        await writer.close();
      )js",
                              1},
             Case{"relay", R"js(
        let upstream;
        const source = new ReadableStream({ start(c) { upstream = c; } });
        const piping = source.pipeTo(socket.writable);
        const reader = socket.readable.getReader();
        let packet;
        for (;;) { const r = await reader.read(); if (r.done) break; packet = r.value; }
        upstream.enqueue(packet);
        upstream.close();
        await piping;
      )js",
               1},
             Case{"transform", R"js(
        let last;
        const transform = new TransformStream({
          transform(packet, c) { last = packet; c.enqueue(packet); },
          async flush(c) { await Promise.resolve(); c.enqueue(last); }
        });
        await socket.readable.pipeThrough(transform).pipeTo(socket.writable);
      )js",
               2},
             Case{"tee", R"js(
        const [fast, slow] = socket.readable.tee();
        await fast.pipeTo(new WritableStream());
        await slow.pipeTo(socket.writable);
      )js",
               1},
             Case{"released writer", R"js(
        const writer = socket.writable.getWriter();
        let packet;
        for await (const value of socket.readable) packet = value;
        writer.releaseLock();
        const next = socket.writable.getWriter();
        await next.write(packet);
        await next.close();
      )js",
               1})) {
      uint sent = 0;
      KJ_TRY {
        fixture.runInIoContext([&](const TestFixture::Environment& env) {
          auto& js = env.js;
          auto socket =
              setupTestDatagramSocket(js, kj::heap<EchoChannel>(sent), kj::none, kj::none);
          auto& handler = KJ_ASSERT_NONNULL(js.tryGetTypeHandler<jsg::Ref<Socket>>());
          auto object = jsg::JsValue(handler.wrap(js, kj::mv(socket)));
          auto code = kj::str("(async (socket) => { let closed = false;",
              "socket.closed.then(() => { closed = true; }, () => { closed = true; });", test.body,
              "await Promise.resolve();",
              "if (closed) throw new Error('read EOF settled socket.closed');",
              "await socket.close(); await socket.closed; })");
          auto fn = KJ_ASSERT_NONNULL(jsg::NonModuleScript::compile(js, code, "udp-eof.js"_kj)
                                          .runAndReturn(js)
                                          .tryCast<jsg::JsFunction>());
          return env.context.awaitJs(js, js.toPromise(fn.call(js, js.undefined(), object)))
              .ignoreResult();
        });
      }
      KJ_CATCH(e) {
        KJ_FAIL_EXPECT(test.name, tsStreams, e);
      }
      KJ_EXPECT(sent == test.packets, test.name, tsStreams, sent);
    }
  }
}

KJ_TEST("UDP socket close joins an already queued writable close and preserves its failure") {
  class PendingSendChannel final: public DatagramChannel {
   public:
    explicit PendingSendChannel(kj::Promise<void> sent): sent(kj::mv(sent)) {}
    kj::Promise<kj::Maybe<kj::Array<kj::byte>>> receive() override {
      return kj::Maybe<kj::Array<kj::byte>>(kj::none);
    }
    kj::Promise<void> send(kj::ArrayPtr<const kj::byte>) override {
      return kj::mv(sent);
    }

   private:
    kj::Promise<void> sent;
  };
  for (bool tsStreams: {false, true}) {
    for (bool fail: {false, true}) {
      capnp::MallocMessageBuilder flagsMessage;
      auto flags = flagsMessage.initRoot<CompatibilityFlags>();
      flags.setStreamsJavaScriptControllers(true);
      flags.setUdpEgress(true);
      flags.setTypeScriptImplementedStreams(tsStreams);
      TestFixture fixture(TestFixture::SetupParams{.featureFlags = flags.asReader()});
      auto request = fixture.newIncomingRequest();
      auto sent = kj::newPromiseAndFulfiller<void>();
      kj::Promise<void> closed = nullptr;
      fixture.enterContext(*request, [&](const TestFixture::Environment& env) {
        auto socket = setupTestDatagramSocket(
            env.js, kj::heap<PendingSendChannel>(kj::mv(sent.promise)), kj::none, kj::none);
        auto closeSocket = socket.addRef();
        auto writable = socket->getWritable(env.js);
        writable.writeForTest(env.js, jsg::JsUint8Array::create(env.js, "pending"_kjb))
            .markAsHandled(env.js);
        writable.forceClose(env.js).markAsHandled(env.js);
        auto& handler = KJ_ASSERT_NONNULL(env.js.tryGetTypeHandler<jsg::Ref<Socket>>());
        auto object = KJ_ASSERT_NONNULL(
            jsg::JsValue(handler.wrap(env.js, kj::mv(socket))).tryCast<jsg::JsObject>());
        env.js.global().set(env.js, "pendingCloseSocket"_kj, object);
        auto promise = KJ_ASSERT_NONNULL(object.get(env.js, "closed"_kj).tryCast<jsg::JsPromise>());
        closed = env.context.awaitJs(env.js, env.js.toVoidPromise(promise)).then([fail]() {
          KJ_EXPECT(!fail);
        }, [fail](kj::Exception&& e) {
          KJ_EXPECT(fail);
          KJ_EXPECT(e.getDescription().contains("UDP pending send failed"), e);
        });
        auto readable =
            KJ_ASSERT_NONNULL(object.get(env.js, "readable"_kj).tryCast<jsg::JsObject>());
        auto getReader =
            KJ_ASSERT_NONNULL(readable.get(env.js, "getReader"_kj).tryCast<jsg::JsFunction>());
        auto reader = KJ_ASSERT_NONNULL(getReader.call(env.js, readable).tryCast<jsg::JsObject>());
        auto read = KJ_ASSERT_NONNULL(reader.get(env.js, "read"_kj).tryCast<jsg::JsFunction>());
        KJ_ASSERT_NONNULL(read.call(env.js, reader).tryCast<jsg::JsPromise>())
            .markAsHandled(env.js);
        closeSocket->close(env.js).markAsHandled(env.js);
      });
      KJ_EXPECT(!closed.poll(fixture.getWaitScope()), tsStreams, fail);
      if (fail)
        sent.fulfiller->reject(KJ_EXCEPTION(DISCONNECTED, "jsg.Error: UDP pending send failed"));
      else
        sent.fulfiller->fulfill();
      closed.wait(fixture.getWaitScope());
      fixture.drainAndDestroy(kj::mv(request));
    }
  }
}

KJ_TEST("UDP close releases the channel after a rejected write") {
  for (bool tsStreams: {false, true}) {
    capnp::MallocMessageBuilder flagsMessage;
    auto flags = flagsMessage.initRoot<CompatibilityFlags>();
    flags.setStreamsJavaScriptControllers(true);
    flags.setUdpEgress(true);
    flags.setTypeScriptImplementedStreams(tsStreams);
    TestFixture fixture(TestFixture::SetupParams{.featureFlags = flags.asReader()});
    kj::Pin<AsyncSendState> state;
    fixture.runInIoContext(kj::Function<kj::Promise<void>(const TestFixture::Environment&)>(
        [&](const TestFixture::Environment& env) -> kj::Promise<void> {
      auto socket = setupTestDatagramSocket(
          env.js, kj::heap<AsyncObservingDatagramChannel>(state.addWeak()), kj::none, kj::none);
      socket->getWritable(env.js)
          .writeForTest(env.js, env.js.str("invalid"_kj))
          .markAsHandled(env.js);
      env.js.runMicrotasks();
      return env.context.awaitJs(env.js, socket->close(env.js)).then([]() {
        KJ_FAIL_EXPECT("UDP close unexpectedly succeeded after an invalid write");
      }, [state = state.addWeak()](kj::Exception&& e) {
        KJ_EXPECT(e.getDescription().contains("only accepts ArrayBuffer or ArrayBufferView"), e);
        KJ_EXPECT(KJ_REQUIRE_NONNULL(state.tryGet()).closed);
      });
    }));
  }
}

KJ_TEST("UDP writes on an open flow wait for the DO output gate") {
  for (bool tsStreams: {false, true}) {
    capnp::MallocMessageBuilder flagsMessage;
    auto flags = flagsMessage.initRoot<CompatibilityFlags>();
    flags.setStreamsJavaScriptControllers(true);
    flags.setUdpEgress(true);
    flags.setTypeScriptImplementedStreams(tsStreams);
    TestFixture fixture(TestFixture::SetupParams{
      .featureFlags = flags.asReader(),
      .actorId = Worker::Actor::Id(kj::str("udp-output-gate")),
      .useRealTimers = false,
    });
    kj::Pin<AsyncSendState> state;
    static constexpr kj::StringPtr errorsToIgnore[] = {
      "failed to invoke drain()"_kj,
      "no subrequests"_kj,
    };
    fixture.runInIoContext(kj::Function<kj::Promise<void>(const TestFixture::Environment&)>(
                               [&](const TestFixture::Environment& env) -> kj::Promise<void> {
      auto socket = setupTestDatagramSocket(
          env.js, kj::heap<AsyncObservingDatagramChannel>(state.addWeak()), kj::none, kj::none);
      auto paf = kj::newPromiseAndFulfiller<void>();
      auto blocker =
          env.context.getActorOrThrow().getOutputGate().lockWhile(kj::mv(paf.promise), nullptr);
      auto bytes = jsg::JsUint8Array::create(env.js, "packet"_kjb);
      auto write =
          env.context.awaitJs(env.js, socket->getWritable(env.js).writeForTest(env.js, bytes));
      env.js.runMicrotasks();
      // No JS/IoOwn accesses after yielding the isolate lock.
      for (uint i = 0; i < 10; ++i) co_await kj::evalLater([]() {});
      KJ_EXPECT(!state->called, "a packet escaped while storage was uncommitted");
      paf.fulfiller->fulfill();
      co_await blocker;
      co_await write;
      KJ_EXPECT(state->called);
      KJ_EXPECT(state->observed.asPtr() == "packet"_kjb);
    }),
        errorsToIgnore);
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
  auto proxyError =
      KJ_EXCEPTION(FAILED, "jsg.Error: UDP egress rejected the connection (HTTP 503).");
  proxyError.setDetail(
      UDP_PROXY_STATUS_DETAIL_ID, kj::heapArray<kj::byte>("Cloudflare-Proxy; error=dns_error"_kjb));
  KJ_EXPECT(KJ_ASSERT_NONNULL(connectErrnoName(proxyError)) == "ENOTFOUND");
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
        kj::none /* tls */, kj::none, kj::heap<kj::TlsStarterCallback>(), SecureTransportKind::OFF,
        kj::none, false /* isDefaultFetchPort */, kj::none);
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

struct HalfClosePeerState {
  kj::HttpHeaderTable headerTable;
  ReadClientEof readClientEof = ReadClientEof::YES;
  bool sawClientEof = false;
  bool workerInterfaceDestroyed = false;
  kj::Maybe<kj::Duration> drainTimeoutDelay;
  kj::Maybe<kj::Own<kj::PromiseFulfiller<void>>> finishHandler;
  kj::Maybe<kj::Own<kj::PromiseFulfiller<void>>> clientEofObserved;
  kj::Maybe<kj::Own<kj::PromiseFulfiller<void>>> destroyedSignal;
  kj::Maybe<kj::Own<kj::PromiseFulfiller<void>>> drainTimeoutFulfiller;

  // Clears all KJ PromiseFulfillers before TestFixture's EventLoop is destroyed.
  void clearFulfillers() {
    finishHandler = kj::none;
    clientEofObserved = kj::none;
    destroyedSignal = kj::none;
    drainTimeoutFulfiller = kj::none;
  }
};

kj::Promise<bool> waitWithTurnLimit(kj::Promise<void> promise, int maxTurns = 100) {
  return promise.then([]() {
    return true;
  }).exclusiveJoin(turnTimeout(maxTurns).then([](size_t) { return false; }));
}

class HalfCloseTimerChannel final: public TimerChannel {
 public:
  HalfCloseTimerChannel(TimerChannel& inner, HalfClosePeerState& state)
      : inner(inner),
        state(state) {}

  void syncTime() override {
    inner.syncTime();
  }
  kj::Date now(kj::Maybe<kj::Date> clockClamp = kj::none) override {
    return inner.now(clockClamp);
  }
  kj::Promise<void> atTime(kj::Date when) override {
    return inner.atTime(when);
  }
  kj::Promise<void> afterLimitTimeout(kj::Duration t) override {
    state.drainTimeoutDelay = t;
    auto paf = kj::newPromiseAndFulfiller<void>();
    state.drainTimeoutFulfiller = kj::mv(paf.fulfiller);
    return kj::mv(paf.promise);
  }

 private:
  TimerChannel& inner;
  HalfClosePeerState& state;
};

class HalfClosePeerWorkerInterface final: public WorkerInterface {
 public:
  explicit HalfClosePeerWorkerInterface(HalfClosePeerState& state): state(state) {}

  ~HalfClosePeerWorkerInterface() noexcept(false) {
    state.workerInterfaceDestroyed = true;
    KJ_IF_SOME(f, state.destroyedSignal) {
      f->fulfill();
    }
  }

  kj::Promise<void> connect(kj::StringPtr host,
      const kj::HttpHeaders& headers,
      kj::AsyncIoStream& connection,
      ConnectResponse& response,
      kj::HttpConnectSettings settings) override {
    kj::HttpHeaders responseHeaders(state.headerTable);
    response.accept(200, "OK"_kj, responseHeaders);
    auto paf = kj::newPromiseAndFulfiller<void>();
    state.finishHandler = kj::mv(paf.fulfiller);
    return [](kj::AsyncIoStream& connection, HalfClosePeerState& state,
               kj::Promise<void> finish) -> kj::Promise<void> {
      co_await connection.write("SERVER-DATA"_kjb);
      connection.shutdownWrite();
      if (state.readClientEof) {
        kj::byte buf[16]{};
        size_t n = co_await connection.tryRead(buf, 1, sizeof(buf));
        if (n == 0) {
          state.sawClientEof = true;
          KJ_IF_SOME(f, state.clientEofObserved) {
            f->fulfill();
          }
        }
      }
      co_await finish;
    }(connection, state, kj::mv(paf.promise));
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
  HalfClosePeerState& state;
};

struct HalfCloseIoChannelFactory final: public TestFixture::DummyIoChannelFactory {
  HalfCloseIoChannelFactory(TimerChannel& timer, HalfClosePeerState& state)
      : DummyIoChannelFactory(timer),
        limitTimer(timer, state),
        state(state) {}

  kj::Own<WorkerInterface> startSubrequest(uint channel, SubrequestMetadata metadata) override {
    return kj::heap<HalfClosePeerWorkerInterface>(state);
  }

  TimerChannel& getTimer() override {
    return limitTimer;
  }

  void abortIsolate(kj::StringPtr reason) override {
    JSG_FAIL_REQUIRE(Error, "abortIsolate() is not implemented for this runtime.");
  }

  HalfCloseTimerChannel limitTimer;
  HalfClosePeerState& state;
};

struct HalfCloseCaseContext {
  kj::Promise<void> done;
  kj::Promise<void> closed;
  kj::Promise<void> clientEof;
  kj::Promise<void> destroyed;
  kj::Own<kj::PromiseFulfiller<void>> gate;
  HalfClosePeerState& state;
  bool useTsStreams;
};

constexpr auto READ_TO_EOF_JS = R"(
  (async (socket, gate) => {
    const dec = new TextDecoder();
    let out = '';
    for await (const chunk of socket.readable) {
      out += dec.decode(chunk, { stream: true });
    }
    out += dec.decode();
    if (out !== 'SERVER-DATA') throw new Error('unexpected: ' + out);
    await socket.closed;
    await gate;
  })
)"_kj;

void runHalfCloseCase(kj::StringPtr scriptName,
    kj::StringPtr jsCode,
    ReadClientEof readClientEof,
    kj::Function<kj::Promise<void>(HalfCloseCaseContext)> verify) {
  for (bool useTsStreams: {false, true}) {
    capnp::MallocMessageBuilder flagsMessage;
    auto flags = flagsMessage.initRoot<CompatibilityFlags>();
    flags.setTypeScriptImplementedStreams(useTsStreams);

    HalfClosePeerState state;
    state.readClientEof = readClientEof;
    TestFixture fixture(TestFixture::SetupParams{
      .featureFlags = flags.asReader(),
      .ioChannelFactory = kj::Function<kj::Rc<IoChannelFactory>(TimerChannel&)>(
          [&](TimerChannel& timer) -> kj::Rc<IoChannelFactory> {
      return kj::rc<HalfCloseIoChannelFactory>(timer, state);
    }),
    });

    fixture.runInIoContext(kj::Function<kj::Promise<void>(const TestFixture::Environment&)>(
        [&](const TestFixture::Environment& env) -> kj::Promise<void> {
      auto cleanupFulfillers = kj::defer([&state]() { state.clearFulfillers(); });
      auto eofPaf = kj::newPromiseAndFulfiller<void>();
      state.clientEofObserved = kj::mv(eofPaf.fulfiller);
      auto destroyedPaf = kj::newPromiseAndFulfiller<void>();
      state.destroyedSignal = kj::mv(destroyedPaf.fulfiller);

      auto& js = env.js;
      auto socket = connectImpl(js, kj::none, kj::str("db.example:5432"), kj::none);
      auto& handler = KJ_ASSERT_NONNULL(js.tryGetTypeHandler<jsg::Ref<Socket>>());
      auto jsSocket = KJ_ASSERT_NONNULL(
          jsg::JsValue(handler.wrap(js, kj::mv(socket))).tryCast<jsg::JsObject>());
      auto closedPromise =
          KJ_ASSERT_NONNULL(jsSocket.get(js, "closed"_kj).tryCast<jsg::JsPromise>());
      auto closed = env.context.awaitJs(js, js.toVoidPromise(closedPromise));

      auto gatePaf = kj::newPromiseAndFulfiller<void>();
      auto jsGateVal =
          jsg::JsValue(env.context.awaitIo(js, kj::mv(gatePaf.promise)).consumeHandle(js));

      auto fn = KJ_ASSERT_NONNULL(jsg::NonModuleScript::compile(js, jsCode, scriptName)
                                      .runAndReturn(js)
                                      .tryCast<jsg::JsFunction>());
      auto done = env.context.awaitJs(
          js, js.toVoidPromise(fn.call(js, js.undefined(), jsSocket, jsGateVal)));

      return verify(HalfCloseCaseContext{
                      .done = kj::mv(done),
                      .closed = kj::mv(closed),
                      .clientEof = kj::mv(eofPaf.promise),
                      .destroyed = kj::mv(destroyedPaf.promise),
                      .gate = kj::mv(gatePaf.fulfiller),
                      .state = state,
                      .useTsStreams = useTsStreams,
                    })
          .attach(kj::mv(cleanupFulfillers));
    }));
  }
}

KJ_TEST("EOF teardown waits for peer connect() handler then releases connection") {
  runHalfCloseCase("half-close-eof.js"_kj, READ_TO_EOF_JS, ReadClientEof::YES,
      [](HalfCloseCaseContext ctx) -> kj::Promise<void> {
    KJ_REQUIRE(co_await waitWithTurnLimit(kj::mv(ctx.closed)), "socket.closed did not resolve",
        ctx.useTsStreams);
    KJ_EXPECT(!ctx.state.workerInterfaceDestroyed, ctx.useTsStreams);

    // The peer handler must observe our write-side EOF without being canceled.
    KJ_REQUIRE(co_await waitWithTurnLimit(kj::mv(ctx.clientEof)), "peer did not observe client EOF",
        ctx.useTsStreams);
    KJ_EXPECT(ctx.state.sawClientEof, ctx.useTsStreams);
    KJ_EXPECT(!ctx.state.workerInterfaceDestroyed, ctx.useTsStreams);

    // Once the peer's connect() handler returns, the connection (and its WorkerInterface) must
    // be released immediately even while `socket` stays strongly referenced in JS.
    KJ_ASSERT_NONNULL(ctx.state.finishHandler)->fulfill();
    KJ_REQUIRE(co_await waitWithTurnLimit(kj::mv(ctx.destroyed)),
        "WorkerInterface was not released after peer settled", ctx.useTsStreams);
    KJ_EXPECT(ctx.state.workerInterfaceDestroyed, ctx.useTsStreams);

    ctx.gate->fulfill();
    co_await ctx.done;
  });
}

KJ_TEST("close() releases a draining EOF connection when peer connect() lingers") {
  auto code = R"(
    (async (socket, triggerClose) => {
      const dec = new TextDecoder();
      let out = '';
      for await (const chunk of socket.readable) {
        out += dec.decode(chunk, { stream: true });
      }
      out += dec.decode();
      if (out !== 'SERVER-DATA') throw new Error('unexpected: ' + out);
      await socket.closed;
      await triggerClose;
      await socket.close();
    })
  )"_kj;
  runHalfCloseCase("half-close-close.js"_kj, code, ReadClientEof::YES,
      [](HalfCloseCaseContext ctx) -> kj::Promise<void> {
    KJ_REQUIRE(co_await waitWithTurnLimit(kj::mv(ctx.closed)), "socket.closed did not resolve",
        ctx.useTsStreams);
    KJ_REQUIRE(co_await waitWithTurnLimit(kj::mv(ctx.clientEof)), "peer did not observe client EOF",
        ctx.useTsStreams);
    KJ_EXPECT(ctx.state.sawClientEof, ctx.useTsStreams);
    KJ_EXPECT(!ctx.state.workerInterfaceDestroyed, ctx.useTsStreams);

    // Explicit close() cancels the draining wait and releases the connection right away.
    ctx.gate->fulfill();
    KJ_REQUIRE(co_await waitWithTurnLimit(kj::mv(ctx.done)), "socket.close() did not settle",
        ctx.useTsStreams);
    KJ_EXPECT(ctx.state.workerInterfaceDestroyed, ctx.useTsStreams);
  });
}

KJ_TEST("draining EOF connection times out when peer connect() hangs") {
  runHalfCloseCase("half-close-timeout.js"_kj, READ_TO_EOF_JS, ReadClientEof::YES,
      [](HalfCloseCaseContext ctx) -> kj::Promise<void> {
    KJ_REQUIRE(co_await waitWithTurnLimit(kj::mv(ctx.closed)), "socket.closed did not resolve",
        ctx.useTsStreams);
    KJ_REQUIRE(co_await waitWithTurnLimit(kj::mv(ctx.clientEof)), "peer did not observe client EOF",
        ctx.useTsStreams);
    KJ_EXPECT(!ctx.state.workerInterfaceDestroyed, ctx.useTsStreams);
    KJ_EXPECT(ctx.state.drainTimeoutDelay == 5 * kj::SECONDS, ctx.useTsStreams);

    // Firing the drain timeout drops the connection even while the peer handler is still hung
    // and the Socket remains strongly referenced in JS.
    KJ_ASSERT_NONNULL(ctx.state.drainTimeoutFulfiller)->fulfill();
    KJ_REQUIRE(co_await waitWithTurnLimit(kj::mv(ctx.destroyed)),
        "WorkerInterface was not released after drain timeout", ctx.useTsStreams);
    KJ_EXPECT(ctx.state.workerInterfaceDestroyed, ctx.useTsStreams);

    ctx.gate->fulfill();
    co_await ctx.done;
  });
}

KJ_TEST("EOF teardown drops connection immediately when writable forceClose() rejects") {
  auto code = R"(
    (async (socket, releaseSocket) => {
      await socket.opened;
      await socket.writable.abort(new Error('write aborted'));
      const dec = new TextDecoder();
      let out = '';
      for await (const chunk of socket.readable) {
        out += dec.decode(chunk, { stream: true });
      }
      out += dec.decode();
      if (out !== 'SERVER-DATA') throw new Error('unexpected: ' + out);
      let rejected = false;
      try {
        await socket.closed;
      } catch {
        rejected = true;
      }
      if (!rejected) throw new Error('expected socket.closed to reject');
      await releaseSocket;
    })
  )"_kj;
  runHalfCloseCase("half-close-force-close-reject.js"_kj, code, ReadClientEof::NO,
      [](HalfCloseCaseContext ctx) -> kj::Promise<void> {
    bool closedRejected = false;
    bool closedSettled = true;
    try {
      closedSettled = co_await waitWithTurnLimit(kj::mv(ctx.closed));
    } catch (kj::Exception&) {
      closedRejected = true;
    }
    KJ_REQUIRE(
        closedSettled, "socket.closed did not settle when forceClose() failed", ctx.useTsStreams);
    KJ_EXPECT(
        closedRejected, "socket.closed must reject when forceClose() fails", ctx.useTsStreams);
    KJ_REQUIRE(co_await waitWithTurnLimit(kj::mv(ctx.destroyed)),
        "WorkerInterface must be released immediately on forceClose() rejection", ctx.useTsStreams);
    KJ_EXPECT(ctx.state.workerInterfaceDestroyed, ctx.useTsStreams);
    KJ_EXPECT(ctx.state.drainTimeoutFulfiller == kj::none, ctx.useTsStreams);

    ctx.gate->fulfill();
    co_await ctx.done;
  });
}

// A stream whose writes succeed and whose destruction is observed by the test.
class ObservedIdleStream final: public kj::AsyncIoStream {
 public:
  explicit ObservedIdleStream(bool& destroyed): destroyed(destroyed) {}
  ~ObservedIdleStream() noexcept(false) {
    destroyed = true;
  }

  kj::Promise<size_t> tryRead(void*, size_t, size_t) override {
    return kj::NEVER_DONE;
  }
  kj::Promise<void> write(kj::ArrayPtr<const kj::byte>) override {
    return kj::READY_NOW;
  }
  kj::Promise<void> write(kj::ArrayPtr<const kj::ArrayPtr<const kj::byte>>) override {
    return kj::READY_NOW;
  }
  kj::Promise<void> whenWriteDisconnected() override {
    return kj::NEVER_DONE;
  }
  void shutdownWrite() override {}
  void abortRead() override {}

 private:
  bool& destroyed;
};

KJ_TEST("Socket::startTls does not strand raw KJ streams on the V8 heap across termination") {
  TestFixture fixture;
  auto context = fixture.newStatelessIoContext();
  auto request = fixture.newIncomingRequest(*context);
  auto handshake = kj::newPromiseAndFulfiller<void>();
  bool streamDestroyed = false;
  bool tlsStarterCalled = false;
  TerminationTrigger termination;

  fixture.enterContext(*request, [&](const TestFixture::Environment& env) {
    auto tlsStarter = kj::heap<kj::TlsStarterCallback>(
        kj::Function<kj::Promise<void>(kj::StringPtr)>([&](kj::StringPtr) -> kj::Promise<void> {
      tlsStarterCalled = true;
      // Queue a JS microtask that triggers TerminateExecution() ahead of awaitJs()'s reaction,
      // which isn't enqueued until this continuation returns and settles the intermediate promise.
      // Returning from C++ into JS hits V8's termination check and discards the remaining queue.
      termination.enqueueTerminatingMicrotask(jsg::Lock::from(v8::Isolate::GetCurrent()));
      return kj::mv(handshake.promise);
    }));

    auto socket = setupSocket(env.js, kj::heap<ObservedIdleStream>(streamDestroyed),
        kj::str("example.com:5432"), kj::none, kj::none /* tls */, kj::none, kj::mv(tlsStarter),
        SecureTransportKind::STARTTLS, kj::str("example.com"), false /* isDefaultFetchPort */,
        kj::none);
    socket->handleProxyStatus(env.js, kj::Promise<kj::Maybe<kj::Exception>>(kj::none));
    socket->trackOpenedState(env.js);

    auto upgraded = socket->startTls(env.js, kj::none);
    (void)upgraded;
  });

  KJ_EXPECT(tlsStarterCalled);
  KJ_EXPECT(termination.wasCalled());
  context->abort(KJ_EXCEPTION(FAILED, "request terminated"));
  request = nullptr;
  context = nullptr;
  fixture.pollEventLoop();

  // The IoContext must have destroyed the upgraded stream on its event loop rather than leaving
  // it wrapped in an unconsumed OpaqueWrappable for V8 GC to finalize later.
  KJ_EXPECT(streamDestroyed);

  fixture.expectNoKjIoOnV8Heap();
}

class GatedWriteStream final: public kj::AsyncIoStream {
 public:
  GatedWriteStream(bool& destroyed, bool& writeStarted, kj::Promise<void> writeGate)
      : destroyed(destroyed),
        writeStarted(writeStarted),
        writeGate(kj::mv(writeGate)) {}
  ~GatedWriteStream() noexcept(false) {
    destroyed = true;
  }

  kj::Promise<size_t> tryRead(void*, size_t, size_t) override {
    return kj::NEVER_DONE;
  }
  kj::Promise<void> write(kj::ArrayPtr<const kj::byte>) override {
    writeStarted = true;
    KJ_IF_SOME(gate, writeGate) {
      auto promise = kj::mv(gate);
      writeGate = kj::none;
      return promise;
    }
    return kj::READY_NOW;
  }
  kj::Promise<void> write(kj::ArrayPtr<const kj::ArrayPtr<const kj::byte>>) override {
    writeStarted = true;
    KJ_IF_SOME(gate, writeGate) {
      auto promise = kj::mv(gate);
      writeGate = kj::none;
      return promise;
    }
    return kj::READY_NOW;
  }
  kj::Promise<void> whenWriteDisconnected() override {
    return kj::NEVER_DONE;
  }
  void shutdownWrite() override {}
  void abortRead() override {}

 private:
  bool& destroyed;
  bool& writeStarted;
  kj::Maybe<kj::Promise<void>> writeGate;
};

KJ_TEST("Socket::startTls from another IoContext does not upgrade the owning request's socket") {
  TestFixture fixture;
  auto contextA = fixture.newStatelessIoContext();
  auto requestA = fixture.newIncomingRequest(*contextA);
  auto contextB = fixture.newStatelessIoContext();
  auto requestB = fixture.newIncomingRequest(*contextB);
  auto writeGate = kj::newPromiseAndFulfiller<void>();
  bool streamDestroyed = false;
  bool writeStarted = false;
  bool writeResolved = false;
  bool tlsStarterCalled = false;
  kj::Maybe<jsg::Ref<Socket>> sharedSocket;

  // Request A creates the socket and starts a pending write so writable.flush() would queue
  // behind it without dereferencing IoOwn<Writable>.
  fixture.enterContext(*requestA, [&](const TestFixture::Environment& env) {
    auto tlsStarter = kj::heap<kj::TlsStarterCallback>(
        kj::Function<kj::Promise<void>(kj::StringPtr)>([&](kj::StringPtr) -> kj::Promise<void> {
      tlsStarterCalled = true;
      return kj::READY_NOW;
    }));
    auto socket = setupSocket(env.js,
        kj::heap<GatedWriteStream>(streamDestroyed, writeStarted, kj::mv(writeGate.promise)),
        kj::str("example.com:5432"), kj::none, kj::none /* tls */, kj::none, kj::mv(tlsStarter),
        SecureTransportKind::STARTTLS, kj::str("example.com"), false /* isDefaultFetchPort */,
        kj::none);
    socket->handleProxyStatus(env.js, kj::Promise<kj::Maybe<kj::Exception>>(kj::none));
    socket->trackOpenedState(env.js);

    auto bytes = jsg::JsUint8Array::create(env.js, "x"_kjb);
    socket->getWritable(env.js)
        .writeForTest(env.js, bytes)
        .then(env.js, [&writeResolved](jsg::Lock&) {
      writeResolved = true;
    }).markAsHandled(env.js);
    sharedSocket = kj::mv(socket);
  });
  fixture.pollEventLoop();
  KJ_EXPECT(writeStarted);
  KJ_EXPECT(!writeResolved);

  // Request B attempts startTls() on request A's socket. It must fail immediately without
  // registering a flush continuation that would later upgrade request A's socket.
  bool threwCrossContext = false;
  fixture.enterContext(*requestB, [&](const TestFixture::Environment& env) {
    auto& socket = *KJ_ASSERT_NONNULL(sharedSocket);
    try {
      (void)socket.startTls(env.js, kj::none);
    } catch (jsg::JsExceptionThrown&) {
      threwCrossContext = true;
    } catch (kj::Exception&) {
      threwCrossContext = true;
    }
  });
  KJ_EXPECT(threwCrossContext);

  // Request B must have failed before calling writable.flush(), so no flush is queued behind
  // request A's pending write (a queued flush makes isClosedOrClosing() return true).
  fixture.enterContext(*requestA, [&](const TestFixture::Environment& env) {
    KJ_EXPECT(!KJ_ASSERT_NONNULL(sharedSocket)->getWritable(env.js).isClosedOrClosing(env.js));
  });

  // Completing request A's pending write must resolve the write without running any startTls
  // continuation on request A's socket.
  writeGate.fulfiller->fulfill();
  fixture.pollEventLoop();

  KJ_EXPECT(writeResolved);
  KJ_EXPECT(!tlsStarterCalled);
  fixture.enterContext(*requestA, [&](const TestFixture::Environment& env) {
    KJ_EXPECT(!KJ_ASSERT_NONNULL(sharedSocket)->getUpgraded());
    sharedSocket = kj::none;
  });

  requestB = nullptr;
  contextB = nullptr;
  requestA = nullptr;
  contextA = nullptr;
  fixture.pollEventLoop();
  KJ_EXPECT(streamDestroyed);
}

KJ_TEST("Socket::startTls rejects opened and stream when tlsStarter is empty") {
  TestFixture fixture;
  bool streamDestroyed = false;

  fixture.runInIoContext(kj::Function<kj::Promise<void>(const TestFixture::Environment&)>(
      [&](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto socket = setupSocket(env.js, kj::heap<ObservedIdleStream>(streamDestroyed),
        kj::str("example.com:5432"), kj::none, kj::none /* tls */, kj::none,
        kj::heap<kj::TlsStarterCallback>(), SecureTransportKind::STARTTLS, kj::str("example.com"),
        false /* isDefaultFetchPort */, kj::none);
    socket->handleProxyStatus(env.js, kj::Promise<kj::Maybe<kj::Exception>>(kj::none));
    socket->trackOpenedState(env.js);

    auto upgraded = socket->startTls(env.js, kj::none);
    auto& handler = KJ_ASSERT_NONNULL(env.js.tryGetTypeHandler<jsg::Ref<Socket>>());
    auto upgradedObj = KJ_ASSERT_NONNULL(
        jsg::JsValue(handler.wrap(env.js, kj::mv(upgraded))).tryCast<jsg::JsObject>());
    auto jsOpened =
        KJ_ASSERT_NONNULL(upgradedObj.get(env.js, "opened"_kj).tryCast<jsg::JsPromise>());
    auto openedPromise = env.context.awaitJs(env.js, env.js.toVoidPromise(jsOpened));
    auto readable =
        KJ_ASSERT_NONNULL(upgradedObj.get(env.js, "readable"_kj).tryCast<jsg::JsObject>());
    auto getReader =
        KJ_ASSERT_NONNULL(readable.get(env.js, "getReader"_kj).tryCast<jsg::JsFunction>());
    auto reader = KJ_ASSERT_NONNULL(getReader.call(env.js, readable).tryCast<jsg::JsObject>());
    auto read = KJ_ASSERT_NONNULL(reader.get(env.js, "read"_kj).tryCast<jsg::JsFunction>());
    auto jsReadPromise = KJ_ASSERT_NONNULL(read.call(env.js, reader).tryCast<jsg::JsPromise>());
    auto readPromise = env.context.awaitJs(env.js, env.js.toVoidPromise(jsReadPromise));
    env.js.runMicrotasks();

    bool openedRejected = false;
    try {
      co_await openedPromise;
    } catch (kj::Exception& e) {
      openedRejected = true;
      KJ_EXPECT(e.getDescription().contains("startTls() is not supported on this connection."), e);
    }
    KJ_EXPECT(openedRejected);

    bool readRejected = false;
    try {
      co_await readPromise;
    } catch (kj::Exception& e) {
      readRejected = true;
      KJ_EXPECT(e.getDescription().contains("startTls() is not supported on this connection."), e);
    }
    KJ_EXPECT(readRejected);
  }));
  KJ_EXPECT(streamDestroyed);
}

KJ_TEST("Socket::startTls skips upgrade when upgraded socket is GC'd before flush completes") {
  TestFixture fixture;
  auto context = fixture.newStatelessIoContext();
  auto request = fixture.newIncomingRequest(*context);
  auto writeGate = kj::newPromiseAndFulfiller<void>();
  bool streamDestroyed = false;
  bool writeStarted = false;
  bool writeResolved = false;
  bool secondWriteResolved = false;
  bool tlsStarterCalled = false;
  kj::Maybe<jsg::Ref<Socket>> keptSocket;

  fixture.enterContext(*request, [&](const TestFixture::Environment& env) {
    auto tlsStarter = kj::heap<kj::TlsStarterCallback>(
        kj::Function<kj::Promise<void>(kj::StringPtr)>([&](kj::StringPtr) -> kj::Promise<void> {
      tlsStarterCalled = true;
      return kj::READY_NOW;
    }));
    auto socket = setupSocket(env.js,
        kj::heap<GatedWriteStream>(streamDestroyed, writeStarted, kj::mv(writeGate.promise)),
        kj::str("example.com:5432"), kj::none, kj::none /* tls */, kj::none, kj::mv(tlsStarter),
        SecureTransportKind::STARTTLS, kj::str("example.com"), false /* isDefaultFetchPort */,
        kj::none);
    socket->handleProxyStatus(env.js, kj::Promise<kj::Maybe<kj::Exception>>(kj::none));
    socket->trackOpenedState(env.js);

    // Queue a pending write so writable.flush() waits for writeGate.
    auto bytes = jsg::JsUint8Array::create(env.js, "x"_kjb);
    socket->getWritable(env.js)
        .writeForTest(env.js, bytes)
        .then(env.js, [&writeResolved](jsg::Lock&) {
      writeResolved = true;
    }).markAsHandled(env.js);

    // Start TLS upgrade and immediately discard the returned upgraded socket.
    (void)socket->startTls(env.js, kj::none);
    keptSocket = kj::mv(socket);
  });
  fixture.pollEventLoop();
  KJ_EXPECT(writeStarted);
  KJ_EXPECT(!writeResolved);

  // Collect the discarded upgraded socket before the flush completes, dropping the KJ wait.
  fixture.enterWorkerLockSynchronously([](Worker::Lock& lock) {
    lock.getIsolate()->LowMemoryNotification();
    lock.getIsolate()->LowMemoryNotification();
  });
  fixture.pollEventLoop();

  // Complete the write so writable.flush() resolves; awaitJs() should skip the upgrade lambda.
  writeGate.fulfiller->fulfill();
  fixture.pollEventLoop();

  KJ_EXPECT(writeResolved);
  KJ_EXPECT(!tlsStarterCalled);
  KJ_EXPECT(!streamDestroyed);

  // Original plaintext socket was not detached and remains usable for reading and writing.
  fixture.enterContext(*request, [&](const TestFixture::Environment& env) {
    auto socket = kj::mv(KJ_ASSERT_NONNULL(keptSocket));
    keptSocket = kj::none;
    KJ_EXPECT(!socket->getUpgraded());
    auto bytes = jsg::JsUint8Array::create(env.js, "y"_kjb);
    socket->getWritable(env.js)
        .writeForTest(env.js, bytes)
        .then(env.js, [&secondWriteResolved](jsg::Lock&) {
      secondWriteResolved = true;
    }).markAsHandled(env.js);
    auto& handler = KJ_ASSERT_NONNULL(env.js.tryGetTypeHandler<jsg::Ref<Socket>>());
    auto socketObj = KJ_ASSERT_NONNULL(
        jsg::JsValue(handler.wrap(env.js, kj::mv(socket))).tryCast<jsg::JsObject>());
    auto readable =
        KJ_ASSERT_NONNULL(socketObj.get(env.js, "readable"_kj).tryCast<jsg::JsObject>());
    auto getReader =
        KJ_ASSERT_NONNULL(readable.get(env.js, "getReader"_kj).tryCast<jsg::JsFunction>());
    auto reader = KJ_ASSERT_NONNULL(getReader.call(env.js, readable).tryCast<jsg::JsObject>());
    auto releaseLock =
        KJ_ASSERT_NONNULL(reader.get(env.js, "releaseLock"_kj).tryCast<jsg::JsFunction>());
    releaseLock.call(env.js, reader);
  });
  fixture.pollEventLoop();
  KJ_EXPECT(secondWriteResolved);

  request = nullptr;
  context = nullptr;
  fixture.pollEventLoop();
  KJ_EXPECT(streamDestroyed);
}

KJ_TEST("IoContext::awaitJs traces JSG_VISITABLE_LAMBDA captures to break GC cycles") {
  TestFixture fixture;
  auto context = fixture.newStatelessIoContext();
  auto request = fixture.newIncomingRequest(*context);
  bool lambdaDestroyed = false;
  kj::Maybe<kj::Promise<void>> kjPromise;

  fixture.enterContext(*request, [&](const TestFixture::Environment& env) {
    // Build a reference cycle: the unresolved JS promise's `.then()` handler captures its own
    // resolver inside a JSG_VISITABLE_LAMBDA. If awaitJs() stored `func` behind an untraced IoOwn,
    // the resolver would act as a strong C++ root and the cycle would leak until IoContext
    // teardown. Keeping visitable `func` in the JS handler lets V8 GC collect the cycle and reject
    // the KJ promise immediately.
    auto paf = env.js.newPromiseAndResolver<void>();
    auto sentinel = kj::defer([&lambdaDestroyed]() { lambdaDestroyed = true; });
    kjPromise = env.context.awaitJs(env.js, kj::mv(paf.promise),
        JSG_VISITABLE_LAMBDA((resolver = kj::mv(paf.resolver), sentinel = kj::mv(sentinel)),
            (resolver), (jsg::Lock&)mutable {}));
  });

  fixture.enterWorkerLockSynchronously([](Worker::Lock& lock) {
    lock.getIsolate()->LowMemoryNotification();
    lock.getIsolate()->LowMemoryNotification();
  });
  fixture.pollEventLoop();

  KJ_ASSERT(lambdaDestroyed,
      "JSG_VISITABLE_LAMBDA cycle leaked until IoContext teardown; awaitJs() must keep visitable "
      "func GC-traced");

  bool rejectedNeverSettled = false;
  try {
    KJ_ASSERT_NONNULL(kjPromise).wait(fixture.getWaitScope());
  } catch (kj::Exception& e) {
    rejectedNeverSettled = true;
    KJ_EXPECT(e.getDescription().contains("never"), e);
  }
  KJ_EXPECT(rejectedNeverSettled);

  kjPromise = kj::none;
  request = nullptr;
  context = nullptr;
  fixture.pollEventLoop();
}
}  // namespace
}  // namespace workerd::api
