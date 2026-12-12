// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#include <workerd/api/basics.h>
#include <workerd/api/worker-rpc.h>
#include <workerd/io/external-pusher.h>
#include <workerd/tests/test-fixture.h>

#include <capnp/capability.h>
#include <capnp/message.h>
#include <kj/test.h>

namespace workerd::api {
namespace {

constexpr int64_t REASON_SIZE = 1024 * 1024;
constexpr uint DELIVERIES = 8;

jsg::JsValue makeReason(jsg::Lock& js) {
  return js.str(kj::str(kj::repeat('x', REASON_SIZE)));
}

// The isolate's external memory, including adjustments not yet applied.
int64_t getExternalMemory(jsg::Lock& js) {
  js.getExternalMemoryTarget()->applyDeferredMemoryUpdate();
  return js.v8Isolate->GetExternalMemory();
}

// External memory held by an abort's queued deliveries, and still held once they have run.
struct QueuedAbortMemory {
  int64_t queued;
  int64_t retained;
};

// Creates a signal in one non-actor IoContext, has `registerDeliveries` register deliveries on it
// in another, and aborts it from the first, which queues the deliveries in the second. Then runs
// them.
QueuedAbortMemory measureQueuedAbort(TestFixture& fixture,
    kj::FunctionParam<void(TestFixture::Environment&, AbortSignal&)> registerDeliveries) {
  auto ownerContext = fixture.newIoContext();
  auto owner = fixture.newIncomingRequest(*ownerContext);
  auto aborterContext = fixture.newIoContext();
  auto aborter = fixture.newIncomingRequest(*aborterContext);
  // Simulates outstanding I/O, so hang detection doesn't abort the contexts when the loop is idle.
  auto ownerPendingEvent = ownerContext->registerPendingEvent();
  auto aborterPendingEvent = aborterContext->registerPendingEvent();

  kj::Maybe<jsg::Ref<AbortSignal>> signal;
  fixture.enterContext(
      *aborter, [&](TestFixture::Environment& env) { signal = env.js.alloc<AbortSignal>(); });
  fixture.enterContext(*owner,
      [&](TestFixture::Environment& env) { registerDeliveries(env, *KJ_ASSERT_NONNULL(signal)); });

  QueuedAbortMemory memory{};
  int64_t before = 0;
  fixture.enterContext(*aborter, [&](TestFixture::Environment& env) {
    before = getExternalMemory(env.js);
    KJ_ASSERT_NONNULL(signal)->triggerAbort(
        env.js, kj::OneOf<kj::Exception, jsg::JsValue>(makeReason(env.js)));
    memory.queued = getExternalMemory(env.js) - before;
  });

  fixture.pollEventLoop();
  fixture.enterContext(*aborter, [&](TestFixture::Environment& env) {
    memory.retained = getExternalMemory(env.js) - before;
    signal = kj::none;
  });

  fixture.drainAndDestroy(kj::mv(aborter));
  fixture.drainAndDestroy(kj::mv(owner));
  return memory;
}

KJ_TEST("queued native abort deliveries share one counted copy of the exception") {
  TestFixture fixture;
  uint delivered = 0;
  kj::Vector<kj::Own<void>> registrations;
  auto memory =
      measureQueuedAbort(fixture, [&](TestFixture::Environment& env, AbortSignal& signal) {
    for (uint i = 0; i < DELIVERIES; i++) {
      registrations.add(signal.addAbortAction(
          env.js, [&delivered](jsg::Lock&, const kj::Exception&) { ++delivered; }));
    }
  });

  // The copy holds the reason once or twice (stringified, and possibly serialized); a copy per
  // delivery would hold it at least DELIVERIES times.
  KJ_EXPECT(memory.queued >= REASON_SIZE && memory.queued < 4 * REASON_SIZE, memory.queued);
  KJ_EXPECT(delivered == DELIVERIES, delivered);
  KJ_EXPECT(memory.retained < REASON_SIZE, memory.retained);
}

KJ_TEST("a native abort delivery to an idle actor waits for its next request") {
  TestFixture fixture({.actorId = Worker::Actor::Id(kj::str("idle-native-delivery-test"))});
  auto actorContext = fixture.newIoContext();
  auto statelessContext = fixture.newStatelessIoContext();
  auto aborter = fixture.newIncomingRequest(*statelessContext);
  // Simulates outstanding I/O, so hang detection doesn't abort the aborter when the loop is idle.
  auto aborterPendingEvent = statelessContext->registerPendingEvent();

  kj::Maybe<jsg::Ref<AbortSignal>> signal;
  fixture.enterContext(
      *aborter, [&](TestFixture::Environment& env) { signal = env.js.alloc<AbortSignal>(); });

  // Registered by an actor request that then ends, leaving the actor idle.
  uint delivered = 0;
  kj::Own<void> registration;
  auto registering = fixture.newIncomingRequest(*actorContext);
  fixture.enterContext(*registering, [&](TestFixture::Environment& env) {
    registration = KJ_ASSERT_NONNULL(signal)->addAbortAction(
        env.js, [&delivered](jsg::Lock&, const kj::Exception&) { ++delivered; });
  });
  fixture.drainAndDestroy(kj::mv(registering));

  fixture.enterContext(*aborter, [&](TestFixture::Environment& env) {
    KJ_ASSERT_NONNULL(signal)->triggerAbort(
        env.js, kj::OneOf<kj::Exception, jsg::JsValue>(jsg::JsValue(env.js.str("done"_kj))));
  });
  fixture.pollEventLoop();
  KJ_EXPECT(delivered == 0, delivered);
  KJ_EXPECT(actorContext->getAbortReason() == kj::none, actorContext->getAbortReason());

  auto next = fixture.newIncomingRequest(*actorContext);
  fixture.pollEventLoop();
  KJ_EXPECT(delivered == 1, delivered);
  KJ_EXPECT(actorContext->getAbortReason() == kj::none, actorContext->getAbortReason());

  fixture.drainAndDestroy(kj::mv(next));
  fixture.enterContext(*aborter, [&](TestFixture::Environment&) {
    registration = nullptr;
    signal = kj::none;
  });
  fixture.drainAndDestroy(kj::mv(aborter));
}

// Counts the aborts sent to a signal's RPC clones.
class CountingAbortTrigger final: public rpc::AbortTrigger::Server {
 public:
  explicit CountingAbortTrigger(uint& aborts): aborts(aborts) {}

