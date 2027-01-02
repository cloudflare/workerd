// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Tests the io-context crate inside and outside a request of a real worker. The Rust half is
// test_bridge.rs.

#include <workerd/api/http.h>
#include <workerd/io/async-trace.h>
#include <workerd/io/io-context/ffi.h>
#include <workerd/io/io-context/test-bridge-state.h>
#include <workerd/io/io-context/test_bridge.rs.h>
#include <workerd/jsg/inspector.h>
#include <workerd/jsg/modules-new.h>
#include <workerd/jsg/modules.h>
#include <workerd/rust/jsg/jsg.h>
#include <workerd/server/workerd-api.h>
#include <workerd/tests/test-fixture.h>
#include <workerd/util/strong-bool.h>

#include <v8-inspector.h>

#include <capnp/message.h>
#include <capnp/serialize.h>
#include <kj/test.h>

#include <bit>
#include <memory>

namespace workerd::io_context::test {

// Arguments of makeArgReentryCallback().
WD_STRONG_BOOL(HoldsRequestOpen);
WD_STRONG_BOOL(TopsUp);

namespace {

uintptr_t isolateOf(const TestFixture::V8Environment& env) {
  return reinterpret_cast<uintptr_t>(env.isolate);
}

uint64_t idOf(const IoContext& context) {
  return std::bit_cast<uint64_t>(context.getId());
}

int64_t nanosNow(IoContext& context) {
  return (context.now() - kj::UNIX_EPOCH) / kj::NANOSECONDS;
}

::rust::Slice<const uint8_t> slice(kj::ArrayPtr<const kj::byte> bytes) {
  return ::rust::Slice<const uint8_t>(bytes.begin(), bytes.size());
}

// A serialized message whose root is `text`.
kj::Array<kj::byte> serialize(kj::StringPtr text) {
  capnp::MallocMessageBuilder message;
  message.initRoot<capnp::AnyPointer>().setAs<capnp::Text>(text);
  auto words = capnp::messageToFlatArray(message);
  return kj::heapArray(words.asBytes());
}

// What the worker wrote to logfwdr, as "<channel>: <root text>" for each message.
struct LogfwdrLog {
  kj::Vector<kj::String> writes;
};

struct RecordingIoChannelFactory final: public TestFixture::DummyIoChannelFactory {
  RecordingIoChannelFactory(TimerChannel& timer, LogfwdrLog& log)
      : DummyIoChannelFactory(timer),
        log(log) {}

  kj::Promise<void> writeLogfwdr(
      uint channel, kj::FunctionParam<void(capnp::AnyPointer::Builder)> buildMessage) override {
    capnp::MallocMessageBuilder message;
    auto root = message.initRoot<capnp::AnyPointer>();
    buildMessage(root);
    log.writes.add(kj::str(channel, ": ", root.getAs<capnp::Text>()));
    return kj::READY_NOW;
  }

  LogfwdrLog& log;
};

TestFixture::SetupParams recordingParams(
    LogfwdrLog& log, kj::Maybe<Worker::Actor::Id> actorId = kj::none) {
  return {
    .actorId = kj::mv(actorId),
    .useRealTimers = false,
    .ioChannelFactory = kj::Function<kj::Rc<IoChannelFactory>(TimerChannel&)>(
        [&log](TimerChannel& timer) -> kj::Rc<IoChannelFactory> {
    return kj::rc<RecordingIoChannelFactory>(timer, log);
  }),
  };
}

KJ_TEST("inside a request, current() finds it, and now() is its clock") {
  TestFixture fixture;
  fixture.runInIoContext([&](const TestFixture::Environment& env) {
    KJ_EXPECT(has_current(isolateOf(env)));
    // The clock can advance between reads.
    auto before = nanosNow(env.context);
    auto now = now_nanos(isolateOf(env));
    KJ_EXPECT(before <= now && now <= nanosNow(env.context), before, now);
  });
}

KJ_TEST("now_in_current_request() is the request's clock, without a lock") {
  // A request clock that the system clock never reads.
  constexpr int64_t fixedNanos = 1'000'000'000'000;
  TestFixture fixture({.fixedNow = kj::UNIX_EPOCH + fixedNanos * kj::NANOSECONDS});
  fixture.runInIoContext([&](const TestFixture::Environment& env) {
    KJ_ASSERT(nanosNow(env.context) == fixedNanos);
    KJ_EXPECT(now_in_current_request_nanos() == fixedNanos);
  });
}

KJ_TEST("now_in_current_request() is none outside a request") {
  KJ_EXPECT_THROW_MESSAGE("not in a request", now_in_current_request_nanos());
}

KJ_TEST("write_logfwdr() writes the message to the channel") {
  LogfwdrLog log;
  TestFixture fixture(recordingParams(log));
  fixture.runInIoContext([&](const TestFixture::Environment& env) {
    auto message = serialize("hello");
    write_logfwdr(isolateOf(env), 7, slice(message));
  });
  KJ_ASSERT(log.writes.size() == 1);
  KJ_EXPECT(log.writes[0] == "7: hello");
}

KJ_TEST("write_logfwdr() rejects anything but exactly one message") {
  LogfwdrLog log;
  TestFixture fixture(recordingParams(log));
  fixture.runInIoContext([&](const TestFixture::Environment& env) {
    auto message = serialize("hello");
    KJ_EXPECT_THROW_MESSAGE(
        "the serialized message is empty", write_logfwdr(isolateOf(env), 7, slice(nullptr)));
    KJ_EXPECT_THROW_MESSAGE("not a whole number of words",
        write_logfwdr(isolateOf(env), 7, slice(message.first(message.size() - 1))));
    auto trailing = kj::heapArray<kj::byte>(message.size() + sizeof(capnp::word));
    trailing.first(message.size()).copyFrom(message);
    trailing.slice(message.size()).fill(0);
    KJ_EXPECT_THROW_MESSAGE(
        "bytes follow the serialized message", write_logfwdr(isolateOf(env), 7, slice(trailing)));
  });
  KJ_EXPECT(log.writes.size() == 0);
}

KJ_TEST("in a Durable Object, write_logfwdr() waits for the output gate") {
  LogfwdrLog log;
  TestFixture fixture(recordingParams(log, Worker::Actor::Id(kj::str("logfwdr-actor"))));
  auto gate = kj::newPromiseAndFulfiller<void>();
  auto blocker = fixture.getActor().getOutputGate().lockWhile(kj::mv(gate.promise), nullptr);

  auto context = fixture.newIoContext();
  auto request = fixture.newIncomingRequest(*context);
  fixture.enterContext(*request, [&](const TestFixture::Environment& env) {
    auto message = serialize("after the gate");
    write_logfwdr(isolateOf(env), 3, slice(message));
  });
  fixture.pollEventLoop();
  KJ_EXPECT(log.writes.size() == 0);

  gate.fulfiller->fulfill();
  blocker.wait(fixture.getWaitScope());
  fixture.pollEventLoop();
  KJ_ASSERT(log.writes.size() == 1);
  KJ_EXPECT(log.writes[0] == "3: after the gate");
  fixture.drainAndDestroy(kj::mv(request));
}

KJ_TEST("in a Durable Object, write_logfwdr_without_output_gate() writes at once") {
  LogfwdrLog log;
  TestFixture fixture(recordingParams(log, Worker::Actor::Id(kj::str("logfwdr-actor"))));
  auto gate = kj::newPromiseAndFulfiller<void>();
  auto blocker = fixture.getActor().getOutputGate().lockWhile(kj::mv(gate.promise), nullptr);

  auto context = fixture.newIoContext();
  auto request = fixture.newIncomingRequest(*context);
  fixture.enterContext(*request, [&](const TestFixture::Environment& env) {
    auto message = serialize("before the gate");
    write_logfwdr_without_output_gate(isolateOf(env), 3, slice(message));
    KJ_EXPECT(log.writes.size() == 1);
    KJ_EXPECT_THROW_MESSAGE("the serialized message is empty",
        write_logfwdr_without_output_gate(isolateOf(env), 3, slice(nullptr)));
  });
  KJ_ASSERT(log.writes.size() == 1);
  KJ_EXPECT(log.writes[0] == "3: before the gate");

  gate.fulfiller->fulfill();
  blocker.wait(fixture.getWaitScope());
  fixture.pollEventLoop();
  KJ_EXPECT(log.writes.size() == 1);
  fixture.drainAndDestroy(kj::mv(request));
}

KJ_TEST("write_logfwdr_with() builds the message as it writes it") {
  LogfwdrLog log;
  constexpr int64_t fixedNanos = 1'000'000'000'000;
  auto params = recordingParams(log);
  params.fixedNow = kj::UNIX_EPOCH + fixedNanos * kj::NANOSECONDS;
  TestFixture fixture(kj::mv(params));
  fixture.runInIoContext([&](const TestFixture::Environment& env) {
    auto message = serialize("built");
    write_logfwdr_with(isolateOf(env), 7, slice(message), false);
    KJ_EXPECT(log.writes.size() == 1);
  });
  KJ_ASSERT(log.writes.size() == 1);
  KJ_EXPECT(log.writes[0] == "7: built");
  auto times = logfwdr_build_times();
  KJ_ASSERT(times.size() == 1);
  KJ_EXPECT(times[0] == fixedNanos, times[0]);
}

KJ_TEST("write_logfwdr_with() fails if the build panics or builds anything but one message") {
  LogfwdrLog log;
  TestFixture fixture(recordingParams(log));
  fixture.runInIoContext([&](const TestFixture::Environment& env) {
    auto message = serialize("hello");
    KJ_EXPECT_THROW_MESSAGE("building a logfwdr message panicked: the build was told to panic",
        write_logfwdr_with(isolateOf(env), 7, slice(message), true));
    KJ_EXPECT_THROW_MESSAGE("the serialized message is empty",
        write_logfwdr_with(isolateOf(env), 7, slice(nullptr), false));
    KJ_EXPECT_THROW_MESSAGE("not a whole number of words",
        write_logfwdr_with(isolateOf(env), 7, slice(message.first(message.size() - 1)), false));
  });
  KJ_EXPECT(log.writes.size() == 0);
  KJ_EXPECT(logfwdr_build_times().size() == 3);
}

KJ_TEST("in a Durable Object, write_logfwdr_with() builds the message once the output gate opens") {
  LogfwdrLog log;
  TestFixture fixture(recordingParams(log, Worker::Actor::Id(kj::str("logfwdr-with-actor"))));
  auto gate = kj::newPromiseAndFulfiller<void>();
  auto blocker = fixture.getActor().getOutputGate().lockWhile(kj::mv(gate.promise), nullptr);

  auto context = fixture.newIoContext();
  auto request = fixture.newIncomingRequest(*context);
  fixture.enterContext(*request, [&](const TestFixture::Environment& env) {
    auto message = serialize("after the gate");
    write_logfwdr_with(isolateOf(env), 3, slice(message), false);
  });
  fixture.pollEventLoop();
  KJ_EXPECT(log.writes.size() == 0);
  KJ_EXPECT(logfwdr_build_times().size() == 0);

  gate.fulfiller->fulfill();
  blocker.wait(fixture.getWaitScope());
  fixture.pollEventLoop();
  KJ_ASSERT(log.writes.size() == 1);
  KJ_EXPECT(log.writes[0] == "3: after the gate");
  // The build ran in the IoContext.
  auto times = logfwdr_build_times();
  KJ_ASSERT(times.size() == 1);
  KJ_EXPECT(times[0] >= 0, times[0]);
  fixture.drainAndDestroy(kj::mv(request));
}

KJ_TEST("in a Durable Object, write_logfwdr_with() drops the build if the IoContext goes first") {
  LogfwdrLog log;
  TestFixture fixture(recordingParams(log, Worker::Actor::Id(kj::str("logfwdr-dropped-actor"))));
  auto gate = kj::newPromiseAndFulfiller<void>();
  auto blocker = fixture.getActor().getOutputGate().lockWhile(kj::mv(gate.promise), nullptr);

  {
    auto context = fixture.newIoContext();
    auto request = fixture.newIncomingRequest(*context);
    fixture.enterContext(*request, [&](const TestFixture::Environment& env) {
      auto message = serialize("never written");
      write_logfwdr_with(isolateOf(env), 3, slice(message), false);
    });
  }
  gate.fulfiller->fulfill();
  blocker.wait(fixture.getWaitScope());
  fixture.pollEventLoop();
  KJ_EXPECT(log.writes.size() == 0);
  KJ_EXPECT(logfwdr_build_times().size() == 0);
}

KJ_TEST("new_analytics_engine_request() asks the request's limit enforcer") {
  TestFixture fixture;
  fixture.runInIoContext(
      [&](const TestFixture::Environment& env) { new_analytics_engine_request(isolateOf(env)); });
}

KJ_TEST("a request that Rust delivers records the Rust caller's location") {
  TestFixture fixture;
  auto context = fixture.newIoContext();
  auto request = fixture.newUndeliveredIncomingRequest(*context);
  auto delivered = deliver_from_rust(*request);
  auto location = kj::heapString(delivered.data(), delivered.size());
  KJ_EXPECT(location.contains("io-context/test_bridge.rs:"), location);
  KJ_EXPECT(location.endsWith(" in io_context_test_bridge"), location);
  fixture.drainAndDestroy(kj::mv(request));

  // With no request left, run() fails and reports where the IoContext's last request was
  // delivered.
  KJ_EXPECT_LOG(WARNING, location);
  KJ_IF_SOME(e,
      kj::runCatchingExceptions([&]() { auto promise = context->run([](Worker::Lock&) {}); })) {
    KJ_EXPECT(e.getDescription().contains("no request in progress"), e);
  } else {
    KJ_FAIL_EXPECT("run() returned a promise without a current IncomingRequest");
  }
}

KJ_TEST("an IoContext id works only while its IoContext is current") {
  TestFixture fixture;
  auto first = fixture.newIncomingRequest();
  uint64_t firstId = 0;
  fixture.enterContext(*first, [&](const TestFixture::Environment& env) {
    firstId = idOf(env.context);
    auto before = nanosNow(env.context);
    auto now = io_context_now(firstId);
    KJ_EXPECT(before <= now && now <= nanosNow(env.context), before, now);
  });

  auto second = fixture.newIncomingRequest();
  fixture.enterContext(*second, [&](const TestFixture::Environment& env) {
    KJ_EXPECT(idOf(env.context) != firstId);
    KJ_EXPECT_THROW_MESSAGE("not the one of the current request", io_context_now(firstId));
  });

  fixture.enterWorkerLockSynchronously([&](Worker::Lock&) {
    KJ_EXPECT_THROW_MESSAGE("there is no current request", io_context_now(firstId));
  });

  fixture.drainAndDestroy(kj::mv(second));
  fixture.drainAndDestroy(kj::mv(first));
}

uintptr_t addressOf(const IoContext& context) {
  return reinterpret_cast<uintptr_t>(&context);
}

KJ_TEST("a request's IoContext is the C++ IoContext") {
  TestFixture fixture;
  auto context = fixture.newIoContext();
  auto request = fixture.newIncomingRequest(*context);
  KJ_EXPECT(context_of_request(*request) == addressOf(*context));
  fixture.drainAndDestroy(kj::mv(request));
}

KJ_TEST("outside a Durable Object, wait_for_output_locks() is ready at once") {
  TestFixture fixture;
  auto context = fixture.newIoContext();
  auto request = fixture.newIncomingRequest(*context);
  auto wait = wait_for_output_locks_of_request(*request);
  KJ_EXPECT(wait.poll(fixture.getWaitScope()));
  wait.wait(fixture.getWaitScope());
  fixture.drainAndDestroy(kj::mv(request));
}

KJ_TEST("in a Durable Object, wait_for_output_locks() waits for the output locks held when it is "
        "called") {
  TestFixture fixture({.actorId = Worker::Actor::Id(kj::str("output-locks-actor"))});
  auto& gate = fixture.getActor().getOutputGate();
  auto first = kj::newPromiseAndFulfiller<void>();
  auto firstLock = gate.lockWhile(kj::mv(first.promise), nullptr);

  auto context = fixture.newIoContext();
  auto request = fixture.newIncomingRequest(*context);
  auto wait = wait_for_output_locks_of_request(*request);

  // Taken after the call, so the wait doesn't include it: C++ waitForOutputLocks() ran when Rust
  // called wait_for_output_locks(), not when the future was first polled.
  auto second = kj::newPromiseAndFulfiller<void>();
  auto secondLock = gate.lockWhile(kj::mv(second.promise), nullptr);
  KJ_EXPECT(!wait.poll(fixture.getWaitScope()));

  first.fulfiller->fulfill();
  firstLock.wait(fixture.getWaitScope());
  KJ_EXPECT(wait.poll(fixture.getWaitScope()));
  wait.wait(fixture.getWaitScope());

  second.fulfiller->fulfill();
  secondLock.wait(fixture.getWaitScope());
  fixture.drainAndDestroy(kj::mv(request));
}

KJ_TEST("in a Durable Object, wait_for_output_locks() fails with the exception that broke the "
        "output gate") {
  TestFixture fixture({.actorId = Worker::Actor::Id(kj::str("broken-output-gate-actor"))});
  auto& gate = fixture.getActor().getOutputGate();
  auto locked = kj::newPromiseAndFulfiller<void>();
  auto lock = gate.lockWhile(kj::mv(locked.promise), nullptr);

  auto context = fixture.newIoContext();
  auto request = fixture.newIncomingRequest(*context);
  auto wait = wait_for_output_locks_of_request(*request);
  KJ_EXPECT(!wait.poll(fixture.getWaitScope()));

  locked.fulfiller->reject(KJ_EXCEPTION(FAILED, "the storage write failed"));
  KJ_EXPECT_THROW_MESSAGE("the storage write failed", lock.wait(fixture.getWaitScope()));
  KJ_EXPECT_THROW_MESSAGE("the storage write failed", wait.wait(fixture.getWaitScope()));
  fixture.drainAndDestroy(kj::mv(request));
}

// An ActorId whose toString() is `id`.
class TestActorId final: public ActorIdFactory::ActorId {
 public:
  explicit TestActorId(kj::StringPtr id): id(kj::str(id)) {}
  kj::String toString() const override {
    return kj::str(id);
  }
  kj::Maybe<kj::StringPtr> getName() const override {
    return kj::none;
  }
  kj::Maybe<kj::StringPtr> getJurisdiction() const override {
    return kj::none;
  }
  bool equals(const ActorId& other) const override {
    return other.toString() == id;
  }
  kj::Own<ActorId> clone() const override {
    return kj::heap<TestActorId>(id);
  }

 private:
  kj::String id;
};

// What actor_id() returns in a request of `fixture`, or "<none>".
kj::String actorIdInRequest(TestFixture& fixture) {
  auto request = fixture.newIncomingRequest();
  kj::Maybe<kj::String> id;
  fixture.enterContext(*request, [&](const TestFixture::Environment& env) {
    auto text = current_actor_id(isolateOf(env));
    id = kj::str(kj::arrayPtr(text.data(), text.size()));
  });
  fixture.drainAndDestroy(kj::mv(request));
  return KJ_ASSERT_NONNULL(kj::mv(id));
}

KJ_TEST("actor_id() is the ActorId of the IoContext's Durable Object, as toString() writes it") {
  TestFixture fixture({
    .actorId =
        Worker::Actor::Id(kj::Own<ActorIdFactory::ActorId>(kj::heap<TestActorId>("0123abcd"))),
  });
  auto id = actorIdInRequest(fixture);
  KJ_EXPECT(id == "0123abcd", id);
}

KJ_TEST("actor_id() is None outside a Durable Object, and in one whose id is a plain string") {
  {
    TestFixture fixture;
    auto id = actorIdInRequest(fixture);
    KJ_EXPECT(id == "<none>", id);
  }
  {
    TestFixture fixture({.actorId = Worker::Actor::Id(kj::str("string-id-actor"))});
    auto id = actorIdInRequest(fixture);
    KJ_EXPECT(id == "<none>", id);
  }
}

KJ_TEST("external_pusher() is the IoContext's ExternalPusherImpl, handed back to C++ as is") {
  TestFixture fixture;
  auto context = fixture.newIoContext();
  auto request = fixture.newIncomingRequest(*context);
  kj::Maybe<kj::Rc<ExternalPusherImpl>> first;
  kj::Maybe<kj::Rc<ExternalPusherImpl>> second;
  fixture.enterContext(*request, [&](const TestFixture::Environment& env) {
    first = current_external_pusher(isolateOf(env));
    second = current_external_pusher(isolateOf(env));
  });
  auto pusher = context->getExternalPusher();
  KJ_EXPECT(KJ_ASSERT_NONNULL(first).get() == pusher.get());
  KJ_EXPECT(KJ_ASSERT_NONNULL(second).get() == pusher.get());
  // The references from Rust outlive the IoContext, which shares the object with them.
  fixture.drainAndDestroy(kj::mv(request));
  { auto destroyed = kj::mv(context); }
  KJ_EXPECT(KJ_ASSERT_NONNULL(first).get() == pusher.get());
}

// Takes a weak reference to the IoContext of `request`, in it, and checks has_output_gate() there.
::rust::Box<HeldIoContextWeakRef> takeWeakRef(
    TestFixture& fixture, IoContext::IncomingRequest& request, bool expectOutputGate) {
  kj::Maybe<::rust::Box<HeldIoContextWeakRef>> weakRef;
  fixture.enterContext(request, [&](const TestFixture::Environment& env) {
    KJ_EXPECT(current_has_output_gate(isolateOf(env)) == expectOutputGate);
    weakRef = take_io_context_weak_ref(isolateOf(env));
  });
  return KJ_ASSERT_NONNULL(kj::mv(weakRef));
}

// How `wait`, a wait for output locks as wait_for_output_locks_of_weak_ref() returns it, settles:
// "waited", "gone" if try_wait_for_output_locks() returned None, or "rejected: <description>".
kj::Promise<kj::String> waitOutcome(kj::Promise<bool> wait) {
  return wait.then([](bool waited) { return kj::str(waited ? "waited" : "gone"); },
      [](kj::Exception&& e) { return kj::str("rejected: ", e.getDescription()); });
}

// How a wait through `weakRef` settles, as waitOutcome() describes.
kj::Promise<kj::String> weakWaitOutcome(const HeldIoContextWeakRef& weakRef) {
  return waitOutcome(wait_for_output_locks_of_weak_ref(weakRef));
}

KJ_TEST("outside a Durable Object, has_output_gate() is false, and a wait through a weak "
        "reference is ready at once") {
  TestFixture fixture;
  auto context = fixture.newIoContext();
  auto request = fixture.newIncomingRequest(*context);
  auto weakRef = takeWeakRef(fixture, *request, false);
  KJ_EXPECT(io_context_weak_ref_alive(*weakRef));
  auto wait = weakWaitOutcome(*weakRef);
  KJ_EXPECT(wait.poll(fixture.getWaitScope()));
  KJ_EXPECT(wait.wait(fixture.getWaitScope()) == "waited");
  fixture.drainAndDestroy(kj::mv(request));
}

KJ_TEST("in a Durable Object, a wait through a weak reference, outside the lock, waits for the "
        "output locks held when it starts") {
  TestFixture fixture({.actorId = Worker::Actor::Id(kj::str("weak-output-locks-actor"))});
  auto& gate = fixture.getActor().getOutputGate();
  auto first = kj::newPromiseAndFulfiller<void>();
  auto firstLock = gate.lockWhile(kj::mv(first.promise), nullptr);

  auto context = fixture.newIoContext();
  auto request = fixture.newIncomingRequest(*context);
  auto weakRef = takeWeakRef(fixture, *request, true);
  // No lock is held from here on: the weak reference is used outside the IoContext.
  auto wait = weakWaitOutcome(*weakRef);

  // Taken after the wait started, so the wait doesn't include it.
  auto second = kj::newPromiseAndFulfiller<void>();
  auto secondLock = gate.lockWhile(kj::mv(second.promise), nullptr);
  KJ_EXPECT(!wait.poll(fixture.getWaitScope()));

  first.fulfiller->fulfill();
  firstLock.wait(fixture.getWaitScope());
  KJ_EXPECT(wait.wait(fixture.getWaitScope()) == "waited");

  second.fulfiller->fulfill();
  secondLock.wait(fixture.getWaitScope());
  fixture.drainAndDestroy(kj::mv(request));
}

KJ_TEST("in a Durable Object, a wait through a weak reference fails with the exception that "
        "broke the output gate") {
  TestFixture fixture({.actorId = Worker::Actor::Id(kj::str("weak-broken-output-gate-actor"))});
  auto& gate = fixture.getActor().getOutputGate();
  auto locked = kj::newPromiseAndFulfiller<void>();
  auto lock = gate.lockWhile(kj::mv(locked.promise), nullptr);

  auto context = fixture.newIoContext();
  auto request = fixture.newIncomingRequest(*context);
  auto weakRef = takeWeakRef(fixture, *request, true);
  auto wait = weakWaitOutcome(*weakRef);
  KJ_EXPECT(!wait.poll(fixture.getWaitScope()));

  locked.fulfiller->reject(KJ_EXCEPTION(FAILED, "the storage write failed"));
  KJ_EXPECT_THROW_MESSAGE("the storage write failed", lock.wait(fixture.getWaitScope()));
  auto outcome = wait.wait(fixture.getWaitScope());
  KJ_EXPECT(
      outcome.startsWith("rejected: ") && outcome.endsWith("the storage write failed"), outcome);
  fixture.drainAndDestroy(kj::mv(request));
}

KJ_TEST("once its IoContext is gone, a weak reference is not alive, and has no output locks to "
        "wait for") {
  TestFixture fixture;
  // The request is the only owner of its IoContext.
  auto request = fixture.newIncomingRequest();
  auto weakRef = takeWeakRef(fixture, *request, false);
  fixture.drainAndDestroy(kj::mv(request));

  KJ_EXPECT(!io_context_weak_ref_alive(*weakRef));
  auto wait = weakWaitOutcome(*weakRef);
  KJ_EXPECT(wait.poll(fixture.getWaitScope()));
  KJ_EXPECT(wait.wait(fixture.getWaitScope()) == "gone");
}

KJ_TEST("in a Durable Object, an abort fails a wait through a weak reference with its reason once "
        "the aborted request is gone, though the output lock is still held") {
  TestFixture fixture({.actorId = Worker::Actor::Id(kj::str("weak-wait-abort-actor"))});
  auto& gate = fixture.getActor().getOutputGate();
  auto locked = kj::newPromiseAndFulfiller<void>();
  auto lock = gate.lockWhile(kj::mv(locked.promise), nullptr);

  auto context = fixture.newIoContext();
  auto request = fixture.newIncomingRequest(*context);
  auto weakRef = takeWeakRef(fixture, *request, true);
  auto wait = weakWaitOutcome(*weakRef);
  KJ_EXPECT(!wait.poll(fixture.getWaitScope()));

  // As for the promise of a C++ reentry callback, abort() alone cancels nothing: the IoContext
  // cancels its pending work, with the abort's reason, once the aborted request is destroyed.
  context->abort(KJ_EXCEPTION(FAILED, "the request was aborted"));
  KJ_EXPECT(!wait.poll(fixture.getWaitScope()));
  fixture.drainAndDestroy(kj::mv(request));
  auto outcome = wait.wait(fixture.getWaitScope());
  KJ_EXPECT(
      outcome.startsWith("rejected: ") && outcome.endsWith("the request was aborted"), outcome);

  locked.fulfiller->fulfill();
  lock.wait(fixture.getWaitScope());
}

KJ_TEST("in a Durable Object, destroying the IoContext fails a wait through a weak reference, "
        "though the output lock is still held") {
  TestFixture fixture({.actorId = Worker::Actor::Id(kj::str("weak-wait-destroy-actor"))});
  auto& gate = fixture.getActor().getOutputGate();
  auto locked = kj::newPromiseAndFulfiller<void>();
  auto lock = gate.lockWhile(kj::mv(locked.promise), nullptr);

  auto context = fixture.newIoContext();
  auto request = fixture.newIncomingRequest(*context);
  auto weakRef = takeWeakRef(fixture, *request, true);
  auto wait = weakWaitOutcome(*weakRef);
  KJ_EXPECT(!wait.poll(fixture.getWaitScope()));

  fixture.drainAndDestroy(kj::mv(request));
  { auto destroyed = kj::mv(context); }
  KJ_EXPECT(!io_context_weak_ref_alive(*weakRef));
  // With the reason the IoContext cancels its reentry callbacks' promises with as it goes.
  auto outcome = wait.wait(fixture.getWaitScope());
  KJ_EXPECT(
      outcome == "rejected: jsg.Error: The execution context responding to this call was canceled.",
      outcome);

  locked.fulfiller->fulfill();
  lock.wait(fixture.getWaitScope());
}

KJ_TEST("await_io_and_run() runs its callback in the async context frame that was current") {
  TestFixture fixture;
  auto request = fixture.newIncomingRequest();
  fixture.enterContext(*request, [&](const TestFixture::Environment& env) {
    jsg::AsyncContextFrame::StorageScope scope(env.js, TEST_KEY.addRef(),
        env.js.v8Ref(v8::Local<v8::Value>(env.js.str("of the caller"_kj))));
    await_and_record_async_context(isolateOf(env));
  });
  fixture.pollEventLoop();
  KJ_EXPECT(recordedAsyncContext == "of the caller", recordedAsyncContext);
  fixture.drainAndDestroy(kj::mv(request));
}

// Records the KJ-to-JS bridges and operations an async tracker creates, their annotations, and the
// causes of turns.
class BridgeListener final: public AsyncTraceListener {
 public:
  explicit BridgeListener(kj::Vector<kj::String>& events): events(events) {}

  void onContextBegin(uint64_t, uint64_t) override {}
  void onInit(uint64_t, const AsyncInitEvent& e) override {
    if (e.kind == AsyncKind::KJ_TO_JS) events.add(kj::str("bridge ", e.id, " ", e.name));
    if (e.kind == AsyncKind::OPERATION) events.add(kj::str("operation ", e.id, " ", e.name));
  }
  void onSettle(uint64_t, AsyncId, AsyncOutcome, uint64_t) override {}
  void onAnnotate(
      uint64_t, AsyncId id, kj::ArrayPtr<const char> key, kj::ArrayPtr<const char> value) override {
    events.add(kj::str("annotate ", id, " ", key, "=", value));
  }
  void onBefore(uint64_t, AsyncId, uint64_t) override {}
  void onAfter(uint64_t, AsyncId, uint64_t) override {}
  void onDestroy(uint64_t, AsyncId, uint64_t) override {}
  void onTurn(uint64_t, const AsyncTurn& turn) override {
    events.add(kj::str("turn cause=", turn.cause));
  }
  void onContextEnd(uint64_t, uint64_t, const AsyncContextStats&) override {}

