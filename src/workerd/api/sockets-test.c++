#include "global-scope.h"
#include "sockets.h"

#include <workerd/io/frankenvalue.h>
#include <workerd/io/io-context.h>
#include <workerd/io/worker-interface.h>
#include <workerd/io/worker.h>
#include <workerd/tests/test-fixture.h>

#include <capnp/message.h>
#include <capnp/rpc-twoparty.h>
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
  bool called = false;
  bool closed = false;
  bool receiving = false;
  uint sent = 0;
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
    KJ_REQUIRE_NONNULL(state.tryGet(), "test state destroyed").called = true;
    return kj::evalLater([state = state, datagram]() {
      auto& live = KJ_REQUIRE_NONNULL(state.tryGet(), "test state destroyed");
      ++live.sent;
      live.observed = kj::heapArray<kj::byte>(datagram);
    });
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
        result(kj::mv(result)) {}

 private:
  kj::Promise<void> sendWithAck(SendWithAckContext context) override {
    KJ_EXPECT(context.getParams().getDatagram() == "packet"_kjb);
    called->fulfill();
    return kj::mv(result);
  }

  kj::Own<kj::PromiseFulfiller<void>> called;
  kj::Promise<void> result;
};

class UdpSendTestDispatcher final: public rpc::EventDispatcher::Server {
 public:
  explicit UdpSendTestDispatcher(rpc::DatagramStream::Client stream): stream(kj::mv(stream)) {}

  rpc::DatagramStream::Client received = nullptr;

 private:
  kj::Promise<void> openUdp(OpenUdpContext context) override {
    received = context.getParams().getReceived();
    context.getResults().setSend(stream);
    return kj::READY_NOW;
  }

  rpc::DatagramStream::Client stream;
};

kj::Own<DatagramChannel> openTestUdpChannel(
    rpc::EventDispatcher::Client dispatcher, kj::WaitScope& waitScope) {
  capnp::ByteStreamFactory byteStreamFactory;
  kj::HttpHeaderTable::Builder headerTableBuilder;
  capnp::HttpOverCapnpFactory httpOverCapnpFactory(
      byteStreamFactory, headerTableBuilder, capnp::HttpOverCapnpFactory::LEVEL_2);
  auto headerTable = headerTableBuilder.build();
  auto opened = kj::newPromiseAndFulfiller<kj::Own<DatagramChannel>>();
  UdpEgressCustomEvent event(kj::str("example.com:8125"), kj::mv(opened.fulfiller));
  event
      .sendRpc(httpOverCapnpFactory, byteStreamFactory, getUnsupportedFrankenvalueHandler(),
          kj::mv(dispatcher))
      .wait(waitScope);
  return opened.promise.wait(waitScope);
}

KJ_TEST("Outbound UDP RPC send waits for transport completion and reports its error") {
  kj::EventLoop loop;
  kj::WaitScope waitScope(loop);
  auto called = kj::newPromiseAndFulfiller<void>();
  auto result = kj::newPromiseAndFulfiller<void>();
  rpc::DatagramStream::Client stream =
      kj::heap<DelayedUdpSendStream>(kj::mv(called.fulfiller), kj::mv(result.promise));
  rpc::EventDispatcher::Client dispatcher = kj::heap<UdpSendTestDispatcher>(kj::mv(stream));
  auto channel = openTestUdpChannel(dispatcher, waitScope);
  auto sent = channel->send("packet"_kjb).eagerlyEvaluate(nullptr);
  called.promise.wait(waitScope);
  KJ_EXPECT(!sent.poll(waitScope));
  result.fulfiller->reject(KJ_EXCEPTION(FAILED, "test UDP transport rejected the payload"));
  KJ_EXPECT_THROW_MESSAGE("test UDP transport rejected the payload", sent.wait(waitScope));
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

  flags.setUdpIngress(false);
  flags.setWorkerdExperimental(true);
  KJ_EXPECT(socketHasProtocolProperty(flags.asReader()));

  flags.setWorkerdExperimental(false);
  flags.setOutboundUdpSockets(true);
  KJ_EXPECT(socketHasProtocolProperty(flags.asReader()));
}