  kj::Promise<void> abort(AbortContext) override {
    ++aborts;
    return kj::READY_NOW;
  }

 private:
  uint& aborts;
};

// Stands in for the receiving end of RPC, giving each serialized signal a CountingAbortTrigger.
class TestExternalPusher final: public rpc::JsValue::ExternalPusher::Server {
 public:
  explicit TestExternalPusher(uint& aborts): aborts(aborts) {}

  kj::Promise<void> pushAbortSignal(PushAbortSignalContext context) override {
    context.initResults().setTrigger(kj::heap<CountingAbortTrigger>(aborts));
    return kj::READY_NOW;
  }

 private:
  uint& aborts;
};

// Serializes `signal` for RPC to `pusher`'s end, which registers an RPC clone with the signal.
void cloneForRpc(jsg::Lock& js, AbortSignal& signal, rpc::JsValue::ExternalPusher::Client& pusher) {
  RpcSerializerExternalHandler handler(RpcSerializerExternalHandler::TRANSFER, pusher, kj::none);
  jsg::Serializer serializer(js, {.externalHandler = handler});
  signal.serialize(js, serializer);
}

KJ_TEST("queued RPC abort deliveries share one counted copy of the serialized reason") {
  capnp::MallocMessageBuilder flagsMessage;
  auto flags = flagsMessage.initRoot<CompatibilityFlags>();
  flags.setAbortSignalRpc(true);
  uint aborts = 0;
  TestFixture fixture({.featureFlags = flags.asReader()});
  rpc::JsValue::ExternalPusher::Client pusher = kj::heap<TestExternalPusher>(aborts);

  int64_t capacity = 0;
  auto memory =
      measureQueuedAbort(fixture, [&](TestFixture::Environment& env, AbortSignal& signal) {
    for (uint i = 0; i < DELIVERIES; i++) {
      cloneForRpc(env.js, signal, pusher);
    }

    // The abort serializes its reason the same way, into a buffer of this capacity.
    jsg::Serializer serializer(env.js);
    serializer.write(env.js, makeReason(env.js));
    capacity = serializer.release().dataCapacity;
  });

  // A copy per clone would hold the buffer DELIVERIES times.
  KJ_EXPECT(memory.queued >= capacity && memory.queued < 2 * capacity, memory.queued, capacity);
  KJ_EXPECT(aborts == DELIVERIES, aborts);
  KJ_EXPECT(memory.retained < REASON_SIZE, memory.retained);
}

constexpr uint REGISTRATIONS = 100;

// Sends `signal` from `sender`'s context to `receiver`'s over RPC, as passing it to a JS RPC call
// would, and returns the clone. The receiver's context owns the clone's RPC subscription.
jsg::Ref<AbortSignal> sendOverRpc(TestFixture& fixture,
    IoContext::IncomingRequest& sender,
    AbortSignal& signal,
    IoContext::IncomingRequest& receiver) {
  capnp::MallocMessageBuilder message;
  capnp::BuilderCapabilityTable caps;
  auto value = caps.imbue(message.initRoot<rpc::JsValue>());
  rpc::JsValue::ExternalPusher::Client pusher = receiver.getContext().getExternalPusher();
  fixture.enterContext(sender, [&](TestFixture::Environment& env) {
    RpcSerializerExternalHandler handler(
        RpcSerializerExternalHandler::TRANSFER, kj::mv(pusher), kj::none);
    jsg::Serializer serializer(env.js, {.externalHandler = handler});
    signal.serialize(env.js, serializer);
    value.setV8Serialized(serializer.release().data);
    value.adoptExternals(handler.build(capnp::Orphanage::getForMessageContaining(value)));
  });

  kj::Maybe<jsg::Ref<AbortSignal>> clone;
  fixture.enterContext(receiver, [&](TestFixture::Environment& env) {
    auto reader = value.asReader();
    RpcStubDisposalGroup disposalGroup;
    RpcDeserializerExternalHandler handler(reader.getExternals(), disposalGroup, kj::none);
    jsg::Deserializer deserializer(env.js, reader.getV8Serialized(), kj::none, kj::none,
        jsg::Deserializer::Options{.externalHandler = handler});
    clone = AbortSignal::deserialize(env.js, rpc::SerializationTag::ABORT_SIGNAL, deserializer);
  });
  return KJ_ASSERT_NONNULL(kj::mv(clone));
}

// Registers and unregisters an abort action on `signal` REGISTRATIONS times.
void churnAbortActions(jsg::Lock& js, AbortSignal& signal) {
  for (uint i = 0; i < REGISTRATIONS; i++) {
    auto registration = signal.addAbortAction(js, [](jsg::Lock&, const kj::Exception&) {});
  }
}

KJ_TEST("an idle actor queues one request to arm a received signal's RPC subscription") {
  capnp::MallocMessageBuilder flagsMessage;
  auto flags = flagsMessage.initRoot<CompatibilityFlags>();
  flags.setAbortSignalRpc(true);
  TestFixture fixture({.featureFlags = flags.asReader(),
    .actorId = Worker::Actor::Id(kj::str("idle-receiver-test"))});
  auto actorContext = fixture.newIoContext();
  auto receiverQueue = actorContext->getCrossContextExecutor();
  auto statelessContext = fixture.newStatelessIoContext();
  auto sender = fixture.newIncomingRequest(*statelessContext);
  // Simulates outstanding I/O, so hang detection doesn't abort the sender when the loop is idle.
  auto senderPendingEvent = statelessContext->registerPendingEvent();

  kj::Maybe<jsg::Ref<AbortSignal>> signal;
  kj::Maybe<jsg::Ref<AbortSignal>> clone;
  fixture.enterContext(
      *sender, [&](TestFixture::Environment& env) { signal = env.js.alloc<AbortSignal>(); });
  auto receiving = fixture.newIncomingRequest(*actorContext);
  clone = sendOverRpc(fixture, *sender, *KJ_ASSERT_NONNULL(signal), *receiving);
  fixture.drainAndDestroy(kj::mv(receiving));

  // The abort reaches the idle receiver, but nothing there observes the clone, so its
  // subscription stays unarmed.
  fixture.enterContext(*sender, [&](TestFixture::Environment& env) {
    KJ_ASSERT_NONNULL(signal)->triggerAbort(
        env.js, kj::OneOf<kj::Exception, jsg::JsValue>(jsg::JsValue(env.js.str("done"_kj))));
  });
  fixture.pollEventLoop();

  // The sender's registrations queue one request on the receiver to arm it, which stays queued.
  uint delivered = 0;
  kj::Own<void> observer;
  fixture.enterContext(*sender, [&](TestFixture::Environment& env) {
    auto& received = *KJ_ASSERT_NONNULL(clone);
    churnAbortActions(env.js, received);
    observer = received.addAbortAction(
        env.js, [&delivered](jsg::Lock&, const kj::Exception&) { ++delivered; });
  });
  fixture.pollEventLoop();
  KJ_EXPECT(receiverQueue.getQueuedActionCountForTest() == 1,
      receiverQueue.getQueuedActionCountForTest());
  KJ_EXPECT(delivered == 0, delivered);

  // The receiver's next request arms the subscription, delivering the abort.
  auto next = fixture.newIncomingRequest(*actorContext);
  fixture.pollEventLoop();
  KJ_EXPECT(delivered == 1, delivered);
  KJ_EXPECT(receiverQueue.getQueuedActionCountForTest() == 0,
      receiverQueue.getQueuedActionCountForTest());
  KJ_EXPECT(actorContext->getAbortReason() == kj::none, actorContext->getAbortReason());

  fixture.drainAndDestroy(kj::mv(next));
  fixture.enterContext(*sender, [&](TestFixture::Environment&) {
    observer = nullptr;
    clone = kj::none;
    signal = kj::none;
  });
  fixture.drainAndDestroy(kj::mv(sender));
}

KJ_TEST("registrations from other contexts queue one request per received signal to arm it") {
  capnp::MallocMessageBuilder flagsMessage;
  auto flags = flagsMessage.initRoot<CompatibilityFlags>();
  flags.setAbortSignalRpc(true);
  TestFixture fixture({.featureFlags = flags.asReader(),
    .actorId = Worker::Actor::Id(kj::str("busy-receiver-test"))});
  auto actorContext = fixture.newIoContext();
  auto receiverQueue = actorContext->getCrossContextExecutor();
  auto statelessContext = fixture.newStatelessIoContext();
  auto sender = fixture.newIncomingRequest(*statelessContext);
  // Simulates outstanding I/O, so hang detection doesn't abort the sender when the loop is idle.
  auto senderPendingEvent = statelessContext->registerPendingEvent();
  auto receiving = fixture.newIncomingRequest(*actorContext);

  kj::Maybe<jsg::Ref<AbortSignal>> signal;
  kj::Maybe<jsg::Ref<AbortSignal>> clone;
  fixture.enterContext(
      *sender, [&](TestFixture::Environment& env) { signal = env.js.alloc<AbortSignal>(); });
  clone = sendOverRpc(fixture, *sender, *KJ_ASSERT_NONNULL(signal), *receiving);

  // Aborted, so that the subscription completes once armed, letting the receiver's request
  // finish draining.
  fixture.enterContext(*sender, [&](TestFixture::Environment& env) {
    KJ_ASSERT_NONNULL(signal)->triggerAbort(
        env.js, kj::OneOf<kj::Exception, jsg::JsValue>(jsg::JsValue(env.js.str("done"_kj))));
  });
  fixture.pollEventLoop();

  // Holding the receiver's input lock keeps the request to arm the subscription queued, while
  // another context makes REGISTRATIONS registrations on the clone.
  auto inputLock = fixture.getActor().getInputGate().wait(nullptr).wait(fixture.getWaitScope());
  fixture.enterContext(*sender,
      [&](TestFixture::Environment& env) { churnAbortActions(env.js, *KJ_ASSERT_NONNULL(clone)); });
  fixture.pollEventLoop();
  KJ_EXPECT(receiverQueue.getQueuedActionCountForTest() == 1,
      receiverQueue.getQueuedActionCountForTest());

  // Running it arms the subscription without aborting the receiver.
  { auto released = kj::mv(inputLock); }
  fixture.pollEventLoop();
  KJ_EXPECT(receiverQueue.getQueuedActionCountForTest() == 0,
      receiverQueue.getQueuedActionCountForTest());
  KJ_EXPECT(actorContext->getAbortReason() == kj::none, actorContext->getAbortReason());

  fixture.drainAndDestroy(kj::mv(receiving));
  fixture.enterContext(*sender, [&](TestFixture::Environment&) {
    clone = kj::none;
    signal = kj::none;
  });
  fixture.drainAndDestroy(kj::mv(sender));
}

KJ_TEST("pending RPC abort is hidden until awaitIo delivers triggerAbort") {
  capnp::MallocMessageBuilder flagsMessage;
  auto flags = flagsMessage.initRoot<CompatibilityFlags>();
  flags.setAbortSignalRpc(true);
  TestFixture fixture({.featureFlags = flags.asReader(),
    .actorId = Worker::Actor::Id(kj::str("hidden-pending-abort-test"))});
  auto actorContext = fixture.newIoContext();
  auto statelessContext = fixture.newStatelessIoContext();
  auto sender = fixture.newIncomingRequest(*statelessContext);
  auto senderPendingEvent = statelessContext->registerPendingEvent();
  auto receiving = fixture.newIncomingRequest(*actorContext);

  kj::Maybe<jsg::Ref<AbortSignal>> signal;
  kj::Maybe<jsg::Ref<AbortSignal>> clone;
  fixture.enterContext(
      *sender, [&](TestFixture::Environment& env) { signal = env.js.alloc<AbortSignal>(); });
  clone = sendOverRpc(fixture, *sender, *KJ_ASSERT_NONNULL(signal), *receiving);

  // Arm the RPC subscription in the receiving context.
  uint delivered = 0;
  kj::Own<void> registration;
  fixture.enterContext(*receiving, [&](TestFixture::Environment& env) {
    registration = KJ_ASSERT_NONNULL(clone)->addAbortAction(
        env.js, [&delivered](jsg::Lock&, const kj::Exception&) { ++delivered; });
  });

  // Hold the actor's input lock so the RPC abort writes PendingAbortReasonBox and fulfills the
  // underlying promise, while awaitIo()'s continuation waits before entering JS.
  auto inputLock = fixture.getActor().getInputGate().wait(nullptr).wait(fixture.getWaitScope());

  fixture.enterContext(*sender, [&](TestFixture::Environment& env) {
    KJ_ASSERT_NONNULL(signal)->triggerAbort(
        env.js, kj::OneOf<kj::Exception, jsg::JsValue>(jsg::JsValue(env.js.obj())));
  });
  fixture.pollEventLoop();

  // While delivery is pending, synchronous polling must not expose the remote abort before
  // triggerAbort() fires registrations/listeners.
  KJ_EXPECT(delivered == 0, delivered);
  fixture.enterContext(*sender, [&](TestFixture::Environment& env) {
    auto& received = *KJ_ASSERT_NONNULL(clone);
    KJ_EXPECT(!received.getAborted(env.js));
    KJ_EXPECT(received.getReason(env.js).isUndefined());
    bool threw = false;
    env.js.tryCatch([&]() { received.throwIfAborted(env.js); }, [&](jsg::Value) { threw = true; });
    KJ_EXPECT(!threw);
  });

  // Releasing the input lock lets awaitIo() run triggerAbort(), flipping aborted/reason and
  // firing the registration atomically.
  { auto released = kj::mv(inputLock); }
  fixture.pollEventLoop();
  KJ_EXPECT(delivered == 1, delivered);
  fixture.enterContext(*sender, [&](TestFixture::Environment& env) {
    auto& received = *KJ_ASSERT_NONNULL(clone);
    KJ_EXPECT(received.getAborted(env.js));
    auto r1 = received.getReason(env.js);
    auto r2 = received.getReason(env.js);
    KJ_EXPECT(!r1.isUndefined());
    KJ_EXPECT(r1.strictEquals(r2));
  });

  fixture.drainAndDestroy(kj::mv(receiving));
  fixture.enterContext(*sender, [&](TestFixture::Environment&) {
    registration = nullptr;
    clone = kj::none;
    signal = kj::none;
  });
  fixture.drainAndDestroy(kj::mv(sender));
}

KJ_TEST("tearing down receiver IoContext exposes pending RPC abort to polling") {
  capnp::MallocMessageBuilder flagsMessage;
  auto flags = flagsMessage.initRoot<CompatibilityFlags>();
  flags.setAbortSignalRpc(true);
  TestFixture fixture({.featureFlags = flags.asReader()});
  auto receiverContext = fixture.newIoContext();
  auto senderContext = fixture.newIoContext();
  auto receiver = fixture.newIncomingRequest(*receiverContext);
  auto sender = fixture.newIncomingRequest(*senderContext);
  auto senderPendingEvent = senderContext->registerPendingEvent();

  kj::Maybe<jsg::Ref<AbortSignal>> signal;
  kj::Maybe<jsg::Ref<AbortSignal>> clone;
  fixture.enterContext(
      *sender, [&](TestFixture::Environment& env) { signal = env.js.alloc<AbortSignal>(); });
  clone = sendOverRpc(fixture, *sender, *KJ_ASSERT_NONNULL(signal), *receiver);

  // Arm the subscription, then tear down the receiving IoContext without delivering an abort.
  kj::Own<void> registration;
  fixture.enterContext(*receiver, [&](TestFixture::Environment& env) {
    registration =
        KJ_ASSERT_NONNULL(clone)->addAbortAction(env.js, [](jsg::Lock&, const kj::Exception&) {});
  });
  fixture.drainAndDestroy(kj::mv(receiver));
  receiverContext = nullptr;

  // Aborting after teardown must still be visible to synchronous polling, with cached identity.
  fixture.enterContext(*sender, [&](TestFixture::Environment& env) {
    KJ_ASSERT_NONNULL(signal)->triggerAbort(
        env.js, kj::OneOf<kj::Exception, jsg::JsValue>(jsg::JsValue(env.js.obj())));
  });
  fixture.pollEventLoop();

  fixture.enterContext(*sender, [&](TestFixture::Environment& env) {
    auto& received = *KJ_ASSERT_NONNULL(clone);
    KJ_EXPECT(received.getAborted(env.js));
    auto r1 = received.getReason(env.js);
    auto r2 = received.getReason(env.js);
    KJ_EXPECT(!r1.isUndefined());
    KJ_EXPECT(r1.strictEquals(r2));
    bool threwSame = false;
    env.js.tryCatch([&]() { received.throwIfAborted(env.js); },
        [&](jsg::Value err) { threwSame = jsg::JsValue(err.getHandle(env.js)).strictEquals(r1); });
    KJ_EXPECT(threwSame);
  });

  fixture.enterContext(*sender, [&](TestFixture::Environment&) {
    registration = nullptr;
    clone = kj::none;
    signal = kj::none;
  });
  fixture.drainAndDestroy(kj::mv(sender));
}

KJ_TEST("unsubscribed RPC abort caches deserialized reason object identity") {
  capnp::MallocMessageBuilder flagsMessage;
  auto flags = flagsMessage.initRoot<CompatibilityFlags>();
  flags.setAbortSignalRpc(true);
  TestFixture fixture({.featureFlags = flags.asReader()});
  auto receiverContext = fixture.newIoContext();
  auto senderContext = fixture.newIoContext();
  auto receiver = fixture.newIncomingRequest(*receiverContext);
  auto sender = fixture.newIncomingRequest(*senderContext);
  auto receiverPendingEvent = receiverContext->registerPendingEvent();
  auto senderPendingEvent = senderContext->registerPendingEvent();

  kj::Maybe<jsg::Ref<AbortSignal>> signal;
  kj::Maybe<jsg::Ref<AbortSignal>> clone;
  fixture.enterContext(
      *sender, [&](TestFixture::Environment& env) { signal = env.js.alloc<AbortSignal>(); });
  clone = sendOverRpc(fixture, *sender, *KJ_ASSERT_NONNULL(signal), *receiver);

  // Never subscribe on `clone`: abort remotely with an object reason and poll directly.
  fixture.enterContext(*sender, [&](TestFixture::Environment& env) {
    KJ_ASSERT_NONNULL(signal)->triggerAbort(
        env.js, kj::OneOf<kj::Exception, jsg::JsValue>(jsg::JsValue(env.js.obj())));
  });
  fixture.pollEventLoop();

  fixture.enterContext(*receiver, [&](TestFixture::Environment& env) {
    auto& received = *KJ_ASSERT_NONNULL(clone);
    KJ_EXPECT(received.getAborted(env.js));
    auto r1 = received.getReason(env.js);
    auto r2 = received.getReason(env.js);
    KJ_EXPECT(!r1.isUndefined());
    KJ_EXPECT(r1.strictEquals(r2));
    bool threwSame = false;
    env.js.tryCatch([&]() { received.throwIfAborted(env.js); },
        [&](jsg::Value err) { threwSame = jsg::JsValue(err.getHandle(env.js)).strictEquals(r1); });
    KJ_EXPECT(threwSame);
  });

  fixture.enterContext(*sender, [&](TestFixture::Environment&) {
    clone = kj::none;
    signal = kj::none;
  });
  fixture.drainAndDestroy(kj::mv(receiver));
  fixture.drainAndDestroy(kj::mv(sender));
}

}  // namespace
}  // namespace workerd::api