 private:
  kj::Vector<kj::String>& events;
};

// Enables async tracing, with a `Listener` that records into `events` as the sink.
template <typename Listener>
class TraceObserver final: public IsolateObserver {
 public:
  explicit TraceObserver(kj::Vector<kj::String>& events): events(events) {}

  kj::Maybe<AsyncTraceConfig> getAsyncTraceConfig() const override {
    return AsyncTraceConfig{};
  }
  void addAsyncTraceSinks(
      AsyncTraceSinks& sinks, kj::StringPtr, kj::Maybe<kj::StringPtr>) const override {
    sinks.add(kj::heap<Listener>(events));
  }

 private:
  kj::Vector<kj::String>& events;
};

using BridgeObserver = TraceObserver<BridgeListener>;

KJ_TEST("await_io_and_run() is recorded for async tracing, as awaitIo() is") {
  kj::Vector<kj::String> events;
  TestFixture fixture({
    .useRealTimers = false,
    .isolateObserver = kj::atomicRefcounted<BridgeObserver>(events),
  });
  auto request = fixture.newIncomingRequest();
  fixture.enterContext(*request,
      [&](const TestFixture::Environment& env) { await_and_record_async_context(isolateOf(env)); });
  fixture.pollEventLoop();
  fixture.drainAndDestroy(kj::mv(request));

  // The wait is a bridge, and causes the turn that runs the callback.
  kj::Maybe<kj::String> bridgeId;
  for (auto& event: events) {
    if (event.startsWith("bridge ") && event.endsWith(" awaitIo")) {
      bridgeId = kj::str(event.first(event.size() - 8).slice(7));
    }
  }
  auto& id = KJ_ASSERT_NONNULL(bridgeId, kj::strArray(events, "\n"));
  bool causedTurn = false;
  for (auto& event: events) {
    if (event == kj::str("turn cause=", id)) causedTurn = true;
  }
  KJ_EXPECT(causedTurn, kj::strArray(events, "\n"));
}

KJ_TEST(
    "await_io_and_run() reports its wait under the operation of a user trace span started before") {
  kj::Vector<kj::String> events;
  TestFixture fixture({
    .useRealTimers = false,
    .isolateObserver = kj::atomicRefcounted<BridgeObserver>(events),
  });
  auto request = fixture.newIncomingRequest();
  fixture.enterContext(*request,
      [&](const TestFixture::Environment& env) { await_in_user_trace_span(isolateOf(env)); });
  fixture.pollEventLoop();
  fixture.drainAndDestroy(kj::mv(request));

  // No bridge of its own: the operation causes the turn that runs the callback.
  kj::Maybe<kj::String> operationId;
  for (auto& event: events) {
    KJ_EXPECT(!event.endsWith(" awaitIo"), kj::strArray(events, "\n"));
    if (event.startsWith("operation ") && event.endsWith(" rust_operation")) {
      operationId = kj::str(event.first(event.size() - 15).slice(10));
    }
  }
  auto& id = KJ_ASSERT_NONNULL(operationId, kj::strArray(events, "\n"));
  bool causedTurn = false;
  for (auto& event: events) {
    if (event == kj::str("turn cause=", id)) causedTurn = true;
  }
  KJ_EXPECT(causedTurn, kj::strArray(events, "\n"));
}

KJ_TEST("await_io_and_run() reports its wait as its own after a user trace span is detached") {
  kj::Vector<kj::String> events;
  TestFixture fixture({
    .useRealTimers = false,
    .isolateObserver = kj::atomicRefcounted<BridgeObserver>(events),
  });
  auto request = fixture.newIncomingRequest();
  fixture.enterContext(*request, [&](const TestFixture::Environment& env) {
    await_after_detached_user_trace_span(isolateOf(env));
  });
  fixture.pollEventLoop();
  fixture.drainAndDestroy(kj::mv(request));

  // The operation is created, but the wait is a bridge of its own, which causes the turn.
  bool hasOperation = false;
  kj::Maybe<kj::String> bridgeId;
  for (auto& event: events) {
    if (event.startsWith("operation ") && event.endsWith(" rust_detached")) hasOperation = true;
    if (event.startsWith("bridge ") && event.endsWith(" awaitIo")) {
      bridgeId = kj::str(event.first(event.size() - 8).slice(7));
    }
  }
  KJ_EXPECT(hasOperation, kj::strArray(events, "\n"));
  auto& id = KJ_ASSERT_NONNULL(bridgeId, kj::strArray(events, "\n"));
  bool causedTurn = false;
  for (auto& event: events) {
    if (event == kj::str("turn cause=", id)) causedTurn = true;
  }
  KJ_EXPECT(causedTurn, kj::strArray(events, "\n"));
}

TestFixture::SetupParams recordingSpans(RecordedSpans& records) {
  return {.requestObserverFactory = records.requestObserverFactory()};
}

KJ_TEST("trace spans are recorded with their tags, under the request's span") {
  auto records = kj::rc<RecordedSpans>();
  TestFixture fixture(recordingSpans(*records));
  auto request = fixture.newIncomingRequest();
  fixture.enterContext(
      *request, [&](const TestFixture::Environment& env) { record_trace_spans(isolateOf(env)); });
  fixture.drainAndDestroy(kj::mv(request));

  auto& span = KJ_ASSERT_NONNULL(records->find("rust_span"));
  KJ_EXPECT(records->parentName(span) == "request", records->parentName(span));
  KJ_EXPECT(span.ended);
  KJ_EXPECT(
      span.tags == "bool=bool:true float=float:1.5 int=int:42 literal=str:literal str=str:dynamic",
      span.tags);

  auto& child = KJ_ASSERT_NONNULL(records->find("rust_child"));
  KJ_EXPECT(records->parentName(child) == "rust_span", records->parentName(child));
  KJ_EXPECT(child.tags == "unsigned=int:2", child.tags);

  // Its internal half; the request has no user tracing.
  auto& user = KJ_ASSERT_NONNULL(records->find("rust_user_span"));
  KJ_EXPECT(records->parentName(user) == "request", records->parentName(user));
  KJ_EXPECT(user.ended);
  KJ_EXPECT(user.tags ==
          "bool=bool:false float=float:0.5 int=int:7 literal=str:user_literal str=str:user",
      user.tags);
}

KJ_TEST("a trace span ends when its SpanBuilder is dropped") {
  auto records = kj::rc<RecordedSpans>();
  TestFixture fixture(recordingSpans(*records));
  auto request = fixture.newIncomingRequest();
  fixture.enterContext(
      *request, [&](const TestFixture::Environment& env) { hold_trace_span(isolateOf(env)); });
  KJ_EXPECT(!KJ_ASSERT_NONNULL(records->find("held_span")).ended);
  drop_held_trace_span();
  KJ_EXPECT(KJ_ASSERT_NONNULL(records->find("held_span")).ended);
  fixture.drainAndDestroy(kj::mv(request));
}

KJ_TEST("a user trace span's tags annotate its operation when its spans are not recorded") {
  kj::Vector<kj::String> events;
  TestFixture fixture({
    .useRealTimers = false,
    .isolateObserver = kj::atomicRefcounted<BridgeObserver>(events),
  });
  auto request = fixture.newIncomingRequest();
  fixture.enterContext(
      *request, [&](const TestFixture::Environment& env) { record_trace_spans(isolateOf(env)); });
  fixture.drainAndDestroy(kj::mv(request));

  kj::Maybe<kj::String> operationId;
  for (auto& event: events) {
    if (event.startsWith("operation ") && event.endsWith(" rust_user_span")) {
      operationId = kj::str(event.first(event.size() - 15).slice(10));
    }
  }
  auto& id = KJ_ASSERT_NONNULL(operationId, kj::strArray(events, "\n"));
  kj::Vector<kj::StringPtr> annotations;
  for (auto& event: events) {
    if (event.startsWith(kj::str("annotate ", id, " "))) {
      annotations.add(event.slice(10 + id.size()));
    }
  }
  KJ_EXPECT(
      kj::strArray(annotations, " ") == "bool=false int=7 float=0.5 str=user literal=user_literal",
      kj::strArray(events, "\n"));
}

KJ_TEST("await_io_and_run() resumes the request when its future completes on another thread") {
  TestFixture fixture;
  auto request = fixture.newIncomingRequest();
  uint64_t id = 0;
  fixture.enterContext(*request, [&](const TestFixture::Environment& env) {
    id = idOf(env.context);
    await_released(isolateOf(env), AwaitEnding::Succeed);
  });
  fixture.pollEventLoop();
  KJ_EXPECT(await_observation() == AwaitObservation::Pending);

  // The other thread wakes this one's event loop, which the wait sleeps in until then.
  auto ran = kj::newPromiseAndFulfiller<void>();
  onAwaitCallback = kj::mv(ran.fulfiller);
  KJ_DEFER(onAwaitCallback = kj::none);
  release_await_from_thread(42);
  ran.promise.wait(fixture.getWaitScope());
  KJ_EXPECT(await_observation() == AwaitObservation::Ran);
  KJ_EXPECT(awaited_value() == 42);
  KJ_EXPECT(KJ_ASSERT_NONNULL(awaitContextId) == id);
  KJ_EXPECT(awaited_future_dropped());
  fixture.drainAndDestroy(kj::mv(request));
}

KJ_TEST("while await_io_and_run() waits, the request is not treated as hung") {
  TestFixture fixture;
  auto context = fixture.newIoContext();
  auto request = fixture.newIncomingRequest(*context);
  auto aborted = context->onAbort();
  fixture.enterContext(*request, [&](const TestFixture::Environment& env) {
    await_released(isolateOf(env), AwaitEnding::Succeed);
  });
  // With no pending event, the request would be aborted once the thread is idle.
  fixture.pollEventLoop();
  KJ_EXPECT(!aborted.poll(fixture.getWaitScope()));

  release_await(1);
  fixture.pollEventLoop();
  KJ_EXPECT(await_observation() == AwaitObservation::Ran);
  fixture.drainAndDestroy(kj::mv(request));
}

KJ_TEST("in a Durable Object, the await_io_and_run() callback waits for the input gate") {
  TestFixture fixture({
    .actorId = Worker::Actor::Id(kj::str("await-io-actor")),
    .useRealTimers = false,
  });
  auto context = fixture.newIoContext();
  auto request = fixture.newIncomingRequest(*context);
  fixture.enterContext(*request, [&](const TestFixture::Environment& env) {
    await_released(isolateOf(env), AwaitEnding::Succeed);
  });
  kj::Maybe<InputGate::Lock> gateLock =
      fixture.getActor().getInputGate().wait(nullptr).wait(fixture.getWaitScope());

  release_await(7);
  fixture.pollEventLoop();
  KJ_EXPECT(await_observation() == AwaitObservation::Pending);

  gateLock = kj::none;
  fixture.pollEventLoop();
  KJ_EXPECT(await_observation() == AwaitObservation::Ran);
  KJ_EXPECT(awaited_value() == 7);
  fixture.drainAndDestroy(kj::mv(request));
}

KJ_TEST("await_io_and_run() drops its future and callback when the IoContext is destroyed first") {
  TestFixture fixture;
  auto request = fixture.newIncomingRequest();
  fixture.enterContext(*request, [&](const TestFixture::Environment& env) {
    await_released(isolateOf(env), AwaitEnding::Succeed);
  });
  fixture.pollEventLoop();
  KJ_EXPECT(await_observation() == AwaitObservation::Pending);
  KJ_EXPECT(!awaited_future_dropped());
  fixture.drainAndDestroy(kj::mv(request));
  KJ_EXPECT(await_observation() == AwaitObservation::Dropped);
  KJ_EXPECT(awaited_future_dropped());
}

KJ_TEST("an await_io_and_run() callback that fails fails the task") {
  TestFixture fixture;
  auto context = fixture.newIoContext();
  auto request = fixture.newIncomingRequest(*context);
  fixture.enterContext(*request, [&](const TestFixture::Environment& env) {
    await_released(isolateOf(env), AwaitEnding::Fail);
  });
  release_await(1);
  fixture.pollEventLoop();
  KJ_EXPECT(await_observation() == AwaitObservation::Ran);
  KJ_EXPECT(context->waitUntilStatus() == EventOutcome::EXCEPTION);
  fixture.drainAndDestroy(kj::mv(request));
}

KJ_TEST("an await_io_and_run() callback that panics terminates execution and fails the task") {
  TestFixture fixture;
  auto context = fixture.newIoContext();
  auto request = fixture.newIncomingRequest(*context);
  fixture.enterContext(*request, [&](const TestFixture::Environment& env) {
    await_released(isolateOf(env), AwaitEnding::PanicInCallback);
  });
  release_await(1);
  {
    KJ_EXPECT_LOG(ERROR, "the callback of IoContext::await_io_and_run() panicked");
    KJ_EXPECT_LOG(ERROR, "internalMessage = the callback panicked");
    fixture.pollEventLoop();
  }
  KJ_EXPECT(await_observation() == AwaitObservation::Ran);
  KJ_EXPECT(context->waitUntilStatus() == EventOutcome::EXCEPTION);

  fixture.drainAndDestroy(kj::mv(request));

  // The termination ends with the turn that ran the callback: the isolate runs JavaScript again.
  request = fixture.newIncomingRequest();
  fixture.enterContext(*request, [&](const TestFixture::Environment& env) {
    auto v8Context = env.isolate->GetCurrentContext();
    auto source = v8::String::NewFromUtf8Literal(env.isolate, "6 * 7");
    auto script = jsg::check(v8::Script::Compile(v8Context, source));
    KJ_EXPECT(jsg::check(script->Run(v8Context))->Int32Value(v8Context).FromJust() == 42);
  });
  fixture.drainAndDestroy(kj::mv(request));
}

KJ_TEST("an await_io_and_run() future that panics fails the task, and its callback is dropped") {
  TestFixture fixture;
  auto context = fixture.newIoContext();
  auto request = fixture.newIncomingRequest(*context);
  fixture.enterContext(*request, [&](const TestFixture::Environment& env) {
    await_released(isolateOf(env), AwaitEnding::PanicInFuture);
  });
  release_await(1);
  {
    KJ_EXPECT_LOG(ERROR, "panic in Rust future: the future panicked");
    fixture.pollEventLoop();
  }
  KJ_EXPECT(await_observation() == AwaitObservation::Dropped);
  KJ_EXPECT(awaited_future_dropped());
  KJ_EXPECT(context->waitUntilStatus() == EventOutcome::EXCEPTION);
  fixture.drainAndDestroy(kj::mv(request));
}

// Records the uncaught exceptions the worker logs, which it logs only at INFO level, while it
// exists, and passes on other messages the log level allowed before, as in request-ops-test.c++.
// Only INFO messages are recorded, so that a failed KJ_EXPECT that quotes one reaches the test.
class UncaughtExceptionLog final: public kj::ExceptionCallback {
 public:
  UncaughtExceptionLog(): previousLevel(currentLogLevel()) {
    kj::_::Debug::setLogLevel(kj::LogSeverity::INFO);
  }
  ~UncaughtExceptionLog() noexcept(false) {
    kj::_::Debug::setLogLevel(previousLevel);
  }

  void logMessage(kj::LogSeverity severity,
      const char* file,
      int line,
      int contextDepth,
      kj::String&& text) override {
    if (severity == kj::LogSeverity::INFO && text.contains("uncaught exception")) {
      messages.add(kj::mv(text));
    } else if (severity >= previousLevel) {
      next.logMessage(severity, file, line, contextDepth, kj::mv(text));
    }
  }

  // The messages recorded since the last call, separated by " | ".
  kj::String take() {
    auto result = kj::strArray(messages, " | ");
    messages.clear();
    return result;
  }

  kj::Vector<kj::String> messages;

 private:
  kj::LogSeverity previousLevel;