void runDatagramSnapshotTest(CompatibilityFlags::Reader flags) {
  TestFixture fixture(TestFixture::SetupParams{.featureFlags = flags});
  kj::Pin<AsyncSendState> state;

  fixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto socket = setupDatagramSocket(
        env.js, kj::heap<AsyncObservingDatagramChannel>(state.addWeak()), kj::none, kj::none);

    auto data = jsg::JsUint8Array::create(env.js, "before"_kjb);
    auto chunk = [&]() -> jsg::JsValue {
      if (flags.getOutboundUdpSockets()) return data;
      auto& handler = KJ_ASSERT_NONNULL(env.js.tryGetTypeHandler<jsg::Ref<Datagram>>());
      return jsg::JsValue(handler.wrap(env.js, env.js.alloc<Datagram>(env.js, data)));
    }();
    auto writePromise = socket->getWritable(env.js).writeForTest(env.js, chunk);
    env.js.runMicrotasks();
    KJ_REQUIRE(state->called);

    data.asArrayPtr().copyFrom("after!"_kjb);
    return env.context.awaitJs(env.js, kj::mv(writePromise));
  });

  KJ_EXPECT(state->observed.asPtr() == "before"_kjb);
}

KJ_TEST("UDP writable stream snapshots bytes before asynchronous send") {
  for (bool rawValues: {false, true}) {
    for (bool tsStreams: {false, true}) {
      capnp::MallocMessageBuilder flagsMessage;
      auto flags = flagsMessage.initRoot<CompatibilityFlags>();
      flags.setStreamsJavaScriptControllers(true);
      flags.setUdpIngress(true);
      flags.setOutboundUdpSockets(rawValues);
      flags.setTypeScriptImplementedStreams(tsStreams);
      runDatagramSnapshotTest(flags.asReader());
    }
  }
}