  // KJ has no getter for the log level.
  static kj::LogSeverity currentLogLevel() {
    for (auto severity: {kj::LogSeverity::INFO, kj::LogSeverity::WARNING, kj::LogSeverity::ERROR,
           kj::LogSeverity::FATAL}) {
      if (kj::_::Debug::shouldLog(severity)) return severity;
    }
    return kj::LogSeverity::DBG;
  }
};

KJ_TEST("run_in_wait_until() runs its prelude, its function on the handles, then its future") {
  TestFixture fixture;
  auto context = fixture.newIoContext();
  auto request = fixture.newIncomingRequest(*context);
  awaitContextId = kj::none;
  run_in_wait_until(*request, RunEnding::Succeed);
  // The function runs in IoContext::run(), which waits for the isolate lock.
  KJ_EXPECT(run_observation() == AwaitObservation::Pending);
  fixture.pollEventLoop();
  KJ_EXPECT(run_observation() == AwaitObservation::Ran);
  KJ_EXPECT(KJ_ASSERT_NONNULL(awaitContextId) == idOf(*context));
  KJ_EXPECT(run_handle() == 42);
  KJ_EXPECT(run_future_done());
  KJ_EXPECT(context->waitUntilStatus() == EventOutcome::OK);
  fixture.drainAndDestroy(kj::mv(request));
}

KJ_TEST("a run_in_wait_until() prelude that throws fails the task, and the function is dropped") {
  TestFixture fixture;
  auto context = fixture.newIoContext();
  auto request = fixture.newIncomingRequest(*context);
  run_in_wait_until(*request, RunEnding::PreludeThrows);
  fixture.pollEventLoop();
  KJ_EXPECT(run_observation() != AwaitObservation::Ran);
  KJ_EXPECT(context->waitUntilStatus() == EventOutcome::EXCEPTION);
  fixture.drainAndDestroy(kj::mv(request));
  KJ_EXPECT(run_observation() == AwaitObservation::Dropped);
}

KJ_TEST("a run_in_wait_until() function that throws fails the task") {
  TestFixture fixture;
  auto context = fixture.newIoContext();
  auto request = fixture.newIncomingRequest(*context);
  UncaughtExceptionLog log;
  run_in_wait_until(*request, RunEnding::Throw);
  fixture.pollEventLoop();
  // run() logs the function's exception as uncaught.
  auto logged = log.take();
  KJ_EXPECT(logged.contains("TypeError: the function threw"), logged);
  KJ_EXPECT(run_observation() == AwaitObservation::Ran);
  KJ_EXPECT(!run_future_done());
  KJ_EXPECT(context->waitUntilStatus() == EventOutcome::EXCEPTION);
  fixture.drainAndDestroy(kj::mv(request));
}

KJ_TEST("a run_in_wait_until() function that fails with a KJ exception fails the task") {
  TestFixture fixture;
  auto context = fixture.newIoContext();
  auto request = fixture.newIncomingRequest(*context);
  UncaughtExceptionLog log;
  run_in_wait_until(*request, RunEnding::FailWithKj);
  fixture.pollEventLoop();
  // The task fails with the KJ exception unchanged.
  auto logged = log.take();
  KJ_EXPECT(logged.contains("jsg.Error: the function failed"), logged);
  KJ_EXPECT(run_observation() == AwaitObservation::Ran);
  KJ_EXPECT(!run_future_done());
  KJ_EXPECT(context->waitUntilStatus() == EventOutcome::EXCEPTION);
  fixture.drainAndDestroy(kj::mv(request));
}

KJ_TEST("a run_in_wait_until() function that fails with a KJ exception while a JavaScript "
        "exception is pending fails the task with the pending exception") {
  TestFixture fixture;
  auto context = fixture.newIoContext();
  auto request = fixture.newIncomingRequest(*context);
  UncaughtExceptionLog log;
  run_in_wait_until(*request, RunEnding::FailWithKjWhilePending);
  fixture.pollEventLoop();
  auto logged = log.take();
  KJ_EXPECT(logged.contains("TypeError: the pending exception"), logged);
  KJ_EXPECT(!logged.contains("the dropped failure"), logged);
  KJ_EXPECT(run_observation() == AwaitObservation::Ran);
  KJ_EXPECT(!run_future_done());
  KJ_EXPECT(context->waitUntilStatus() == EventOutcome::EXCEPTION);
  fixture.drainAndDestroy(kj::mv(request));
}

KJ_TEST("a run_in_wait_until() function that panics terminates execution and fails the task") {
  TestFixture fixture;
  auto context = fixture.newIoContext();
  auto request = fixture.newIncomingRequest(*context);
  run_in_wait_until(*request, RunEnding::PanicInFunction);
  {
    KJ_EXPECT_LOG(
        ERROR, "the function of IoContext::IncomingRequest::run_in_wait_until() panicked");
    KJ_EXPECT_LOG(ERROR, "internalMessage = the function panicked");
    fixture.pollEventLoop();
  }
  KJ_EXPECT(run_observation() == AwaitObservation::Ran);
  KJ_EXPECT(context->waitUntilStatus() == EventOutcome::EXCEPTION);
  fixture.drainAndDestroy(kj::mv(request));
}

KJ_TEST("a run_in_wait_until() future that panics fails the task") {
  TestFixture fixture;
  auto context = fixture.newIoContext();
  auto request = fixture.newIncomingRequest(*context);
  run_in_wait_until(*request, RunEnding::PanicInFuture);
  {
    KJ_EXPECT_LOG(ERROR, "panic in Rust future: the future panicked");
    fixture.pollEventLoop();
  }
  KJ_EXPECT(run_observation() == AwaitObservation::Ran);
  KJ_EXPECT(!run_future_done());
  KJ_EXPECT(context->waitUntilStatus() == EventOutcome::EXCEPTION);
  fixture.drainAndDestroy(kj::mv(request));
}

KJ_TEST("run_in_wait_until() drops its function unrun when the request is destroyed first") {
  TestFixture fixture;
  auto request = fixture.newIncomingRequest();
  run_in_wait_until(*request, RunEnding::Succeed);
  {
    KJ_EXPECT_LOG(WARNING, "failed to invoke drain() on IncomingRequest before destroying it");
    request = nullptr;
  }
  KJ_EXPECT(run_observation() == AwaitObservation::Dropped);
  fixture.pollEventLoop();
  KJ_EXPECT(run_observation() == AwaitObservation::Dropped);
}

// IoContextRef::run_in_wait_until() in the IoContext of `request`, from within it.
void runInWaitUntilOfCurrent(
    TestFixture& fixture, IoContext::IncomingRequest& request, RunEnding ending, bool ignore) {
  fixture.enterContext(request, [&](const TestFixture::Environment& env) {
    run_in_wait_until_of_current(isolateOf(env), ending, ignore);
  });
}

KJ_TEST("IoContextRef::run_in_wait_until() runs its function later, under the lock, in a "
        "waitUntil task of the request") {
  TestFixture fixture;
  auto context = fixture.newIoContext();
  auto request = fixture.newIncomingRequest(*context);
  awaitContextId = kj::none;
  runInWaitUntilOfCurrent(fixture, *request, RunEnding::Succeed, false);
  // The function runs in another IoContext::run(), not in the one that scheduled it.
  KJ_EXPECT(run_observation() == AwaitObservation::Pending);
  fixture.pollEventLoop();
  KJ_EXPECT(run_observation() == AwaitObservation::Ran);
  KJ_EXPECT(KJ_ASSERT_NONNULL(awaitContextId) == idOf(*context));
  KJ_EXPECT(context->waitUntilStatus() == EventOutcome::OK);
  fixture.drainAndDestroy(kj::mv(request));
}

KJ_TEST("an IoContextRef::run_in_wait_until() function that throws fails the task, unless the "
        "failure is ignored") {
  TestFixture fixture;
  {
    auto context = fixture.newIoContext();
    auto request = fixture.newIncomingRequest(*context);
    UncaughtExceptionLog log;
    runInWaitUntilOfCurrent(fixture, *request, RunEnding::Throw, false);
    fixture.pollEventLoop();
    auto logged = log.take();
    KJ_EXPECT(logged.contains("TypeError: the function threw"), logged);
    KJ_EXPECT(context->waitUntilStatus() == EventOutcome::EXCEPTION);
    fixture.drainAndDestroy(kj::mv(request));
  }
  {
    auto context = fixture.newIoContext();
    auto request = fixture.newIncomingRequest(*context);
    UncaughtExceptionLog log;
    runInWaitUntilOfCurrent(fixture, *request, RunEnding::Throw, true);
    fixture.pollEventLoop();
    // run() still logs the function's exception as uncaught, but the task succeeds.
    auto logged = log.take();
    KJ_EXPECT(logged.contains("TypeError: the function threw"), logged);
    KJ_EXPECT(run_observation() == AwaitObservation::Ran);
    KJ_EXPECT(context->waitUntilStatus() == EventOutcome::OK);
    fixture.drainAndDestroy(kj::mv(request));
  }
}

KJ_TEST("an IoContextRef::run_in_wait_until() function that panics terminates execution and fails "
        "the task") {
  TestFixture fixture;
  auto context = fixture.newIoContext();
  auto request = fixture.newIncomingRequest(*context);
  runInWaitUntilOfCurrent(fixture, *request, RunEnding::PanicInFunction, false);
  {
    KJ_EXPECT_LOG(ERROR, "the function of IoContextRef::run_in_wait_until() panicked");
    KJ_EXPECT_LOG(ERROR, "internalMessage = the function panicked");
    fixture.pollEventLoop();
  }
  KJ_EXPECT(context->waitUntilStatus() == EventOutcome::EXCEPTION);
  fixture.drainAndDestroy(kj::mv(request));
}

KJ_TEST("IoContextWeakRef::run_in_wait_until(), outside the lock, runs its function under the "
        "lock in a waitUntil task of the current request") {
  TestFixture fixture({.actorId = Worker::Actor::Id(kj::str("weak-run-in-wait-until-actor"))});
  auto context = fixture.newIoContext();
  auto request = fixture.newIncomingRequest(*context);
  auto weakRef = takeWeakRef(fixture, *request, true);
  awaitContextId = kj::none;
  KJ_EXPECT(run_in_wait_until_through_weak_ref(*weakRef, RunEnding::Succeed, false));
  KJ_EXPECT(run_observation() == AwaitObservation::Pending);
  fixture.pollEventLoop();
  KJ_EXPECT(run_observation() == AwaitObservation::Ran);
  KJ_EXPECT(KJ_ASSERT_NONNULL(awaitContextId) == idOf(*context));
  KJ_EXPECT(context->waitUntilStatus() == EventOutcome::OK);
  fixture.drainAndDestroy(kj::mv(request));
}

KJ_TEST("an IoContextWeakRef::run_in_wait_until() function that throws fails the task, unless the "
        "failure is ignored") {
  TestFixture fixture;
  {
    auto context = fixture.newIoContext();
    auto request = fixture.newIncomingRequest(*context);
    auto weakRef = takeWeakRef(fixture, *request, false);
    UncaughtExceptionLog log;
    KJ_EXPECT(run_in_wait_until_through_weak_ref(*weakRef, RunEnding::Throw, false));
    fixture.pollEventLoop();
    KJ_EXPECT(run_observation() == AwaitObservation::Ran);
    KJ_EXPECT(context->waitUntilStatus() == EventOutcome::EXCEPTION);
    fixture.drainAndDestroy(kj::mv(request));
  }
  {
    auto context = fixture.newIoContext();
    auto request = fixture.newIncomingRequest(*context);
    auto weakRef = takeWeakRef(fixture, *request, false);
    UncaughtExceptionLog log;
    KJ_EXPECT(run_in_wait_until_through_weak_ref(*weakRef, RunEnding::Throw, true));
    fixture.pollEventLoop();
    KJ_EXPECT(run_observation() == AwaitObservation::Ran);
    KJ_EXPECT(context->waitUntilStatus() == EventOutcome::OK);
    fixture.drainAndDestroy(kj::mv(request));
  }
}

KJ_TEST("IoContextWeakRef::run_in_wait_until() drops its function unrun once the IoContext is "
        "gone") {
  TestFixture fixture;
  // The request is the only owner of its IoContext.
  auto request = fixture.newIncomingRequest();
  auto weakRef = takeWeakRef(fixture, *request, false);
  fixture.drainAndDestroy(kj::mv(request));

  KJ_EXPECT(!run_in_wait_until_through_weak_ref(*weakRef, RunEnding::Succeed, false));
  KJ_EXPECT(run_observation() == AwaitObservation::Dropped);
}

KJ_TEST("in a Durable Object between requests, IoContextWeakRef::run_in_wait_until() drops its "
        "function unrun, as IoContext::run() would throw") {
  TestFixture fixture({.actorId = Worker::Actor::Id(kj::str("weak-run-no-request-actor"))});
  auto context = fixture.newIoContext();
  auto request = fixture.newIncomingRequest(*context);
  auto weakRef = takeWeakRef(fixture, *request, true);
  fixture.drainAndDestroy(kj::mv(request));
  KJ_EXPECT(io_context_weak_ref_alive(*weakRef));

  KJ_EXPECT(!run_in_wait_until_through_weak_ref(*weakRef, RunEnding::Succeed, false));
  KJ_EXPECT(run_observation() == AwaitObservation::Dropped);
  fixture.pollEventLoop();
  KJ_EXPECT(run_observation() == AwaitObservation::Dropped);
}

KJ_TEST("IoContextWeakRef::run_in_wait_until() in an aborted IoContext that still has a current "
        "request drops its function unrun, and its task fails with the abort reason, unless the "
        "failure is ignored") {
  TestFixture fixture;
  for (bool ignore: {false, true}) {
    auto context = fixture.newIoContext();
    auto request = fixture.newIncomingRequest(*context);
    auto weakRef = takeWeakRef(fixture, *request, false);
    context->abort(JSG_KJ_EXCEPTION(FAILED, Error, "the request was aborted"));
    KJ_EXPECT(context->hasCurrentIncomingRequest());

    UncaughtExceptionLog log;
    KJ_EXPECT(run_in_wait_until_through_weak_ref(*weakRef, RunEnding::Succeed, ignore));
    // The task is added, but IoContext::run() fails it with the abort reason as it is called, and
    // drops the function there and then.
    KJ_EXPECT(run_observation() == AwaitObservation::Dropped);
    fixture.pollEventLoop();
    auto logged = log.take();
    if (ignore) {
      KJ_EXPECT(logged == "", logged);
      KJ_EXPECT(context->waitUntilStatus() == EventOutcome::OK);
    } else {
      KJ_EXPECT(logged.contains("jsg.Error: the request was aborted"), logged);
      KJ_EXPECT(context->waitUntilStatus() == EventOutcome::EXCEPTION);
    }
    fixture.drainAndDestroy(kj::mv(request));
  }
}

// Fails the test if a task fails, for a kj::TaskSet that a test drains a request into.
struct FailingErrorHandler final: public kj::TaskSet::ErrorHandler {
  void taskFailed(kj::Exception&& exception) override {
    KJ_FAIL_EXPECT("a waitUntil task failed", exception);
  }
};

KJ_TEST("in a Durable Object, a value that the destruction of an aborted request drops can use "
        "its weak reference: run_in_wait_until() drops its function, and a wait for output locks "
        "fails with the abort reason once the IoContext is gone") {
  TestFixture fixture({.actorId = Worker::Actor::Id(kj::str("teardown-probe-abort-actor"))});
  auto& gate = fixture.getActor().getOutputGate();
  auto locked = kj::newPromiseAndFulfiller<void>();
  auto lock = gate.lockWhile(kj::mv(locked.promise), nullptr);

  auto context = fixture.newIoContext();
  auto request = fixture.newIncomingRequest(*context);
  hold_teardown_probe(*request, takeWeakRef(fixture, *request, true));
  fixture.pollEventLoop();
  KJ_EXPECT(teardown_probe_observation() == TeardownProbeObservation::Held);

  // Destroying the aborted request cancels the IoContext's pending work, which drops the value
  // while the request is still current: run() fails with the abort reason as it is called.
  context->abort(JSG_KJ_EXCEPTION(FAILED, Error, "the request was aborted"));
  fixture.drainAndDestroy(kj::mv(request));
  KJ_EXPECT(teardown_probe_observation() == TeardownProbeObservation::DroppedAlive);
  KJ_EXPECT(run_observation() == AwaitObservation::Dropped);

  // The wait started after the IoContext canceled its reentry callbacks' promises, so it outlives
  // the request, until the IoContext cancels it as it is destroyed.
  auto wait = waitOutcome(take_teardown_probe_wait());
  KJ_EXPECT(!wait.poll(fixture.getWaitScope()));
  { auto destroyed = kj::mv(context); }
  auto outcome = wait.wait(fixture.getWaitScope());
  KJ_EXPECT(outcome == "rejected: jsg.Error: the request was aborted", outcome);

  locked.fulfiller->fulfill();
  lock.wait(fixture.getWaitScope());
}

KJ_TEST("in a Durable Object, a value that ~IoContext drops finds its weak reference gone: "
        "run_in_wait_until() drops its function, and there are no output locks to wait for") {
  TestFixture fixture({.actorId = Worker::Actor::Id(kj::str("teardown-probe-destroy-actor"))});
  auto context = fixture.newIoContext();
  auto request = fixture.newIncomingRequest(*context);
  hold_teardown_probe(*request, takeWeakRef(fixture, *request, true));
  fixture.pollEventLoop();
  KJ_EXPECT(teardown_probe_observation() == TeardownProbeObservation::Held);

  // The value's task keeps an actor's request draining. Canceling the drain destroys the request,
  // which leaves the task to the IoContext.
  FailingErrorHandler errorHandler;
  kj::TaskSet drains(errorHandler);
  incoming_request_drain(kj::mv(request), drains);
  fixture.pollEventLoop();
  KJ_EXPECT(!drains.isEmpty());
  drains.clear();
  KJ_EXPECT(teardown_probe_observation() == TeardownProbeObservation::Held);

  // ~IoContext invalidates its weak references before its members, the task among them, are
  // destroyed.
  { auto destroyed = kj::mv(context); }
  KJ_EXPECT(teardown_probe_observation() == TeardownProbeObservation::DroppedGone);
  KJ_EXPECT(run_observation() == AwaitObservation::Dropped);
  auto wait = waitOutcome(take_teardown_probe_wait());
  KJ_EXPECT(wait.poll(fixture.getWaitScope()));
  KJ_EXPECT(wait.wait(fixture.getWaitScope()) == "gone");
}

// Starts a run with io_context::IncomingRequest::run(), which starts it as it is called, and
// returns the promise that it completes.
kj::Promise<void> runInContext(IoContext::IncomingRequest& request, RunEnding ending) {
  return wait_started_run(start_run_in_context(request, ending));
}

KJ_TEST("a run with RunPrelude::empty() runs its function on no handles") {
  TestFixture fixture;
  auto context = fixture.newIoContext();
  auto request = fixture.newIncomingRequest(*context);
  wait_started_run(start_run_with_empty_prelude(*request)).wait(fixture.getWaitScope());
  KJ_EXPECT(empty_prelude_handles() == 0);
  fixture.drainAndDestroy(kj::mv(request));
}

KJ_TEST("while a registered pending event is held, the request is not aborted as hung") {
  TestFixture fixture;
  auto context = fixture.newIoContext();
  auto request = fixture.newIncomingRequest(*context);
  auto aborted = context->onAbort();
  auto event = register_pending_event_of_request(*request);
  fixture.pollEventLoop();
  KJ_EXPECT(!aborted.poll(fixture.getWaitScope()));

  // The last pending event gone, the request is aborted once the thread is idle.
  { auto dropped = kj::mv(event); }
  fixture.pollEventLoop();
  KJ_EXPECT_THROW_MESSAGE("hung", aborted.wait(fixture.getWaitScope()));
  fixture.drainAndDestroy(kj::mv(request));
}

KJ_TEST("drain_and_wait() waits for the waitUntil tasks, then resolves to their outcome") {
  TestFixture fixture;
  auto context = fixture.newIoContext();
  auto request = fixture.newIncomingRequest(*context);
  auto task = kj::newPromiseAndFulfiller<void>();
  context->addWaitUntil(kj::mv(task.promise));
  auto drained = drain_and_wait_from_rust(kj::mv(request));
  KJ_EXPECT(!drained.poll(fixture.getWaitScope()));

  task.fulfiller->fulfill();
  KJ_EXPECT(drained.wait(fixture.getWaitScope()));
}

KJ_TEST("drain_and_wait() resolves to a failed waitUntil task's outcome") {
  TestFixture fixture;
  auto context = fixture.newIoContext();
  auto request = fixture.newIncomingRequest(*context);
  context->addWaitUntil(KJ_EXCEPTION(FAILED, "jsg.Error: the task failed"));
  KJ_EXPECT(!drain_and_wait_from_rust(kj::mv(request)).wait(fixture.getWaitScope()));
}

KJ_TEST("run() runs its prelude, its function on the handles, then its future, and resolves") {
  TestFixture fixture;
  auto context = fixture.newIoContext();
  auto request = fixture.newIncomingRequest(*context);
  awaitContextId = kj::none;
  runInContext(*request, RunEnding::Succeed).wait(fixture.getWaitScope());
  KJ_EXPECT(run_observation() == AwaitObservation::Ran);
  KJ_EXPECT(KJ_ASSERT_NONNULL(awaitContextId) == idOf(*context));
  KJ_EXPECT(run_handle() == 42);
  KJ_EXPECT(run_future_done());
  fixture.drainAndDestroy(kj::mv(request));
}

KJ_TEST("a run() prelude that throws fails the run, and the function is dropped") {
  TestFixture fixture;
  auto request = fixture.newIncomingRequest();
  auto promise = runInContext(*request, RunEnding::PreludeThrows);
  KJ_EXPECT_THROW_MESSAGE("the prelude threw", promise.wait(fixture.getWaitScope()));
  KJ_EXPECT(run_observation() == AwaitObservation::Dropped);
  fixture.drainAndDestroy(kj::mv(request));
}

KJ_TEST("a run() function that throws fails the run with its exception") {
  TestFixture fixture;
  auto request = fixture.newIncomingRequest();
  UncaughtExceptionLog log;
  auto promise = runInContext(*request, RunEnding::Throw);
  KJ_EXPECT_THROW_MESSAGE("TypeError: the function threw", promise.wait(fixture.getWaitScope()));
  // run() logs the exception as uncaught, as for C++ code it runs.
  auto logged = log.take();
  KJ_EXPECT(logged.contains("TypeError: the function threw"), logged);
  KJ_EXPECT(!run_future_done());
  fixture.drainAndDestroy(kj::mv(request));
}

KJ_TEST("a run() function that fails with a KJ exception fails the run with it, unchanged") {
  TestFixture fixture;
  auto request = fixture.newIncomingRequest();
  UncaughtExceptionLog log;
  auto promise = runInContext(*request, RunEnding::FailWithKj);
  KJ_EXPECT_THROW_MESSAGE("jsg.Error: the function failed", promise.wait(fixture.getWaitScope()));
  // run() doesn't log a KJ exception; it is for its caller to handle.
  auto logged = log.take();
  KJ_EXPECT(!logged.contains("the function failed"), logged);
  KJ_EXPECT(!run_future_done());
  fixture.drainAndDestroy(kj::mv(request));
}

KJ_TEST("a run() function that fails with a KJ exception while a JavaScript exception is pending "
        "fails the run with the pending exception") {
  TestFixture fixture;
  auto request = fixture.newIncomingRequest();
  UncaughtExceptionLog log;
  auto promise = runInContext(*request, RunEnding::FailWithKjWhilePending);
  KJ_EXPECT_THROW_MESSAGE("TypeError: the pending exception", promise.wait(fixture.getWaitScope()));
  auto logged = log.take();
  KJ_EXPECT(logged.contains("TypeError: the pending exception"), logged);
  KJ_EXPECT(!logged.contains("the dropped failure"), logged);
  KJ_EXPECT(run_observation() == AwaitObservation::Ran);
  KJ_EXPECT(!run_future_done());
  fixture.drainAndDestroy(kj::mv(request));
}

KJ_TEST("a run() function that panics terminates execution and fails the run") {
  TestFixture fixture;
  auto request = fixture.newIncomingRequest();
  auto promise = runInContext(*request, RunEnding::PanicInFunction);
  {
    KJ_EXPECT_LOG(ERROR, "internalMessage = the function panicked");
    KJ_EXPECT_THROW_MESSAGE("the function of IoContext::IncomingRequest::run() panicked",
        promise.wait(fixture.getWaitScope()));
  }
  KJ_EXPECT(run_observation() == AwaitObservation::Ran);
  fixture.drainAndDestroy(kj::mv(request));
}

KJ_TEST("a run() future that panics fails the run") {
  TestFixture fixture;
  auto request = fixture.newIncomingRequest();
  auto promise = runInContext(*request, RunEnding::PanicInFuture);
  KJ_EXPECT_THROW_MESSAGE("the future panicked", promise.wait(fixture.getWaitScope()));
  KJ_EXPECT(run_observation() == AwaitObservation::Ran);
  KJ_EXPECT(!run_future_done());
  fixture.drainAndDestroy(kj::mv(request));
}

KJ_TEST("run() fails, without running its prelude or function, when IoContext::run() throws as it "
        "is called") {
  TestFixture fixture;
  auto context = fixture.newIoContext();
  // With no request delivered, IoContext::run() throws before it returns a promise.
  auto request = fixture.newUndeliveredIncomingRequest(*context);
  KJ_EXPECT_THROW_MESSAGE(
      "no request in progress", start_run_in_context(*request, RunEnding::Succeed));
  KJ_EXPECT(run_observation() == AwaitObservation::Dropped);
  request->delivered();
  fixture.drainAndDestroy(kj::mv(request));
}

KJ_TEST("a run() dropped before its prelude runs drops its function unrun") {
  TestFixture fixture({
    .actorId = Worker::Actor::Id(kj::str("run-actor")),
    .useRealTimers = false,
  });
  auto context = fixture.newIoContext();
  auto request = fixture.newIncomingRequest(*context);
  kj::Maybe<InputGate::Lock> gateLock =
      fixture.getActor().getInputGate().wait(nullptr).wait(fixture.getWaitScope());
  auto promise = runInContext(*request, RunEnding::Succeed);
  // IoContext::run() waits for the input gate.
  promise.poll(fixture.getWaitScope());
  KJ_EXPECT(run_observation() == AwaitObservation::Pending);
  promise = nullptr;
  KJ_EXPECT(run_observation() == AwaitObservation::Dropped);
  gateLock = kj::none;
  fixture.pollEventLoop();
  KJ_EXPECT(run_observation() == AwaitObservation::Dropped);
  fixture.drainAndDestroy(kj::mv(request));
}

KJ_TEST("a run() dropped while its future waits drops the future") {
  TestFixture fixture;
  auto request = fixture.newIncomingRequest();
  auto promise = runInContext(*request, RunEnding::Pend);
  promise.poll(fixture.getWaitScope());
  KJ_EXPECT(run_observation() == AwaitObservation::Ran);
  KJ_EXPECT(!run_future_dropped());
  promise = nullptr;
  KJ_EXPECT(run_future_dropped());
  KJ_EXPECT(!run_future_done());
  fixture.drainAndDestroy(kj::mv(request));
}

KJ_TEST("IoContextWeakRef::run(), outside the lock, runs its prelude and its function in the "
        "IoContext, then its future, and resolves") {
  TestFixture fixture;
  auto context = fixture.newIoContext();
  auto request = fixture.newIncomingRequest(*context);
  auto weakRef = takeWeakRef(fixture, *request, false);
  awaitContextId = kj::none;
  auto promise = wait_started_run(start_run_through_weak_ref(*weakRef, RunEnding::Succeed));
  // The run waits for the lock, in a later turn.
  KJ_EXPECT(run_observation() == AwaitObservation::Pending);
  promise.wait(fixture.getWaitScope());
  KJ_EXPECT(run_observation() == AwaitObservation::Ran);
  KJ_EXPECT(KJ_ASSERT_NONNULL(awaitContextId) == idOf(*context));
  KJ_EXPECT(run_handle() == 42);
  KJ_EXPECT(run_future_done());
  fixture.drainAndDestroy(kj::mv(request));
}

KJ_TEST("an IoContextWeakRef::run() function that throws fails the run with its exception") {
  TestFixture fixture;
  auto request = fixture.newIncomingRequest();
  auto weakRef = takeWeakRef(fixture, *request, false);
  UncaughtExceptionLog log;
  auto promise = wait_started_run(start_run_through_weak_ref(*weakRef, RunEnding::Throw));
  KJ_EXPECT_THROW_MESSAGE("TypeError: the function threw", promise.wait(fixture.getWaitScope()));
  auto logged = log.take();
  KJ_EXPECT(logged.contains("TypeError: the function threw"), logged);
  fixture.drainAndDestroy(kj::mv(request));
}

KJ_TEST("IoContextWeakRef::run() fails as it is called, dropping its function unrun, once the "
        "IoContext is gone") {
  TestFixture fixture;
  // The request is the only owner of its IoContext.
  auto request = fixture.newIncomingRequest();
  auto weakRef = takeWeakRef(fixture, *request, false);
  fixture.drainAndDestroy(kj::mv(request));

  KJ_EXPECT_THROW_MESSAGE(
      "the IoContext is gone", start_run_through_weak_ref(*weakRef, RunEnding::Succeed));
  KJ_EXPECT(run_observation() == AwaitObservation::Dropped);
}

KJ_TEST("in a Durable Object between requests, IoContextWeakRef::run() fails as it is called, as "
        "IoContext::run() throws, dropping its function unrun") {
  TestFixture fixture({.actorId = Worker::Actor::Id(kj::str("weak-run-between-requests-actor"))});
  auto context = fixture.newIoContext();
  auto request = fixture.newIncomingRequest(*context);
  auto weakRef = takeWeakRef(fixture, *request, true);
  fixture.drainAndDestroy(kj::mv(request));
  KJ_EXPECT(io_context_weak_ref_alive(*weakRef));

  KJ_EXPECT_THROW_MESSAGE(
      "no request in progress", start_run_through_weak_ref(*weakRef, RunEnding::Succeed));
  KJ_EXPECT(run_observation() == AwaitObservation::Dropped);
}

KJ_TEST("in an aborted IoContext, IoContextWeakRef::run() drops its function unrun, and its "
        "future fails with the abort reason") {
  TestFixture fixture;
  auto context = fixture.newIoContext();
  auto request = fixture.newIncomingRequest(*context);
  auto weakRef = takeWeakRef(fixture, *request, false);
  context->abort(JSG_KJ_EXCEPTION(FAILED, Error, "the request was aborted"));

  // IoContext::run() returns a rejected promise, rather than throwing, and drops the function.
  auto promise = wait_started_run(start_run_through_weak_ref(*weakRef, RunEnding::Succeed));
  KJ_EXPECT(run_observation() == AwaitObservation::Dropped);
  KJ_EXPECT_THROW_MESSAGE("the request was aborted", promise.wait(fixture.getWaitScope()));
  fixture.drainAndDestroy(kj::mv(request));
}

KJ_TEST("in a Durable Object, IoContextWeakRef::run() waits for the input gate, but not for the "
        "output gate") {
  TestFixture fixture({
    .actorId = Worker::Actor::Id(kj::str("weak-run-gates-actor")),
    .useRealTimers = false,
  });
  auto context = fixture.newIoContext();
  auto request = fixture.newIncomingRequest(*context);
  auto weakRef = takeWeakRef(fixture, *request, true);

  // As C++ IoContext::run() does for a new event, the run takes an input lock first.
  kj::Maybe<InputGate::Lock> inputLock =
      fixture.getActor().getInputGate().wait(nullptr).wait(fixture.getWaitScope());
  auto promise = wait_started_run(start_run_through_weak_ref(*weakRef, RunEnding::Succeed));
  KJ_EXPECT(!promise.poll(fixture.getWaitScope()));
  KJ_EXPECT(run_observation() == AwaitObservation::Pending);
  inputLock = kj::none;
  promise.wait(fixture.getWaitScope());
  KJ_EXPECT(run_observation() == AwaitObservation::Ran);

  // A run completes while the output gate is locked: waiting for it is the caller's to do.
  auto locked = kj::newPromiseAndFulfiller<void>();
  auto outputLock = fixture.getActor().getOutputGate().lockWhile(kj::mv(locked.promise), nullptr);
  wait_started_run(start_run_through_weak_ref(*weakRef, RunEnding::Succeed))
      .wait(fixture.getWaitScope());
  KJ_EXPECT(run_observation() == AwaitObservation::Ran);
  auto wait = weakWaitOutcome(*weakRef);
  KJ_EXPECT(!wait.poll(fixture.getWaitScope()));
  locked.fulfiller->fulfill();
  outputLock.wait(fixture.getWaitScope());
  KJ_EXPECT(wait.wait(fixture.getWaitScope()) == "waited");

  fixture.drainAndDestroy(kj::mv(request));
}

KJ_TEST("incoming_request_drain() waits in the task set for the request's waitUntil tasks") {
  TestFixture fixture;
  auto context = fixture.newIoContext();
  auto request = fixture.newIncomingRequest(*context);
  auto paf = kj::newPromiseAndFulfiller<void>();
  kj::Pin<bool> ran;
  context->addWaitUntil(paf.promise.then([ran = ran.addWeak()]() {
    KJ_REQUIRE_NONNULL(ran.tryGet(), "the flag was destroyed before the task ran") = true;
  }));
  struct ErrorHandler final: public kj::TaskSet::ErrorHandler {
    void taskFailed(kj::Exception&& exception) override {
      KJ_FAIL_EXPECT("a waitUntil task failed", exception);
    }
  } errorHandler;
  kj::TaskSet tasks(errorHandler);
  incoming_request_drain(kj::mv(request), tasks);
  // The drain is a task of `tasks` until the request's waitUntil tasks are done.
  fixture.pollEventLoop();
  KJ_EXPECT(!tasks.isEmpty());
  paf.fulfiller->fulfill();
  tasks.onEmpty().wait(fixture.getWaitScope());
  KJ_EXPECT(*ran);
}

// How the promise of the last await_promise() or await_value() has settled. It is read in a
// request of its own: the one that awaited may have nothing left to wait for, and be aborted.
kj::String awaitedOutcome(TestFixture& fixture) {
  kj::String outcome;
  auto reader = fixture.newIncomingRequest();
  fixture.enterContext(*reader, [&](const TestFixture::Environment& env) {
    outcome = kj::str(awaited_promise_outcome(isolateOf(env)));
  });
  fixture.drainAndDestroy(kj::mv(reader));
  return outcome;
}

// The value of `source`, a script, run in the current request.
v8::Local<v8::Value> runScript(const TestFixture::Environment& env, kj::StringPtr source) {
  auto v8Context = env.isolate->GetCurrentContext();
  auto script =
      jsg::check(v8::Script::Compile(v8Context, v8::Local<v8::String>(env.js.str(source))));
  return jsg::check(script->Run(v8Context));
}

// The value of `source`, a script, run in a request of its own, as a string.
kj::String evaluate(TestFixture& fixture, kj::StringPtr source) {
  kj::String value;
  auto reader = fixture.newIncomingRequest();
  fixture.enterContext(*reader, [&](const TestFixture::Environment& env) {
    value = env.js.toString(jsg::JsValue(runScript(env, source)));
  });
  fixture.drainAndDestroy(kj::mv(reader));
  return value;
}

KJ_TEST("await_io() resolves its promise with what the callback returns") {
  TestFixture fixture;
  auto request = fixture.newIncomingRequest();
  fixture.enterContext(*request, [&](const TestFixture::Environment& env) {
    await_promise(isolateOf(env), PromiseEnding::Value);
  });
  fixture.pollEventLoop();
  KJ_EXPECT(awaitedOutcome(fixture) == "pending");
  release_await(42);
  fixture.pollEventLoop();
  KJ_EXPECT(await_observation() == AwaitObservation::Ran);
  KJ_EXPECT(awaitedOutcome(fixture) == "fulfilled: 42");
  fixture.drainAndDestroy(kj::mv(request));
}

KJ_TEST("await_io() follows a promise that the callback returns") {
  TestFixture fixture;
  auto request = fixture.newIncomingRequest();
  fixture.enterContext(*request, [&](const TestFixture::Environment& env) {
    await_promise(isolateOf(env), PromiseEnding::Promise);
  });
  release_await(42);
  fixture.pollEventLoop();
  KJ_EXPECT(awaitedOutcome(fixture) == "fulfilled: 43");
  fixture.drainAndDestroy(kj::mv(request));
}

KJ_TEST("await_io() reads the then of the callback's value once, as C++ awaitIo() does") {
  TestFixture fixture;
  auto request = fixture.newIncomingRequest();
  fixture.enterContext(*request, [&](const TestFixture::Environment& env) {
    auto returnsThenable = runScript(env,
        "(function () {"
        "  let reads = 0;"
        "  return {"
        "    get then() { if (reads++) throw new TypeError('then read twice'); },"
        "    valueOf() { return 7; },"
        "  };"
        "})");
    keep_js_function(
        isolateOf(env), ::workerd::rust::jsg::to_ffi(returnsThenable.As<v8::Function>()).ptr);
    await_promise(isolateOf(env), PromiseEnding::CallJs);
  });
  release_await(42);
  fixture.pollEventLoop();
  auto outcome = awaitedOutcome(fixture);
  KJ_EXPECT(outcome == "fulfilled: 7", outcome);
  fixture.drainAndDestroy(kj::mv(request));
}

KJ_TEST("await_io() rejects its promise with the error the callback returns") {
  TestFixture fixture;
  auto context = fixture.newIoContext();
  auto request = fixture.newIncomingRequest(*context);
  fixture.enterContext(*request, [&](const TestFixture::Environment& env) {
    await_promise(isolateOf(env), PromiseEnding::Fail);
  });
  release_await(42);
  fixture.pollEventLoop();
  auto outcome = awaitedOutcome(fixture);
  KJ_EXPECT(outcome == "rejected: TypeError: the callback failed", outcome);
  // The rejection is the promise's, not the task's.
  KJ_EXPECT(context->waitUntilStatus() == EventOutcome::OK);
  fixture.drainAndDestroy(kj::mv(request));
}

KJ_TEST("await_io() creates the error the callback returns in a reaction, with an async stack") {
  TestFixture fixture;
  auto request = fixture.newIncomingRequest();
  fixture.enterContext(*request, [&](const TestFixture::Environment& env) {
    await_promise(isolateOf(env), PromiseEnding::Fail);
    v8::Local<v8::Value> promise = ::workerd::rust::jsg::local_from_ffi<v8::Promise>(
        ::workerd::rust::jsg::Local{awaited_promise(isolateOf(env))});
    auto awaiter = runScript(env,
        "(async function awaiter(promise) {"
        "  try { await promise; } catch (e) { globalThis.awaitedStack = e.stack; }"
        "})")
                       .As<v8::Function>();
    jsg::check(
        awaiter->Call(env.isolate->GetCurrentContext(), v8::Undefined(env.isolate), 1, &promise));
  });
  release_await(42);
  fixture.pollEventLoop();
  auto stack = evaluate(fixture, "globalThis.awaitedStack");
  KJ_EXPECT(stack.startsWith("TypeError: the callback failed"), stack);
  KJ_EXPECT(stack.contains("at async awaiter"), stack);
  fixture.drainAndDestroy(kj::mv(request));
}

KJ_TEST("await_io() rejects its promise with what JavaScript threw in the callback") {
  TestFixture fixture;
  auto request = fixture.newIncomingRequest();
  fixture.enterContext(*request, [&](const TestFixture::Environment& env) {
    await_promise(isolateOf(env), PromiseEnding::Throw);
  });
  release_await(42);
  fixture.pollEventLoop();
  auto outcome = awaitedOutcome(fixture);
  KJ_EXPECT(outcome == "rejected: RangeError: thrown by JavaScript", outcome);
  fixture.drainAndDestroy(kj::mv(request));
}

KJ_TEST("a panic in the await_io() future rejects its promise, and execution continues") {
  TestFixture fixture;
  auto context = fixture.newIoContext();
  auto request = fixture.newIncomingRequest(*context);
  fixture.enterContext(*request, [&](const TestFixture::Environment& env) {
    await_promise(isolateOf(env), PromiseEnding::PanicInFuture);
  });
  release_await(42);
  {
    KJ_EXPECT_LOG(ERROR, "the future that IoContext::await_io() waited for panicked");
    fixture.pollEventLoop();
  }
  KJ_EXPECT(await_observation() == AwaitObservation::Dropped);
  KJ_EXPECT(awaited_future_dropped());
  auto outcome = awaitedOutcome(fixture);
  KJ_EXPECT(outcome.startsWith("rejected: Error: internal error; reference = "), outcome);
  KJ_EXPECT(context->waitUntilStatus() == EventOutcome::OK);
  fixture.drainAndDestroy(kj::mv(request));
}

KJ_TEST("a panic in the await_io() callback terminates execution and settles nothing") {
  TestFixture fixture;
  auto context = fixture.newIoContext();
  auto request = fixture.newIncomingRequest(*context);
  fixture.enterContext(*request, [&](const TestFixture::Environment& env) {
    await_promise(isolateOf(env), PromiseEnding::PanicInCallback);
  });
  release_await(42);
  {
    KJ_EXPECT_LOG(ERROR, "the callback of IoContext::await_io_and_run() panicked");
    KJ_EXPECT_LOG(ERROR, "internalMessage = the callback panicked");
    fixture.pollEventLoop();
  }
  KJ_EXPECT(await_observation() == AwaitObservation::Ran);
  KJ_EXPECT(context->waitUntilStatus() == EventOutcome::EXCEPTION);
  fixture.drainAndDestroy(kj::mv(request));

  KJ_EXPECT(awaitedOutcome(fixture) == "pending");
}

KJ_TEST("termination in the await_io() callback fails the task with the exceeded limit") {
  TestFixture fixture;
  auto context = fixture.newIoContext();
  auto request = fixture.newIncomingRequest(*context);
  fixture.enterContext(*request, [&](const TestFixture::Environment& env) {
    keep_js_function(isolateOf(env),
        ::workerd::rust::jsg::to_ffi(runScript(env, "(function () {})").As<v8::Function>()).ptr);
    await_promise(isolateOf(env), PromiseEnding::Terminate);
  });
  fixture.setLimitsExceeded(EventOutcome::EXCEEDED_CPU);
  release_await(42);
  {
    KJ_EXPECT_LOG(ERROR, "the test exceeded its limits");
    fixture.pollEventLoop();
  }
  KJ_EXPECT(await_observation() == AwaitObservation::Ran);
  KJ_EXPECT(context->waitUntilStatus() == EventOutcome::EXCEEDED_CPU);
  fixture.drainAndDestroy(kj::mv(request));

  KJ_EXPECT(awaitedOutcome(fixture) == "pending");
}

KJ_TEST("a panic while dropping a completed await_io() future is logged, and the output kept") {
  TestFixture fixture;
  auto request = fixture.newIncomingRequest();
  fixture.enterContext(*request, [&](const TestFixture::Environment& env) {
    await_promise(isolateOf(env), PromiseEnding::PanicDroppingFuture);
  });
  release_await(42);
  {
    KJ_EXPECT_LOG(ERROR, "dropping the future that IoContext::await_io() waited for panicked");
    fixture.pollEventLoop();
  }
  KJ_EXPECT(awaited_future_dropped());
  KJ_EXPECT(awaitedOutcome(fixture) == "fulfilled: 42");
  fixture.drainAndDestroy(kj::mv(request));
}

KJ_TEST("a panic while dropping a cancelled future is logged") {
  TestFixture fixture;
  auto request = fixture.newIncomingRequest();
  fixture.enterContext(*request, [&](const TestFixture::Environment& env) {
    await_promise(isolateOf(env), PromiseEnding::PanicDroppingFuture);
  });
  fixture.pollEventLoop();
  {
    KJ_EXPECT_LOG(ERROR, "panic in Rust future destructor: the future panicked when dropped");
    fixture.drainAndDestroy(kj::mv(request));
  }
  KJ_EXPECT(awaited_future_dropped());
  KJ_EXPECT(await_observation() == AwaitObservation::Dropped);
}

KJ_TEST("if the IoContext is destroyed first, the await_io() promise never settles") {
  TestFixture fixture;
  auto request = fixture.newIncomingRequest();
  fixture.enterContext(*request, [&](const TestFixture::Environment& env) {
    await_promise(isolateOf(env), PromiseEnding::Value);
  });
  fixture.pollEventLoop();
  fixture.drainAndDestroy(kj::mv(request));
  KJ_EXPECT(await_observation() == AwaitObservation::Dropped);
  KJ_EXPECT(awaited_future_dropped());

  KJ_EXPECT(awaitedOutcome(fixture) == "pending");
}

KJ_TEST("in a Durable Object, an await_io() callback runs after the request that started it ends") {
  TestFixture fixture({
    .actorId = Worker::Actor::Id(kj::str("await-io-actor")),
    .useRealTimers = false,
  });
  auto context = fixture.newIoContext();
  auto first = fixture.newIncomingRequest(*context);
  fixture.enterContext(*first, [&](const TestFixture::Environment& env) {
    await_promise(isolateOf(env), PromiseEnding::Value);
  });
  // An actor's request drains until a newer one takes over its tasks.
  auto second = fixture.newIncomingRequest(*context);
  fixture.drainAndDestroy(kj::mv(first));
  KJ_EXPECT(await_observation() == AwaitObservation::Pending);

  release_await(42);
  fixture.pollEventLoop();
  KJ_EXPECT(await_observation() == AwaitObservation::Ran);
  fixture.enterContext(*second, [&](const TestFixture::Environment& env) {
    KJ_EXPECT(kj::str(awaited_promise_outcome(isolateOf(env))) == "fulfilled: 42");
  });
  fixture.drainAndDestroy(kj::mv(second));
}

KJ_TEST("await_io_value() resolves with the future's converted output, or rejects with its error") {
  TestFixture fixture;
  auto request = fixture.newIncomingRequest();
  fixture.enterContext(
      *request, [&](const TestFixture::Environment& env) { await_value(isolateOf(env), false); });
  release_await(5);
  fixture.pollEventLoop();
  KJ_EXPECT(awaitedOutcome(fixture) == "fulfilled: 5");
  fixture.drainAndDestroy(kj::mv(request));

  request = fixture.newIncomingRequest();
  fixture.enterContext(
      *request, [&](const TestFixture::Environment& env) { await_value(isolateOf(env), true); });
  release_await(5);
  fixture.pollEventLoop();
  auto outcome = awaitedOutcome(fixture);
  KJ_EXPECT(outcome == "rejected: TypeError: the future failed", outcome);
  fixture.drainAndDestroy(kj::mv(request));
}

KJ_TEST("add_object() drops the value with the IoContext, unless it was taken") {
  TestFixture fixture;

  auto request = fixture.newIncomingRequest();
  fixture.enterContext(
      *request, [&](const TestFixture::Environment& env) { add_owned_value(isolateOf(env)); });
  fixture.drainAndDestroy(kj::mv(request));
  KJ_EXPECT(owned_value_dropped());
  drop_owned_handle();

  request = fixture.newIncomingRequest();
  fixture.enterContext(*request, [&](const TestFixture::Environment& env) {
    add_owned_value(isolateOf(env));
    KJ_EXPECT(!owned_value_dropped());
    KJ_EXPECT(take_owned_value(isolateOf(env)));
    KJ_EXPECT(owned_value_dropped());
    KJ_EXPECT(!take_owned_value(isolateOf(env)));
  });
  drop_owned_handle();
  fixture.drainAndDestroy(kj::mv(request));
}

KJ_TEST("an add_object() value can be taken only while its IoContext is current") {
  constexpr kj::StringPtr OTHER_REQUEST = "Cannot perform I/O on behalf of a different request"_kj;
  TestFixture fixture;
  auto owner = fixture.newIncomingRequest();
  auto other = fixture.newIncomingRequest();

  fixture.enterContext(
      *owner, [&](const TestFixture::Environment& env) { add_owned_value(isolateOf(env)); });
  fixture.enterContext(*other, [&](const TestFixture::Environment& env) {
    KJ_EXPECT_THROW_MESSAGE(OTHER_REQUEST, take_owned_value(isolateOf(env)));
  });
  KJ_EXPECT(!owned_value_dropped());
  fixture.enterContext(*owner,
      [&](const TestFixture::Environment& env) { KJ_EXPECT(take_owned_value(isolateOf(env))); });
  drop_owned_handle();

  // Once its IoContext is destroyed, no other is its.
  fixture.enterContext(
      *owner, [&](const TestFixture::Environment& env) { add_owned_value(isolateOf(env)); });
  fixture.drainAndDestroy(kj::mv(owner));
  fixture.enterContext(*other, [&](const TestFixture::Environment& env) {
    KJ_EXPECT_THROW_MESSAGE(OTHER_REQUEST, take_owned_value(isolateOf(env)));
  });
  drop_owned_handle();
  fixture.drainAndDestroy(kj::mv(other));
}

KJ_TEST("dropping an add_object() handle drops the value, at once only if its request is current") {
  TestFixture fixture;
  auto request = fixture.newIncomingRequest();

  fixture.enterContext(*request, [&](const TestFixture::Environment& env) {
    add_owned_value(isolateOf(env));
    drop_owned_handle();
    KJ_EXPECT(owned_value_dropped());
  });

  fixture.enterContext(
      *request, [&](const TestFixture::Environment& env) { add_owned_value(isolateOf(env)); });
  drop_owned_handle();
  KJ_EXPECT(!owned_value_dropped());
  // The request drops the value the next time it runs.
  fixture.enterContext(
      *request, [&](const TestFixture::Environment&) { KJ_EXPECT(owned_value_dropped()); });

  auto other = fixture.newIncomingRequest();
  fixture.enterContext(
      *request, [&](const TestFixture::Environment& env) { add_owned_value(isolateOf(env)); });
  fixture.enterContext(*other, [&](const TestFixture::Environment&) {
    drop_owned_handle();
    KJ_EXPECT(!owned_value_dropped());
  });
  fixture.enterContext(
      *request, [&](const TestFixture::Environment&) { KJ_EXPECT(owned_value_dropped()); });

  fixture.drainAndDestroy(kj::mv(other));
  fixture.drainAndDestroy(kj::mv(request));
}

KJ_TEST("an add_object() value can be used in place only while its IoContext is current") {
  constexpr kj::StringPtr OTHER_REQUEST = "Cannot perform I/O on behalf of a different request"_kj;
  TestFixture fixture;
  auto owner = fixture.newIncomingRequest();
  auto other = fixture.newIncomingRequest();

  fixture.enterContext(*owner, [&](const TestFixture::Environment& env) {
    add_owned_value(isolateOf(env));
    KJ_EXPECT(use_owned_value(isolateOf(env)) == 1);
    KJ_EXPECT(use_owned_value(isolateOf(env)) == 2);
  });
  fixture.enterContext(*other, [&](const TestFixture::Environment& env) {
    KJ_EXPECT_THROW_MESSAGE(OTHER_REQUEST, use_owned_value(isolateOf(env)));
  });
  fixture.enterContext(*owner, [&](const TestFixture::Environment& env) {
    // The value went back into the handle after each use.
    KJ_EXPECT(use_owned_value(isolateOf(env)) == 3);
    KJ_EXPECT(!owned_value_dropped());
    KJ_EXPECT(take_owned_value(isolateOf(env)));
    KJ_EXPECT(use_owned_value(isolateOf(env)) == -1);
  });
  drop_owned_handle();
  fixture.drainAndDestroy(kj::mv(other));
  fixture.drainAndDestroy(kj::mv(owner));
}

// A full garbage collection that doesn't scan the native stack. By default cppgc scans the stack
// conservatively, so a stale pointer left there can keep an unreachable JSG object alive,
// depending on how the compiler laid out the frames.
void collectGarbageIgnoringStack(v8::Isolate* isolate) {
  isolate->RequestGarbageCollectionForTesting(
      v8::Isolate::kFullGarbageCollection, v8::StackState::kNoHeapPointers);
}

// A full garbage collection, in the request that `request` runs. It runs in an enterContext() of
// its own, so that no handle in the frames of the one that created the objects keeps them alive.
void collectGarbage(TestFixture& fixture, IoContext::IncomingRequest& request) {
  fixture.enterContext(request,
      [&](const TestFixture::Environment& env) { collectGarbageIgnoringStack(env.isolate); });
}

// In `request`, registers reactions with `kind` on a promise that the script `settle.resolve(v)` or
// `settle.reject(e)` settles, with the value of the script `held` as their data, and has
// `globalThis.outcome` record how the promise they return settles: "fulfilled: <value>", or the
// value's `marker` for an object, or "rejected: <message>". The promise is created in `createdIn`,
// if given, and otherwise in `request`.
void registerReaction(TestFixture& fixture,
    IoContext::IncomingRequest& request,
    ReactionKind kind,
    kj::StringPtr held = "41"_kj,
    kj::Maybe<IoContext::IncomingRequest&> createdIn = kj::none) {
  reactionDataDropContextId = kj::none;
  auto create = [](const TestFixture::Environment& env) {
    runScript(env,
        "globalThis.outcome = 'pending';"
        "globalThis.settle = {};"
        "globalThis.created = new Promise((resolve, reject) => {"
        "  settle.resolve = resolve; settle.reject = reject;"
        "})");
  };
  KJ_IF_SOME(creator, createdIn) {
    fixture.enterContext(creator, create);
  } else {
    fixture.enterContext(request, create);
  }
  fixture.enterContext(request, [&](const TestFixture::Environment& env) {
    // Taken out of the global, which would otherwise keep the promise alive.
    auto promise =
        runScript(env, "(() => { const p = created; delete globalThis.created; return p; })()")
            .As<v8::Promise>();
    auto heldValue = runScript(env, held);
    v8::Local<v8::Value> returned =
        ::workerd::rust::jsg::local_from_ffi<v8::Promise>(::workerd::rust::jsg::Local{
          register_reaction(isolateOf(env), kind, ::workerd::rust::jsg::to_ffi(kj::mv(promise)),
              ::workerd::rust::jsg::to_ffi(kj::mv(heldValue)))});
    auto track = runScript(env,
        "(function (promise) {"
        "  promise.then("
        "      v => { globalThis.outcome = 'fulfilled: ' + (typeof v === 'object' ? v.marker : v); },"
        "      e => { globalThis.outcome = 'rejected: ' + e.message; });"
        "})")
                     .As<v8::Function>();
    jsg::check(
        track->Call(env.isolate->GetCurrentContext(), v8::Undefined(env.isolate), 1, &returned));
  });
}

// Runs the script `source` in `request`, whose microtasks run the reactions it queues.
void settleIn(TestFixture& fixture, IoContext::IncomingRequest& request, kj::StringPtr source) {
  awaitContextId = kj::none;
  fixture.enterContext(
      request, [&](const TestFixture::Environment& env) { runScript(env, source); });
}

// How the promise that the reactions of the last registerReaction() return has settled.
kj::String reactionOutcome(TestFixture& fixture) {
  return evaluate(fixture, "outcome");
}

// The IoContext that was current when the data of the last registerReaction() was dropped.
kj::Maybe<uint64_t> reactionDataDroppedIn() {
  return KJ_ASSERT_NONNULL(reactionDataDropContextId, "the reaction data has not been dropped");
}

constexpr kj::StringPtr OTHER_REQUEST_MESSAGE =
    "Cannot perform I/O on behalf of a different request"_kj;

void expectFailedInOtherRequest(TestFixture& fixture) {
  auto outcome = reactionOutcome(fixture);
  KJ_EXPECT(outcome.startsWith("rejected: ") && outcome.contains(OTHER_REQUEST_MESSAGE), outcome);
  // The reaction's callback did not run.
  KJ_EXPECT(awaitContextId == kj::none);
}

KJ_TEST("then() runs its reaction in the IoContext that registered it, which the reaction gets") {
  TestFixture fixture;
  auto context = fixture.newIoContext();
  auto owner = fixture.newIncomingRequest(*context);
  auto otherContext = fixture.newIoContext();
  auto other = fixture.newIncomingRequest(*otherContext);

  registerReaction(fixture, *owner, ReactionKind::Then);
  settleIn(fixture, *owner, "settle.resolve(1)");
  KJ_EXPECT(reactionOutcome(fixture) == "fulfilled: 41");
  KJ_EXPECT(KJ_ASSERT_NONNULL(awaitContextId) == idOf(*context));
  KJ_EXPECT(reactionDataDroppedIn() == idOf(*context));

  // A rejection passes through, in any IoContext, without running the reaction, and the data is
  // dropped in the IoContext it passes through in.
  registerReaction(fixture, *owner, ReactionKind::Then);
  settleIn(fixture, *other, "settle.reject(new Error('the reason'))");
  KJ_EXPECT(reactionOutcome(fixture) == "rejected: the reason");
  KJ_EXPECT(awaitContextId == kj::none);
  KJ_EXPECT(reactionDataDroppedIn() == idOf(*otherContext));

  fixture.drainAndDestroy(kj::mv(other));
  fixture.drainAndDestroy(kj::mv(owner));
}

KJ_TEST("catch() runs its reaction in the IoContext that registered it, and passes a fulfillment "
        "through") {
  TestFixture fixture;
  auto context = fixture.newIoContext();
  auto owner = fixture.newIncomingRequest(*context);
  auto otherContext = fixture.newIoContext();
  auto other = fixture.newIncomingRequest(*otherContext);

  registerReaction(fixture, *owner, ReactionKind::Catch);
  settleIn(fixture, *owner, "settle.reject(new Error('the reason'))");
  KJ_EXPECT(reactionOutcome(fixture) == "fulfilled: caught");
  KJ_EXPECT(KJ_ASSERT_NONNULL(awaitContextId) == idOf(*context));

  registerReaction(fixture, *owner, ReactionKind::Catch);
  settleIn(fixture, *other, "settle.resolve(1)");
  KJ_EXPECT(reactionOutcome(fixture) == "fulfilled: 1");
  KJ_EXPECT(awaitContextId == kj::none);
  KJ_EXPECT(reactionDataDroppedIn() == idOf(*otherContext));

  fixture.drainAndDestroy(kj::mv(other));
  fixture.drainAndDestroy(kj::mv(owner));
}

KJ_TEST("then_or_catch() runs either reaction in the IoContext that registered it") {
  TestFixture fixture;
  auto context = fixture.newIoContext();
  auto owner = fixture.newIncomingRequest(*context);

  registerReaction(fixture, *owner, ReactionKind::ThenOrCatch);
  settleIn(fixture, *owner, "settle.resolve(1)");
  KJ_EXPECT(reactionOutcome(fixture) == "fulfilled: 41");
  KJ_EXPECT(KJ_ASSERT_NONNULL(awaitContextId) == idOf(*context));

  registerReaction(fixture, *owner, ReactionKind::ThenOrCatch);
  settleIn(fixture, *owner, "settle.reject(new Error('the reason'))");
  KJ_EXPECT(reactionOutcome(fixture) == "fulfilled: caught");
  KJ_EXPECT(KJ_ASSERT_NONNULL(awaitContextId) == idOf(*context));

  fixture.drainAndDestroy(kj::mv(owner));
}

KJ_TEST("a reaction of then(), catch() or then_or_catch() fails without running in another "
        "IoContext") {
  TestFixture fixture;
  auto owner = fixture.newIncomingRequest();
  auto otherContext = fixture.newIoContext();
  auto other = fixture.newIncomingRequest(*otherContext);

  registerReaction(fixture, *owner, ReactionKind::Then);
  settleIn(fixture, *other, "settle.resolve(1)");
  expectFailedInOtherRequest(fixture);
  // The data is dropped in the IoContext the reaction failed in.
  KJ_EXPECT(reactionDataDroppedIn() == idOf(*otherContext));

  registerReaction(fixture, *owner, ReactionKind::Catch);
  settleIn(fixture, *other, "settle.reject(new Error('the reason'))");
  expectFailedInOtherRequest(fixture);

  registerReaction(fixture, *owner, ReactionKind::ThenOrCatch);
  settleIn(fixture, *other, "settle.resolve(1)");
  expectFailedInOtherRequest(fixture);

  registerReaction(fixture, *owner, ReactionKind::ThenOrCatch);
  settleIn(fixture, *other, "settle.reject(new Error('the reason'))");
  expectFailedInOtherRequest(fixture);

  // An IoContext that is destroyed never becomes current again, so its reactions fail in any other.
  registerReaction(fixture, *owner, ReactionKind::Then);
  fixture.drainAndDestroy(kj::mv(owner));
  settleIn(fixture, *other, "settle.resolve(1)");
  expectFailedInOtherRequest(fixture);

  fixture.drainAndDestroy(kj::mv(other));
}

KJ_TEST("the data of then()'s reaction is traced, so a cycle through it can be collected") {
  capnp::MallocMessageBuilder flagsMessage;
  auto flags = flagsMessage.initRoot<CompatibilityFlags>();
  flags.setJsWeakRef(true);
  TestFixture fixture({.featureFlags = flags.asReader()});
  auto request = fixture.newIncomingRequest();

  // The data holds the functions that settle the promise, which hold the promise, which holds the
  // reaction, which holds the data. Nothing else holds any of them, so only tracing the data lets
  // the garbage collector find that the cycle is unreachable; a strong handle would keep it.
  registerReaction(fixture, *request, ReactionKind::Then,
      "(() => {"
      "  const held = { marker: 'held', settle: globalThis.settle };"
      "  delete globalThis.settle;"
      "  globalThis.heldRef = new WeakRef(held);"
      "  return held;"
      "})()");
  KJ_EXPECT(evaluate(fixture, "String(heldRef.deref() !== undefined)") == "true");
  collectGarbage(fixture, *request);
  KJ_EXPECT(evaluate(fixture, "String(heldRef.deref() === undefined)") == "true");
  KJ_EXPECT(reactionOutcome(fixture) == "pending");
  fixture.drainAndDestroy(kj::mv(request));
}

// The parameters of a fixture with handle_cross_request_promise_resolution, which is on by default
// for compatibility dates since 2024-10-14.
TestFixture::SetupParams crossRequestResolutionParams(capnp::MallocMessageBuilder& flagsMessage) {
  auto flags = flagsMessage.initRoot<CompatibilityFlags>();
  flags.setHandleCrossRequestPromiseResolution(true);
  return {.featureFlags = flags.asReader()};
}

KJ_TEST("with handle_cross_request_promise_resolution, a reaction that another request queues runs "
        "in the IoContext that registered it, or never once it is gone") {
  capnp::MallocMessageBuilder flagsMessage;
  TestFixture fixture(crossRequestResolutionParams(flagsMessage));
  auto context = fixture.newIoContext();
  auto owner = fixture.newIncomingRequest(*context);
  auto otherContext = fixture.newIoContext();
  auto other = fixture.newIncomingRequest(*otherContext);
  // Neither request is treated as hung while the event loop runs the queued reaction.
  auto ownerPending = context->registerPendingEvent();
  auto otherPending = otherContext->registerPendingEvent();

  registerReaction(fixture, *owner, ReactionKind::Then);
  settleIn(fixture, *other, "settle.resolve(1)");
  fixture.pollEventLoop();
  KJ_EXPECT(reactionOutcome(fixture) == "fulfilled: 41");
  KJ_EXPECT(KJ_ASSERT_NONNULL(awaitContextId) == idOf(*context));

  registerReaction(fixture, *owner, ReactionKind::Then);
  { auto released = kj::mv(ownerPending); }
  fixture.drainAndDestroy(kj::mv(owner));
  settleIn(fixture, *other, "settle.resolve(1)");
  fixture.pollEventLoop();
  KJ_EXPECT(reactionOutcome(fixture) == "pending");
  KJ_EXPECT(awaitContextId == kj::none);

  { auto released = kj::mv(otherPending); }
  fixture.drainAndDestroy(kj::mv(other));
}

KJ_TEST(
    "with handle_cross_request_promise_resolution, a reaction on a promise that another request "
    "creates and settles runs in the IoContext that registered it") {
  capnp::MallocMessageBuilder flagsMessage;
  TestFixture fixture(crossRequestResolutionParams(flagsMessage));
  auto context = fixture.newIoContext();
  auto owner = fixture.newIncomingRequest(*context);
  auto otherContext = fixture.newIoContext();
  auto other = fixture.newIncomingRequest(*otherContext);
  auto ownerPending = context->registerPendingEvent();
  auto otherPending = otherContext->registerPendingEvent();

  registerReaction(fixture, *owner, ReactionKind::Then, "41"_kj, *other);
  settleIn(fixture, *other, "settle.resolve(1)");
  fixture.pollEventLoop();
  KJ_EXPECT(reactionOutcome(fixture) == "fulfilled: 41");
  KJ_EXPECT(KJ_ASSERT_NONNULL(awaitContextId) == idOf(*context));

  { auto released = kj::mv(ownerPending); }
  { auto released = kj::mv(otherPending); }
  fixture.drainAndDestroy(kj::mv(other));
  fixture.drainAndDestroy(kj::mv(owner));
}

// How the wait of the last await_js_start() ended.
kj::String jsOutcome() {
  return kj::str(awaited_js_outcome());
}

constexpr kj::StringPtr NEVER_SETTLED_OUTCOME =
    "rejected: jsg.Error: Promise will never complete."_kj;

KJ_TEST("await_js() resolves with the converted value") {
  TestFixture fixture;
  auto request = fixture.newIncomingRequest();
  fixture.enterContext(*request, [&](const TestFixture::Environment& env) {
    await_js_start(isolateOf(env), AwaitJsStart::KeepResolver);
  });
  fixture.pollEventLoop();
  KJ_EXPECT(jsOutcome() == "pending");

  fixture.enterContext(*request,
      [&](const TestFixture::Environment& env) { settle_awaited_js(isolateOf(env), true); });
  fixture.pollEventLoop();
  KJ_EXPECT(jsOutcome() == "fulfilled: 42", jsOutcome());
  KJ_EXPECT(awaited_js_map_runs() == 1);
  fixture.drainAndDestroy(kj::mv(request));
}

KJ_TEST("await_js() fails with the promise's rejection") {
  TestFixture fixture;
  auto request = fixture.newIncomingRequest();
  fixture.enterContext(*request, [&](const TestFixture::Environment& env) {
    await_js_start(isolateOf(env), AwaitJsStart::KeepResolver);
  });
  fixture.enterContext(*request,
      [&](const TestFixture::Environment& env) { settle_awaited_js(isolateOf(env), false); });
  fixture.pollEventLoop();
  KJ_EXPECT(jsOutcome() == "rejected: jsg.TypeError: boom", jsOutcome());
  KJ_EXPECT(awaited_js_map_runs() == 0);
  fixture.drainAndDestroy(kj::mv(request));
}

KJ_TEST("await_js() fails as never settled if tunneling the rejection throws") {
  TestFixture fixture;
  auto request = fixture.newIncomingRequest();
  fixture.enterContext(*request, [&](const TestFixture::Environment& env) {
    await_js_start(isolateOf(env), AwaitJsStart::KeepResolver);
  });
  // As in C++, what the `stack` getter throws rejects the reaction's promise, which drops the
  // half of the wait that settles it.
  fixture.enterContext(*request, [&](const TestFixture::Environment& env) {
    auto reason = runScript(env, R"(
      const error = new Error("boom");
      Object.defineProperty(error, "stack", {
        get() { throw new TypeError("from stack getter"); },
      });
      error
    )");
    reject_awaited_js(isolateOf(env), ::workerd::rust::jsg::to_ffi(kj::mv(reason)));
  });
  fixture.pollEventLoop();
  KJ_EXPECT(jsOutcome() == NEVER_SETTLED_OUTCOME, jsOutcome());
  fixture.drainAndDestroy(kj::mv(request));
}

KJ_TEST("await_js() fails as never settled once GC collects the unsettled promise") {
  TestFixture fixture;
  auto request = fixture.newIncomingRequest();
  fixture.enterContext(*request, [&](const TestFixture::Environment& env) {
    await_js_start(isolateOf(env), AwaitJsStart::DropResolver);
  });
  fixture.pollEventLoop();
  KJ_EXPECT(jsOutcome() == "pending");

  // The reactions' data is dropped inside the collection, with the request current, so the wait
  // settles there, as C++ awaitJs()'s does.
  collectGarbage(fixture, *request);
  fixture.pollEventLoop();
  KJ_EXPECT(jsOutcome() == NEVER_SETTLED_OUTCOME, jsOutcome());
  KJ_EXPECT(awaited_js_map_runs() == 0);
  fixture.drainAndDestroy(kj::mv(request));
}

KJ_TEST("a promise GC collects in another request settles the wait when its request next runs") {
  TestFixture fixture;
  auto owner = fixture.newIncomingRequest();
  auto other = fixture.newIncomingRequest();
  fixture.enterContext(*owner, [&](const TestFixture::Environment& env) {
    await_js_start(isolateOf(env), AwaitJsStart::DropResolver);
  });

  // The sender is queued for its own request to drop, as an IoOwn is.
  collectGarbage(fixture, *other);
  fixture.pollEventLoop();
  KJ_EXPECT(jsOutcome() == "pending");

  fixture.enterContext(*owner, [&](const TestFixture::Environment&) {});
  fixture.pollEventLoop();
  KJ_EXPECT(jsOutcome() == NEVER_SETTLED_OUTCOME, jsOutcome());
  fixture.drainAndDestroy(kj::mv(other));
  fixture.drainAndDestroy(kj::mv(owner));
}

KJ_TEST("a span given to its IoContext ends with it, though its handle outlives it") {
  auto records = kj::rc<RecordedSpans>();
  TestFixture fixture(recordingSpans(*records));
  auto request = fixture.newIncomingRequest();
  fixture.enterContext(*request, [&](const TestFixture::Environment& env) {
    add_owned_span(isolateOf(env));
    KJ_EXPECT(tag_owned_span(isolateOf(env)));
  });
  KJ_EXPECT(!KJ_ASSERT_NONNULL(records->find("owned_span")).ended);
  fixture.drainAndDestroy(kj::mv(request));

  auto& span = KJ_ASSERT_NONNULL(records->find("owned_span"));
  KJ_EXPECT(span.ended);
  KJ_EXPECT(records->parentName(span) == "request", records->parentName(span));
  KJ_EXPECT(span.tags == "tagged=bool:true", span.tags);
  drop_owned_span_handle();
}

KJ_TEST("a span given to its IoContext ends when its handle is dropped, once its request runs") {
  auto records = kj::rc<RecordedSpans>();
  TestFixture fixture(recordingSpans(*records));
  auto request = fixture.newIncomingRequest();
  fixture.enterContext(
      *request, [&](const TestFixture::Environment& env) { add_owned_span(isolateOf(env)); });
  // Outside the request, as when the garbage collector drops what holds the handle.
  drop_owned_span_handle();
  KJ_EXPECT(!KJ_ASSERT_NONNULL(records->find("owned_span")).ended);
  fixture.enterContext(*request, [&](const TestFixture::Environment&) {
    KJ_EXPECT(KJ_ASSERT_NONNULL(records->find("owned_span")).ended);
  });
  fixture.drainAndDestroy(kj::mv(request));
}

KJ_TEST("a promise that is kept alive is not settled by GC") {
  TestFixture fixture;
  auto request = fixture.newIncomingRequest();
  fixture.enterContext(*request, [&](const TestFixture::Environment& env) {
    await_js_start(isolateOf(env), AwaitJsStart::KeepResolver);
  });
  collectGarbage(fixture, *request);
  fixture.pollEventLoop();
  KJ_EXPECT(jsOutcome() == "pending");

  fixture.enterContext(*request,
      [&](const TestFixture::Environment& env) { settle_awaited_js(isolateOf(env), true); });
  fixture.pollEventLoop();
  KJ_EXPECT(jsOutcome() == "fulfilled: 42", jsOutcome());
  fixture.drainAndDestroy(kj::mv(request));
}

// A call served as JsRpcTargetBase's handleResult() serves one, composed from then_or_catch()
// and await_js(): see composed_call_start() in test_bridge.rs.

KJ_TEST("then_or_catch() and await_js() compose: a fulfilled call writes its result") {
  TestFixture fixture;
  auto context = fixture.newIoContext();
  auto request = fixture.newIncomingRequest(*context);
  fixture.enterContext(
      *request, [&](const TestFixture::Environment& env) { composed_call_start(isolateOf(env)); });
  fixture.enterContext(*request,
      [&](const TestFixture::Environment& env) { settle_composed_call(isolateOf(env), true); });
  fixture.pollEventLoop();
  KJ_EXPECT(composed_call_report() ==
          "fulfilled; written: 42; disposed values: 0; stub disposals: 1; context releases: 1",
      composed_call_report());
  fixture.drainAndDestroy(kj::mv(request));
}

KJ_TEST("then_or_catch() and await_js() compose: a rejected call disposes of its stubs") {
  TestFixture fixture;
  auto context = fixture.newIoContext();
  auto request = fixture.newIncomingRequest(*context);
  fixture.enterContext(
      *request, [&](const TestFixture::Environment& env) { composed_call_start(isolateOf(env)); });
  fixture.enterContext(*request,
      [&](const TestFixture::Environment& env) { settle_composed_call(isolateOf(env), false); });
  fixture.pollEventLoop();
  KJ_EXPECT(composed_call_report() ==
          "rejected: jsg.TypeError: boom; written: none; disposed values: 0; stub disposals: 1; "
          "context releases: 1",
      composed_call_report());
  fixture.drainAndDestroy(kj::mv(request));
}

KJ_TEST("then_or_catch() and await_js() compose: a cancelled call disposes of its value") {
  TestFixture fixture;
  auto context = fixture.newIoContext();
  auto request = fixture.newIncomingRequest(*context);
  // Once the call is cancelled, the request has nothing else to wait for, and would be aborted
  // as hung.
  auto pendingEvent = context->registerPendingEvent();
  fixture.enterContext(
      *request, [&](const TestFixture::Environment& env) { composed_call_start(isolateOf(env)); });
  KJ_EXPECT(cancel_composed_call());
  fixture.pollEventLoop();
  // Cancelling releases the call context and disposes of the stubs at once, before the method's
  // promise settles.
  KJ_EXPECT(composed_call_report() ==
          "cancelled; written: none; disposed values: 0; stub disposals: 1; context releases: 1",
      composed_call_report());

  // The continuation still runs once the promise settles, finds the result target gone, and
  // disposes of the value instead, without disposing of the stubs again.
  fixture.enterContext(*request,
      [&](const TestFixture::Environment& env) { settle_composed_call(isolateOf(env), true); });
  fixture.pollEventLoop();
  KJ_EXPECT(composed_call_report() ==
          "cancelled; written: none; disposed values: 1; stub disposals: 1; context releases: 1",
      composed_call_report());
  pendingEvent = nullptr;
  fixture.drainAndDestroy(kj::mv(request));
}

KJ_TEST("then_or_catch() and await_js() compose: destroying the IoContext drops the call") {
  TestFixture fixture;
  auto request = fixture.newIncomingRequest();
  fixture.enterContext(
      *request, [&](const TestFixture::Environment& env) { composed_call_start(isolateOf(env)); });
  fixture.pollEventLoop();
  fixture.drainAndDestroy(kj::mv(request));
  // The call's future went with the IoContext's tasks, releasing the call context, and the
  // IoContext dropped the continuations' data, disposing of the stubs. No continuation ran.
  KJ_EXPECT(composed_call_report() ==
          "pending; written: none; disposed values: 0; stub disposals: 1; context releases: 1",
      composed_call_report());
  forget_composed_resolver();
}

KJ_TEST("then_or_catch() and await_js() compose: aborting the request fails the call") {
  TestFixture fixture;
  auto request = fixture.newIncomingRequest();
  fixture.enterContext(
      *request, [&](const TestFixture::Environment& env) { composed_call_start(isolateOf(env)); });
  fixture.pollEventLoop();
  fixture.enterContext(*request, [&](const TestFixture::Environment& env) {
    auto reason = runScript(env, R"(new RangeError("custom reason"))");
    abort_request(isolateOf(env), ::workerd::rust::jsg::to_ffi(kj::mv(reason)));
    env.isolate->CancelTerminateExecution();
  });
  fixture.pollEventLoop();
  // The wait fails with the abort, and the call's future releases the call context. The method's
  // promise never settles, so no continuation runs, and the stubs wait for the IoContext.
  KJ_EXPECT(composed_call_report() ==
          "rejected: jsg.RangeError: custom reason; written: none; disposed values: 0; "
          "stub disposals: 0; context releases: 1",
      composed_call_report());
  forget_composed_resolver();
  fixture.drainAndDestroy(kj::mv(request));
  KJ_EXPECT(composed_call_report() ==
          "rejected: jsg.RangeError: custom reason; written: none; disposed values: 0; "
          "stub disposals: 1; context releases: 1",
      composed_call_report());
}

KJ_TEST("a cancelled await_js() does not run its conversion") {
  TestFixture fixture;
  auto context = fixture.newIoContext();
  auto request = fixture.newIncomingRequest(*context);
  // Once the wait is cancelled, the request has nothing else to wait for, and would be aborted
  // as hung.
  auto pendingEvent = context->registerPendingEvent();
  fixture.enterContext(*request, [&](const TestFixture::Environment& env) {
    await_js_start(isolateOf(env), AwaitJsStart::Cancellable);
  });
  KJ_EXPECT(cancel_awaited_js());
  fixture.pollEventLoop();
  KJ_EXPECT(jsOutcome() == "cancelled", jsOutcome());

  fixture.enterContext(*request,
      [&](const TestFixture::Environment& env) { settle_awaited_js(isolateOf(env), true); });
  fixture.pollEventLoop();
  KJ_EXPECT(awaited_js_map_runs() == 0);
  pendingEvent = nullptr;
  fixture.drainAndDestroy(kj::mv(request));
}

KJ_TEST("a cancelled await_js() whose promise GC collects drops its sender quietly") {
  TestFixture fixture;
  auto context = fixture.newIoContext();
  auto request = fixture.newIncomingRequest(*context);
  // As above.
  auto pendingEvent = context->registerPendingEvent();
  fixture.enterContext(*request, [&](const TestFixture::Environment& env) {
    await_js_start(isolateOf(env), AwaitJsStart::Cancellable);
  });
  forget_awaited_js_resolver();
  KJ_EXPECT(cancel_awaited_js());
  fixture.pollEventLoop();
  KJ_EXPECT(jsOutcome() == "cancelled", jsOutcome());
  collectGarbage(fixture, *request);
  fixture.pollEventLoop();
  KJ_EXPECT(jsOutcome() == "cancelled", jsOutcome());
  pendingEvent = nullptr;
  fixture.drainAndDestroy(kj::mv(request));
}

KJ_TEST("destroying the IoContext drops an unsettled await_js() with its wait") {
  TestFixture fixture;
  auto request = fixture.newIncomingRequest();
  fixture.enterContext(*request, [&](const TestFixture::Environment& env) {
    await_js_start(isolateOf(env), AwaitJsStart::KeepResolver);
  });
  fixture.pollEventLoop();
  fixture.drainAndDestroy(kj::mv(request));
  // The future and its callback went with the IoContext's tasks.
  KJ_EXPECT(jsOutcome() == "pending");
  forget_awaited_js_resolver();
}

constexpr kj::StringPtr MEMORY_LIMIT_OUTCOME =
    "rejected: jsg.Error: Worker has exceeded memory limit."_kj;

// The exception the wait of the last await_js_start() failed with. Call it once per wait.
kj::Exception awaitedJsError() {
  return KJ_ASSERT_NONNULL(
      kj::runCatchingExceptions([]() { take_awaited_js_error(); }), "the wait has not failed");
}

// `exception`'s details, as "<id>: <size>" each, separated by ", ".
kj::String describeDetails(const kj::Exception& exception) {
  return kj::strArray(KJ_MAP(detail, exception.getDetails()) {
    return kj::str(kj::hex(detail.id), ": ", detail.value.size());
  }, ", ");
}

// Checks that `exception` is IoContext::memoryLimitException(), as awaitJs() fails with it. Its
// location is the one memoryLimitException() records, which C++ and Rust share; an exception that
// Rust created would have a location in Rust instead.
void expectMemoryLimitException(const kj::Exception& exception) {
  auto expected = IoContext::memoryLimitException();
  KJ_EXPECT(exception.getType() == kj::Exception::Type::OVERLOADED, exception);
  KJ_EXPECT(exception.getDescription() == kj::str("jsg.Error: ", IoContext::MEMORY_LIMIT_MESSAGE),
      exception);
  KJ_EXPECT(exception.getFile() == kj::StringPtr(expected.getFile()), exception.getFile());
  KJ_EXPECT(exception.getLine() == expected.getLine(), exception.getLine());
  // The detail, whose value is empty, marks the outcome as out of memory.
  KJ_EXPECT(describeDetails(exception) == kj::str(kj::hex(MEMORY_LIMIT_DETAIL_ID), ": 0"),
      describeDetails(exception));
  KJ_EXPECT(RequestObserver::outcomeFromException(exception) == EventOutcome::EXCEEDED_MEMORY);
}

KJ_TEST("await_js() fails with the memory-limit error once GC collects the unsettled promise "
        "while the isolate is past its heap limit") {
  TestFixture fixture;
  auto request = fixture.newIncomingRequest();
  fixture.enterContext(*request, [&](const TestFixture::Environment& env) {
    await_js_start(isolateOf(env), AwaitJsStart::DropResolver);
  });
  fixture.setHeapLimitExcessivelyExceeded(true);
  collectGarbage(fixture, *request);
  // As in C++, the error is chosen when the promise's reactions are collected, not when the
  // wait's future is next polled.
  fixture.setHeapLimitExcessivelyExceeded(false);
  fixture.pollEventLoop();
  KJ_EXPECT(jsOutcome() == MEMORY_LIMIT_OUTCOME, jsOutcome());
  expectMemoryLimitException(awaitedJsError());
  KJ_EXPECT(awaited_js_map_runs() == 0);
  fixture.drainAndDestroy(kj::mv(request));
}

KJ_TEST("await_js() fails as never settled if the isolate is past its heap limit only while the "
        "wait starts") {
  TestFixture fixture;
  auto request = fixture.newIncomingRequest();
  fixture.setHeapLimitExcessivelyExceeded(true);
  fixture.enterContext(*request, [&](const TestFixture::Environment& env) {
    await_js_start(isolateOf(env), AwaitJsStart::DropResolver);
  });
  fixture.setHeapLimitExcessivelyExceeded(false);
  collectGarbage(fixture, *request);
  fixture.pollEventLoop();
  KJ_EXPECT(jsOutcome() == NEVER_SETTLED_OUTCOME, jsOutcome());
  auto error = awaitedJsError();
  KJ_EXPECT(error.getType() == kj::Exception::Type::FAILED, error);
  KJ_EXPECT(error.getDetail(MEMORY_LIMIT_DETAIL_ID) == kj::none, describeDetails(error));
  fixture.drainAndDestroy(kj::mv(request));
}

// Whether the isolate is past its heap limit while destroyContextWithHeldWait() destroys the
// IoContext.
enum class HeapLimit { EXCEEDED, NOT_EXCEEDED };

// Starts a wait that outlives its IoContext, then destroys the IoContext, with the isolate past
// its heap limit meanwhile as `heapLimit` says, and returns how the wait ended.
kj::String destroyContextWithHeldWait(HeapLimit heapLimit) {
  TestFixture fixture;
  auto context = fixture.newIoContext();
  auto request = fixture.newIncomingRequest(*context);
  // The request waits for nothing that the event loop runs, and would be aborted as hung, which
  // would fail the wait first.
  auto pendingEvent = context->registerPendingEvent();
  fixture.enterContext(*request, [&](const TestFixture::Environment& env) {
    await_js_start(isolateOf(env), AwaitJsStart::Held);
  });
  fixture.pollEventLoop();
  KJ_EXPECT(!poll_held_awaited_js());
  fixture.setHeapLimitExcessivelyExceeded(heapLimit == HeapLimit::EXCEEDED);
  fixture.drainAndDestroy(kj::mv(request));
  pendingEvent = nullptr;
  context = nullptr;
  fixture.setHeapLimitExcessivelyExceeded(false);
  // The IoContext dropped the sender, and with it the abort watcher, which never saw an abort: the
  // sender settled the wait as it was dropped.
  KJ_EXPECT(poll_held_awaited_js());
  forget_awaited_js_resolver();
  return jsOutcome();
}

KJ_TEST("destroying the IoContext while the isolate is past its heap limit fails an unsettled "
        "await_js() with the memory-limit error") {
  auto outcome = destroyContextWithHeldWait(HeapLimit::EXCEEDED);
  KJ_EXPECT(outcome == MEMORY_LIMIT_OUTCOME, outcome);
  expectMemoryLimitException(awaitedJsError());
}

KJ_TEST("destroying the IoContext fails an unsettled await_js() as never settled") {
  auto outcome = destroyContextWithHeldWait(HeapLimit::NOT_EXCEEDED);
  KJ_EXPECT(outcome == NEVER_SETTLED_OUTCOME, outcome);
}

KJ_TEST("past the heap limit, await_js() fails with the exception C++ awaitJs() fails with") {
  TestFixture fixture;
  auto request = fixture.newIncomingRequest();
  kj::Maybe<kj::Exception> cppError;
  kj::Maybe<kj::Promise<void>> cppWait;
  fixture.enterContext(*request, [&](const TestFixture::Environment& env) {
    // Both promises are unreachable once their resolvers are dropped, here and in Rust.
    auto paf = env.js.newPromiseAndResolver<void>();
    cppWait = env.context.awaitJs(env.js, kj::mv(paf.promise))
                  .then([]() { KJ_FAIL_EXPECT("C++ awaitJs() fulfilled"); },
                      [&cppError](kj::Exception&& e) {
      cppError = kj::mv(e);
    }).eagerlyEvaluate(nullptr);
    await_js_start(isolateOf(env), AwaitJsStart::DropResolver);
  });
  fixture.setHeapLimitExcessivelyExceeded(true);
  collectGarbage(fixture, *request);
  fixture.setHeapLimitExcessivelyExceeded(false);
  fixture.pollEventLoop();

  auto& cpp = KJ_ASSERT_NONNULL(cppError, "C++ awaitJs() has not failed");
  auto rust = awaitedJsError();
  expectMemoryLimitException(cpp);
  KJ_EXPECT(rust.getType() == cpp.getType(), rust, cpp);
  KJ_EXPECT(rust.getDescription() == cpp.getDescription(), rust, cpp);
  KJ_EXPECT(kj::StringPtr(rust.getFile()) == kj::StringPtr(cpp.getFile()), rust, cpp);
  KJ_EXPECT(rust.getLine() == cpp.getLine(), rust, cpp);
  KJ_EXPECT(describeDetails(rust) == describeDetails(cpp), rust, cpp);
  cppWait = kj::none;
  fixture.drainAndDestroy(kj::mv(request));
}

// Records the init, settle and destroy events of the awaitJs resources an async tracker creates,
// labelled as in async-trace-io-test.c++: "awaitJs#1" is the first, and "request" a request, so
// that the events of different runs compare equal.
class AwaitJsTraceListener final: public AsyncTraceListener {
 public:
  explicit AwaitJsTraceListener(kj::Vector<kj::String>& events): events(events) {}

  void onInit(uint64_t, const AsyncInitEvent& e) override {
    if (e.kind == AsyncKind::REQUEST) {
      labels.insert(e.id, kj::str("request"));
    } else if (e.kind == AsyncKind::JS_TO_KJ && e.name == "awaitJs"_kj.asArray()) {
      auto label = kj::str("awaitJs#", ++awaitJsCount);
      events.add(
          kj::str("init ", label, " trigger=", labelOf(e.trigger), " exec=", labelOf(e.execution)));
      labels.insert(e.id, kj::mv(label));
    }
  }
  void onSettle(uint64_t, AsyncId id, AsyncOutcome outcome, uint64_t) override {
    KJ_IF_SOME(label, awaitJsLabel(id)) {
      events.add(kj::str("settle ", label, " ", nameOf(outcome)));
    }
  }
  void onDestroy(uint64_t, AsyncId id, uint64_t) override {
    KJ_IF_SOME(label, awaitJsLabel(id)) {
      events.add(kj::str("destroy ", label));
    }
  }

 private:
  kj::Vector<kj::String>& events;
  kj::HashMap<AsyncId, kj::String> labels;
  uint awaitJsCount = 0;

  kj::String labelOf(AsyncId id) {
    if (id == 0) return kj::str("-");
    KJ_IF_SOME(label, labels.find(id)) {
      return kj::str(label);
    }
    return kj::str("?", id);
  }