KJ_TEST("UDP socket close drains queued writes with or without a queued writable close") {
  for (bool tsStreams: {false, true}) {
    for (bool writerClose: {false, true}) {
      capnp::MallocMessageBuilder flagsMessage;
      auto flags = flagsMessage.initRoot<CompatibilityFlags>();
      flags.setStreamsJavaScriptControllers(true);
      flags.setOutboundUdpSockets(true);
      flags.setTypeScriptImplementedStreams(tsStreams);
      TestFixture fixture(TestFixture::SetupParams{.featureFlags = flags.asReader()});
      kj::Pin<AsyncSendState> state;
      fixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
        auto socket = setupDatagramSocket(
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
      KJ_EXPECT(state->observed.asPtr() == "second"_kjb, tsStreams, writerClose);
      KJ_EXPECT(state->closed, tsStreams, writerClose);
    }
  }
}

KJ_TEST("UDP socket closed settles when a read observes EOF or a transport failure") {
  for (bool tsStreams: {false, true}) {
    for (bool fail: {false, true}) {
      capnp::MallocMessageBuilder flagsMessage;
      auto flags = flagsMessage.initRoot<CompatibilityFlags>();
      flags.setStreamsJavaScriptControllers(true);
      flags.setOutboundUdpSockets(true);
      flags.setTypeScriptImplementedStreams(tsStreams);
      TestFixture fixture(TestFixture::SetupParams{.featureFlags = flags.asReader()});
      fixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
        auto socket =
            setupDatagramSocket(env.js, kj::heap<EndingDatagramChannel>(fail), kj::none, kj::none);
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
    flags.setOutboundUdpSockets(true);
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
      auto socket = setupDatagramSocket(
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

KJ_TEST("UDP teardown preserves an already failed write across stream compatibility modes") {
  class FailedSendChannel final: public DatagramChannel {
   public:
    kj::Promise<kj::Maybe<kj::Array<kj::byte>>> receive() override {
      return kj::Maybe<kj::Array<kj::byte>>(kj::none);
    }
    kj::Promise<void> send(kj::ArrayPtr<const kj::byte>) override {
      return KJ_EXCEPTION(FAILED, "jsg.Error: UDP test send failed");
    }
  };
  for (bool tsStreams: {false, true}) {
    for (bool pedantic: {false, true}) {
      for (bool eof: {false, true}) {
        capnp::MallocMessageBuilder flagsMessage;
        auto flags = flagsMessage.initRoot<CompatibilityFlags>();
        flags.setStreamsJavaScriptControllers(true);
        flags.setOutboundUdpSockets(true);
        flags.setTypeScriptImplementedStreams(tsStreams);
        flags.setPedanticWpt(pedantic);
        TestFixture fixture(TestFixture::SetupParams{.featureFlags = flags.asReader()});
        auto request = fixture.newIncomingRequest();
        kj::Promise<void> completed = nullptr;
        kj::Promise<void> closed = nullptr;
        jsg::WeakRef<Socket> weak = nullptr;
        fixture.enterContext(*request, [&](const TestFixture::Environment& env) {
          auto socket =
              setupDatagramSocket(env.js, kj::heap<FailedSendChannel>(), kj::none, kj::none);
          weak = socket.getWeakRef(env.js);
          auto sent = socket->getWritable(env.js).writeForTest(
              env.js, jsg::JsUint8Array::create(env.js, "packet"_kjb));
          completed = env.context.awaitJs(env.js, kj::mv(sent)).then([]() {
            KJ_FAIL_EXPECT("UDP write unexpectedly succeeded");
          }, [](kj::Exception&& e) {
            KJ_EXPECT(e.getDescription().contains("UDP test send failed"), e);
          });
          auto& handler = KJ_ASSERT_NONNULL(env.js.tryGetTypeHandler<jsg::Ref<Socket>>());
          auto object = KJ_ASSERT_NONNULL(
              jsg::JsValue(handler.wrap(env.js, kj::mv(socket))).tryCast<jsg::JsObject>());
          env.js.global().set(env.js, "failedSendSocket"_kj, object);
          auto promise =
              KJ_ASSERT_NONNULL(object.get(env.js, "closed"_kj).tryCast<jsg::JsPromise>());
          closed = env.context.awaitJs(env.js, env.js.toVoidPromise(promise)).then([]() {
            KJ_FAIL_EXPECT("socket.closed unexpectedly fulfilled after a failed send");
          }, [tsStreams, pedantic, eof](kj::Exception&& e) {
            KJ_EXPECT(
                e.getDescription().contains("UDP test send failed"), e, tsStreams, pedantic, eof);
          });
        });
        completed.wait(fixture.getWaitScope());
        fixture.enterContext(*request, [&](const TestFixture::Environment& env) {
          auto socket = KJ_ASSERT_NONNULL(weak.tryAddRef(env.js));
          if (!eof) {
            completed = env.context.awaitJs(env.js, socket->close(env.js));
            return;
          }
          auto object = KJ_ASSERT_NONNULL(
              env.js.global().get(env.js, "failedSendSocket"_kj).tryCast<jsg::JsObject>());
          auto readable =
              KJ_ASSERT_NONNULL(object.get(env.js, "readable"_kj).tryCast<jsg::JsObject>());
          auto getReader =
              KJ_ASSERT_NONNULL(readable.get(env.js, "getReader"_kj).tryCast<jsg::JsFunction>());
          auto reader =
              KJ_ASSERT_NONNULL(getReader.call(env.js, readable).tryCast<jsg::JsObject>());
          auto read = KJ_ASSERT_NONNULL(reader.get(env.js, "read"_kj).tryCast<jsg::JsFunction>());
          KJ_ASSERT_NONNULL(read.call(env.js, reader).tryCast<jsg::JsPromise>())
              .markAsHandled(env.js);
          completed = kj::READY_NOW;
        });
        completed.wait(fixture.getWaitScope());
        closed.wait(fixture.getWaitScope());
        fixture.drainAndDestroy(kj::mv(request));
      }
    }
  }
}

KJ_TEST("UDP EOF joins an already queued writable close and preserves its failure") {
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
      flags.setOutboundUdpSockets(true);
      flags.setTypeScriptImplementedStreams(tsStreams);
      TestFixture fixture(TestFixture::SetupParams{.featureFlags = flags.asReader()});
      auto request = fixture.newIncomingRequest();
      auto sent = kj::newPromiseAndFulfiller<void>();
      kj::Promise<void> closed = nullptr;
      fixture.enterContext(*request, [&](const TestFixture::Environment& env) {
        auto socket = setupDatagramSocket(
            env.js, kj::heap<PendingSendChannel>(kj::mv(sent.promise)), kj::none, kj::none);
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

KJ_TEST("UDP completion survives GC without rooting unused sockets") {
  for (bool retainParts: {false, true}) {
    for (bool tsStreams: {false, true}) {
      for (bool fail: {false, true}) {
        capnp::MallocMessageBuilder flagsMessage;
        auto flags = flagsMessage.initRoot<CompatibilityFlags>();
        flags.setStreamsJavaScriptControllers(true);
        flags.setOutboundUdpSockets(true);
        flags.setTypeScriptImplementedStreams(tsStreams);
        TestFixture fixture(TestFixture::SetupParams{.featureFlags = flags.asReader()});
        auto request = fixture.newIncomingRequest();
        jsg::WeakRef<Socket> weak = nullptr;
        kj::Own<void> pendingEvent;
        fixture.enterContext(*request, [&](const TestFixture::Environment& env) {
          pendingEvent = env.context.registerPendingEvent();
          auto socket = setupDatagramSocket(
              env.js, kj::heap<EndingDatagramChannel>(fail), kj::none, kj::none);
          weak = socket.getWeakRef(env.js);
          auto& handler = KJ_ASSERT_NONNULL(env.js.tryGetTypeHandler<jsg::Ref<Socket>>());
          auto object = KJ_ASSERT_NONNULL(
              jsg::JsValue(handler.wrap(env.js, kj::mv(socket))).tryCast<jsg::JsObject>());
          auto closed = object.get(env.js, "closed"_kj);
          auto readable = object.get(env.js, "readable"_kj);
          if (retainParts) {
            env.js.global().set(env.js, "retainedClosed"_kj, closed);
            env.js.global().set(env.js, "retainedReadable"_kj, readable);
          }
        });
        // Finish the open observer before collection so it cannot keep the Socket alive.
        fixture.pollEventLoop();
        kj::Promise<void> completed = nullptr;
        fixture.enterContext(*request, [&](const TestFixture::Environment& env) {
          env.isolate->RequestGarbageCollectionForTesting(
              v8::Isolate::kFullGarbageCollection, v8::StackState::kNoHeapPointers);
          if (!retainParts) {
            KJ_EXPECT(!weak.isAlive(), tsStreams, fail);
            completed = kj::READY_NOW;
            return;
          }
          auto closed = KJ_ASSERT_NONNULL(
              env.js.global().get(env.js, "retainedClosed"_kj).tryCast<jsg::JsPromise>());
          auto readable = KJ_ASSERT_NONNULL(
              env.js.global().get(env.js, "retainedReadable"_kj).tryCast<jsg::JsObject>());
          auto getReader =
              KJ_ASSERT_NONNULL(readable.get(env.js, "getReader"_kj).tryCast<jsg::JsFunction>());
          auto reader =
              KJ_ASSERT_NONNULL(getReader.call(env.js, readable).tryCast<jsg::JsObject>());
          auto read = KJ_ASSERT_NONNULL(reader.get(env.js, "read"_kj).tryCast<jsg::JsFunction>());
          KJ_ASSERT_NONNULL(read.call(env.js, reader).tryCast<jsg::JsPromise>())
              .markAsHandled(env.js);
          auto settled = env.context.awaitJs(env.js, env.js.toVoidPromise(closed)).then([fail]() {
            KJ_EXPECT(!fail);
            return true;
          }, [fail](kj::Exception&& e) {
            KJ_EXPECT(fail);
            KJ_EXPECT(e.getDescription().contains("UDP test transport disconnected"), e);
            return true;
          });
          completed = settled.exclusiveJoin(turnTimeout(100).then([](size_t) {
            return false;
          })).then([](bool done) { KJ_EXPECT(done, "closed stayed pending after GC"); });
        });
        completed.wait(fixture.getWaitScope());
        pendingEvent = nullptr;
        fixture.drainAndDestroy(kj::mv(request));
      }
    }
  }
}

KJ_TEST("An unread UDP socket does not prevent hung-request detection") {
  for (bool tsStreams: {false, true}) {
    capnp::MallocMessageBuilder flagsMessage;
    auto flags = flagsMessage.initRoot<CompatibilityFlags>();
    flags.setStreamsJavaScriptControllers(true);
    flags.setOutboundUdpSockets(true);
    flags.setTypeScriptImplementedStreams(tsStreams);
    TestFixture fixture(TestFixture::SetupParams{.featureFlags = flags.asReader()});
    auto context = fixture.newStatelessIoContext();
    auto request = fixture.newIncomingRequest(*context);
    fixture.enterContext(*request, [&](const TestFixture::Environment& env) {
      auto socket =
          setupDatagramSocket(env.js, kj::heap<EndingDatagramChannel>(false), kj::none, kj::none);
      auto& handler = KJ_ASSERT_NONNULL(env.js.tryGetTypeHandler<jsg::Ref<Socket>>());
      // Keep the unread socket reachable, as a send-only application can do.
      env.js.global().set(
          env.js, "udpSocket"_kj, jsg::JsValue(handler.wrap(env.js, kj::mv(socket))));
      auto pending = env.context.registerPendingEvent();
    });
    fixture.pollEventLoop();
    KJ_IF_SOME(reason, context->getAbortReason()) {
      KJ_EXPECT(reason.getDescription().contains("had hung"), reason);
    } else {
      KJ_FAIL_EXPECT("An unread UDP socket kept the request alive without I/O");
    }
    fixture.drainAndDestroy(kj::mv(request));
  }
}

KJ_TEST("UDP close releases the channel after a rejected write") {
  for (bool tsStreams: {false, true}) {
    capnp::MallocMessageBuilder flagsMessage;
    auto flags = flagsMessage.initRoot<CompatibilityFlags>();
    flags.setStreamsJavaScriptControllers(true);
    flags.setOutboundUdpSockets(true);
    flags.setTypeScriptImplementedStreams(tsStreams);
    TestFixture fixture(TestFixture::SetupParams{.featureFlags = flags.asReader()});
    kj::Pin<AsyncSendState> state;
    fixture.runInIoContext(kj::Function<kj::Promise<void>(const TestFixture::Environment&)>(
        [&](const TestFixture::Environment& env) -> kj::Promise<void> {
      auto socket = setupDatagramSocket(
          env.js, kj::heap<AsyncObservingDatagramChannel>(state.addWeak()), kj::none, kj::none);
      socket->getWritable(env.js)
          .writeForTest(env.js, env.js.str("invalid"_kj))
          .markAsHandled(env.js);
      env.js.runMicrotasks();
      return env.context.awaitJs(env.js, socket->close(env.js)).then([state = state.addWeak()]() {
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
    flags.setOutboundUdpSockets(true);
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
      auto socket = setupDatagramSocket(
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

}  // namespace
}  // namespace workerd::api