  kj::Maybe<kj::StringPtr> awaitJsLabel(AsyncId id) {
    KJ_IF_SOME(label, labels.find(id)) {
      if (label.startsWith("awaitJs#")) return label.asPtr();
    }
    return kj::none;
  }

  static kj::StringPtr nameOf(AsyncOutcome outcome) {
    switch (outcome) {
      case AsyncOutcome::OK:
        return "OK"_kj;
      case AsyncOutcome::ERROR:
        return "ERROR"_kj;
      case AsyncOutcome::CANCELED:
        return "CANCELED"_kj;
    }
    KJ_UNREACHABLE;
  }
};

// Records "released" as the tracker releases the resource of an await_js() wait. A Rust wait's
// sender holds the resource and its abort watcher, and releases the resource, settled or not, as
// it is dropped, so this records when the watcher is dropped.
class AwaitJsReleaseListener final: public AsyncTraceListener {
 public:
  explicit AwaitJsReleaseListener(kj::Vector<kj::String>& events): events(events) {}

  void onInit(uint64_t, const AsyncInitEvent& e) override {
    if (e.kind == AsyncKind::JS_TO_KJ && e.name == "awaitJs"_kj.asArray()) {
      awaitJsIds.insert(e.id);
    }
  }
  void onRelease(uint64_t, AsyncId id) override {
    if (awaitJsIds.contains(id)) {
      events.add(kj::str("released"));
    }
  }

 private:
  kj::Vector<kj::String>& events;
  kj::HashSet<AsyncId> awaitJsIds;
};

// How the wait that traceAwaitJs() starts ends.
enum class TracedWait {
  FULFILLED,
  REJECTED,
  // The conversion fails with its own error, a KJ exception in C++.
  MAP_FAILS,
  // JavaScript throws in the conversion.
  MAP_THROWS,
  CANCELLED_THEN_FULFILLED,
  CANCELLED_THEN_REJECTED,
  // GC collects the promise of a cancelled wait, which never settles.
  CANCELLED_THEN_COLLECTED,
  // GC collects the promise, which never settles.
  NEVER_SETTLED,
};

kj::StringPtr nameOf(TracedWait scenario) {
  switch (scenario) {
    case TracedWait::FULFILLED:
      return "FULFILLED"_kj;
    case TracedWait::REJECTED:
      return "REJECTED"_kj;
    case TracedWait::MAP_FAILS:
      return "MAP_FAILS"_kj;
    case TracedWait::MAP_THROWS:
      return "MAP_THROWS"_kj;
    case TracedWait::CANCELLED_THEN_FULFILLED:
      return "CANCELLED_THEN_FULFILLED"_kj;
    case TracedWait::CANCELLED_THEN_REJECTED:
      return "CANCELLED_THEN_REJECTED"_kj;
    case TracedWait::CANCELLED_THEN_COLLECTED:
      return "CANCELLED_THEN_COLLECTED"_kj;
    case TracedWait::NEVER_SETTLED:
      return "NEVER_SETTLED"_kj;
  }
  KJ_UNREACHABLE;
}

bool isCancelled(TracedWait scenario) {
  return scenario == TracedWait::CANCELLED_THEN_FULFILLED ||
      scenario == TracedWait::CANCELLED_THEN_REJECTED ||
      scenario == TracedWait::CANCELLED_THEN_COLLECTED;
}

bool isCollected(TracedWait scenario) {
  return scenario == TracedWait::NEVER_SETTLED || scenario == TracedWait::CANCELLED_THEN_COLLECTED;
}

bool fulfills(TracedWait scenario) {
  return scenario != TracedWait::REJECTED && scenario != TracedWait::CANCELLED_THEN_REJECTED;
}

enum class Implementation { CPP, RUST };

// A wait of C++ IoContext::awaitJs(), the counterpart of the one await_js_start() starts through
// Rust's await_js(). Its resolver, if kept, must be taken in a request.
struct CppAwaitJs {
  kj::Maybe<jsg::Promise<double>::Resolver> resolver;
  kj::Maybe<kj::Promise<void>> wait;
  // How many times the conversion ran, as awaited_js_map_runs() counts for Rust's.
  static inline uint mapRuns = 0;

  // Starts the wait, with the conversion `scenario` calls for, and keeps the resolver unless GC
  // is to collect the promise.
  void start(const TestFixture::Environment& env, TracedWait scenario) {
    switch (scenario) {
      case TracedWait::MAP_FAILS:
        startWith(env, scenario, [](jsg::Lock&, double) -> double {
          ++mapRuns;
          JSG_FAIL_REQUIRE(RangeError, "the conversion failed");
        });
        break;
      case TracedWait::MAP_THROWS:
        startWith(env, scenario, [](jsg::Lock& js, double) -> double {
          ++mapRuns;
          js.throwException(js.rangeError("thrown by JavaScript"));
        });
        break;
      default:
        startWith(env, scenario, [](jsg::Lock&, double value) {
          ++mapRuns;
          return value;
        });
        break;
    }
  }

  // Fulfills the promise with 42, or rejects it with a TypeError, as `scenario` says, like
  // settle_awaited_js().
  void settle(const TestFixture::Environment& env, TracedWait scenario) {
    auto taken = KJ_ASSERT_NONNULL(kj::mv(resolver), "the resolver was not kept");
    resolver = kj::none;
    if (fulfills(scenario)) {
      taken.resolve(env.js, 42.0);
    } else {
      taken.reject(env.js, env.js.typeError("boom"));
    }
  }

 private:
  template <typename Func>
  void startWith(const TestFixture::Environment& env, TracedWait scenario, Func func) {
    auto paf = env.js.newPromiseAndResolver<double>();
    wait = env.context.awaitJs(env.js, kj::mv(paf.promise), kj::mv(func))
               .then([](double) {}, [](kj::Exception&&) {
    }).eagerlyEvaluate(nullptr);
    if (!isCollected(scenario)) resolver = kj::mv(paf.resolver);
  }
};

// The way await_js_start() starts the Rust counterpart of `scenario`'s wait.
AwaitJsStart rustStart(TracedWait scenario) {
  switch (scenario) {
    case TracedWait::FULFILLED:
    case TracedWait::REJECTED:
      return AwaitJsStart::KeepResolver;
    case TracedWait::MAP_FAILS:
      return AwaitJsStart::MapFails;
    case TracedWait::MAP_THROWS:
      return AwaitJsStart::MapThrows;
    case TracedWait::CANCELLED_THEN_FULFILLED:
    case TracedWait::CANCELLED_THEN_REJECTED:
    case TracedWait::CANCELLED_THEN_COLLECTED:
      return AwaitJsStart::Cancellable;
    case TracedWait::NEVER_SETTLED:
      return AwaitJsStart::DropResolver;
  }
  KJ_UNREACHABLE;
}

// Starts a wait in a traced request through C++ awaitJs() or Rust's await_js(), has it go as
// `scenario` says, and returns the events of its awaitJs resource, one per line. "settling" and
// "settled" bracket the turn in which the promise settles or GC collects it, so the events show
// that the resource is settled or destroyed in that turn, by the reaction or the collection.
kj::String traceAwaitJs(TracedWait scenario, Implementation implementation) {
  kj::Vector<kj::String> events;
  {
    TestFixture fixture({
      .useRealTimers = false,
      .isolateObserver = kj::atomicRefcounted<TraceObserver<AwaitJsTraceListener>>(events),
    });
    auto context = fixture.newIoContext();
    auto request = fixture.newIncomingRequest(*context);
    // A cancelled wait leaves the request nothing else to wait for, and it would be aborted as
    // hung.
    auto pendingEvent = context->registerPendingEvent();
    CppAwaitJs cpp;
    CppAwaitJs::mapRuns = 0;

    fixture.enterContext(*request, [&](const TestFixture::Environment& env) {
      if (implementation == Implementation::RUST) {
        await_js_start(isolateOf(env), rustStart(scenario));
        // A cancellable wait keeps its resolver; this one's promise is to be collected.
        if (scenario == TracedWait::CANCELLED_THEN_COLLECTED) forget_awaited_js_resolver();
      } else {
        cpp.start(env, scenario);
      }
    });
    fixture.pollEventLoop();

    if (isCancelled(scenario)) {
      if (implementation == Implementation::RUST) {
        KJ_EXPECT(cancel_awaited_js());
        fixture.pollEventLoop();
        KJ_EXPECT(jsOutcome() == "cancelled", jsOutcome());
      } else {
        cpp.wait = kj::none;
        fixture.pollEventLoop();
      }
    }

    events.add(kj::str("settling"));
    if (isCollected(scenario)) {
      collectGarbage(fixture, *request);
    } else {
      fixture.enterContext(*request, [&](const TestFixture::Environment& env) {
        if (implementation == Implementation::RUST) {
          settle_awaited_js(isolateOf(env), fulfills(scenario));
        } else {
          cpp.settle(env, scenario);
        }
      });
    }
    events.add(kj::str("settled"));
    fixture.pollEventLoop();
    if (isCancelled(scenario)) {
      auto mapRuns =
          implementation == Implementation::RUST ? awaited_js_map_runs() : CppAwaitJs::mapRuns;
      KJ_EXPECT(mapRuns == 0, nameOf(scenario), mapRuns);
    }

    cpp.wait = kj::none;
    pendingEvent = nullptr;
    fixture.drainAndDestroy(kj::mv(request));
  }
  return kj::strArray(events, "\n");
}

// Runs `scenario` through C++ awaitJs() and Rust's await_js(), checks that their events are
// the same, and returns them.
kj::String traceAwaitJsOnBoth(TracedWait scenario) {
  auto cpp = traceAwaitJs(scenario, Implementation::CPP);
  auto rust = traceAwaitJs(scenario, Implementation::RUST);
  KJ_EXPECT(cpp == rust, nameOf(scenario), cpp, rust);
  return cpp;
}

// The events traceAwaitJs() expects when the wait's resource is created, then `last` happens in
// the turn in which its promise settles or GC collects it.
kj::String expectedAwaitJsEvents(kj::StringPtr last) {
  return kj::str("init awaitJs#1 trigger=request exec=request\nsettling\n", last, "\nsettled");
}

KJ_TEST("await_js() is recorded for async tracing and settled OK when fulfilled, as in C++") {
  auto events = traceAwaitJsOnBoth(TracedWait::FULFILLED);
  KJ_EXPECT(events == expectedAwaitJsEvents("settle awaitJs#1 OK"), events);
}

KJ_TEST("await_js() is settled with an error for async tracing when the promise rejects or the "
        "conversion fails, as in C++") {
  for (auto scenario: {TracedWait::REJECTED, TracedWait::MAP_FAILS, TracedWait::MAP_THROWS}) {
    auto events = traceAwaitJsOnBoth(scenario);
    KJ_EXPECT(events == expectedAwaitJsEvents("settle awaitJs#1 ERROR"), nameOf(scenario), events);
  }
}

KJ_TEST("a cancelled await_js() is still settled for async tracing as its promise settles, as in "
        "C++") {
  auto fulfilled = traceAwaitJsOnBoth(TracedWait::CANCELLED_THEN_FULFILLED);
  KJ_EXPECT(fulfilled == expectedAwaitJsEvents("settle awaitJs#1 OK"), fulfilled);
  auto rejected = traceAwaitJsOnBoth(TracedWait::CANCELLED_THEN_REJECTED);
  KJ_EXPECT(rejected == expectedAwaitJsEvents("settle awaitJs#1 ERROR"), rejected);
}

KJ_TEST("an await_js() whose promise never settles is destroyed unsettled for async tracing, as "
        "in C++") {
  for (auto scenario: {TracedWait::NEVER_SETTLED, TracedWait::CANCELLED_THEN_COLLECTED}) {
    auto events = traceAwaitJsOnBoth(scenario);
    KJ_EXPECT(events == expectedAwaitJsEvents("destroy awaitJs#1"), nameOf(scenario), events);
  }
}

// Starts a wait of Rust's await_js() as `start` says in a new request of `fixture`, which must
// not be traced, fulfills its promise or has GC collect it, and returns how the wait ended.
kj::String awaitJsUntraced(TestFixture& fixture, AwaitJsStart start) {
  auto request = fixture.newIncomingRequest();
  fixture.enterContext(*request, [&](const TestFixture::Environment& env) {
    KJ_EXPECT(env.context.tryGetAsyncTracker() == kj::none);
    KJ_EXPECT(io_context_make_await_js_resource(idOf(env.context)) == kj::none);
    await_js_start(isolateOf(env), start);
  });
  if (start == AwaitJsStart::DropResolver) {
    collectGarbage(fixture, *request);
  } else {
    fixture.enterContext(*request,
        [&](const TestFixture::Environment& env) { settle_awaited_js(isolateOf(env), true); });
  }
  fixture.pollEventLoop();
  fixture.drainAndDestroy(kj::mv(request));
  return jsOutcome();
}

KJ_TEST("in an untraced request, await_js() creates no async trace resource and still settles") {
  TestFixture fixture;
  auto fulfilled = awaitJsUntraced(fixture, AwaitJsStart::KeepResolver);
  KJ_EXPECT(fulfilled == "fulfilled: 42", fulfilled);
  auto mapFailed = awaitJsUntraced(fixture, AwaitJsStart::MapFails);
  KJ_EXPECT(mapFailed == "rejected: jsg.RangeError: the conversion failed", mapFailed);
  auto neverSettled = awaitJsUntraced(fixture, AwaitJsStart::DropResolver);
  KJ_EXPECT(neverSettled == NEVER_SETTLED_OUTCOME, neverSettled);
}

// How an await_js() rejection is logged, up to what follows "stack = " or "exception = ".
constexpr kj::StringPtr IN_PROMISE = "uncaught exception; source = Uncaught (in promise); "_kj;

// Rejects the promise of the last await_js_start() with the value of `source`, a script.
void rejectAwaitedJs(
    TestFixture& fixture, IoContext::IncomingRequest& request, kj::StringPtr source) {
  fixture.enterContext(request, [&](const TestFixture::Environment& env) {
    reject_awaited_js(isolateOf(env), ::workerd::rust::jsg::to_ffi(runScript(env, source)));
  });
}

KJ_TEST("await_js() logs a rejection as an uncaught exception, once, with its stack") {
  TestFixture fixture;
  auto request = fixture.newIncomingRequest();
  fixture.enterContext(*request, [&](const TestFixture::Environment& env) {
    await_js_start(isolateOf(env), AwaitJsStart::KeepResolver);
  });
  UncaughtExceptionLog log;
  rejectAwaitedJs(fixture, *request, R"((() => {
    const error = new RangeError("boom");
    error.stack = "the stack";
    return error;
  })())");
  fixture.pollEventLoop();
  KJ_EXPECT(jsOutcome() == "rejected: jsg.RangeError: boom", jsOutcome());
  auto logged = log.take();
  KJ_EXPECT(logged == kj::str(IN_PROMISE, "stack = the stack"), logged);
  fixture.drainAndDestroy(kj::mv(request));
}

KJ_TEST("await_js() logs a rejection with a value that has no stack as the value") {
  TestFixture fixture;
  auto request = fixture.newIncomingRequest();
  fixture.enterContext(*request, [&](const TestFixture::Environment& env) {
    await_js_start(isolateOf(env), AwaitJsStart::KeepResolver);
  });
  UncaughtExceptionLog log;
  rejectAwaitedJs(fixture, *request, R"("a string")");
  fixture.pollEventLoop();
  KJ_EXPECT(jsOutcome() == "rejected: jsg.Error: a string", jsOutcome());
  auto logged = log.take();
  KJ_EXPECT(logged == kj::str(IN_PROMISE, "exception = a string"), logged);
  fixture.drainAndDestroy(kj::mv(request));
}

KJ_TEST("await_js() logs what JavaScript throws in its conversion, once, then tunnels it") {
  TestFixture fixture;
  auto request = fixture.newIncomingRequest();
  fixture.enterContext(*request, [&](const TestFixture::Environment& env) {
    await_js_start(isolateOf(env), AwaitJsStart::MapThrows);
  });
  UncaughtExceptionLog log;
  fixture.enterContext(*request,
      [&](const TestFixture::Environment& env) { settle_awaited_js(isolateOf(env), true); });
  fixture.pollEventLoop();
  KJ_EXPECT(jsOutcome() == "rejected: jsg.RangeError: thrown by JavaScript", jsOutcome());
  KJ_EXPECT(awaited_js_map_runs() == 1);
  KJ_EXPECT(log.messages.size() == 1, kj::strArray(log.messages, " | "));
  auto logged = log.take();
  KJ_EXPECT(
      logged.startsWith(kj::str(IN_PROMISE, "stack = RangeError: thrown by JavaScript")), logged);
  fixture.drainAndDestroy(kj::mv(request));
}

KJ_TEST("await_js() converts its conversion's own error, logs it and tunnels it as one thrown") {
  TestFixture fixture;
  auto request = fixture.newIncomingRequest();
  fixture.enterContext(*request, [&](const TestFixture::Environment& env) {
    await_js_start(isolateOf(env), AwaitJsStart::MapFails);
  });
  UncaughtExceptionLog log;
  fixture.enterContext(*request,
      [&](const TestFixture::Environment& env) { settle_awaited_js(isolateOf(env), true); });
  fixture.pollEventLoop();
  KJ_EXPECT(jsOutcome() == "rejected: jsg.RangeError: the conversion failed", jsOutcome());
  // Tunneled as a JavaScript exception is, with the error serialized and its name and stack.
  auto detailIds = awaited_js_detail_ids();
  auto ids = kj::arrayPtr(detailIds.data(), detailIds.size());
  KJ_EXPECT(ids.findFirst(jsg::TUNNELED_EXCEPTION_DETAIL_ID) != kj::none);
  KJ_EXPECT(ids.findFirst(jsg::JS_EXCEPTION_METADATA_DETAIL_ID) != kj::none);
  KJ_EXPECT(log.messages.size() == 1, kj::strArray(log.messages, " | "));
  auto logged = log.take();
  KJ_EXPECT(
      logged.startsWith(kj::str(IN_PROMISE, "stack = RangeError: the conversion failed")), logged);
  fixture.drainAndDestroy(kj::mv(request));
}

KJ_TEST("await_js() redacts and logs its conversion's internal error, then tunnels it") {
  TestFixture fixture;
  auto request = fixture.newIncomingRequest();
  fixture.enterContext(*request, [&](const TestFixture::Environment& env) {
    await_js_start(isolateOf(env), AwaitJsStart::MapFailsInternally);
  });
  UncaughtExceptionLog log;
  {
    KJ_EXPECT_LOG(ERROR, "internalMessage = the conversion failed internally");
    fixture.enterContext(*request,
        [&](const TestFixture::Environment& env) { settle_awaited_js(isolateOf(env), true); });
    fixture.pollEventLoop();
  }
  KJ_EXPECT(
      jsOutcome().startsWith("rejected: jsg.Error: internal error; reference = "), jsOutcome());
  auto logged = log.take();
  KJ_EXPECT(logged.startsWith(kj::str(IN_PROMISE, "stack = Error: internal error; reference = ")),
      logged);
  fixture.drainAndDestroy(kj::mv(request));
}

KJ_TEST("a fulfilled await_js() logs nothing") {
  TestFixture fixture;
  auto request = fixture.newIncomingRequest();
  fixture.enterContext(*request, [&](const TestFixture::Environment& env) {
    await_js_start(isolateOf(env), AwaitJsStart::KeepResolver);
  });
  UncaughtExceptionLog log;
  fixture.enterContext(*request,
      [&](const TestFixture::Environment& env) { settle_awaited_js(isolateOf(env), true); });
  fixture.pollEventLoop();
  KJ_EXPECT(jsOutcome() == "fulfilled: 42", jsOutcome());
  auto logged = log.take();
  KJ_EXPECT(logged == "", logged);
  fixture.drainAndDestroy(kj::mv(request));
}

KJ_TEST("await_js() logs a rejection before tunneling it, which then does not happen if logging "
        "throws") {
  TestFixture fixture;
  auto request = fixture.newIncomingRequest();
  fixture.enterContext(*request, [&](const TestFixture::Environment& env) {
    await_js_start(isolateOf(env), AwaitJsStart::KeepResolver);
  });
  UncaughtExceptionLog log;
  // Tunneling reads `overloaded` first, and logging reads `stack`.
  rejectAwaitedJs(fixture, *request, R"(({
    get overloaded() { globalThis.tunneled = true; return false; },
    get stack() { throw new TypeError("from stack getter"); },
  }))");
  fixture.pollEventLoop();
  KJ_EXPECT(jsOutcome() == NEVER_SETTLED_OUTCOME, jsOutcome());
  KJ_EXPECT(evaluate(fixture, "String(globalThis.tunneled)") == "undefined");
  auto logged = log.take();
  KJ_EXPECT(!logged.contains("Uncaught (in promise)"), logged);
  fixture.drainAndDestroy(kj::mv(request));
}

// The notifications an inspector session sends, which InspectorChannel receives.
class InspectorNotifications {
 public:
  void add(kj::String notification) {
    notifications.add(kj::mv(notification));
  }

  // The notifications received since the last call, separated by " | ", with the values of the
  // fields that differ from one report of an exception to that of the same exception, created by
  // the same source in another script, replaced with `_`.
  kj::String take() {
    auto result = kj::strArray(KJ_MAP(notification, notifications) {
      return withoutFields(
          notification, {"timestamp"_kj, "exceptionId"_kj, "objectId"_kj, "scriptId"_kj});
    }, " | ");
    notifications.clear();
    return result;
  }

 private:
  kj::Vector<kj::String> notifications;

  // `json` with the value of each field named in `names` replaced with `_`.
  static kj::String withoutFields(kj::StringPtr json, std::initializer_list<kj::StringPtr> names) {
    kj::String result = kj::str(json);
    for (auto name: names) {
      auto key = kj::str("\"", name, "\":");
      kj::Vector<char> out;
      kj::StringPtr rest = result;
      while (true) {
        KJ_IF_SOME(at, rest.find(key)) {
          out.addAll(rest.first(at + key.size()));
          rest = rest.slice(at + key.size());
          size_t end = 0;
          if (rest.startsWith("\"")) {
            end = 1;
            while (end < rest.size() && rest[end] != '"') {
              end += rest[end] == '\\' ? 2 : 1;
            }
            ++end;
          } else {
            while (end < rest.size() && rest[end] != ',' && rest[end] != '}') ++end;
          }
          out.add('_');
          rest = rest.slice(kj::min(end, rest.size()));
        } else {
          out.addAll(rest);
          break;
        }
      }
      out.add('\0');
      result = kj::String(out.releaseAsArray());
    }
    return result;
  }
};

class InspectorChannel final: public v8_inspector::V8Inspector::Channel {
 public:
  explicit InspectorChannel(InspectorNotifications& notifications): notifications(notifications) {}

  void sendResponse(int, std::unique_ptr<v8_inspector::StringBuffer>) override {}
  void sendNotification(std::unique_ptr<v8_inspector::StringBuffer> message) override {
    notifications.add(kj::str(message->string()));
  }
  void flushProtocolNotifications() override {}

 private:
  InspectorNotifications& notifications;
};

// The parameters of a fixture whose isolate has an inspector, without a DevTools server.
TestFixture::SetupParams inspectorParams(capnp::MallocMessageBuilder& flagsMessage) {
  auto flags = flagsMessage.initRoot<CompatibilityFlags>();
  flags.setEnableNodeJsInspectorLocalDev(true);
  return {.featureFlags = flags.asReader(), .useRealTimers = false};
}

// Connects a session to the inspector of the isolate of `env`, and enables its Runtime domain,
// which reports exceptions. The session must be destroyed under the isolate lock.
std::unique_ptr<v8_inspector::V8InspectorSession> connectInspector(
    const TestFixture::Environment& env, InspectorChannel& channel) {
  auto& inspector = KJ_ASSERT_NONNULL(env.context.getWorker().getIsolate().tryGetV8Inspector());
  // Context group 1 is the worker's (setupContext() in worker.c++).
  auto session = inspector.connect(
      1, &channel, v8_inspector::StringView(), v8_inspector::V8Inspector::kFullyTrusted);
  auto enable = R"({"id":1,"method":"Runtime.enable"})"_kj;
  session->dispatchProtocolMessage(
      v8_inspector::StringView(enable.asBytes().begin(), enable.size()));
  return session;
}

KJ_TEST("log_uncaught_exception() reports to the inspector and logs as C++ logUncaughtException() "
        "does") {
  capnp::MallocMessageBuilder flagsMessage;
  TestFixture fixture(inspectorParams(flagsMessage));
  UncaughtExceptionLog log;
  InspectorNotifications notifications;
  InspectorChannel channel(notifications);
  fixture.runInIoContext([&](const TestFixture::Environment& env) {
    auto session = connectInspector(env, channel);
    notifications.take();

    struct Source {
      UncaughtExceptionSource cpp;
      LogSource rust;
    };
    for (auto source: {Source{UncaughtExceptionSource::INTERNAL, LogSource::Internal},
           Source{UncaughtExceptionSource::INTERNAL_ASYNC, LogSource::InternalAsync}}) {
      auto prefix = kj::str("uncaught exception; source = ", source.cpp, "; ");
      for (auto script:
          {
            R"(new RangeError("boom"))"_kj,
            R"((() => { const e = new Error("with\0nul"); e.stack = "before\0after"; return e; })())"_kj,
            R"(new TypeError("caf\u00e9 \u{1F600}"))"_kj,
            R"("a string")"_kj,
            R"(({ stack: 42 }))"_kj,
            R"(({}))"_kj,
            R"(Symbol("symbol"))"_kj,
            "undefined"_kj,
            "null"_kj,
          }) {
        // Each implementation gets a value of its own, since reading an error's `stack` formats
        // its stack trace, after which V8 no longer finds the location of the error in it.
        auto cppValue = runScript(env, script);
        auto rustValue = runScript(env, script);
        env.context.logUncaughtException(source.cpp, jsg::JsValue(cppValue));
        auto cppReport = notifications.take();
        auto cppLog = log.take();

        log_uncaught_exception(
            isolateOf(env), source.rust, ::workerd::rust::jsg::to_ffi(kj::mv(rustValue)));
        auto rustReport = notifications.take();
        auto rustLog = log.take();

        KJ_EXPECT(cppReport.contains(R"j("method":"Runtime.exceptionThrown")j"), script, cppReport);
        KJ_EXPECT(rustReport == cppReport, script, rustReport, cppReport);
        KJ_EXPECT(cppLog.startsWith(prefix), script, cppLog);
        KJ_EXPECT(rustLog == cppLog, script, rustLog, cppLog);
      }
    }
    // Disconnected under the isolate lock.
    session = nullptr;
  });
}

KJ_TEST("await_js() reports a rejection to the inspector once, without logging at INFO level") {
  capnp::MallocMessageBuilder flagsMessage;
  TestFixture fixture(inspectorParams(flagsMessage));
  InspectorNotifications notifications;
  InspectorChannel channel(notifications);
  std::unique_ptr<v8_inspector::V8InspectorSession> session;
  auto context = fixture.newIoContext();
  auto request = fixture.newIncomingRequest(*context);
  // Once the wait ends, the request has nothing else to wait for, and would be aborted as hung
  // before the session is disconnected.
  auto pendingEvent = context->registerPendingEvent();
  fixture.enterContext(*request, [&](const TestFixture::Environment& env) {
    session = connectInspector(env, channel);
    await_js_start(isolateOf(env), AwaitJsStart::KeepResolver);
  });
  notifications.take();
  rejectAwaitedJs(fixture, *request, R"(new RangeError("boom"))");
  fixture.pollEventLoop();
  KJ_EXPECT(jsOutcome() == "rejected: jsg.RangeError: boom", jsOutcome());
  auto reports = notifications.take();
  KJ_EXPECT(reports.startsWith(R"j({"method":"Runtime.exceptionThrown")j"), reports);
  KJ_EXPECT(reports.contains(R"j("text":"Uncaught RangeError: boom")j"), reports);
  KJ_EXPECT(!reports.contains(" | "), reports);
  fixture.enterContext(*request, [&](const TestFixture::Environment&) { session = nullptr; });
  pendingEvent = nullptr;
  fixture.drainAndDestroy(kj::mv(request));
}

enum class LogLevel { DEFAULT, INFO };

// How many times the `stack` getter of a rejection runs while await_js() handles it, at `level`.
kj::String stackReads(LogLevel level) {
  TestFixture fixture;
  auto request = fixture.newIncomingRequest();
  fixture.enterContext(*request, [&](const TestFixture::Environment& env) {
    await_js_start(isolateOf(env), AwaitJsStart::KeepResolver);
  });
  kj::Maybe<UncaughtExceptionLog> log;
  if (level == LogLevel::INFO) log.emplace();
  rejectAwaitedJs(fixture, *request, R"(({
    get stack() {
      globalThis.stackReads = (globalThis.stackReads ?? 0) + 1;
      return "the stack";
    },
  }))");
  fixture.pollEventLoop();
  KJ_EXPECT(jsOutcome().startsWith("rejected: "), jsOutcome());
  auto reads = evaluate(fixture, "String(globalThis.stackReads)");
  fixture.drainAndDestroy(kj::mv(request));
  return reads;
}

KJ_TEST("await_js() reads a rejection's stack to log it only when KJ logs at INFO level") {
  // Tunneling reads it too.
  auto quiet = stackReads(LogLevel::DEFAULT);
  auto verbose = stackReads(LogLevel::INFO);
  auto quietReads = KJ_ASSERT_NONNULL(quiet.tryParseAs<int>(), quiet);
  KJ_EXPECT(verbose == kj::str(quietReads + 1), quiet, verbose);
}

constexpr kj::Exception::DetailTypeId ABORT_DETAIL_ID = 0xab07'0000'0000'0001ull;

// The exception the tests below abort a request with. Its type is not FAILED, and it has a
// detail and a stack trace, so that a wait that fails with it is seen to fail with this very
// exception.
kj::Exception abortException() {
  auto e = KJ_EXCEPTION(OVERLOADED, "jsg.Error: aborted by the test");
  e.setDetail(ABORT_DETAIL_ID, kj::heapArray<kj::byte>({1, 2, 3}));
  e.addTrace(reinterpret_cast<void*>(0xab07));
  return e;
}

// The first address of `exception`'s stack trace, in hex, or "none".
kj::String traceOrigin(const kj::Exception& exception) {
  auto trace = exception.getStackTrace();
  if (trace.size() == 0) return kj::str("none");
  return kj::str(kj::hex(reinterpret_cast<uintptr_t>(trace[0])));
}

// Checks that `actual` is `expected`: with its type, description, location and details, and, if
// `expected` has a stack trace, with the trace starting where it does. Each KJ promise that an
// exception passes through adds an address to its trace, and those differ between C++ and Rust.
void expectSameException(const kj::Exception& actual, const kj::Exception& expected) {
  KJ_EXPECT(actual.getType() == expected.getType(), actual, expected);
  KJ_EXPECT(actual.getDescription() == expected.getDescription(), actual, expected);
  KJ_EXPECT(kj::StringPtr(actual.getFile()) == kj::StringPtr(expected.getFile()), actual, expected);
  KJ_EXPECT(actual.getLine() == expected.getLine(), actual, expected);
  KJ_EXPECT(describeDetails(actual) == describeDetails(expected), describeDetails(actual),
      describeDetails(expected));
  if (expected.getStackTrace().size() > 0) {
    KJ_EXPECT(
        traceOrigin(actual) == traceOrigin(expected), traceOrigin(actual), traceOrigin(expected));
  }
}

// A wait of C++ IoContext::awaitJs(), recorded as await_js_start() records Rust's.
struct RecordedCppAwaitJs {
  kj::Maybe<jsg::Promise<double>::Resolver> resolver;
  kj::String outcome = kj::str("pending");
  kj::Maybe<kj::Exception> error;
  // Declared after what its continuations record into, so that it is destroyed first.
  kj::Maybe<kj::Promise<void>> wait;
  // How many times the conversion ran, as awaited_js_map_runs() counts for Rust's.
  static inline uint mapRuns = 0;

  // The wait, which nothing waits for until waitHeld() is called; see startHeld().
  kj::Maybe<kj::Promise<double>> held;

  void start(const TestFixture::Environment& env) {
    startHeld(env);
    waitHeld();
  }

  // Starts the wait without waiting for it, as await_js_start(Held) does.
  void startHeld(const TestFixture::Environment& env) {
    auto paf = env.js.newPromiseAndResolver<double>();
    resolver = kj::mv(paf.resolver);
    held = env.context.awaitJs(env.js, kj::mv(paf.promise), [](jsg::Lock&, double value) {
      ++mapRuns;
      return value;
    });
  }

  // Waits for the wait startHeld() started, recording its outcome.
  void waitHeld() {
    auto promise = KJ_ASSERT_NONNULL(kj::mv(held), "no held wait");
    held = kj::none;
    // The continuations record into members of this object, which owns them through `wait`.
    // NOLINTBEGIN(workerd-unsafe-continuation-capture)
    wait = kj::mv(promise)
               .then([&outcome = outcome](double value) {
      outcome = kj::str("fulfilled: ", value);
    }, [&outcome = outcome, &error = error](kj::Exception&& e) {
      outcome = kj::str("rejected: ", e.getDescription());
      error = kj::mv(e);
    }).eagerlyEvaluate(nullptr);
    // NOLINTEND(workerd-unsafe-continuation-capture)
  }

  // Cancels the wait, recorded as Rust's cancelled wait is.
  void cancel() {
    wait = kj::none;
    outcome = kj::str("cancelled");
  }

  // Fulfills the promise with 42, or rejects it with a TypeError, as settle_awaited_js() does.
  void settle(jsg::Lock& js, bool fulfill) {
    auto taken = KJ_ASSERT_NONNULL(kj::mv(resolver), "the resolver was not kept");
    resolver = kj::none;
    if (fulfill) {
      taken.resolve(js, 42.0);
    } else {
      taken.reject(js, js.typeError("boom"));
    }
  }
};

// Runs `settle` outside any request, then has `context`, which was aborted and no longer runs,
// run the reactions it queued with `context` current, as V8 runs them in the next microtask
// checkpoint of the isolate: here, in the one `context` runs when it logs an uncaught exception
// with the isolate lock, as it does when the isolate has an inspector.
template <typename Func>
void settleOnceAborted(TestFixture& fixture, IoContext& context, Func&& settle) {
  fixture.enterWorkerLock([&](Worker::Lock& lock) {
    JSG_WITHIN_CONTEXT_SCOPE(lock, lock.getContext(), [&](jsg::Lock& js) { settle(js); });
  });
  KJ_EXPECT_LOG(ERROR, "draining the microtask queue");
  context.logUncaughtExceptionAsync(UncaughtExceptionSource::INTERNAL,
      KJ_EXCEPTION(FAILED, "draining the microtask queue"), kj::none);
}

// When the request a wait runs in is aborted, with IoContext::abort(), relative to the wait.
enum class AbortedWait {
  // While the wait is pending. Its promise never settles.
  PENDING,
  // While the wait is pending. Once the abort has reached the wait, its promise is fulfilled.
  THEN_FULFILLED,
  // As THEN_FULFILLED, but the promise is rejected.
  THEN_REJECTED,
  // While the wait is pending, in the turn that then fulfills its promise.
  FULFILLED_IN_SAME_TURN,
  // As FULFILLED_IN_SAME_TURN, but the promise is rejected.
  REJECTED_IN_SAME_TURN,
  // While the wait is pending, in the turn in which GC then collects its unsettled promise.
  COLLECTED_IN_SAME_TURN,
  // Before the wait starts, in the turn it starts in. Its promise never settles.
  BEFORE_START,
  // Before the wait starts, in the turn it starts in, which then fulfills its promise.
  BEFORE_START_THEN_FULFILLED_IN_SAME_TURN,
  // Once its promise has been fulfilled and the wait has ended.
  AFTER_FULFILLED,
  // Once the wait has been cancelled. Then its promise is fulfilled.
  AFTER_CANCELLED,
  // As THEN_FULFILLED, but nothing waits for the wait until its promise has been fulfilled.
  THEN_FULFILLED_WAITED_LATE,
  // As BEFORE_START, but the promise is fulfilled in a later turn, and nothing waits for the
  // wait until then.
  BEFORE_START_THEN_FULFILLED_WAITED_LATE,
};

kj::StringPtr nameOf(AbortedWait scenario) {
  switch (scenario) {
    case AbortedWait::PENDING:
      return "PENDING"_kj;
    case AbortedWait::THEN_FULFILLED:
      return "THEN_FULFILLED"_kj;
    case AbortedWait::THEN_REJECTED:
      return "THEN_REJECTED"_kj;
    case AbortedWait::FULFILLED_IN_SAME_TURN:
      return "FULFILLED_IN_SAME_TURN"_kj;
    case AbortedWait::REJECTED_IN_SAME_TURN:
      return "REJECTED_IN_SAME_TURN"_kj;
    case AbortedWait::COLLECTED_IN_SAME_TURN:
      return "COLLECTED_IN_SAME_TURN"_kj;
    case AbortedWait::BEFORE_START:
      return "BEFORE_START"_kj;
    case AbortedWait::BEFORE_START_THEN_FULFILLED_IN_SAME_TURN:
      return "BEFORE_START_THEN_FULFILLED_IN_SAME_TURN"_kj;
    case AbortedWait::AFTER_FULFILLED:
      return "AFTER_FULFILLED"_kj;
    case AbortedWait::AFTER_CANCELLED:
      return "AFTER_CANCELLED"_kj;
    case AbortedWait::THEN_FULFILLED_WAITED_LATE:
      return "THEN_FULFILLED_WAITED_LATE"_kj;
    case AbortedWait::BEFORE_START_THEN_FULFILLED_WAITED_LATE:
      return "BEFORE_START_THEN_FULFILLED_WAITED_LATE"_kj;
  }
  KJ_UNREACHABLE;
}

// What a wait whose request is aborted lets the test observe.
struct AbortedWaitOutcome {
  // As jsOutcome() describes it, once the abort and the settling have been handled.
  kj::String outcome;
  kj::Maybe<kj::Exception> error;
  uint mapRuns;
  // The events of its awaitJs resource, as traceAwaitJs() records them.
  kj::String events;
  // The uncaught exceptions logged from awaiting the promise, "Uncaught (in promise)".
  kj::String inPromise;

  // All but `error`, whose location differs by implementation unless it is the abort's.
  kj::String toString() const {
    return kj::str("outcome: ", outcome, "\nmap runs: ", mapRuns, "\nevents: ", events,
        "\nuncaught (in promise): ", inPromise);
  }
};

// Starts a wait in a traced request, whose isolate has an inspector, through C++ awaitJs() or
// Rust's await_js(), aborts the request as `scenario` says, and returns what was observed.
AbortedWaitOutcome abortWait(AbortedWait scenario, Implementation implementation) {
  bool rust = implementation == Implementation::RUST;
  kj::Vector<kj::String> events;
  UncaughtExceptionLog log;
  AbortedWaitOutcome result;
  {
    capnp::MallocMessageBuilder flagsMessage;
    auto params = inspectorParams(flagsMessage);
    params.isolateObserver = kj::atomicRefcounted<TraceObserver<AwaitJsTraceListener>>(events);
    TestFixture fixture(kj::mv(params));
    auto context = fixture.newIoContext();
    auto request = fixture.newIncomingRequest(*context);
    // Once the wait ends, the request has nothing else to wait for, and would be aborted as hung.
    auto pendingEvent = context->registerPendingEvent();
    RecordedCppAwaitJs cpp;
    RecordedCppAwaitJs::mapRuns = 0;

    bool late = scenario == AbortedWait::THEN_FULFILLED_WAITED_LATE ||
        scenario == AbortedWait::BEFORE_START_THEN_FULFILLED_WAITED_LATE;
    auto start = [&](const TestFixture::Environment& env) {
      if (!rust) {
        if (late) {
          cpp.startHeld(env);
        } else {
          cpp.start(env);
        }
      } else if (late) {
        await_js_start(isolateOf(env), AwaitJsStart::Held);
      } else if (scenario == AbortedWait::AFTER_CANCELLED) {
        await_js_start(isolateOf(env), AwaitJsStart::Cancellable);
      } else if (scenario == AbortedWait::COLLECTED_IN_SAME_TURN) {
        await_js_start(isolateOf(env), AwaitJsStart::DropResolver);
      } else {
        await_js_start(isolateOf(env), AwaitJsStart::KeepResolver);
      }
    };
    auto settle = [&](jsg::Lock& js, bool fulfill) {
      if (rust) {
        settle_awaited_js(reinterpret_cast<uintptr_t>(js.v8Isolate), fulfill);
      } else {
        cpp.settle(js, fulfill);
      }
    };
    auto abort = [&]() { context->abort(abortException()); };

    switch (scenario) {
      case AbortedWait::PENDING:
      case AbortedWait::THEN_FULFILLED:
      case AbortedWait::THEN_REJECTED:
        fixture.enterContext(*request, start);
        fixture.pollEventLoop();
        abort();
        fixture.pollEventLoop();
        if (scenario != AbortedWait::PENDING) {
          settleOnceAborted(fixture, *context,
              [&](jsg::Lock& js) { settle(js, scenario == AbortedWait::THEN_FULFILLED); });
          fixture.pollEventLoop();
        }
        break;
      case AbortedWait::FULFILLED_IN_SAME_TURN:
      case AbortedWait::REJECTED_IN_SAME_TURN:
        fixture.enterContext(*request, start);
        fixture.pollEventLoop();
        fixture.enterContext(*request, [&](const TestFixture::Environment& env) {
          abort();
          settle(env.js, scenario == AbortedWait::FULFILLED_IN_SAME_TURN);
        });
        fixture.pollEventLoop();
        break;
      case AbortedWait::COLLECTED_IN_SAME_TURN:
        fixture.enterContext(*request, [&](const TestFixture::Environment& env) {
          start(env);
          // Both promises are unreachable once their resolvers are dropped.
          cpp.resolver = kj::none;
        });
        fixture.pollEventLoop();
        fixture.enterContext(*request, [&](const TestFixture::Environment& env) {
          abort();
          collectGarbageIgnoringStack(env.isolate);
          // GC collected the reactions, and with them the sender, which holds the watcher and
          // destroys the unsettled resource as it is dropped.
          if (rust) {
            KJ_EXPECT(events.size() > 0 && events.back() == "destroy awaitJs#1",
                kj::strArray(events, "; "));
          }
        });
        fixture.pollEventLoop();
        break;
      case AbortedWait::BEFORE_START:
      case AbortedWait::BEFORE_START_THEN_FULFILLED_IN_SAME_TURN:
        fixture.enterContext(*request, [&](const TestFixture::Environment& env) {
          abort();
          start(env);
          if (scenario == AbortedWait::BEFORE_START_THEN_FULFILLED_IN_SAME_TURN) {
            settle(env.js, true);
          }
        });
        fixture.pollEventLoop();
        break;
      case AbortedWait::AFTER_FULFILLED:
        fixture.enterContext(*request, start);
        fixture.enterContext(
            *request, [&](const TestFixture::Environment& env) { settle(env.js, true); });
        fixture.pollEventLoop();
        abort();
        fixture.pollEventLoop();
        break;
      case AbortedWait::AFTER_CANCELLED:
        fixture.enterContext(*request, start);
        fixture.pollEventLoop();
        if (rust) {
          KJ_EXPECT(cancel_awaited_js());
        } else {
          cpp.cancel();
        }
        fixture.pollEventLoop();
        abort();
        fixture.pollEventLoop();
        settleOnceAborted(fixture, *context, [&](jsg::Lock& js) { settle(js, true); });
        fixture.pollEventLoop();
        break;
      case AbortedWait::THEN_FULFILLED_WAITED_LATE:
      case AbortedWait::BEFORE_START_THEN_FULFILLED_WAITED_LATE:
        if (scenario == AbortedWait::THEN_FULFILLED_WAITED_LATE) {
          fixture.enterContext(*request, start);
          fixture.pollEventLoop();
          abort();
        } else {
          fixture.enterContext(*request, [&](const TestFixture::Environment& env) {
            abort();
            start(env);
          });
        }
        fixture.pollEventLoop();
        settleOnceAborted(fixture, *context, [&](jsg::Lock& js) { settle(js, true); });
        fixture.pollEventLoop();
        // Only now is the wait waited for.
        if (rust) {
          KJ_EXPECT(poll_held_awaited_js());
        } else {
          cpp.waitHeld();
          fixture.pollEventLoop();
        }
        break;
    }

    if (rust) {
      result.outcome = jsOutcome();
      result.mapRuns = awaited_js_map_runs();
      if (result.outcome.startsWith("rejected: ")) result.error = awaitedJsError();
    } else {
      result.outcome = kj::str(cpp.outcome);
      result.mapRuns = RecordedCppAwaitJs::mapRuns;
      result.error = kj::mv(cpp.error);
    }
    cpp.wait = kj::none;
    forget_awaited_js_resolver();
    pendingEvent = nullptr;
    fixture.drainAndDestroy(kj::mv(request));
  }
  result.events = kj::strArray(events, "\n");
  kj::Vector<kj::StringPtr> inPromise;
  for (auto& message: log.messages) {
    if (message.contains(IN_PROMISE)) inPromise.add(message);
  }
  result.inPromise = kj::str(inPromise.size());
  return result;
}

// Runs `scenario` through C++ awaitJs() and Rust's await_js(), checks that they are observed
// alike, and returns what was observed of Rust's.
AbortedWaitOutcome abortWaitOnBoth(AbortedWait scenario) {
  auto cpp = abortWait(scenario, Implementation::CPP);
  auto rust = abortWait(scenario, Implementation::RUST);
  KJ_EXPECT(cpp.toString() == rust.toString(), nameOf(scenario), cpp.toString(), rust.toString());
  KJ_IF_SOME(cppError, cpp.error) {
    KJ_IF_SOME(rustError, rust.error) {
      if (cppError.getDetail(ABORT_DETAIL_ID) != kj::none) {
        expectSameException(rustError, cppError);
      }
    } else {
      KJ_FAIL_EXPECT("only C++ failed", nameOf(scenario), cppError);
    }
  }
  return rust;
}

constexpr kj::StringPtr ABORTED_OUTCOME = "rejected: jsg.Error: aborted by the test"_kj;

// The events of the awaitJs resource of a wait whose promise settles as `last` says, or that is
// destroyed unsettled with its request.
kj::String expectedAbortedWaitEvents(kj::StringPtr last) {
  return kj::str("init awaitJs#1 trigger=request exec=request\n", last);
}

KJ_TEST("await_js() fails with the exception its request is aborted with, as C++ awaitJs() does") {
  auto outcome = abortWaitOnBoth(AbortedWait::PENDING);
  KJ_EXPECT(outcome.outcome == ABORTED_OUTCOME, outcome.outcome);
  expectSameException(KJ_ASSERT_NONNULL(outcome.error), abortException());
  KJ_EXPECT(outcome.mapRuns == 0);
  // The promise never settles, so the resource is destroyed with the request.
  KJ_EXPECT(outcome.events == expectedAbortedWaitEvents("destroy awaitJs#1"), outcome.events);
}

KJ_TEST("once the abort has failed an await_js(), its promise's fulfillment runs no conversion and "
        "settles the trace OK, as in C++") {
  auto outcome = abortWaitOnBoth(AbortedWait::THEN_FULFILLED);
  KJ_EXPECT(outcome.outcome == ABORTED_OUTCOME, outcome.outcome);
  KJ_EXPECT(outcome.mapRuns == 0);
  KJ_EXPECT(outcome.events == expectedAbortedWaitEvents("settle awaitJs#1 OK"), outcome.events);
  KJ_EXPECT(outcome.inPromise == "0", outcome.inPromise);
}

KJ_TEST("once the abort has failed an await_js(), its promise's rejection is still logged and "
        "settles the trace ERROR, as in C++") {
  auto outcome = abortWaitOnBoth(AbortedWait::THEN_REJECTED);
  KJ_EXPECT(outcome.outcome == ABORTED_OUTCOME, outcome.outcome);
  KJ_EXPECT(outcome.events == expectedAbortedWaitEvents("settle awaitJs#1 ERROR"), outcome.events);
  KJ_EXPECT(outcome.inPromise == "1", outcome.inPromise);
}

KJ_TEST("a promise that settles in the turn its request is aborted in loses to the abort, as in "
        "C++") {
  auto fulfilled = abortWaitOnBoth(AbortedWait::FULFILLED_IN_SAME_TURN);
  KJ_EXPECT(fulfilled.outcome == ABORTED_OUTCOME, fulfilled.outcome);
  auto rejected = abortWaitOnBoth(AbortedWait::REJECTED_IN_SAME_TURN);
  KJ_EXPECT(rejected.outcome == ABORTED_OUTCOME, rejected.outcome);
  KJ_EXPECT(rejected.inPromise == "1", rejected.inPromise);
}

KJ_TEST("a promise that GC collects in the turn its request is aborted in loses to the abort, as "
        "in C++") {
  auto outcome = abortWaitOnBoth(AbortedWait::COLLECTED_IN_SAME_TURN);
  KJ_EXPECT(outcome.outcome == ABORTED_OUTCOME, outcome.outcome);
  expectSameException(KJ_ASSERT_NONNULL(outcome.error), abortException());
  KJ_EXPECT(outcome.events == expectedAbortedWaitEvents("destroy awaitJs#1"), outcome.events);
}

KJ_TEST("await_js() in a request that was already aborted fails with the abort in a later turn, as "
        "in C++") {
  auto pending = abortWaitOnBoth(AbortedWait::BEFORE_START);
  KJ_EXPECT(pending.outcome == ABORTED_OUTCOME, pending.outcome);
  expectSameException(KJ_ASSERT_NONNULL(pending.error), abortException());

  // A promise that settles in the same turn settles the wait first.
  auto fulfilled = abortWaitOnBoth(AbortedWait::BEFORE_START_THEN_FULFILLED_IN_SAME_TURN);
  KJ_EXPECT(fulfilled.outcome == "fulfilled: 42", fulfilled.outcome);
  KJ_EXPECT(fulfilled.mapRuns == 1);
}

KJ_TEST("when the abort fails an await_js() doesn't depend on when it is waited for, as in C++") {
  // C++ joins the wait with onAbort() as the wait starts, and the first to fire wins, so an abort
  // wins over a promise fulfilled after it even if nothing waited for the wait until then.
  for (auto scenario: {AbortedWait::THEN_FULFILLED_WAITED_LATE,
         AbortedWait::BEFORE_START_THEN_FULFILLED_WAITED_LATE}) {
    auto outcome = abortWaitOnBoth(scenario);
    KJ_EXPECT(outcome.outcome == ABORTED_OUTCOME, nameOf(scenario), outcome.outcome);
    KJ_EXPECT(outcome.mapRuns == 0, nameOf(scenario));
    KJ_EXPECT(outcome.events == expectedAbortedWaitEvents("settle awaitJs#1 OK"), nameOf(scenario),
        outcome.events);
    expectSameException(KJ_ASSERT_NONNULL(outcome.error), abortException());
  }
}

KJ_TEST("an abort after await_js() has ended or been cancelled changes nothing, as in C++") {
  auto fulfilled = abortWaitOnBoth(AbortedWait::AFTER_FULFILLED);
  KJ_EXPECT(fulfilled.outcome == "fulfilled: 42", fulfilled.outcome);
  KJ_EXPECT(fulfilled.mapRuns == 1);
  KJ_EXPECT(fulfilled.events == expectedAbortedWaitEvents("settle awaitJs#1 OK"), fulfilled.events);

  auto cancelled = abortWaitOnBoth(AbortedWait::AFTER_CANCELLED);
  KJ_EXPECT(cancelled.outcome == "cancelled", cancelled.outcome);
  KJ_EXPECT(cancelled.mapRuns == 0);
  KJ_EXPECT(cancelled.events == expectedAbortedWaitEvents("settle awaitJs#1 OK"), cancelled.events);
}

KJ_TEST("await_js() fails with the reason Rust's ctx.abort(reason) aborts with, as C++ awaitJs() "
        "does") {
  TestFixture fixture;
  auto request = fixture.newIncomingRequest();
  RecordedCppAwaitJs cpp;
  fixture.enterContext(*request, [&](const TestFixture::Environment& env) {
    cpp.start(env);
    await_js_start(isolateOf(env), AwaitJsStart::KeepResolver);
  });
  fixture.pollEventLoop();
  kj::Maybe<kj::Exception> abortReason;
  fixture.enterContext(*request, [&](const TestFixture::Environment& env) {
    auto reason = runScript(env, R"(new RangeError("custom reason"))");
    abort_request(isolateOf(env), ::workerd::rust::jsg::to_ffi(kj::mv(reason)));
    env.isolate->CancelTerminateExecution();
    abortReason = env.context.getAbortReason();
  });
  fixture.pollEventLoop();

  auto& reason = KJ_ASSERT_NONNULL(abortReason, "the request was not aborted");
  KJ_EXPECT(reason.getDescription() == "jsg.RangeError: custom reason", reason);
  // The reason is tunneled as a JavaScript exception is.
  KJ_EXPECT(reason.getDetail(jsg::TUNNELED_EXCEPTION_DETAIL_ID) != kj::none, reason);
  KJ_EXPECT(jsOutcome() == "rejected: jsg.RangeError: custom reason", jsOutcome());
  expectSameException(awaitedJsError(), reason);
  expectSameException(KJ_ASSERT_NONNULL(cpp.error, "C++ awaitJs() has not failed"), reason);
  KJ_EXPECT(awaited_js_map_runs() == 0);
  cpp.wait = kj::none;
  forget_awaited_js_resolver();
  fixture.drainAndDestroy(kj::mv(request));
}

KJ_TEST("a settled await_js() releases its abort watcher in the reaction, and the abort then "
        "changes nothing") {
  kj::Vector<kj::String> released;
  TestFixture fixture({
    .isolateObserver = kj::atomicRefcounted<TraceObserver<AwaitJsReleaseListener>>(released),
  });
  auto request = fixture.newIncomingRequest();
  fixture.enterContext(*request, [&](const TestFixture::Environment& env) {
    await_js_start(isolateOf(env), AwaitJsStart::KeepResolver);
  });
  KJ_EXPECT(released.size() == 0, kj::strArray(released, "; "));
  fixture.enterContext(*request,
      [&](const TestFixture::Environment& env) { settle_awaited_js(isolateOf(env), true); });
  // The reaction ran at the end of that turn, with the request current.
  KJ_EXPECT(released.size() == 1, kj::strArray(released, "; "));
  fixture.pollEventLoop();
  KJ_EXPECT(jsOutcome() == "fulfilled: 42", jsOutcome());

  request->getContext().abort(abortException());
  fixture.pollEventLoop();
  KJ_EXPECT(jsOutcome() == "fulfilled: 42", jsOutcome());
  fixture.drainAndDestroy(kj::mv(request));
  KJ_EXPECT(released.size() == 1, kj::strArray(released, "; "));
}

KJ_TEST("a cancelled await_js() keeps its abort watcher until its sender is dropped, and the "
        "abort then settles nothing") {
  kj::Vector<kj::String> released;
  TestFixture fixture({
    .isolateObserver = kj::atomicRefcounted<TraceObserver<AwaitJsReleaseListener>>(released),
  });
  auto context = fixture.newIoContext();
  auto request = fixture.newIncomingRequest(*context);
  // As in "a cancelled await_js() does not run its conversion".
  auto pendingEvent = context->registerPendingEvent();
  fixture.enterContext(*request, [&](const TestFixture::Environment& env) {
    await_js_start(isolateOf(env), AwaitJsStart::Cancellable);
  });
  KJ_EXPECT(cancel_awaited_js());
  fixture.pollEventLoop();
  KJ_EXPECT(jsOutcome() == "cancelled", jsOutcome());
  // The request still owns the sender, which holds the watcher.
  KJ_EXPECT(released.size() == 0, kj::strArray(released, "; "));

  // The abort settles nothing, and the promise still runs no conversion.
  context->abort(abortException());
  fixture.pollEventLoop();
  KJ_EXPECT(jsOutcome() == "cancelled", jsOutcome());
  KJ_EXPECT(awaited_js_map_runs() == 0);

  // Destroying the IoContext drops the sender, and the watcher with it.
  forget_awaited_js_resolver();
  fixture.drainAndDestroy(kj::mv(request));
  pendingEvent = nullptr;
  context = nullptr;
  KJ_EXPECT(released.size() == 1, kj::strArray(released, "; "));
}

KJ_TEST("an await_js() whose promise GC collects releases its abort watcher with its sender") {
  kj::Vector<kj::String> released;
  TestFixture fixture({
    .isolateObserver = kj::atomicRefcounted<TraceObserver<AwaitJsReleaseListener>>(released),
  });
  auto owner = fixture.newIncomingRequest();
  fixture.enterContext(*owner, [&](const TestFixture::Environment& env) {
    await_js_start(isolateOf(env), AwaitJsStart::DropResolver);
  });
  KJ_EXPECT(released.size() == 0, kj::strArray(released, "; "));
  collectGarbage(fixture, *owner);
  // The sender was dropped in the collection, with the request current.
  KJ_EXPECT(released.size() == 1, kj::strArray(released, "; "));
  fixture.pollEventLoop();
  KJ_EXPECT(jsOutcome() == NEVER_SETTLED_OUTCOME, jsOutcome());
  fixture.drainAndDestroy(kj::mv(owner));
}

KJ_TEST("an await_js() whose promise GC collects in another request releases its abort watcher "
        "when its request next runs") {
  kj::Vector<kj::String> released;
  TestFixture fixture({
    .isolateObserver = kj::atomicRefcounted<TraceObserver<AwaitJsReleaseListener>>(released),
  });
  auto owner = fixture.newIncomingRequest();
  auto other = fixture.newIncomingRequest();
  fixture.enterContext(*owner, [&](const TestFixture::Environment& env) {
    await_js_start(isolateOf(env), AwaitJsStart::DropResolver);
  });
  // The sender is queued for its own request to drop, with the watcher.
  collectGarbage(fixture, *other);
  KJ_EXPECT(released.size() == 0, kj::strArray(released, "; "));
  KJ_EXPECT(jsOutcome() == "pending");
  fixture.enterContext(*owner, [&](const TestFixture::Environment&) {});
  KJ_EXPECT(released.size() == 1, kj::strArray(released, "; "));
  fixture.pollEventLoop();
  KJ_EXPECT(jsOutcome() == NEVER_SETTLED_OUTCOME, jsOutcome());
  fixture.drainAndDestroy(kj::mv(other));
  fixture.drainAndDestroy(kj::mv(owner));
}

constexpr kj::StringPtr PROBE_SPECIFIER = "test:io-context-probe"_kj;
constexpr kj::StringPtr FAILING_SPECIFIER = "test:io-context-failing"_kj;
constexpr kj::StringPtr TERMINATING_SPECIFIER = "test:io-context-terminating"_kj;

// Has `registerModules` add Rust modules to a legacy registry, then calls `body` with the
// registry inside a request.
void withLegacyRustRegistry(auto&& registerModules, auto&& body) {
  // The type wrapper is used only to register C++ resources, which these tests don't.
  struct UnusedTypeWrapper {};
  jsg::CompilationObserver observer;
  jsg::ModuleRegistryImpl<UnusedTypeWrapper> registry(observer);
  ::workerd::rust::jsg::RustModuleRegistry<decltype(registry), SuppressIoContextScope> adapter(
      registry);
  registerModules(adapter);

  TestFixture fixture;
  fixture.runInIoContext([&](const TestFixture::Environment& env) { body(env, registry); });
}

// Has `registerModules` add Rust modules to the new registry, then calls `body` inside a request
// of a worker that uses it.
void withNewRustRegistry(auto&& registerModules, auto&& body) {
  constexpr auto mainModule = "export default {};"_kjc;
  const auto base = "file:///"_url;
  jsg::modules::ModuleRegistry::Builder registryBuilder(base);
  jsg::modules::ModuleBundle::BundleBuilder bundleBuilder(base);
  bundleBuilder.addEsmModule("main"_kj, jsg::copyToArc(mainModule));
  jsg::modules::ModuleBundle::BuiltinBuilder builtinBuilder(
      jsg::modules::ModuleBundle::BuiltinBuilder::Type::BUILTIN_ONLY);
  ::workerd::rust::jsg::RustBuiltinModuleAdapter<SuppressIoContextScope> adapter(builtinBuilder);
  registerModules(adapter);
  registryBuilder.add(bundleBuilder.finish()).add(builtinBuilder.finish());

  capnp::MallocMessageBuilder flagsMessage;
  auto flags = flagsMessage.initRoot<CompatibilityFlags>();
  flags.setNewModuleRegistry(true);
  TestFixture fixture({
    .featureFlags = flags.asReader(),
    .mainModuleSource = mainModule,
    .useRealTimers = false,
    .newModuleRegistry = registryBuilder.finish(),
  });
  fixture.runInIoContext([&](const TestFixture::Environment& env) { body(env); });
}

// Whether calling `fn` throws `JsExceptionThrown` with execution terminating. Cancels the
// termination.
bool terminates(const TestFixture::Environment& env, auto&& fn) {
  // NOLINTNEXTLINE(custom-raw-v8-trycatch): the test only checks that the termination stays.
  v8::TryCatch tryCatch(env.isolate);
  KJ_DEFER(env.isolate->CancelTerminateExecution());
  try {
    fn();
    return false;
  } catch (jsg::JsExceptionThrown&) {
    return tryCatch.HasTerminated();
  }
}

// What calling `fn` throws, as a string.
kj::String thrownBy(jsg::Lock& js, auto&& fn) {
  return js.tryCatch([&]() -> kj::String {
    fn();
    return kj::str("no exception");
  }, [&](jsg::Value value) { return kj::str(jsg::JsValue(value.getHandle(js))); });
}

KJ_TEST("the legacy registry creates a Rust module's exports outside the request resolving it") {
  withLegacyRustRegistry(register_probe_module, [](const auto& env, auto& registry) {
    KJ_EXPECT(registry.resolve(env.js, kj::Path::parse(PROBE_SPECIFIER), kj::none,
                  jsg::ModuleRegistry::ResolveOption::INTERNAL_ONLY) != kj::none);
    KJ_EXPECT(IoContext::hasCurrent());
  });
  KJ_EXPECT(take_probe_observation() == ProbeObservation::NoRequest);
}

KJ_TEST("the new registry creates a Rust module's exports outside the request resolving it") {
  withNewRustRegistry(register_probe_module, [](const auto& env) {
    KJ_EXPECT(env.js.resolveInternalModule(PROBE_SPECIFIER) != kj::none);
    KJ_EXPECT(IoContext::hasCurrent());
  });
  KJ_EXPECT(take_probe_observation() == ProbeObservation::NoRequest);
}

// What the C++ shim of a Rust API does with a reentry callback to hand it to code that takes a
// kj::Function, as WorkerLoader::get() hands one to IoChannelFactory::loadIsolate(): the function
// calls the callback through the Rust type that holds it, and converts its output. As for the
// callback of IoContext::makeReentryCallbackWeak(), the function must outlive each promise it
// returns, and be called and destroyed on the IoContext's thread.
kj::Function<kj::Promise<kj::String>()> wrapReentryCallback(
    ::rust::Box<HeldReentryCallback> callback) {
  return [callback = kj::mv(callback)]() {
    return call_reentry_callback(*callback).then(
        [](::rust::String value) { return kj::str(kj::arrayPtr(value.data(), value.size())); });
  };
}

// A reentry callback made in `request` by make_reentry_callback(), with the function that the
// script `function` evaluates to, wrapped as wrapReentryCallback() wraps it.
kj::Function<kj::Promise<kj::String>()> makeReentryCallback(TestFixture& fixture,
    IoContext::IncomingRequest& request,
    ReentryBehavior behavior,
    kj::StringPtr function = "(function () {})"_kj) {
  kj::Maybe<::rust::Box<HeldReentryCallback>> callback;
  fixture.enterContext(request, [&](const TestFixture::Environment& env) {
    auto handle = runScript(env, function).As<v8::Function>();
    callback = make_reentry_callback(
        isolateOf(env), behavior, ::workerd::rust::jsg::to_ffi(kj::mv(handle)));
  });
  return wrapReentryCallback(KJ_ASSERT_NONNULL(kj::mv(callback)));
}

// How a call of a reentry callback settles: "fulfilled: <value>" or "rejected: <description>".
kj::String callOutcome(TestFixture& fixture, kj::Function<kj::Promise<kj::String>()>& callback) {
  return callback()
      .then([](kj::String value) { return kj::str("fulfilled: ", value); }, [](kj::Exception&& e) {
    return kj::str("rejected: ", e.getDescription());
  }).wait(fixture.getWaitScope());
}

KJ_TEST("a reentry callback runs its function from KJ, in the IoContext that created it") {
  TestFixture fixture;
  auto context = fixture.newIoContext();
  auto request = fixture.newIncomingRequest(*context);
  auto callback = makeReentryCallback(fixture, *request, ReentryBehavior::CallJs,
      "(function () { return Promise.resolve('the code'); })");
  // The call that created it has returned, and the function has not run.
  KJ_EXPECT(reentry_function_runs() == 0);

  awaitContextId = kj::none;
  KJ_EXPECT(callOutcome(fixture, callback) == "fulfilled: the code");
  KJ_EXPECT(reentry_function_runs() == 1);
  // The function, and the await_js() conversion after it, ran in the IoContext that created it.
  KJ_EXPECT(KJ_ASSERT_NONNULL(awaitContextId) == idOf(*context));

  // It can be called again.
  awaitContextId = kj::none;
  KJ_EXPECT(callOutcome(fixture, callback) == "fulfilled: the code");
  KJ_EXPECT(reentry_function_runs() == 2);
  KJ_EXPECT(KJ_ASSERT_NONNULL(awaitContextId) == idOf(*context));
  KJ_EXPECT(!reentry_function_dropped());

  { auto dropped = kj::mv(callback); }
  KJ_EXPECT(reentry_function_dropped());
  fixture.drainAndDestroy(kj::mv(request));
}

KJ_TEST("a reentry callback can be dropped while a call is in flight, which still completes") {
  TestFixture fixture;
  auto context = fixture.newIoContext();
  auto request = fixture.newIncomingRequest(*context);
  kj::Maybe<::rust::Box<HeldReentryCallback>> callback;
  fixture.enterContext(*request, [&](const TestFixture::Environment& env) {
    auto handle =
        runScript(env, "(function () { return Promise.resolve('the code'); })").As<v8::Function>();
    callback = make_reentry_callback(
        isolateOf(env), ReentryBehavior::CallJs, ::workerd::rust::jsg::to_ffi(kj::mv(handle)));
  });

  auto outcome = call_and_drop_reentry_callback(KJ_ASSERT_NONNULL(kj::mv(callback)))
                     .then([](::rust::String value) {
    return kj::str("fulfilled: ", kj::arrayPtr(value.data(), value.size()));
  }, [](kj::Exception&& e) {
    return kj::str("rejected: ", e.getDescription());
  }).wait(fixture.getWaitScope());
  KJ_EXPECT(outcome == "fulfilled: the code", outcome);
  KJ_EXPECT(reentry_function_runs() == 1);
  // The call kept the function alive past the callback, and dropped it once it finished.
  KJ_EXPECT(!reentry_function_dropped_with_callback());
  KJ_EXPECT(reentry_function_dropped());
  fixture.drainAndDestroy(kj::mv(request));
}

KJ_TEST("a reentry callback holds its IoContext weakly, and fails once the IoContext is gone") {
  TestFixture fixture;
  // The request is the only owner of its IoContext.
  auto request = fixture.newIncomingRequest();
  auto callback = makeReentryCallback(fixture, *request, ReentryBehavior::Ready);

  // The callback does not keep the IoContext alive: it is destroyed with the request, and the
  // function with it, though the callback is still held.
  fixture.drainAndDestroy(kj::mv(request));
  KJ_EXPECT(reentry_function_dropped());

  // As the callback of C++ makeReentryCallbackWeak() fails, with the description of its
  // JSG_REQUIRE_NONNULL().
  auto outcome = callOutcome(fixture, callback);
  KJ_EXPECT(outcome.startsWith("rejected: "), outcome);
  KJ_EXPECT(
      outcome.endsWith("; jsg.Error: The execution context which hosts this callback is no longer "
                       "running."),
      outcome);
  KJ_EXPECT(reentry_function_runs() == 0);
}

KJ_TEST("in a Durable Object, a reentry callback does not keep its request open, and fails once "
        "the object hibernates") {
  TestFixture fixture({
    .actorId = Worker::Actor::Id(kj::str("reentry-callback-actor")),
    .useRealTimers = false,
  });
  auto context = fixture.newIoContext();
  auto first = fixture.newIncomingRequest(*context);
  auto tasks = context->taskCount();
  auto callback = makeReentryCallback(fixture, *first, ReentryBehavior::Ready);

  // In an actor, every task is a waitUntil() task, which an actor's request drains until it is
  // done. The callback adds none, so the request drains while the callback is held, where the
  // task of a makeReentryCallback() callback would keep it open. Asserted, so that a task fails
  // the test here rather than hanging the drain.
  KJ_ASSERT(context->taskCount() == tasks);
  fixture.drainAndDestroy(kj::mv(first));

  // The IoContext lives on, and runs the function for a later request.
  auto second = fixture.newIncomingRequest(*context);
  KJ_EXPECT(callOutcome(fixture, callback) == "fulfilled: ready");
  KJ_EXPECT(reentry_function_runs() == 1);

  second->cancelPendingWorkForHibernation();
  auto outcome = callOutcome(fixture, callback);
  KJ_EXPECT(outcome.startsWith("rejected: "), outcome);
  KJ_EXPECT(outcome.endsWith("; jsg.Error: The Durable Object is hibernating."), outcome);
  KJ_EXPECT(reentry_function_runs() == 1);
  fixture.drainAndDestroy(kj::mv(second));
}

KJ_TEST("a reentry callback fails with what its function throws or returns") {
  TestFixture fixture;
  auto context = fixture.newIoContext();
  auto request = fixture.newIncomingRequest(*context);

  UncaughtExceptionLog log;

  // What JavaScript throws is logged as uncaught, once, as IoContext::run() logs what JavaScript
  // throws in the C++ code it runs.
  auto throws = makeReentryCallback(fixture, *request, ReentryBehavior::CallJs,
      "(function () { const error = new TypeError('boom'); error.stack = 'the stack'; "
      "throw error; })");
  KJ_EXPECT(callOutcome(fixture, throws) == "rejected: jsg.TypeError: boom");
  auto logged = log.take();
  KJ_EXPECT(logged == "uncaught exception; source = Uncaught; stack = the stack", logged);

  // The rejection is logged by await_js(), as uncaught in a promise.
  auto rejects = makeReentryCallback(fixture, *request, ReentryBehavior::CallJs,
      "(function () { return Promise.reject(new RangeError('no code')); })");
  KJ_EXPECT(callOutcome(fixture, rejects) == "rejected: jsg.RangeError: no code");
  logged = log.take();
  KJ_EXPECT(logged.startsWith(kj::str(IN_PROMISE, "stack = RangeError: no code")), logged);

  // An error that Rust returns is not logged, as a KJ exception that C++ throws is not.
  auto fails = makeReentryCallback(fixture, *request, ReentryBehavior::Fail);
  KJ_EXPECT(callOutcome(fixture, fails) == "rejected: jsg.RangeError: the function failed");
  logged = log.take();
  KJ_EXPECT(logged == "", logged);

  // The request goes on.
  KJ_EXPECT(evaluate(fixture, "6 * 7") == "42");
  fixture.drainAndDestroy(kj::mv(request));
}

// The function of a reentry callback that queues a microtask, which would record that it ran.
constexpr kj::StringPtr QUEUES_MICROTASK =
    "(function () { Promise.resolve().then(() => { globalThis.microtaskRan = true; }); })"_kj;

KJ_TEST("termination in a reentry callback's function fails the call with the exceeded limit, "
        "and cancels the microtasks it queued") {
  TestFixture fixture;
  auto context = fixture.newIoContext();
  auto request = fixture.newIncomingRequest(*context);
  auto callback =
      makeReentryCallback(fixture, *request, ReentryBehavior::Terminate, QUEUES_MICROTASK);
  // The limit is recorded only once the function's scope of the limit enforcer ends, which
  // IoContext::run() ends before it checks the limits.
  fixture.setLimitsExceededOnLeavingJs(EventOutcome::EXCEEDED_CPU);
  auto outcome = callOutcome(fixture, callback);
  KJ_EXPECT(outcome.endsWith("the test exceeded its limits"), outcome);
  KJ_EXPECT(reentry_function_runs() == 1);

  // The termination ends with the turn that ran the function, whose microtask checkpoint
  // cancelled the microtask: the isolate runs JavaScript again, and the microtask never runs.
  KJ_EXPECT(evaluate(fixture, "typeof globalThis.microtaskRan") == "undefined");
  KJ_EXPECT(evaluate(fixture, "6 * 7") == "42");
  KJ_EXPECT(evaluate(fixture, "typeof globalThis.microtaskRan") == "undefined");
  fixture.drainAndDestroy(kj::mv(request));
}

KJ_TEST("a reentry callback's function that aborts the IoContext fails the call with the abort "
        "reason, and cancels the microtasks it queued") {
  TestFixture fixture;
  auto context = fixture.newIoContext();
  auto request = fixture.newIncomingRequest(*context);
  auto callback = makeReentryCallback(fixture, *request, ReentryBehavior::Abort, QUEUES_MICROTASK);
  auto outcome = callOutcome(fixture, callback);
  KJ_EXPECT(outcome == "rejected: jsg.RangeError: the abort reason", outcome);
  KJ_EXPECT(reentry_function_runs() == 1);

  KJ_EXPECT(evaluate(fixture, "typeof globalThis.microtaskRan") == "undefined");
  fixture.drainAndDestroy(kj::mv(request));
}

KJ_TEST("a panic in a reentry callback's function fails the call, terminates execution and "
        "cancels the microtasks it queued") {
  TestFixture fixture;
  auto context = fixture.newIoContext();
  auto request = fixture.newIncomingRequest(*context);
  auto callback = makeReentryCallback(fixture, *request, ReentryBehavior::Panic, QUEUES_MICROTASK);
  kj::String outcome;
  {
    KJ_EXPECT_LOG(ERROR, "internalMessage = the reentry function panicked");
    outcome = callOutcome(fixture, callback);
  }
  KJ_EXPECT(
      outcome.contains("the function of IoContextRef::make_reentry_callback() panicked"), outcome);

  KJ_EXPECT(evaluate(fixture, "typeof globalThis.microtaskRan") == "undefined");
  KJ_EXPECT(evaluate(fixture, "6 * 7") == "42");
  KJ_EXPECT(evaluate(fixture, "typeof globalThis.microtaskRan") == "undefined");
  fixture.drainAndDestroy(kj::mv(request));
}

// A reentry callback made in `request` by make_arg_reentry_callback(), which holds the request
// open if `open`, and tops up before each call if `topUp`. Its function returns its argument with
// the number of top-ups made by then.
::rust::Box<HeldArgReentryCallback> makeArgReentryCallback(TestFixture& fixture,
    IoContext::IncomingRequest& request,
    HoldsRequestOpen open,
    TopsUp topUp) {
  kj::Maybe<::rust::Box<HeldArgReentryCallback>> callback;
  fixture.enterContext(request, [&](const TestFixture::Environment& env) {
    callback = make_arg_reentry_callback(isolateOf(env), open.toBool(), topUp.toBool());
  });
  return KJ_ASSERT_NONNULL(kj::mv(callback));
}

// How a call of `callback` with `arg` settles: "fulfilled: <value>" or "rejected: <description>".
kj::String callArgOutcome(
    TestFixture& fixture, const HeldArgReentryCallback& callback, kj::StringPtr arg) {
  return call_arg_reentry_callback(callback, ::rust::String(arg.begin(), arg.size()))
      .then([](::rust::String value) {
    return kj::str("fulfilled: ", kj::arrayPtr(value.data(), value.size()));
  }, [](kj::Exception&& e) {
    return kj::str("rejected: ", e.getDescription());
  }).wait(fixture.getWaitScope());
}

KJ_TEST("a reentry callback passes each call's argument to its function, in its IoContext") {
  TestFixture fixture;
  auto context = fixture.newIoContext();
  auto request = fixture.newIncomingRequest(*context);
  auto callback = makeArgReentryCallback(fixture, *request, HoldsRequestOpen::YES, TopsUp::NO);
  KJ_EXPECT(arg_reentry_function_runs() == 0);

  awaitContextId = kj::none;
  KJ_EXPECT(callArgOutcome(fixture, *callback, "first") == "fulfilled: first after 0 top-ups");
  KJ_EXPECT(KJ_ASSERT_NONNULL(awaitContextId) == idOf(*context));
  KJ_EXPECT(callArgOutcome(fixture, *callback, "second") == "fulfilled: second after 0 top-ups");
  KJ_EXPECT(arg_reentry_function_runs() == 2);
  // Each argument was moved into the function, which dropped it.
  KJ_EXPECT(arg_reentry_arg_drops() == 2);

  { auto dropped = kj::mv(callback); }
  fixture.drainAndDestroy(kj::mv(request));
}

KJ_TEST("a reentry callback made with ReentryTopUp::Yes tops up before each call takes the lock") {
  // Other tests' callbacks report the count too, so it is left at 0.
  topUpCount = 0;
  KJ_DEFER(topUpCount = 0);
  TestFixture fixture({.topUpCount = topUpCount});
  auto context = fixture.newIoContext();
  auto request = fixture.newIncomingRequest(*context);

  auto open = makeArgReentryCallback(fixture, *request, HoldsRequestOpen::YES, TopsUp::YES);
  KJ_EXPECT(topUpCount == 0);
  // The function sees the top-up of its own call: it was made before the lock was taken.
  KJ_EXPECT(callArgOutcome(fixture, *open, "a") == "fulfilled: a after 1 top-ups");
  KJ_EXPECT(callArgOutcome(fixture, *open, "b") == "fulfilled: b after 2 top-ups");

  // A weak callback tops up too, if asked to.
  auto weak = makeArgReentryCallback(fixture, *request, HoldsRequestOpen::NO, TopsUp::YES);
  KJ_EXPECT(callArgOutcome(fixture, *weak, "c") == "fulfilled: c after 3 top-ups");

  // Without ReentryTopUp::Yes, neither does.
  auto openNoTopUp = makeArgReentryCallback(fixture, *request, HoldsRequestOpen::YES, TopsUp::NO);
  auto weakNoTopUp = makeArgReentryCallback(fixture, *request, HoldsRequestOpen::NO, TopsUp::NO);
  KJ_EXPECT(callArgOutcome(fixture, *openNoTopUp, "d") == "fulfilled: d after 3 top-ups");
  KJ_EXPECT(callArgOutcome(fixture, *weakNoTopUp, "e") == "fulfilled: e after 3 top-ups");
  KJ_EXPECT(topUpCount == 3);

  { auto dropped = kj::mv(open); }
  { auto dropped = kj::mv(openNoTopUp); }
  fixture.drainAndDestroy(kj::mv(request));
}

KJ_TEST("in a Durable Object, an open reentry callback keeps its request open until it is "
        "dropped") {
  TestFixture fixture({
    .actorId = Worker::Actor::Id(kj::str("open-reentry-callback-actor")),
    .useRealTimers = false,
  });
  auto context = fixture.newIoContext();
  auto request = fixture.newIncomingRequest(*context);
  auto tasks = context->taskCount();
  auto callback = makeArgReentryCallback(fixture, *request, HoldsRequestOpen::YES, TopsUp::NO);
  // As C++ makeReentryCallback() does, the callback adds a task, which in an actor is a waitUntil
  // task, where makeReentryCallbackWeak()'s adds none.
  KJ_EXPECT(context->taskCount() == tasks + 1);

  FailingErrorHandler errorHandler;
  kj::TaskSet drains(errorHandler);
  incoming_request_drain(kj::mv(request), drains);
  // The request does not drain while the callback is held, and the callback still runs.
  fixture.pollEventLoop();
  KJ_EXPECT(!drains.isEmpty());
  KJ_EXPECT(callArgOutcome(fixture, *callback, "held") == "fulfilled: held after 0 top-ups");
  KJ_EXPECT(!drains.isEmpty());

  // Dropping the callback completes its task, and the request drains.
  { auto dropped = kj::mv(callback); }
  drains.onEmpty().wait(fixture.getWaitScope());
}

KJ_TEST("an open reentry callback does not keep its IoContext alive, and fails once it is gone, "
        "dropping the argument") {
  TestFixture fixture;
  // The request is the only owner of its IoContext. Outside an actor, a task does not keep a
  // request from draining, so the request drains while the open callback is held.
  auto request = fixture.newIncomingRequest();
  auto callback = makeArgReentryCallback(fixture, *request, HoldsRequestOpen::YES, TopsUp::NO);
  fixture.drainAndDestroy(kj::mv(request));

  auto outcome = callArgOutcome(fixture, *callback, "late");
  KJ_EXPECT(outcome.startsWith("rejected: "), outcome);
  KJ_EXPECT(
      outcome.endsWith("; jsg.Error: The execution context which hosts this callback is no longer "
                       "running."),
      outcome);
  KJ_EXPECT(arg_reentry_function_runs() == 0);
  KJ_EXPECT(arg_reentry_arg_drops() == 1);
}

KJ_TEST("in a Durable Object that hibernates, an open reentry callback fails, dropping the "
        "argument") {
  TestFixture fixture({
    .actorId = Worker::Actor::Id(kj::str("hibernating-reentry-callback-actor")),
    .useRealTimers = false,
  });
  auto context = fixture.newIoContext();
  auto request = fixture.newIncomingRequest(*context);
  auto callback = makeArgReentryCallback(fixture, *request, HoldsRequestOpen::YES, TopsUp::NO);

  request->cancelPendingWorkForHibernation();
  auto outcome = callArgOutcome(fixture, *callback, "asleep");
  KJ_EXPECT(outcome.startsWith("rejected: "), outcome);
  KJ_EXPECT(outcome.endsWith("; jsg.Error: The Durable Object is hibernating."), outcome);
  KJ_EXPECT(arg_reentry_function_runs() == 0);
  KJ_EXPECT(arg_reentry_arg_drops() == 1);

  { auto dropped = kj::mv(callback); }
  fixture.drainAndDestroy(kj::mv(request));
}

KJ_TEST("in a Durable Object, destroying the IoContext while an open reentry callback is held "
        "drops its function, and the callback then fails, dropping the argument") {
  TestFixture fixture({
    .actorId = Worker::Actor::Id(kj::str("destroyed-open-reentry-callback-actor")),
    .useRealTimers = false,
  });
  auto context = fixture.newIoContext();
  auto request = fixture.newIncomingRequest(*context);
  auto callback = makeArgReentryCallback(fixture, *request, HoldsRequestOpen::YES, TopsUp::NO);

  // The callback's task keeps the request draining. Canceling the drain destroys the request,
  // which leaves the task to the IoContext.
  FailingErrorHandler errorHandler;
  kj::TaskSet drains(errorHandler);
  incoming_request_drain(kj::mv(request), drains);
  fixture.pollEventLoop();
  KJ_EXPECT(!drains.isEmpty());
  drains.clear();
  KJ_EXPECT(!arg_reentry_function_dropped());

  { auto destroyed = kj::mv(context); }
  KJ_EXPECT(arg_reentry_function_dropped());

  auto outcome = callArgOutcome(fixture, *callback, "late");
  KJ_EXPECT(outcome.startsWith("rejected: "), outcome);
  KJ_EXPECT(
      outcome.endsWith("; jsg.Error: The execution context which hosts this callback is no longer "
                       "running."),
      outcome);
  KJ_EXPECT(arg_reentry_function_runs() == 0);
  KJ_EXPECT(arg_reentry_arg_drops() == 1);

  // Dropping the callback releases its task, which the IoContext destroyed.
  { auto dropped = kj::mv(callback); }
}

KJ_TEST("dropping the future of a reentry call before its function runs cancels it, and drops "
        "the argument") {
  TestFixture fixture;
  auto context = fixture.newIoContext();
  auto request = fixture.newIncomingRequest(*context);
  auto callback = makeArgReentryCallback(fixture, *request, HoldsRequestOpen::YES, TopsUp::NO);

  // The call waits for the lock in a later turn, so dropping its future cancels it first, which
  // drops the argument there and then.
  KJ_EXPECT(cancel_arg_reentry_call(*callback, "canceled"));
  fixture.pollEventLoop();
  KJ_EXPECT(arg_reentry_function_runs() == 0);
  KJ_EXPECT(arg_reentry_arg_drops() == 1);

  // The callback still works.
  KJ_EXPECT(callArgOutcome(fixture, *callback, "next") == "fulfilled: next after 0 top-ups");

  { auto dropped = kj::mv(callback); }
  fixture.drainAndDestroy(kj::mv(request));
}

// How a call that try_call_arg_reentry_callback() starts with `arg` ends: "threw: <description>"
// if it failed before it started, as the C++ callback throws, otherwise "fulfilled: <value>" or
// "rejected: <description>", as its future settles. Calls `beforeWait` once the call has started,
// before it waits.
kj::String tryCallArgOutcome(TestFixture& fixture,
    const HeldArgReentryCallback& callback,
    kj::StringPtr arg,
    kj::Function<void()> beforeWait = []() {}) {
  kj::Maybe<::rust::Box<StartedArgReentryCall>> call;
  KJ_IF_SOME(e, kj::runCatchingExceptions([&]() {
    call = try_call_arg_reentry_callback(callback, ::rust::String(arg.begin(), arg.size()));
  })) {
    return kj::str("threw: ", e.getDescription());
  }
  beforeWait();
  return wait_arg_reentry_call(KJ_ASSERT_NONNULL(kj::mv(call)))
      .then([](::rust::String value) {
    return kj::str("fulfilled: ", kj::arrayPtr(value.data(), value.size()));
  }, [](kj::Exception&& e) {
    return kj::str("rejected: ", e.getDescription());
  }).wait(fixture.getWaitScope());
}

KJ_TEST("try_call_with() returns the future of a call that has started, whose function runs in a "
        "later turn") {
  TestFixture fixture;
  auto context = fixture.newIoContext();
  auto request = fixture.newIncomingRequest(*context);
  auto callback = makeArgReentryCallback(fixture, *request, HoldsRequestOpen::YES, TopsUp::NO);

  auto outcome = tryCallArgOutcome(fixture, *callback, "started", [&]() {
    KJ_EXPECT(arg_reentry_function_runs() == 0);
    KJ_EXPECT(arg_reentry_arg_drops() == 0);
  });
  KJ_EXPECT(outcome == "fulfilled: started after 0 top-ups", outcome);
  KJ_EXPECT(arg_reentry_function_runs() == 1);

  { auto dropped = kj::mv(callback); }
  fixture.drainAndDestroy(kj::mv(request));
}

KJ_TEST("try_call_with() fails as it is called, having dropped the argument, once the IoContext is "
        "gone") {
  TestFixture fixture;
  auto request = fixture.newIncomingRequest();
  auto callback = makeArgReentryCallback(fixture, *request, HoldsRequestOpen::NO, TopsUp::NO);
  fixture.drainAndDestroy(kj::mv(request));

  auto outcome = tryCallArgOutcome(fixture, *callback, "late");
  KJ_EXPECT(outcome.startsWith("threw: "), outcome);
  KJ_EXPECT(
      outcome.endsWith("; jsg.Error: The execution context which hosts this callback is no longer "
                       "running."),
      outcome);
  KJ_EXPECT(arg_reentry_function_runs() == 0);
  KJ_EXPECT(arg_reentry_arg_drops() == 1);
}

KJ_TEST("in a Durable Object, try_call_with() fails as it is called, having dropped the argument, "
        "while the object hibernates or has no request") {
  TestFixture fixture({
    .actorId = Worker::Actor::Id(kj::str("try-call-reentry-callback-actor")),
    .useRealTimers = false,
  });
  auto context = fixture.newIoContext();
  auto first = fixture.newIncomingRequest(*context);
  auto callback = makeArgReentryCallback(fixture, *first, HoldsRequestOpen::NO, TopsUp::NO);
  fixture.drainAndDestroy(kj::mv(first));

  // Between requests, IoContext::run() throws as it is called.
  auto outcome = tryCallArgOutcome(fixture, *callback, "idle");
  KJ_EXPECT(outcome.startsWith("threw: "), outcome);
  KJ_EXPECT(outcome.contains("the execution context has no request in progress"), outcome);
  KJ_EXPECT(arg_reentry_arg_drops() == 1);

  auto second = fixture.newIncomingRequest(*context);
  second->cancelPendingWorkForHibernation();
  outcome = tryCallArgOutcome(fixture, *callback, "asleep");
  KJ_EXPECT(outcome.startsWith("threw: "), outcome);
  KJ_EXPECT(outcome.endsWith("; jsg.Error: The Durable Object is hibernating."), outcome);
  KJ_EXPECT(arg_reentry_arg_drops() == 2);
  KJ_EXPECT(arg_reentry_function_runs() == 0);
  fixture.drainAndDestroy(kj::mv(second));
}

KJ_TEST("in an aborted IoContext with a current request, try_call_with() returns a future that "
        "fails with the abort reason, having dropped the argument") {
  TestFixture fixture;
  auto context = fixture.newIoContext();
  auto request = fixture.newIncomingRequest(*context);
  auto callback = makeArgReentryCallback(fixture, *request, HoldsRequestOpen::YES, TopsUp::NO);
  context->abort(JSG_KJ_EXCEPTION(FAILED, Error, "the request was aborted"));

  // IoContext::run() returns a rejected promise, rather than throwing, and drops its function.
  auto outcome = tryCallArgOutcome(
      fixture, *callback, "aborted", [&]() { KJ_EXPECT(arg_reentry_arg_drops() == 1); });
  KJ_EXPECT(outcome == "rejected: jsg.Error: the request was aborted", outcome);
  KJ_EXPECT(arg_reentry_function_runs() == 0);

  { auto dropped = kj::mv(callback); }
  fixture.drainAndDestroy(kj::mv(request));
}

// A channel that can be passed to another worker. It is never sent requests.
class TransferableChannel final: public IoChannelFactory::SubrequestChannel {
 public:
  kj::Own<WorkerInterface> startRequest(IoChannelFactory::SubrequestMetadata metadata) override {
    KJ_UNIMPLEMENTED("not used by these tests");
  }
  void requireAllowsTransfer() override {}
  kj::OneOf<kj::Array<byte>, kj::Promise<kj::Array<byte>>> getTokenMaybeSync(
      IoChannelFactory::ChannelTokenUsage usage) override {
    KJ_UNIMPLEMENTED("not used by these tests");
  }
};

// A reentry callback made in `request` by make_channel_reentry_callback(), with the function that
// the script `function` evaluates to, wrapped as wrapReentryCallback() wraps a callback. The script
// can use `service`, a Fetcher on a TransferableChannel, which is stored in `channelOut` if given.
kj::Function<kj::Promise<void>()> makeChannelReentryCallback(TestFixture& fixture,
    IoContext::IncomingRequest& request,
    kj::StringPtr function,
    kj::Maybe<IoChannelFactory::SubrequestChannel&>* channelOut = nullptr) {
  kj::Maybe<::rust::Box<HeldChannelReentryCallback>> callback;
  fixture.enterContext(request, [&](const TestFixture::Environment& env) {
    auto& js = env.js;
    kj::Rc<IoChannelFactory::SubrequestChannel> channel = kj::rc<TransferableChannel>();
    if (channelOut != nullptr) *channelOut = *channel;
    auto& handler = KJ_ASSERT_NONNULL(js.tryGetTypeHandler<jsg::Ref<api::Fetcher>>());
    auto service = handler.wrap(js, js.alloc<api::Fetcher>(env.context.addObject(kj::mv(channel))));
    jsg::JsObject(js.v8Context()->Global()).set(js, "service"_kj, jsg::JsValue(service));
    auto handle = runScript(env, function).As<v8::Function>();
    callback =
        make_channel_reentry_callback(isolateOf(env), ::workerd::rust::jsg::to_ffi(kj::mv(handle)));
  });
  return [callback = KJ_ASSERT_NONNULL(kj::mv(callback))]() {
    return call_channel_reentry_callback(*callback);
  };
}

KJ_TEST("a reentry callback converts with await_js_with_context(), in its IoContext") {
  TestFixture fixture;
  auto context = fixture.newIoContext();
  auto request = fixture.newIncomingRequest(*context);
  kj::Maybe<IoChannelFactory::SubrequestChannel&> channel;
  auto callback = makeChannelReentryCallback(
      fixture, *request, "(function () { return Promise.resolve(service); })", &channel);
  KJ_EXPECT(channel_conversion_runs() == 0);

  for (auto expectedRuns: {1, 2}) {
    awaitContextId = kj::none;
    keptChannel = kj::none;
    callback().wait(fixture.getWaitScope());
    KJ_EXPECT(channel_conversion_runs() == expectedRuns);
    // The conversion ran in the IoContext that created the callback, and got it.
    KJ_EXPECT(KJ_ASSERT_NONNULL(awaitContextId) == idOf(*context));
    KJ_EXPECT(channel_conversion_context() == idOf(*context));

    // C++ got the Fetcher's own channel, which Rust can't hold across threads.
    auto& kept = KJ_ASSERT_NONNULL(keptChannel);
    KJ_EXPECT(kept.get() == &KJ_ASSERT_NONNULL(channel));
  }
  keptChannel = kj::none;
  fixture.drainAndDestroy(kj::mv(request));
}

KJ_TEST("await_js_with_context() fails without converting what another request resolves") {
  TestFixture fixture;
  auto owner = fixture.newIncomingRequest();
  auto other = fixture.newIncomingRequest();
  auto callback = makeChannelReentryCallback(fixture, *owner,
      "(function () { return new Promise(resolve => { globalThis.resolveService = resolve; }); })");
  keptChannel = kj::none;
  auto call = callback()
                  .then([]() -> kj::String { return kj::str("fulfilled"); }, [](kj::Exception&& e) {
    return kj::str("rejected: ", e.getDescription());
  }).eagerlyEvaluate(nullptr);
  fixture.pollEventLoop();
  KJ_EXPECT(!call.poll(fixture.getWaitScope()));

  // A promise resolved in another request runs its reactions there, which fail before the
  // conversion runs.
  fixture.enterContext(*other,
      [&](const TestFixture::Environment& env) { runScript(env, "resolveService(service)"_kj); });
  fixture.pollEventLoop();
  KJ_EXPECT(channel_conversion_runs() == 0);
  KJ_EXPECT(!call.poll(fixture.getWaitScope()));

  // The wait fails as never settled once GC collects the reactions, which drops their sender, as
  // when C++ awaitJs() waits for such a promise.
  collectGarbage(fixture, *owner);
  auto outcome = call.wait(fixture.getWaitScope());
  KJ_EXPECT(outcome == NEVER_SETTLED_OUTCOME, outcome);
  KJ_EXPECT(channel_conversion_runs() == 0);
  KJ_EXPECT(keptChannel == kj::none);
  fixture.drainAndDestroy(kj::mv(other));
  fixture.drainAndDestroy(kj::mv(owner));
}

// Each test imports the module twice, so that a failure is not remembered as success.
KJ_TEST("the legacy registry throws the error of a failing Rust module callback") {
  withLegacyRustRegistry(register_failing_module, [](const auto& env, auto& registry) {
    for (auto i KJ_UNUSED: kj::zeroTo(2)) {
      auto thrown = thrownBy(env.js, [&] {
        registry.resolve(env.js, kj::Path::parse(FAILING_SPECIFIER), kj::none,
            jsg::ModuleRegistry::ResolveOption::INTERNAL_ONLY);
      });
      KJ_EXPECT(thrown == "TypeError: the module failed", thrown);
    }
  });
}

KJ_TEST("the new registry throws the error of a failing Rust module callback") {
  withNewRustRegistry(register_failing_module, [](const auto& env) {
    for (auto i KJ_UNUSED: kj::zeroTo(2)) {
      auto thrown = thrownBy(env.js, [&] { env.js.resolveInternalModule(FAILING_SPECIFIER); });
      KJ_EXPECT(thrown == "TypeError: the module failed", thrown);
    }
  });
}

KJ_TEST("the legacy registry keeps the termination of a terminating Rust module callback") {
  withLegacyRustRegistry(register_terminating_module, [](const auto& env, auto& registry) {
    KJ_EXPECT(terminates(env, [&] {
      registry.resolve(env.js, kj::Path::parse(TERMINATING_SPECIFIER), kj::none,
          jsg::ModuleRegistry::ResolveOption::INTERNAL_ONLY);
    }));
  });
}

KJ_TEST("the new registry keeps the termination of a terminating Rust module callback") {
  withNewRustRegistry(register_terminating_module, [](const auto& env) {
    KJ_EXPECT(terminates(env, [&] { env.js.resolveInternalModule(TERMINATING_SPECIFIER); }));
  });
}

KJ_TEST("a termination in a nested dynamic import stays a termination for the importing graph") {
  // A module body imports another module dynamically, and the evaluation of that import is
  // terminated, as when a request's CPU limit expires there. The termination must unwind the
  // graph that is still evaluating, including the importer's Rust builtin module dependency,
  // rather than being turned into an "internal error" rejection while evaluation goes on.
  constexpr auto mainModule = "export function load(specifier) { return import(specifier); }"_kjc;
  const auto base = "file:///"_url;
  jsg::modules::ModuleRegistry::Builder registryBuilder(base);
  jsg::modules::ModuleBundle::BundleBuilder bundleBuilder(base);
  bundleBuilder.addEsmModule("main"_kj, jsg::copyToArc(mainModule));
  // Requests termination of whatever JavaScript runs next, like the CPU time limiter does.
  bundleBuilder.addSyntheticModule("terminate"_kj,
      [](jsg::Lock& js, const jsg::Url&, const jsg::modules::Module::ModuleNamespace& ns,
          const jsg::CompilationObserver&) -> bool {
    js.terminateNextExecution();
    return ns.setDefault(js, js.num(1));
  });
  bundleBuilder.addEsmModule(
      "terminated"_kj, jsg::copyToArc("import 'terminate'; export default 1;"_kj.asArray()));
  bundleBuilder.addEsmModule(
      "importer"_kj, jsg::copyToArc("import('terminated').catch(() => {});"_kj.asArray()));
  bundleBuilder.addEsmModule(
      "graph"_kj, jsg::copyToArc("import 'importer'; import 'test:rust-wrapper';"_kj.asArray()));
  // A public builtin that depends on an internal Rust module, as node:url does on
  // node-internal:url.
  jsg::modules::ModuleBundle::BuiltinBuilder publicBuilder(
      jsg::modules::ModuleBundle::BuiltinBuilder::Type::BUILTIN);
  publicBuilder.addEsm("test:rust-wrapper"_url,
      jsg::copyToArc(
          "import probe from 'test:io-context-probe'; export default probe;"_kj.asArray()));
  jsg::modules::ModuleBundle::BuiltinBuilder internalBuilder(
      jsg::modules::ModuleBundle::BuiltinBuilder::Type::BUILTIN_ONLY);
  ::workerd::rust::jsg::RustBuiltinModuleAdapter<SuppressIoContextScope> adapter(internalBuilder);
  register_probe_module(adapter);
  registryBuilder.add(bundleBuilder.finish())
      .add(publicBuilder.finish())
      .add(internalBuilder.finish());

  capnp::MallocMessageBuilder flagsMessage;
  auto flags = flagsMessage.initRoot<CompatibilityFlags>();
  flags.setNewModuleRegistry(true);
  TestFixture fixture({
    .featureFlags = flags.asReader(),
    .mainModuleSource = mainModule,
    .useRealTimers = false,
    .newModuleRegistry = registryBuilder.finish(),
  });
  fixture.runInIoContext([&](const TestFixture::Environment& env) {
    auto load =
        jsg::JsValue(jsg::modules::ModuleRegistry::resolve(env.js, "file:///main"_kj, "load"_kjc));
    auto fn = v8::Local<v8::Value>(load).As<v8::Function>();
    v8::Local<v8::Value> specifier = env.js.str("file:///graph"_kj);
    KJ_EXPECT(terminates(env,
        [&] { jsg::check(fn->Call(env.js.v8Context(), env.js.v8Undefined(), 1, &specifier)); }));
  });
}

// What resolved_export_type() describes for `specifier`'s export `exportName`.
kj::String resolvedExportType(
    const TestFixture::Environment& env, kj::StringPtr specifier, kj::StringPtr exportName) {
  return kj::str(
      resolved_export_type(isolateOf(env), ::rust::Str(specifier.begin(), specifier.size()),
          ::rust::Str(exportName.begin(), exportName.size())));
}

// Makes `registry` the module registry of the context `js` is in, as the legacy registry's
// install() does, until the returned guard is destroyed, which restores the context's own.
auto useLegacyRegistry(jsg::Lock& js, jsg::ModuleRegistry& registry) {
  auto context = js.v8Context();
  auto& own = KJ_ASSERT_NONNULL(jsg::getAlignedPointerFromEmbedderData<jsg::ModuleRegistry>(
      context, jsg::ContextPointerSlot::MODULE_REGISTRY));
  jsg::setAlignedPointerInEmbedderData(
      context, jsg::ContextPointerSlot::MODULE_REGISTRY, &registry);
  return kj::defer([context, &own]() {
    jsg::setAlignedPointerInEmbedderData(context, jsg::ContextPointerSlot::MODULE_REGISTRY, &own);
  });
}

// Calls `body` inside a request of a worker that uses the new registry with workerd's own built-in
// modules, as a worker with the new_module_registry flag does, and nodejs_compat, for the
// public `node:` modules.
void withNewWorkerdRegistry(auto&& body) {
  constexpr auto mainModule = "export default {};"_kjc;
  capnp::MallocMessageBuilder flagsMessage;
  auto flags = flagsMessage.initRoot<CompatibilityFlags>();
  flags.setNewModuleRegistry(true);
  flags.setNodeJsCompat(true);
  auto modules = kj::heapArrayBuilder<Worker::Script::Module>(1);
  modules.add(Worker::Script::Module{
    .name = "main"_kj,
    .content = Worker::Script::EsModule{.body = mainModule},
  });
  Worker::Script::ModulesSource source{
    .mainModule = "main"_kj,
    .modules = modules.finish(),
    .capnpSchemas = {},
    .isPython = false,
  };
  const server::PythonConfig pythonConfig{.createSnapshot = false, .createBaselineSnapshot = false};
  auto registry = server::WorkerdApi::newWorkerdModuleRegistry(source, flags.asReader(),
      pythonConfig, "file:///"_url, capnp::List<server::config::Extension>::Reader{});
  TestFixture fixture({
    .featureFlags = flags.asReader(),
    .mainModuleSource = mainModule,
    .useRealTimers = false,
    .newModuleRegistry = kj::mv(registry),
  });
  fixture.runInIoContext([&](const TestFixture::Environment& env) { body(env); });
}

KJ_TEST("jsg_cpp::resolve_internal_module() resolves an internal module of the legacy registry") {
  TestFixture fixture;
  fixture.runInIoContext([](const TestFixture::Environment& env) {
    auto type = resolvedExportType(env, "node-internal:internal_inspect"_kj, "inspect"_kj);
    KJ_EXPECT(type == "function", type);
  });
}

KJ_TEST("jsg_cpp::resolve_internal_module() resolves an internal module of the new registry") {
  withNewWorkerdRegistry([](const auto& env) {
    auto type = resolvedExportType(env, "node-internal:internal_inspect"_kj, "inspect"_kj);
    KJ_EXPECT(type == "function", type);
  });
}

// Neither registry finds a public built-in module, though the worker has it (nodejs_compat).
KJ_TEST("jsg_cpp::resolve_internal_module() finds no public built-in module") {
  withNewWorkerdRegistry([](const auto& env) {
    auto type = resolvedExportType(env, "node:buffer"_kj, "Buffer"_kj);
    KJ_EXPECT(type == "none", type);
  });
  capnp::MallocMessageBuilder flagsMessage;
  auto flags = flagsMessage.initRoot<CompatibilityFlags>();
  flags.setNodeJsCompat(true);
  TestFixture fixture({.featureFlags = flags.asReader()});
  fixture.runInIoContext([](const TestFixture::Environment& env) {
    KJ_EXPECT_LOG(ERROR, "No such module");
    auto type = resolvedExportType(env, "node:buffer"_kj, "Buffer"_kj);
    KJ_EXPECT(type.startsWith("threw: Error: internal error"), type);
  });
}

KJ_TEST("jsg_cpp::resolve_internal_module() fails for a module the legacy registry lacks") {
  TestFixture fixture;
  fixture.runInIoContext([](const TestFixture::Environment& env) {
    KJ_EXPECT_LOG(ERROR, "No such module");
    auto type = resolvedExportType(env, "node-internal:no-such-module"_kj, "default"_kj);
    KJ_EXPECT(type.startsWith("threw: Error: internal error"), type);
  });
}

KJ_TEST("jsg_cpp::resolve_internal_module() resolves a built-in module of the new registry") {
  withNewRustRegistry(register_probe_module, [](const auto& env) {
    auto type = resolvedExportType(env, PROBE_SPECIFIER, "default"_kj);
    KJ_EXPECT(type == "object", type);
  });
  KJ_EXPECT(take_probe_observation() == ProbeObservation::NoRequest);
}

KJ_TEST("jsg_cpp::resolve_internal_module() is none for a module the new registry lacks") {
  withNewRustRegistry(register_probe_module, [](const auto& env) {
    auto missing = resolvedExportType(env, "test:no-such-module"_kj, "default"_kj);
    KJ_EXPECT(missing == "none", missing);
    // The worker's main module is not built in.
    auto main = resolvedExportType(env, "file:///main"_kj, "default"_kj);
    KJ_EXPECT(main == "none", main);
  });
  KJ_EXPECT(take_probe_observation() == ProbeObservation::NotRun);
}

KJ_TEST(
    "jsg_cpp::resolve_internal_module() throws the error of a failing module of the new registry") {
  withNewRustRegistry(register_failing_module, [](const auto& env) {
    auto type = resolvedExportType(env, FAILING_SPECIFIER, "default"_kj);
    KJ_EXPECT(type == "threw: TypeError: the module failed", type);
  });
}

KJ_TEST(
    "jsg_cpp::resolve_internal_module() throws the error of a failing module of the legacy registry") {
  withLegacyRustRegistry(register_failing_module, [](const auto& env, auto& registry) {
    auto restore = useLegacyRegistry(env.js, registry);
    auto type = resolvedExportType(env, FAILING_SPECIFIER, "default"_kj);
    KJ_EXPECT(type == "threw: TypeError: the module failed", type);
  });
}

KJ_TEST("jsg_cpp::resolve_internal_module() keeps the termination of a terminating module of the "
        "new registry") {
  withNewRustRegistry(register_terminating_module, [](const auto& env) {
    KJ_EXPECT(resolve_leaves_termination(
        isolateOf(env), ::rust::Str(TERMINATING_SPECIFIER.begin(), TERMINATING_SPECIFIER.size())));
    KJ_EXPECT(env.isolate->IsExecutionTerminating());
    env.isolate->CancelTerminateExecution();
  });
}

KJ_TEST("jsg_cpp::resolve_internal_module() keeps the termination of a terminating module of the "
        "legacy registry") {
  withLegacyRustRegistry(register_terminating_module, [](const auto& env, auto& registry) {
    auto restore = useLegacyRegistry(env.js, registry);
    KJ_EXPECT(resolve_leaves_termination(
        isolateOf(env), ::rust::Str(TERMINATING_SPECIFIER.begin(), TERMINATING_SPECIFIER.size())));
    KJ_EXPECT(env.isolate->IsExecutionTerminating());
    env.isolate->CancelTerminateExecution();
  });
}

}  // namespace
}  // namespace workerd::io_context::test
