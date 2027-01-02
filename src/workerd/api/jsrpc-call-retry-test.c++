// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#include "actor.h"
#include "http.h"
#include "worker-rpc.h"

#include <workerd/jsg/script.h>
#include <workerd/tests/test-fixture.h>

#include <kj/async-io.h>
#include <kj/test.h>

namespace workerd::api {
namespace {

enum class FailurePattern {
  AMBIGUOUS,
  NOT_DELIVERED,
  DELIVERED,
};

// What the attempt after the failing ones connects to.
enum class Replacement {
  RECEIVER,
  HANGING,
  DEFERRED,
};

// How a KJ DISCONNECTED exception surfaces to JS; its description is not exposed.
constexpr kj::StringPtr DISCONNECT_JS_MESSAGE = "Error: Network connection lost."_kj;

// How a call whose promise was disposed rejects, with `rpc_dispose_cancels_call`.
constexpr kj::StringPtr DISPOSED_JS_MESSAGE =
    "AbortError: The RPC call was canceled because its promise was disposed."_kj;

constexpr kj::StringPtr RECEIVER_SOURCE = R"JS(
  import { DurableObject, RpcTarget, WorkerEntrypoint } from "cloudflare:workers";

  class Child extends RpcTarget {
    async child() {
      await scheduler.wait(1);
      return 42;
    }
    async makeChild() {
      await scheduler.wait(1);
      return new Child();
    }
    answer() { return 42; }
  }

  export default class extends WorkerEntrypoint {
    echo(value) { return value; }
    get nested() { return { echo(value) { return value + 1; } }; }
    makeChild() { return new Child(); }
    async pendingChild() {
      await scheduler.wait(1);
      return new Child();
    }
    get value() { return 42; }
  }

  export class FailingReceiver extends DurableObject {
    async pendingFailure() {
      await scheduler.wait(1);
      throw new Error("boom");
    }
  }
)JS"_kj;

struct RetryTestState {
  kj::Vector<IoChannelFactory::ActorRetryRequestMetadata> metadata;
  kj::Vector<CountSubrequest> countSubrequests;
  kj::Vector<ActorRetryOutcome> outcomes;
  kj::Vector<ActorCallTargetRetryable> observedTargetRetryability;
  uint acceptedRetries = 0;
  uint observedRetries = 0;
  uint observedAttempts = 0;
  uint committedAttempts = 0;
  uint pendingFailureClassifications = 0;
  uint finalizedFailureClassifications = 0;
  uint canceledReplacementSessions = 0;
  uint reservationAttempts = 0;
  uint rejectedReservations = 0;
  uint activeRequestObservers = 0;
  // Calls outside the retry controller connect through newSingleUseClient(), which only the tests
  // of disabled retries allow.
  bool allowSingleUseClients = false;
  uint singleUseClients = 0;
  ActorCallPayloadReplayable expectedPayload = ActorCallPayloadReplayable::YES;
  size_t replayReservationLimit = kj::maxValue;
  // Tracked and reserved replay memory still held.
  size_t replayMemoryBytes = 0;
  kj::Maybe<size_t> lastReservationBytes;
  kj::Maybe<size_t> lastTrackedBytes;
  // `replayMemoryBytes` when the retry outcome was recorded, the first step after reentry.
  kj::Maybe<size_t> replayMemoryBytesAtOutcome;
  kj::Maybe<kj::Own<kj::PromiseFulfiller<void>>> failureObserved;
  kj::Maybe<kj::Own<kj::PromiseFulfiller<void>>> successObserved;
  kj::Maybe<kj::Own<kj::PromiseFulfiller<void>>> replacementStarted;
  kj::Maybe<kj::Own<kj::PromiseFulfiller<void>>> replacementCanceled;
  kj::Maybe<kj::Own<kj::PromiseFulfiller<kj::Own<WorkerInterface>>>> replacementFulfiller;
};

class PausingTimerChannel final: public TimerChannel {
 public:
  explicit PausingTimerChannel(uint pauseAtBackoff = 0): pauseAtBackoff(pauseAtBackoff) {
    auto started = kj::newPromiseAndFulfiller<void>();
    backoffStarted = kj::mv(started.promise);
    backoffStartedFulfiller = kj::mv(started.fulfiller);
  }

  void syncTime() override {}

  kj::Date now(kj::Maybe<kj::Date>) override {
    return kj::UNIX_EPOCH;
  }

  kj::Promise<void> atTime(kj::Date) override {
    return kj::READY_NOW;
  }

  kj::Promise<void> afterLimitTimeout(kj::Duration delay) override {
    // Retry backoffs never exceed 4 seconds. Longer waits, such as the blockConcurrencyWhile()
    // timeout, never finish.
    if (delay > 4 * kj::SECONDS) return kj::NEVER_DONE;
    if (++backoffCount == pauseAtBackoff) {
      KJ_REQUIRE_NONNULL(backoffStartedFulfiller)->fulfill();
      backoffStartedFulfiller = kj::none;
      auto paf = kj::newPromiseAndFulfiller<void>();
      resumeFulfiller = kj::mv(paf.fulfiller);
      return kj::mv(paf.promise);
    }
    return kj::READY_NOW;
  }

  // Finishes the paused backoff.
  void resumeBackoff() {
    KJ_REQUIRE_NONNULL(resumeFulfiller)->fulfill();
  }

  kj::TimePoint nowForLimitTimeout() override {
    return kj::origin<kj::TimePoint>();
  }

  // The clock never advances, so a future deadline never arrives.
  kj::Promise<void> atLimitTimeout(kj::TimePoint) override {
    return kj::NEVER_DONE;
  }

  kj::Promise<void> onBackoffStarted() {
    return kj::mv(backoffStarted);
  }

 private:
  kj::Promise<void> backoffStarted = nullptr;
  kj::Maybe<kj::Own<kj::PromiseFulfiller<void>>> backoffStartedFulfiller;
  kj::Maybe<kj::Own<kj::PromiseFulfiller<void>>> resumeFulfiller;
  uint pauseAtBackoff;
  uint backoffCount = 0;
};

class HoldingTimerChannel final: public TimerChannel {
 public:
  HoldingTimerChannel() {
    auto paf = kj::newPromiseAndFulfiller<void>();
    timeout = kj::mv(paf.promise);
    timeoutFulfiller = kj::mv(paf.fulfiller);
    auto started = kj::newPromiseAndFulfiller<void>();
    waitStarted = kj::mv(started.promise);
    waitStartedFulfiller = kj::mv(started.fulfiller);
  }

  void syncTime() override {}

  kj::Date now(kj::Maybe<kj::Date>) override {
    return kj::UNIX_EPOCH;
  }

  kj::Promise<void> atTime(kj::Date) override {
    KJ_REQUIRE(!timeoutClaimed);
    timeoutClaimed = true;
    waitStartedFulfiller->fulfill();
    return kj::mv(timeout);
  }

  kj::Promise<void> afterLimitTimeout(kj::Duration) override {
    return kj::READY_NOW;
  }

  kj::TimePoint nowForLimitTimeout() override {
    return kj::origin<kj::TimePoint>();
  }

  // The clock never advances, so a future deadline never arrives.
  kj::Promise<void> atLimitTimeout(kj::TimePoint) override {
    return kj::NEVER_DONE;
  }

  void release() {
    timeoutFulfiller->fulfill();
  }

  kj::Promise<void> onWaitStarted() {
    return kj::mv(waitStarted);
  }

 private:
  kj::Promise<void> timeout = nullptr;
  kj::Own<kj::PromiseFulfiller<void>> timeoutFulfiller;
  kj::Promise<void> waitStarted = nullptr;
  kj::Own<kj::PromiseFulfiller<void>> waitStartedFulfiller;
  bool timeoutClaimed = false;
};

// Backoffs finish immediately, and the retry timeout expires only when the test calls `expire()`.
class RetryTimeoutTimerChannel final: public TimerChannel {
 public:
  RetryTimeoutTimerChannel() {
    auto paf = kj::newPromiseAndFulfiller<void>();
    timeout = kj::mv(paf.promise).fork();
    timeoutFulfiller = kj::mv(paf.fulfiller);
  }

  void syncTime() override {}

  kj::Date now(kj::Maybe<kj::Date>) override {
    return kj::UNIX_EPOCH;
  }

  kj::Promise<void> atTime(kj::Date) override {
    return kj::READY_NOW;
  }

  kj::Promise<void> afterLimitTimeout(kj::Duration) override {
    return kj::READY_NOW;
  }

  // Moves past any retry timeout once expired, as the real clock would be when the timeout fires.
  kj::TimePoint nowForLimitTimeout() override {
    return kj::origin<kj::TimePoint>() + (expired ? 1 * kj::HOURS : elapsed);
  }

  kj::Promise<void> atLimitTimeout(kj::TimePoint deadline) override {
    retryDeadline = deadline;
    return timeout.addBranch();
  }

  kj::Maybe<kj::TimePoint> getRetryDeadline() const {
    return retryDeadline;
  }

  void expire() {
    expired = true;
    timeoutFulfiller->fulfill();
  }

  // Advances the clock without firing the retry timeout.
  void advance(kj::Duration delay) {
    elapsed += delay;
  }

 private:
  kj::ForkedPromise<void> timeout = nullptr;
  kj::Own<kj::PromiseFulfiller<void>> timeoutFulfiller;
  kj::Maybe<kj::TimePoint> retryDeadline;
  kj::Duration elapsed = 0 * kj::SECONDS;
  bool expired = false;
};

class RetryCallObserver final: public OutgoingActorCallObserver {
 public:
  explicit RetryCallObserver(RetryTestState& state): state(state) {}
  ~RetryCallObserver() noexcept(false) {
    if (classificationPending) {
      --state.pendingFailureClassifications;
      ++state.finalizedFailureClassifications;
    }
  }

  void markPipelineCommitted() override {
    if (!pipelineCommitted) {
      pipelineCommitted = true;
      ++state.committedAttempts;
    }
  }
  void recordSuccess() override {
    KJ_IF_SOME(fulfiller, state.successObserved) {
      fulfiller->fulfill();
      state.successObserved = kj::none;
    }
  }
  void recordFailureAwaitingRetryDecision(kj::Exception&) override {
    ++state.pendingFailureClassifications;
    classificationPending = true;
    KJ_IF_SOME(fulfiller, state.failureObserved) {
      fulfiller->fulfill();
      state.failureObserved = kj::none;
    }
  }

 private:
  RetryTestState& state;
  bool pipelineCommitted = false;
  bool classificationPending = false;
};

kj::Own<void> holdReplayMemory(RetryTestState& state, size_t bytes) {
  state.replayMemoryBytes += bytes;
  return kj::heap(kj::defer([&state, bytes]() { state.replayMemoryBytes -= bytes; }));
}

class RetryObserver final: public RequestObserver {
 public:
  explicit RetryObserver(RetryTestState& state): state(state) {
    ++state.activeRequestObservers;
  }
  ~RetryObserver() noexcept(false) {
    --state.activeRequestObservers;
  }

  kj::Maybe<kj::Own<OutgoingActorCallObserver>> observeOutgoingActorRpcCall(
      ActorCallPayloadReplayable payloadReplayable,
      ActorCallTargetRetryable targetRetryable) override {
    KJ_EXPECT(payloadReplayable == state.expectedPayload);
    state.observedTargetRetryability.add(targetRetryable);
    ++state.observedAttempts;
    return kj::heap<RetryCallObserver>(state);
  }

  void recordActorRetry(ActorRetryCallType callType) override {
    KJ_EXPECT(callType == ActorRetryCallType::JSRPC);
    ++state.observedRetries;
  }

  void recordActorRetryOutcome(
      ActorRetryCallType callType, ActorRetryOutcome outcome, kj::Duration) override {
    KJ_EXPECT(callType == ActorRetryCallType::JSRPC);
    state.outcomes.add(outcome);
    state.replayMemoryBytesAtOutcome = state.replayMemoryBytes;
  }

  kj::Own<void> trackActorCallReplayMemory(size_t bytes) override {
    state.lastTrackedBytes = bytes;
    return holdReplayMemory(state, bytes);
  }

  void recordActorCallReplayMemoryRejected() override {
    ++state.rejectedReservations;
  }

 private:
  RetryTestState& state;
};

kj::Maybe<kj::Own<void>> reserveReplayMemory(RetryTestState& state, size_t bytes) {
  ++state.reservationAttempts;
  state.lastReservationBytes = bytes;
  if (bytes > state.replayReservationLimit) return kj::none;
  return holdReplayMemory(state, bytes);
}

// A session that fails before returning a call result.
kj::Own<WorkerInterface> newFailingSession(FailurePattern failurePattern) {
  auto exception = KJ_EXCEPTION(DISCONNECTED, "JSRPC session disconnected");
  if (failurePattern == FailurePattern::NOT_DELIVERED) {
    jsg::markActorRequestNotDelivered(exception);
  } else if (failurePattern == FailurePattern::DELIVERED) {
    exception.setDetail(jsg::REQUEST_DELIVERED_TO_ACTOR_DETAIL_ID, kj::heapArray<kj::byte>(0));
  }
  return newPromisedWorkerInterface(kj::mv(exception));
}

// A session that never delivers its event.
kj::Own<WorkerInterface> newHangingSession(RetryTestState& state) {
  return newPromisedWorkerInterface(
      kj::Promise<kj::Own<WorkerInterface>>(kj::NEVER_DONE).attach(kj::defer([&state]() {
    ++state.canceledReplacementSessions;
    KJ_IF_SOME(fulfiller, state.replacementCanceled) {
      fulfiller->fulfill();
      state.replacementCanceled = kj::none;
    }
  })));
}

class RetryOutgoingFactory final: public Fetcher::OutgoingFactory {
 public:
  RetryOutgoingFactory(TestFixture& receiver,
      RetryTestState& state,
      FailurePattern failurePattern,
      uint failingAttempts,
      Replacement replacement,
      kj::Maybe<UserDefinedRetryPolicy> retryPolicy)
      : receiver(receiver),
        state(state),
        failurePattern(failurePattern),
        failingAttempts(failingAttempts),
        replacement(replacement),
        retryPolicy(retryPolicy) {}

  Result newSingleUseClient(kj::Maybe<kj::String>, MakeUserSpanParent) override {
    KJ_REQUIRE(state.allowSingleUseClients, "retryable JSRPC call bypassed actor attempt plumbing");
    ++state.singleUseClients;
    return {.client = newFailingSession(failurePattern), .spanParents = kj::none};
  }

  kj::Maybe<ActorCallTargetRetryable> getActorTargetRetryability() const override {
    return ActorCallTargetRetryable::YES;
  }

  void onActorCallRetry() override {
    ++state.acceptedRetries;
  }

  kj::Maybe<UserDefinedRetryPolicy> getUserDefinedRetryPolicy() const override {
    return retryPolicy;
  }

  Result newActorCallAttempt(
      kj::Maybe<kj::String>, ActorCallRetryState::Attempt attempt, MakeUserSpanParent) override {
    state.countSubrequests.add(attempt.getCountSubrequest());
    state.metadata.add(KJ_REQUIRE_NONNULL(attempt.takeMetadata()));
    if (state.metadata.size() <= failingAttempts) {
      return {.client = newFailingSession(failurePattern), .spanParents = kj::none};
    }
    kj::Maybe<kj::Promise<kj::Own<WorkerInterface>>> replacementPromise;
    if (replacement == Replacement::DEFERRED) {
      auto paf = kj::newPromiseAndFulfiller<kj::Own<WorkerInterface>>();
      replacementPromise = kj::mv(paf.promise);
      state.replacementFulfiller = kj::mv(paf.fulfiller);
    }
    KJ_IF_SOME(fulfiller, state.replacementStarted) {
      fulfiller->fulfill();
      state.replacementStarted = kj::none;
    }
    if (replacement == Replacement::HANGING) {
      return {.client = newHangingSession(state), .spanParents = kj::none};
    }
    KJ_IF_SOME(promise, replacementPromise) {
      return {.client = newPromisedWorkerInterface(kj::mv(promise)), .spanParents = kj::none};
    }
    auto worker = receiver.makeWorkerEntrypoint();
    if (state.replacementCanceled != kj::none) {
      worker = worker.attach(kj::defer([&state = state]() {
        ++state.canceledReplacementSessions;
        KJ_ASSERT_NONNULL(state.replacementCanceled)->fulfill();
        state.replacementCanceled = kj::none;
      }));
    }
    return {.client = kj::mv(worker), .spanParents = kj::none};
  }

 private:
  TestFixture& receiver;
  RetryTestState& state;
  FailurePattern failurePattern;
  uint failingAttempts;
  Replacement replacement;
  kj::Maybe<UserDefinedRetryPolicy> retryPolicy;
};

// The pre-resolved primary channel given to a ReplicaActorOutgoingFactory. Every attempt starts a
// session on this one channel.
class ReplicaPrimaryChannel final: public IoChannelFactory::ActorChannel {
 public:
  ReplicaPrimaryChannel(TestFixture& receiver, RetryTestState& state, uint failingAttempts)
      : receiver(receiver),
        state(state),
        failingAttempts(failingAttempts) {}

  kj::Own<WorkerInterface> startRequest(IoChannelFactory::SubrequestMetadata metadata) override {
    state.metadata.add(KJ_REQUIRE_NONNULL(kj::mv(metadata.actorRetryRequestMetadata)));
    if (state.metadata.size() <= failingAttempts) {
      return newFailingSession(FailurePattern::AMBIGUOUS);
    }
    return receiver.makeWorkerEntrypoint();
  }

  void requireAllowsTransfer() override {
    KJ_UNIMPLEMENTED("not used in this test");
  }

  kj::OneOf<kj::Array<byte>, kj::Promise<kj::Array<byte>>> getTokenMaybeSync(
      IoChannelFactory::ChannelTokenUsage) override {
    KJ_UNIMPLEMENTED("not used in this test");
  }

 private:
  TestFixture& receiver;
  RetryTestState& state;
  uint failingAttempts;
};

CompatibilityFlags::Reader makeRetryFlags(capnp::MallocMessageBuilder& message) {
  auto flags = message.initRoot<CompatibilityFlags>();
  flags.setFetcherRpc(true);
  return flags.asReader();
}

CompatibilityFlags::Reader makeDisposeCancelsFlags(capnp::MallocMessageBuilder& message) {
  auto flags = message.initRoot<CompatibilityFlags>();
  flags.setFetcherRpc(true);
  flags.setRpcDisposeCancelsCall(true);
  return flags.asReader();
}

TestFixture::SetupParams makeReceiverParams(kj::WaitScope& waitScope) {
  return {
    .waitScope = waitScope,
    .mainModuleSource = RECEIVER_SOURCE,
    .useRealTimers = false,
  };
}

TestFixture::SetupParams makeReceiverParams(kj::WaitScope& waitScope, HoldingTimerChannel& timer) {
  auto params = makeReceiverParams(waitScope);
  params.ioChannelFactory = kj::Function<kj::Rc<IoChannelFactory>(TimerChannel&)>(
      [&timer](TimerChannel&) -> kj::Rc<IoChannelFactory> {
    return kj::rc<TestFixture::DummyIoChannelFactory>(timer);
  });
  return params;
}

TestFixture::SetupParams makeSenderParams(kj::WaitScope& waitScope,
    CompatibilityFlags::Reader flags,
    TimerChannel& timer,
    RetryTestState& state) {
  return {
    .waitScope = waitScope,
    .featureFlags = flags,
    .useRealTimers = false,
    .ioChannelFactory = kj::Function<kj::Rc<IoChannelFactory>(TimerChannel&)>(
        [&timer](TimerChannel&) -> kj::Rc<IoChannelFactory> {
    return kj::rc<TestFixture::DummyIoChannelFactory>(timer);
  }),
    .requestObserverFactory = kj::Function<kj::Own<RequestObserver>()>(
        [&state]() -> kj::Own<RequestObserver> { return kj::refcounted<RetryObserver>(state); }),
    .actorCallReplayMemoryReserver = TestFixture::ActorCallReplayMemoryReserver(
        [&state](size_t bytes) { return reserveReplayMemory(state, bytes); }),
  };
}

// A sender running as an actor, so its calls wait for the actor's output gate.
TestFixture::SetupParams makeActorSenderParams(kj::WaitScope& waitScope,
    CompatibilityFlags::Reader flags,
    TimerChannel& timer,
    RetryTestState& state) {
  auto params = makeSenderParams(waitScope, flags, timer, state);
  params.actorId = Worker::Actor::Id(kj::str("retry-sender"));
  return params;
}

jsg::Ref<Fetcher> makeRetryFetcher(const TestFixture::Environment& env,
    TestFixture& receiver,
    RetryTestState& state,
    FailurePattern failurePattern,
    uint failingAttempts,
    Replacement replacement = Replacement::RECEIVER,
    kj::Maybe<UserDefinedRetryPolicy> retryPolicy = kj::none) {
  return env.js.alloc<Fetcher>(
      env.context.addObject<Fetcher::OutgoingFactory>(kj::heap<RetryOutgoingFactory>(
          receiver, state, failurePattern, failingAttempts, replacement, retryPolicy)),
      Fetcher::RequiresHostAndProtocol::YES);
}

// Pipelines a call to `child()` on `parent`, returning the child's result promise.
jsg::JsValue callChild(jsg::Lock& js, JsRpcPromise& parent) {
  auto childMethod = KJ_REQUIRE_NONNULL(parent.getProperty(js, kj::str("child")));
  auto& handler = KJ_REQUIRE_NONNULL(js.tryGetTypeHandler<jsg::Ref<JsRpcProperty>>());
  auto childFunction = KJ_REQUIRE_NONNULL(
      jsg::JsValue(handler.wrap(js, kj::mv(childMethod))).tryCast<jsg::JsFunction>());
  return childFunction.call(js, js.undefined());
}

// Resolves once `value` rejects with a disconnect, as the stored first-attempt failure is.
jsg::Promise<void> expectDisconnect(jsg::Lock& js, jsg::JsValue value) {
  return js.toPromise(value).then(js, [](jsg::Lock& js, jsg::Value) {
    KJ_FAIL_ASSERT("committed RPC attempt unexpectedly succeeded");
  }, [](jsg::Lock& js, jsg::Value error) {
    auto message = jsg::JsValue(error.getHandle(js)).toString(js);
    KJ_EXPECT(message == DISCONNECT_JS_MESSAGE, message);
  });
}

// Resolves once `value` rejects because its promise was disposed.
jsg::Promise<void> expectDisposed(jsg::Lock& js, jsg::JsValue value) {
  return js.toPromise(value).then(js, [](jsg::Lock& js, jsg::Value) {
    KJ_FAIL_ASSERT("disposed RPC call unexpectedly succeeded");
  }, [](jsg::Lock& js, jsg::Value error) {
    auto message = jsg::JsValue(error.getHandle(js)).toString(js);
    KJ_EXPECT(message == DISPOSED_JS_MESSAGE, message);
  });
}

jsg::Ref<JsRpcPromise> unwrapJsRpcPromise(jsg::Lock& js, jsg::JsValue value) {
  auto object = KJ_REQUIRE_NONNULL(value.tryCast<jsg::JsObject>());
  return KJ_REQUIRE_NONNULL(object.tryUnwrapAs<JsRpcPromise>(js));
}

jsg::JsFunction getRpcFunction(jsg::Lock& js,
    Fetcher& fetcher,
    kj::StringPtr name,
    kj::Maybe<kj::StringPtr> child = kj::none) {
  auto method = KJ_REQUIRE_NONNULL(fetcher.getRpcMethodForTestOnly(js, kj::str(name)));
  KJ_IF_SOME(part, child) {
    method = KJ_REQUIRE_NONNULL(method->getProperty(js, kj::str(part)));
  }
  auto& handler = KJ_REQUIRE_NONNULL(js.tryGetTypeHandler<jsg::Ref<JsRpcProperty>>());
  return KJ_REQUIRE_NONNULL(
      jsg::JsValue(handler.wrap(js, kj::mv(method))).tryCast<jsg::JsFunction>());
}

KJ_TEST("ambiguous actor RPC disconnect is retried") {
  auto io = kj::setupAsyncIo();
  capnp::MallocMessageBuilder flagsMessage;
  RetryTestState state;
  PausingTimerChannel timer;
  TestFixture receiver(makeReceiverParams(io.waitScope));
  TestFixture sender(makeSenderParams(io.waitScope, makeRetryFlags(flagsMessage), timer, state));

  sender.runInIoContext([&](const TestFixture::Environment& env) {
    auto fetcher = makeRetryFetcher(env, receiver, state, FailurePattern::AMBIGUOUS, 1);
    auto function = getRpcFunction(env.js, *fetcher, "echo"_kj);
    auto result = function.call(env.js, env.js.undefined(), env.js.num(42));
    auto checked = env.js.toPromise(result).then(env.js, [](jsg::Lock& js, jsg::Value value) {
      KJ_EXPECT(jsg::JsValue(value.getHandle(js)).strictEquals(js.num(42)));
    });
    return env.context.awaitJs(env.js, kj::mv(checked)).attach(kj::mv(fetcher));
  });

  KJ_ASSERT(state.metadata.size() == 2);
  KJ_EXPECT(state.metadata[0].nonce == state.metadata[1].nonce);
  KJ_EXPECT(state.metadata[0].isRetry == IsActorRetry::NO);
  KJ_EXPECT(state.metadata[1].isRetry == IsActorRetry::YES);
  KJ_ASSERT(state.countSubrequests.size() == 2);
  KJ_EXPECT(state.countSubrequests[0] == CountSubrequest::YES);
  KJ_EXPECT(state.countSubrequests[1] == CountSubrequest::NO);
  KJ_EXPECT(state.acceptedRetries == 1);
  KJ_EXPECT(state.observedRetries == 1);
  KJ_EXPECT(state.observedAttempts == 2);
  KJ_EXPECT(state.finalizedFailureClassifications == 1);
  KJ_ASSERT(state.outcomes.size() == 1);
  KJ_EXPECT(state.outcomes[0] == ActorRetryOutcome::RECOVERED);
  KJ_EXPECT(state.rejectedReservations == 0);
  // A reserved call counts toward demand too.
  KJ_EXPECT(state.lastReservationBytes != kj::none);
  KJ_EXPECT(state.lastTrackedBytes == state.lastReservationBytes);
  // The payload is released at native success, before the call reenters the isolate.
  KJ_EXPECT(KJ_ASSERT_NONNULL(state.replayMemoryBytesAtOutcome) == 0);
  KJ_EXPECT(state.replayMemoryBytes == 0);
}

KJ_TEST("successful actor RPC keeps its first-attempt result pipeline alive") {
  auto io = kj::setupAsyncIo();
  capnp::MallocMessageBuilder flagsMessage;
  RetryTestState state;
  PausingTimerChannel timer;
  HoldingTimerChannel childTimer;
  TestFixture receiver(makeReceiverParams(io.waitScope, childTimer));
  TestFixture sender(makeSenderParams(io.waitScope, makeRetryFlags(flagsMessage), timer, state));

  sender.runInIoContext([&](const TestFixture::Environment& env) {
    auto fetcher = makeRetryFetcher(env, receiver, state, FailurePattern::AMBIGUOUS, 0);
    auto function = getRpcFunction(env.js, *fetcher, "makeChild"_kj);
    auto parentValue = function.call(env.js, env.js.undefined());
    auto parentObject = KJ_REQUIRE_NONNULL(parentValue.tryCast<jsg::JsObject>());
    auto parent = KJ_REQUIRE_NONNULL(parentObject.tryUnwrapAs<JsRpcPromise>(env.js));
    auto childMethod = KJ_REQUIRE_NONNULL(parent->getProperty(env.js, kj::str("makeChild")));
    auto& handler = KJ_REQUIRE_NONNULL(env.js.tryGetTypeHandler<jsg::Ref<JsRpcProperty>>());
    auto childFunction = KJ_REQUIRE_NONNULL(
        jsg::JsValue(handler.wrap(env.js, kj::mv(childMethod))).tryCast<jsg::JsFunction>());
    auto childValue = childFunction.call(env.js, env.js.undefined());

    auto parentSettled = env.context.awaitJs(
        env.js, env.js.toPromise(parentValue).then(env.js, [&childTimer](jsg::Lock&, jsg::Value) {
      childTimer.release();
    }));
    auto childSettled = env.context.awaitJs(
        env.js, env.js.toPromise(childValue).then(env.js, [](jsg::Lock& js, jsg::Value value) {
      auto stub = jsg::JsValue(value.getHandle(js));
      auto method = KJ_REQUIRE_NONNULL(KJ_REQUIRE_NONNULL(stub.tryCast<jsg::JsObject>())
                                           .get(js, "answer"_kj)
                                           .tryCast<jsg::JsFunction>());
      return js.toPromise(method.call(js, stub)).then(js, [](jsg::Lock& js, jsg::Value answer) {
        KJ_EXPECT(jsg::JsValue(answer.getHandle(js)).strictEquals(js.num(42)));
      });
    }));
    return kj::joinPromises(kj::arr(kj::mv(parentSettled), kj::mv(childSettled)))
        .attach(kj::mv(parent), kj::mv(fetcher));
  });

  KJ_EXPECT(state.acceptedRetries == 0);
  KJ_EXPECT(state.observedRetries == 0);
  KJ_EXPECT(state.replayMemoryBytes == 0);
}

// A retryable() method's duplicate session relies on this: a retry replays only the top-level
// call, so a call on its result runs once even when the method runs twice.
KJ_TEST("calls on an actor RPC result are never retry-eligible") {
  auto io = kj::setupAsyncIo();
  capnp::MallocMessageBuilder flagsMessage;
  RetryTestState state;
  PausingTimerChannel timer;
  TestFixture receiver(makeReceiverParams(io.waitScope));
  TestFixture sender(makeSenderParams(io.waitScope, makeRetryFlags(flagsMessage), timer, state));

  sender.runInIoContext([&](const TestFixture::Environment& env) {
    auto fetcher = makeRetryFetcher(env, receiver, state, FailurePattern::AMBIGUOUS, 0);
    auto parentValue =
        getRpcFunction(env.js, *fetcher, "makeChild"_kj).call(env.js, env.js.undefined());
    auto parent = KJ_REQUIRE_NONNULL(
        KJ_REQUIRE_NONNULL(parentValue.tryCast<jsg::JsObject>()).tryUnwrapAs<JsRpcPromise>(env.js));

    // A call through the pending result.
    auto answerMethod = KJ_REQUIRE_NONNULL(parent->getProperty(env.js, kj::str("answer")));
    auto& handler = KJ_REQUIRE_NONNULL(env.js.tryGetTypeHandler<jsg::Ref<JsRpcProperty>>());
    auto answerFunction = KJ_REQUIRE_NONNULL(
        jsg::JsValue(handler.wrap(env.js, kj::mv(answerMethod))).tryCast<jsg::JsFunction>());
    auto pipelinedValue = answerFunction.call(env.js, env.js.undefined());
    auto pipelined = env.context.awaitJs(
        env.js, env.js.toPromise(pipelinedValue).then(env.js, [](jsg::Lock& js, jsg::Value answer) {
      KJ_EXPECT(jsg::JsValue(answer.getHandle(js)).strictEquals(js.num(42)));
    }));

    // A call on the stub the result resolves to.
    auto onStub = env.context.awaitJs(
        env.js, env.js.toPromise(parentValue).then(env.js, [](jsg::Lock& js, jsg::Value value) {
      auto stub = jsg::JsValue(value.getHandle(js));
      auto method = KJ_REQUIRE_NONNULL(KJ_REQUIRE_NONNULL(stub.tryCast<jsg::JsObject>())
                                           .get(js, "answer"_kj)
                                           .tryCast<jsg::JsFunction>());
      return js.toPromise(method.call(js, stub)).then(js, [](jsg::Lock& js, jsg::Value answer) {
        KJ_EXPECT(jsg::JsValue(answer.getHandle(js)).strictEquals(js.num(42)));
      });
    }));
    return kj::joinPromises(kj::arr(kj::mv(pipelined), kj::mv(onStub)))
        .attach(kj::mv(parent), kj::mv(fetcher));
  });

  // Only the top-level call is an actor call attempt. The pipelined call is observed as not
  // retryable, and the call on the returned stub is not an actor call at all.
  KJ_EXPECT(state.metadata.size() == 1);
  KJ_ASSERT(state.observedTargetRetryability.size() == 2);
  KJ_EXPECT(state.observedTargetRetryability[0] == ActorCallTargetRetryable::YES);
  KJ_EXPECT(state.observedTargetRetryability[1] == ActorCallTargetRetryable::NO);
}

KJ_TEST("successful actor RPC keeps its replacement result pipeline alive") {
  auto io = kj::setupAsyncIo();
  capnp::MallocMessageBuilder flagsMessage;
  RetryTestState state;
  PausingTimerChannel timer;
  HoldingTimerChannel childTimer;
  TestFixture receiver(makeReceiverParams(io.waitScope, childTimer));
  TestFixture sender(makeSenderParams(io.waitScope, makeRetryFlags(flagsMessage), timer, state));

  auto replacementStarted = kj::newPromiseAndFulfiller<void>();
  state.replacementStarted = kj::mv(replacementStarted.fulfiller);

  sender.runInIoContext([&](const TestFixture::Environment& env) {
    auto fetcher =
        makeRetryFetcher(env, receiver, state, FailurePattern::AMBIGUOUS, 1, Replacement::DEFERRED);
    auto function = getRpcFunction(env.js, *fetcher, "makeChild"_kj);
    auto parentValue = function.call(env.js, env.js.undefined());
    auto parentObject = KJ_REQUIRE_NONNULL(parentValue.tryCast<jsg::JsObject>());
    auto parent = KJ_REQUIRE_NONNULL(parentObject.tryUnwrapAs<JsRpcPromise>(env.js));

    auto parentSettled = env.context.awaitJs(
        env.js, env.js.toPromise(parentValue).then(env.js, [&childTimer](jsg::Lock&, jsg::Value) {
      childTimer.release();
    }));
    auto commitReplacement = env.context.awaitIo(env.js, kj::mv(replacementStarted.promise),
        [parent = parent.addRef(), &receiver, &state](jsg::Lock& js) mutable {
      auto childValue = callChild(js, *parent);
      KJ_ASSERT_NONNULL(state.replacementFulfiller)->fulfill(receiver.makeWorkerEntrypoint());
      state.replacementFulfiller = kj::none;
      return js.toPromise(childValue).then(js, [](jsg::Lock& js, jsg::Value value) {
        KJ_EXPECT(jsg::JsValue(value.getHandle(js)).strictEquals(js.num(42)));
      });
    });
    auto childSettled = env.context.awaitJs(env.js, kj::mv(commitReplacement));
    return kj::joinPromises(kj::arr(kj::mv(parentSettled), kj::mv(childSettled)))
        .attach(kj::mv(parent), kj::mv(fetcher));
  });

  KJ_EXPECT(state.acceptedRetries == 1);
  KJ_EXPECT(state.observedRetries == 1);
  KJ_ASSERT(state.outcomes.size() == 1);
  KJ_EXPECT(state.outcomes[0] == ActorRetryOutcome::RECOVERED);
  KJ_EXPECT(state.replayMemoryBytes == 0);
}

KJ_TEST("not-delivered actor RPC disconnect retries with a new token") {
  auto io = kj::setupAsyncIo();
  capnp::MallocMessageBuilder flagsMessage;
  RetryTestState state;
  PausingTimerChannel timer;
  TestFixture receiver(makeReceiverParams(io.waitScope));
  TestFixture sender(makeSenderParams(io.waitScope, makeRetryFlags(flagsMessage), timer, state));

  sender.runInIoContext([&](const TestFixture::Environment& env) {
    auto fetcher = makeRetryFetcher(env, receiver, state, FailurePattern::NOT_DELIVERED, 1);
    auto function = getRpcFunction(env.js, *fetcher, "echo"_kj);
    auto result = function.call(env.js, env.js.undefined(), env.js.num(42));
    auto checked = env.js.toPromise(result).then(env.js, [](jsg::Lock& js, jsg::Value value) {
      KJ_EXPECT(jsg::JsValue(value.getHandle(js)).strictEquals(js.num(42)));
    });
    return env.context.awaitJs(env.js, kj::mv(checked)).attach(kj::mv(fetcher));
  });

  KJ_ASSERT(state.metadata.size() == 2);
  KJ_EXPECT(state.metadata[0].nonce != state.metadata[1].nonce);
  KJ_EXPECT(state.metadata[0].isRetry == IsActorRetry::NO);
  KJ_EXPECT(state.metadata[1].isRetry == IsActorRetry::NO);
  KJ_EXPECT(state.acceptedRetries == 1);
  KJ_EXPECT(state.observedRetries == 1);
  KJ_EXPECT(state.observedAttempts == 2);
  KJ_ASSERT(state.outcomes.size() == 1);
  KJ_EXPECT(state.outcomes[0] == ActorRetryOutcome::RECOVERED);
  KJ_EXPECT(state.replayMemoryBytes == 0);
}

KJ_TEST("using the result pipeline before disconnect prevents an actor RPC retry") {
  auto io = kj::setupAsyncIo();
  capnp::MallocMessageBuilder flagsMessage;
  RetryTestState state;
  PausingTimerChannel timer;
  TestFixture receiver(makeReceiverParams(io.waitScope));
  TestFixture sender(makeSenderParams(io.waitScope, makeRetryFlags(flagsMessage), timer, state));

  sender.runInIoContext([&](const TestFixture::Environment& env) {
    auto fetcher = makeRetryFetcher(env, receiver, state, FailurePattern::AMBIGUOUS, 1);
    auto function = getRpcFunction(env.js, *fetcher, "echo"_kj);
    auto parentValue = function.call(env.js, env.js.undefined(), env.js.num(42));
    auto parentObject = KJ_REQUIRE_NONNULL(parentValue.tryCast<jsg::JsObject>());
    auto parent = KJ_REQUIRE_NONNULL(parentObject.tryUnwrapAs<JsRpcPromise>(env.js));

    auto childValue = callChild(env.js, *parent);
    KJ_EXPECT(state.replayMemoryBytes == 0);

    auto expectRejected = [&](jsg::JsValue value) {
      return env.context.awaitJs(env.js, expectDisconnect(env.js, value));
    };
    return kj::joinPromises(kj::arr(expectRejected(parentValue), expectRejected(childValue)))
        .attach(kj::mv(parent), kj::mv(fetcher));
  });

  KJ_EXPECT(state.metadata.size() == 1);
  KJ_EXPECT(state.acceptedRetries == 0);
  KJ_EXPECT(state.observedRetries == 0);
  KJ_EXPECT(state.committedAttempts == 1);
  KJ_EXPECT(state.outcomes.empty());
  KJ_EXPECT(state.replayMemoryBytes == 0);
}

KJ_TEST("using the result pipeline during backoff prevents an actor RPC retry") {
  auto io = kj::setupAsyncIo();
  capnp::MallocMessageBuilder flagsMessage;
  RetryTestState state;
  PausingTimerChannel timer(1);
  TestFixture receiver(makeReceiverParams(io.waitScope));
  TestFixture sender(makeSenderParams(io.waitScope, makeRetryFlags(flagsMessage), timer, state));

  sender.runInIoContext([&](const TestFixture::Environment& env) {
    auto fetcher = makeRetryFetcher(env, receiver, state, FailurePattern::AMBIGUOUS, 1);
    auto function = getRpcFunction(env.js, *fetcher, "echo"_kj);
    auto parentValue = function.call(env.js, env.js.undefined(), env.js.num(42));
    auto parentObject = KJ_REQUIRE_NONNULL(parentValue.tryCast<jsg::JsObject>());
    auto parent = KJ_REQUIRE_NONNULL(parentObject.tryUnwrapAs<JsRpcPromise>(env.js));

    auto parentRejected = env.context.awaitJs(env.js, expectDisconnect(env.js, parentValue));
    auto commitDuringBackoff = env.context.awaitIo(env.js, timer.onBackoffStarted(),
        [parent = parent.addRef(), &state](jsg::Lock& js) mutable {
      KJ_EXPECT(state.pendingFailureClassifications == 1);
      auto childValue = callChild(js, *parent);
      KJ_EXPECT(state.replayMemoryBytes == 0);
      return expectDisconnect(js, childValue);
    });
    auto childRejected = env.context.awaitJs(env.js, kj::mv(commitDuringBackoff));
    return kj::joinPromises(kj::arr(kj::mv(parentRejected), kj::mv(childRejected)))
        .attach(kj::mv(parent), kj::mv(fetcher));
  });

  KJ_EXPECT(state.metadata.size() == 1);
  KJ_EXPECT(state.acceptedRetries == 1);
  KJ_EXPECT(state.observedRetries == 0);
  KJ_EXPECT(state.committedAttempts == 1);
  KJ_EXPECT(state.finalizedFailureClassifications == 1);
  KJ_EXPECT(state.outcomes.empty());
  KJ_EXPECT(state.replayMemoryBytes == 0);
}

KJ_TEST("using the result pipeline after one retry records unable-to-retry") {
  auto io = kj::setupAsyncIo();
  capnp::MallocMessageBuilder flagsMessage;
  RetryTestState state;
  PausingTimerChannel timer(2);
  TestFixture receiver(makeReceiverParams(io.waitScope));
  TestFixture sender(makeSenderParams(io.waitScope, makeRetryFlags(flagsMessage), timer, state));

  sender.runInIoContext([&](const TestFixture::Environment& env) {
    auto fetcher = makeRetryFetcher(env, receiver, state, FailurePattern::AMBIGUOUS, 2);
    auto function = getRpcFunction(env.js, *fetcher, "echo"_kj);
    auto parentValue = function.call(env.js, env.js.undefined(), env.js.num(42));
    auto parentObject = KJ_REQUIRE_NONNULL(parentValue.tryCast<jsg::JsObject>());
    auto parent = KJ_REQUIRE_NONNULL(parentObject.tryUnwrapAs<JsRpcPromise>(env.js));

    auto parentRejected = env.context.awaitJs(env.js, expectDisconnect(env.js, parentValue));
    auto commitDuringBackoff = env.context.awaitIo(
        env.js, timer.onBackoffStarted(), [parent = parent.addRef()](jsg::Lock& js) mutable {
      return expectDisconnect(js, callChild(js, *parent));
    });
    auto childRejected = env.context.awaitJs(env.js, kj::mv(commitDuringBackoff));
    return kj::joinPromises(kj::arr(kj::mv(parentRejected), kj::mv(childRejected)))
        .attach(kj::mv(parent), kj::mv(fetcher));
  });

  KJ_EXPECT(state.metadata.size() == 2);
  KJ_EXPECT(state.acceptedRetries == 2);
  KJ_EXPECT(state.observedRetries == 1);
  KJ_EXPECT(state.committedAttempts == 1);
  KJ_EXPECT(state.finalizedFailureClassifications == 2);
  KJ_ASSERT(state.outcomes.size() == 1);
  KJ_EXPECT(state.outcomes[0] == ActorRetryOutcome::UNABLE_TO_RETRY);
  KJ_EXPECT(state.replayMemoryBytes == 0);
}

KJ_TEST("claim rejection after pipeline commitment preserves the original disconnect") {
  auto io = kj::setupAsyncIo();
  capnp::MallocMessageBuilder flagsMessage;
  RetryTestState state;
  PausingTimerChannel timer;
  TestFixture receiver(makeReceiverParams(io.waitScope));
  TestFixture sender(makeSenderParams(io.waitScope, makeRetryFlags(flagsMessage), timer, state));

  auto replacementStarted = kj::newPromiseAndFulfiller<void>();
  state.replacementStarted = kj::mv(replacementStarted.fulfiller);

  sender.runInIoContext([&](const TestFixture::Environment& env) {
    auto fetcher =
        makeRetryFetcher(env, receiver, state, FailurePattern::AMBIGUOUS, 1, Replacement::DEFERRED);
    auto function = getRpcFunction(env.js, *fetcher, "echo"_kj);
    auto parentValue = function.call(env.js, env.js.undefined(), env.js.num(42));
    auto parentObject = KJ_REQUIRE_NONNULL(parentValue.tryCast<jsg::JsObject>());
    auto parent = KJ_REQUIRE_NONNULL(parentObject.tryUnwrapAs<JsRpcPromise>(env.js));

    auto parentRejected = env.context.awaitJs(env.js, expectDisconnect(env.js, parentValue));
    auto commitReplacement = env.context.awaitIo(env.js, kj::mv(replacementStarted.promise),
        [parent = parent.addRef(), &state](jsg::Lock& js) mutable {
      auto childValue = callChild(js, *parent);
      auto rejection = KJ_EXCEPTION(FAILED, "retry claim rejected");
      rejection.setDetail(jsg::ACTOR_RETRY_CLAIM_REJECTED_DETAIL_ID, kj::heapArray<kj::byte>(0));
      KJ_ASSERT_NONNULL(state.replacementFulfiller)->reject(kj::mv(rejection));
      state.replacementFulfiller = kj::none;
      return expectDisconnect(js, childValue);
    });
    auto childRejected = env.context.awaitJs(env.js, kj::mv(commitReplacement));
    return kj::joinPromises(kj::arr(kj::mv(parentRejected), kj::mv(childRejected)))
        .attach(kj::mv(parent), kj::mv(fetcher));
  });

  KJ_EXPECT(state.metadata.size() == 2);
  KJ_EXPECT(state.acceptedRetries == 1);
  KJ_EXPECT(state.observedRetries == 1);
  KJ_EXPECT(state.committedAttempts == 1);
  KJ_ASSERT(state.outcomes.size() == 1);
  KJ_EXPECT(state.outcomes[0] == ActorRetryOutcome::CLAIM_REJECTED);
  KJ_EXPECT(state.replayMemoryBytes == 0);
}

KJ_TEST("claim rejection breaks session pipelines with a disconnect") {
  auto io = kj::setupAsyncIo();
  auto session =
      kj::refcounted<JsRpcSessionCustomEvent>(JsRpcSessionCustomEvent::WORKER_RPC_EVENT_TYPE);
  auto cap = session->getCap();
  auto request = cap.callRequest();
  request.setMethodName("echo");
  auto parent = request.send();
  auto childRequest = parent.getCallPipeline().callRequest();
  childRequest.setMethodName("child");
  auto child = childRequest.send();

  auto rejection = KJ_EXCEPTION(FAILED, "retry claim rejected");
  rejection.setDetail(jsg::ACTOR_RETRY_CLAIM_REJECTED_DETAIL_ID, kj::heapArray<kj::byte>(0));
  session->failed(rejection);

  auto childFailure =
      KJ_ASSERT_NONNULL(kj::runCatchingExceptions([&] { child.wait(io.waitScope); }));
  KJ_EXPECT(childFailure.getType() == kj::Exception::Type::DISCONNECTED, childFailure);
  KJ_EXPECT(childFailure.getDetail(jsg::ACTOR_RETRY_CLAIM_REJECTED_DETAIL_ID) != kj::none);
  auto parentFailure =
      KJ_ASSERT_NONNULL(kj::runCatchingExceptions([&] { parent.wait(io.waitScope); }));
  KJ_EXPECT(parentFailure.getType() == kj::Exception::Type::DISCONNECTED, parentFailure);
  KJ_EXPECT(parentFailure.getDetail(jsg::ACTOR_RETRY_CLAIM_REJECTED_DETAIL_ID) != kj::none);
}

KJ_TEST("dropping a pipeline-used replacement records actor RPC retry cancellation") {
  auto io = kj::setupAsyncIo();
  capnp::MallocMessageBuilder flagsMessage;
  RetryTestState state;
  PausingTimerChannel timer;
  TestFixture receiver(makeReceiverParams(io.waitScope));
  TestFixture sender(makeSenderParams(io.waitScope, makeRetryFlags(flagsMessage), timer, state));

  auto replacementStarted = kj::newPromiseAndFulfiller<void>();
  state.replacementStarted = kj::mv(replacementStarted.fulfiller);

  sender.runInIoContext([&](const TestFixture::Environment& env) {
    auto fetcher =
        makeRetryFetcher(env, receiver, state, FailurePattern::AMBIGUOUS, 1, Replacement::HANGING);
    auto function = getRpcFunction(env.js, *fetcher, "echo"_kj);
    auto parentValue = function.call(env.js, env.js.undefined(), env.js.num(42));
    auto parentObject = KJ_REQUIRE_NONNULL(parentValue.tryCast<jsg::JsObject>());
    auto parent = KJ_REQUIRE_NONNULL(parentObject.tryUnwrapAs<JsRpcPromise>(env.js));

    // Commit to the hanging replacement attempt, then let the context end with the call in flight.
    auto commitToReplacement = env.context.awaitIo(env.js, kj::mv(replacementStarted.promise),
        [parent = parent.addRef()](jsg::Lock& js) mutable { callChild(js, *parent); });
    return env.context.awaitJs(env.js, kj::mv(commitToReplacement))
        .attach(kj::mv(parent), kj::mv(fetcher));
  });

  KJ_EXPECT(state.metadata.size() == 2);
  KJ_EXPECT(state.acceptedRetries == 1);
  KJ_EXPECT(state.observedRetries == 1);
  KJ_ASSERT(state.outcomes.size() == 1);
  KJ_EXPECT(state.outcomes[0] == ActorRetryOutcome::CANCELED);
  KJ_EXPECT(state.replayMemoryBytes == 0);
}

KJ_TEST("failed replay memory reservation disables actor RPC retries") {
  auto io = kj::setupAsyncIo();
  capnp::MallocMessageBuilder flagsMessage;
  RetryTestState state;
  state.replayReservationLimit = 0;
  PausingTimerChannel timer;
  TestFixture receiver(makeReceiverParams(io.waitScope));
  TestFixture sender(makeSenderParams(io.waitScope, makeRetryFlags(flagsMessage), timer, state));

  sender.runInIoContext([&](const TestFixture::Environment& env) {
    auto fetcher = makeRetryFetcher(env, receiver, state, FailurePattern::AMBIGUOUS, 1);
    auto function = getRpcFunction(env.js, *fetcher, "echo"_kj);
    auto rejected =
        expectDisconnect(env.js, function.call(env.js, env.js.undefined(), env.js.num(42)));
    return env.context.awaitJs(env.js, kj::mv(rejected)).attach(kj::mv(fetcher));
  });

  KJ_ASSERT(state.metadata.size() == 1);
  KJ_EXPECT(state.metadata[0].retryGateEnabled == ActorRetryGateEnabled::NO);
  KJ_EXPECT(state.reservationAttempts == 1);
  KJ_EXPECT(state.rejectedReservations == 1);
  KJ_EXPECT(state.acceptedRetries == 0);
  KJ_EXPECT(state.observedRetries == 0);
  KJ_EXPECT(state.pendingFailureClassifications == 0);
  KJ_EXPECT(state.replayMemoryBytes == 0);
}

KJ_TEST("actor RPC does not retry a delivered disconnect") {
  auto io = kj::setupAsyncIo();
  capnp::MallocMessageBuilder flagsMessage;
  RetryTestState state;
  PausingTimerChannel timer;
  TestFixture receiver(makeReceiverParams(io.waitScope));
  TestFixture sender(makeSenderParams(io.waitScope, makeRetryFlags(flagsMessage), timer, state));

  sender.runInIoContext([&](const TestFixture::Environment& env) {
    auto fetcher = makeRetryFetcher(env, receiver, state, FailurePattern::DELIVERED, 1);
    auto function = getRpcFunction(env.js, *fetcher, "echo"_kj);
    auto rejected =
        expectDisconnect(env.js, function.call(env.js, env.js.undefined(), env.js.num(42)));
    return env.context.awaitJs(env.js, kj::mv(rejected)).attach(kj::mv(fetcher));
  });

  KJ_EXPECT(state.metadata.size() == 1);
  KJ_EXPECT(state.acceptedRetries == 0);
  KJ_EXPECT(state.observedRetries == 0);
  KJ_EXPECT(state.outcomes.empty());
  KJ_EXPECT(state.pendingFailureClassifications == 0);
  KJ_EXPECT(state.finalizedFailureClassifications == 1);
  KJ_EXPECT(state.replayMemoryBytes == 0);
}

KJ_TEST("dropping an actor RPC promise during backoff releases retry state") {
  auto io = kj::setupAsyncIo();
  capnp::MallocMessageBuilder flagsMessage;
  RetryTestState state;
  PausingTimerChannel timer(1);
  TestFixture receiver(makeReceiverParams(io.waitScope));
  TestFixture sender(makeSenderParams(io.waitScope, makeRetryFlags(flagsMessage), timer, state));

  sender.runInIoContext([&](const TestFixture::Environment& env) {
    auto fetcher = makeRetryFetcher(env, receiver, state, FailurePattern::AMBIGUOUS, 1);
    auto function = getRpcFunction(env.js, *fetcher, "echo"_kj);
    function.call(env.js, env.js.undefined(), env.js.num(42));
    auto backoffStarted = env.context.awaitIo(env.js, timer.onBackoffStarted());
    return env.context.awaitJs(env.js, kj::mv(backoffStarted)).attach(kj::mv(fetcher));
  });

  KJ_EXPECT(state.metadata.size() == 1);
  KJ_EXPECT(state.acceptedRetries == 1);
  KJ_EXPECT(state.observedRetries == 0);
  KJ_EXPECT(state.outcomes.empty());
  KJ_EXPECT(state.pendingFailureClassifications == 0);
  KJ_EXPECT(state.finalizedFailureClassifications == 1);
  KJ_EXPECT(state.replayMemoryBytes == 0);
}

KJ_TEST("disposing a pending actor RPC promise cancels its attempt") {
  auto io = kj::setupAsyncIo();
  capnp::MallocMessageBuilder flagsMessage;
  RetryTestState state;
  PausingTimerChannel timer;
  TestFixture receiver(makeReceiverParams(io.waitScope));
  TestFixture sender(
      makeSenderParams(io.waitScope, makeDisposeCancelsFlags(flagsMessage), timer, state));
  auto attemptStarted = kj::newPromiseAndFulfiller<void>();
  state.replacementStarted = kj::mv(attemptStarted.fulfiller);

  sender.runInIoContext([&](const TestFixture::Environment& env) {
    // The first attempt connects to a session that never delivers the call.
    auto fetcher =
        makeRetryFetcher(env, receiver, state, FailurePattern::AMBIGUOUS, 0, Replacement::HANGING);
    auto function = getRpcFunction(env.js, *fetcher, "echo"_kj);
    auto value = function.call(env.js, env.js.undefined(), env.js.num(42));
    auto promise = unwrapJsRpcPromise(env.js, value);

    auto rejected = env.context.awaitJs(env.js, expectDisposed(env.js, value));
    auto disposed = env.context.awaitIo(env.js, kj::mv(attemptStarted.promise),
        [promise = promise.addRef()](jsg::Lock& js) mutable { promise->dispose(js); });
    return kj::joinPromises(
        kj::arr(env.context.awaitJs(env.js, kj::mv(disposed)), kj::mv(rejected)))
        .attach(kj::mv(promise), kj::mv(fetcher));
  });

  KJ_EXPECT(state.metadata.size() == 1);
  KJ_EXPECT(state.canceledReplacementSessions == 1);
  KJ_EXPECT(state.acceptedRetries == 0);
  KJ_EXPECT(state.observedRetries == 0);
  KJ_EXPECT(state.replayMemoryBytes == 0);
}

KJ_TEST("disposing an actor RPC promise during backoff cancels the call without retrying") {
  auto io = kj::setupAsyncIo();
  capnp::MallocMessageBuilder flagsMessage;
  RetryTestState state;
  PausingTimerChannel timer(1);
  TestFixture receiver(makeReceiverParams(io.waitScope));
  TestFixture sender(
      makeSenderParams(io.waitScope, makeDisposeCancelsFlags(flagsMessage), timer, state));

  sender.runInIoContext([&](const TestFixture::Environment& env) {
    auto fetcher = makeRetryFetcher(env, receiver, state, FailurePattern::AMBIGUOUS, 1);
    auto function = getRpcFunction(env.js, *fetcher, "echo"_kj);
    auto value = function.call(env.js, env.js.undefined(), env.js.num(42));
    auto promise = unwrapJsRpcPromise(env.js, value);

    auto rejected = env.context.awaitJs(env.js, expectDisposed(env.js, value));
    // Finishing the backoff after disposing must not start the retry, which would succeed.
    auto disposed = env.context.awaitIo(env.js, timer.onBackoffStarted(),
        [promise = promise.addRef(), &timer](jsg::Lock& js) mutable {
      promise->dispose(js);
      timer.resumeBackoff();
    });
    return kj::joinPromises(
        kj::arr(env.context.awaitJs(env.js, kj::mv(disposed)), kj::mv(rejected)))
        .attach(kj::mv(promise), kj::mv(fetcher));
  });

  KJ_EXPECT(state.metadata.size() == 1);
  KJ_EXPECT(state.acceptedRetries == 1);
  KJ_EXPECT(state.observedRetries == 0);
  KJ_EXPECT(state.replayMemoryBytes == 0);
}

KJ_TEST("disposing an actor RPC promise as its first attempt fails does not accept a retry") {
  auto io = kj::setupAsyncIo();
  capnp::MallocMessageBuilder flagsMessage;
  RetryTestState state;
  PausingTimerChannel timer;
  TestFixture receiver(makeReceiverParams(io.waitScope));
  TestFixture sender(
      makeSenderParams(io.waitScope, makeDisposeCancelsFlags(flagsMessage), timer, state));
  auto failureObserved = kj::newPromiseAndFulfiller<void>();
  state.failureObserved = kj::mv(failureObserved.fulfiller);

  sender.runInIoContext([&](const TestFixture::Environment& env) {
    // Register `awaitIo` before starting the call so `dispose()` runs after the first attempt
    // settles natively, but before `handleFailedJsRpcCallAttempt()` processes the failure.
    auto targetPromise = kj::heap<kj::Maybe<JsRpcPromise&>>();
    auto disposed = env.context.awaitIo(env.js, kj::mv(failureObserved.promise),
        [targetPromise = targetPromise.get()](
            jsg::Lock& js) { KJ_REQUIRE_NONNULL(*targetPromise).dispose(js); });
    auto fetcher = makeRetryFetcher(env, receiver, state, FailurePattern::AMBIGUOUS, 1);
    auto function = getRpcFunction(env.js, *fetcher, "echo"_kj);
    auto value = function.call(env.js, env.js.undefined(), env.js.num(42));
    auto promise = unwrapJsRpcPromise(env.js, value);
    *targetPromise = *promise;
    auto rejected = env.context.awaitJs(env.js, expectDisposed(env.js, value));
    return kj::joinPromises(
        kj::arr(env.context.awaitJs(env.js, kj::mv(disposed)), kj::mv(rejected)))
        .attach(kj::mv(targetPromise), kj::mv(promise), kj::mv(fetcher));
  });

  KJ_EXPECT(state.metadata.size() == 1);
  KJ_EXPECT(state.acceptedRetries == 0);
  KJ_EXPECT(state.observedRetries == 0);
  KJ_EXPECT(state.outcomes.empty());
  KJ_EXPECT(state.pendingFailureClassifications == 0);
  KJ_EXPECT(state.finalizedFailureClassifications == 1);
  KJ_EXPECT(state.replayMemoryBytes == 0);
}

KJ_TEST("disposing an actor RPC promise as its retry succeeds records cancellation") {
  auto io = kj::setupAsyncIo();
  capnp::MallocMessageBuilder flagsMessage;
  RetryTestState state;
  PausingTimerChannel timer;
  TestFixture receiver(makeReceiverParams(io.waitScope));
  TestFixture sender(
      makeSenderParams(io.waitScope, makeDisposeCancelsFlags(flagsMessage), timer, state));
  auto successObserved = kj::newPromiseAndFulfiller<void>();
  state.successObserved = kj::mv(successObserved.fulfiller);

  sender.runInIoContext([&](const TestFixture::Environment& env) {
    auto fetcher = makeRetryFetcher(env, receiver, state, FailurePattern::AMBIGUOUS, 1);
    auto function = getRpcFunction(env.js, *fetcher, "echo"_kj);
    auto value = function.call(env.js, env.js.undefined(), env.js.num(42));
    auto promise = unwrapJsRpcPromise(env.js, value);
    // `recordSuccess()` fires when the retry resolves natively, before `awaitJsRpcCallAttempt()`
    // reenters JS. Disposing here must reject with AbortError and record CANCELED, not RECOVERED.
    auto disposed = env.context.awaitIo(env.js, kj::mv(successObserved.promise),
        [promise = promise.addRef()](jsg::Lock& js) mutable { promise->dispose(js); });
    auto rejected = env.context.awaitJs(env.js, expectDisposed(env.js, value));
    return kj::joinPromises(
        kj::arr(env.context.awaitJs(env.js, kj::mv(disposed)), kj::mv(rejected)))
        .attach(kj::mv(promise), kj::mv(fetcher));
  });

  KJ_EXPECT(state.metadata.size() == 2);
  KJ_EXPECT(state.acceptedRetries == 1);
  KJ_EXPECT(state.observedRetries == 1);
  KJ_ASSERT(state.outcomes.size() == 1);
  KJ_EXPECT(state.outcomes[0] == ActorRetryOutcome::CANCELED);
  KJ_EXPECT(state.pendingFailureClassifications == 0);
  KJ_EXPECT(state.finalizedFailureClassifications == 1);
  KJ_EXPECT(state.replayMemoryBytes == 0);
}

KJ_TEST("actor RPC property reads retry on a fresh session") {
  auto io = kj::setupAsyncIo();
  capnp::MallocMessageBuilder flagsMessage;
  RetryTestState state;
  PausingTimerChannel timer;
  TestFixture receiver(makeReceiverParams(io.waitScope));
  TestFixture sender(makeSenderParams(io.waitScope, makeRetryFlags(flagsMessage), timer, state));

  sender.runInIoContext([&](const TestFixture::Environment& env) {
    auto fetcher = makeRetryFetcher(env, receiver, state, FailurePattern::AMBIGUOUS, 1);
    auto property = KJ_REQUIRE_NONNULL(fetcher->getRpcMethodForTestOnly(env.js, kj::str("value")));
    auto& handler = KJ_REQUIRE_NONNULL(env.js.tryGetTypeHandler<jsg::Ref<JsRpcProperty>>());
    auto value = jsg::JsValue(handler.wrap(env.js, kj::mv(property)));
    auto checked = env.js.toPromise(value).then(env.js, [](jsg::Lock& js, jsg::Value value) {
      KJ_EXPECT(jsg::JsValue(value.getHandle(js)).strictEquals(js.num(42)));
    });
    return env.context.awaitJs(env.js, kj::mv(checked)).attach(kj::mv(fetcher));
  });

  KJ_ASSERT(state.metadata.size() == 2);
  KJ_EXPECT(state.metadata[0].nonce == state.metadata[1].nonce);
  KJ_EXPECT(state.metadata[1].isRetry == IsActorRetry::YES);
  KJ_EXPECT(state.acceptedRetries == 1);
  KJ_EXPECT(state.observedRetries == 1);
  KJ_ASSERT(state.outcomes.size() == 1);
  KJ_EXPECT(state.outcomes[0] == ActorRetryOutcome::RECOVERED);
  KJ_EXPECT(state.replayMemoryBytes == 0);
}

KJ_TEST("argument-free actor RPC reserves memory for retained metadata") {
  auto io = kj::setupAsyncIo();
  capnp::MallocMessageBuilder flagsMessage;
  RetryTestState state;
  state.replayReservationLimit = 0;
  PausingTimerChannel timer;
  TestFixture receiver(makeReceiverParams(io.waitScope));
  TestFixture sender(makeSenderParams(io.waitScope, makeRetryFlags(flagsMessage), timer, state));
  constexpr auto METHOD_NAME =
      "a_long_actor_rpc_method_name_that_must_be_included_in_the_replay_memory_reservation"_kj;

  sender.runInIoContext([&](const TestFixture::Environment& env) {
    auto fetcher = makeRetryFetcher(env, receiver, state, FailurePattern::AMBIGUOUS, 1);
    auto function = getRpcFunction(env.js, *fetcher, METHOD_NAME);
    auto rejected = expectDisconnect(env.js, function.call(env.js, env.js.undefined()));
    return env.context.awaitJs(env.js, kj::mv(rejected)).attach(kj::mv(fetcher));
  });

  KJ_EXPECT(state.reservationAttempts == 1);
  KJ_EXPECT(KJ_ASSERT_NONNULL(state.lastReservationBytes) > METHOD_NAME.size());
  // A rejected call tracks the bytes it tried to reserve.
  KJ_EXPECT(state.lastTrackedBytes == state.lastReservationBytes);
  KJ_EXPECT(state.replayMemoryBytes == 0);
}

KJ_TEST("rejected actor RPC promise does not retain its request observer") {
  auto io = kj::setupAsyncIo();
  capnp::MallocMessageBuilder flagsMessage;
  RetryTestState state;
  PausingTimerChannel timer;
  TestFixture receiver(makeReceiverParams(io.waitScope));
  TestFixture sender(makeSenderParams(io.waitScope, makeRetryFlags(flagsMessage), timer, state));

  sender.runInIoContext([&](const TestFixture::Environment& env) {
    auto fetcher = makeRetryFetcher(env, receiver, state, FailurePattern::DELIVERED, 1);
    auto global = jsg::JsObject(env.js.v8Context()->Global());
    auto& handler = KJ_REQUIRE_NONNULL(env.js.tryGetTypeHandler<jsg::Ref<Fetcher>>());
    global.set(env.js, "fetcher"_kj, jsg::JsValue(handler.wrap(env.js, fetcher.addRef())));
    KJ_DEFER(global.delete_(env.js, "fetcher"_kj));
    auto rejected = jsg::NonModuleScript::compile(env.js,
        "globalThis.retainedRejectedRpc = fetcher.echo(42); retainedRejectedRpc"_kj,
        "jsrpc-call-retry-test.js"_kj)
                        .runAndReturn(env.js);
    return env.context.awaitJs(env.js, expectDisconnect(env.js, rejected)).attach(kj::mv(fetcher));
  });

  KJ_EXPECT(state.activeRequestObservers == 0);
}

// Fulfills `done` once the receiver's request has finished. Actor requests are never aborted as
// hung, so a pinned session keeps this request, and its observer, alive.
class ReceiverRequestObserver final: public RequestObserver {
 public:
  explicit ReceiverRequestObserver(kj::Own<kj::PromiseFulfiller<void>> done): done(kj::mv(done)) {}
  ~ReceiverRequestObserver() noexcept(false) {
    done->fulfill();
  }

 private:
  kj::Own<kj::PromiseFulfiller<void>> done;
};

// Pipelining on the call commits its attempt, so the retry state keeps the original pipeline.
// Both promises stay referenced while the test waits for the receiver's request to finish.
KJ_TEST("rejected actor RPC promise releases its committed result pipeline") {
  auto io = kj::setupAsyncIo();
  capnp::MallocMessageBuilder flagsMessage;
  RetryTestState state;
  PausingTimerChannel timer;
  HoldingTimerChannel receiverTimer;
  auto receiverDone = kj::newPromiseAndFulfiller<void>();
  auto receiverParams = makeReceiverParams(io.waitScope, receiverTimer);
  receiverParams.actorId = Worker::Actor::Id(kj::str("failing-receiver"));
  receiverParams.actorClassName = "FailingReceiver"_kj;
  kj::Maybe<kj::Own<kj::PromiseFulfiller<void>>> receiverDoneFulfiller =
      kj::mv(receiverDone.fulfiller);
  receiverParams.requestObserverFactory = kj::Function<kj::Own<RequestObserver>()>(
      [&receiverDoneFulfiller]() -> kj::Own<RequestObserver> {
    KJ_IF_SOME(fulfiller, receiverDoneFulfiller) {
      auto observer = kj::refcounted<ReceiverRequestObserver>(kj::mv(fulfiller));
      receiverDoneFulfiller = kj::none;
      return observer;
    }
    KJ_FAIL_REQUIRE("receiver handled more than one request");
  });
  TestFixture receiver(kj::mv(receiverParams));
  TestFixture sender(makeSenderParams(io.waitScope, makeRetryFlags(flagsMessage), timer, state));
  auto receiverWaiting = receiverTimer.onWaitStarted();

  sender.runInIoContext([&](const TestFixture::Environment& env) {
    auto fetcher = makeRetryFetcher(env, receiver, state, FailurePattern::AMBIGUOUS, 0);
    auto function = getRpcFunction(env.js, *fetcher, "pendingFailure"_kj);
    auto parentValue = function.call(env.js, env.js.undefined());
    auto parentObject = KJ_REQUIRE_NONNULL(parentValue.tryCast<jsg::JsObject>());
    auto parent = KJ_REQUIRE_NONNULL(parentObject.tryUnwrapAs<JsRpcPromise>(env.js));
    auto childValue = callChild(env.js, *parent);
    auto childObject = KJ_REQUIRE_NONNULL(childValue.tryCast<jsg::JsObject>());
    auto child = KJ_REQUIRE_NONNULL(childObject.tryUnwrapAs<JsRpcPromise>(env.js));

    auto expectRejection = [&](jsg::JsValue value) {
      return env.context.awaitJs(
          env.js, env.js.toPromise(value).then(env.js, [](jsg::Lock&, jsg::Value) {
        KJ_FAIL_ASSERT("rejected actor RPC unexpectedly succeeded");
      }, [](jsg::Lock& js, jsg::Value error) {
        auto message = jsg::JsValue(error.getHandle(js)).toString(js);
        KJ_EXPECT(message == "Error: boom"_kj, message);
      }));
    };
    auto parentRejected = expectRejection(parentValue);
    auto childRejected = expectRejection(childValue);
    auto failReceiver =
        kj::mv(receiverWaiting).then([&receiverTimer]() { receiverTimer.release(); });
    auto settled = kj::joinPromisesFailFast(
        kj::arr(kj::mv(parentRejected), kj::mv(childRejected), kj::mv(failReceiver)));
    auto ended =
        io.provider->getTimer().timeoutAfter(10 * kj::SECONDS, kj::mv(receiverDone.promise));
    return settled.then([ended = kj::mv(ended)]() mutable {
      return kj::mv(ended);
    }).attach(kj::mv(parent), kj::mv(child), kj::mv(fetcher));
  });

  KJ_EXPECT(state.committedAttempts == 1);
  KJ_EXPECT(state.replayMemoryBytes == 0);
}

KJ_TEST("actor RPC retry failures preserve the asynchronous caller stack") {
  auto io = kj::setupAsyncIo();
  capnp::MallocMessageBuilder flagsMessage;
  RetryTestState state;
  PausingTimerChannel timer;
  TestFixture receiver(makeReceiverParams(io.waitScope));
  TestFixture sender(makeSenderParams(io.waitScope, makeRetryFlags(flagsMessage), timer, state));

  sender.runInIoContext([&](const TestFixture::Environment& env) {
    auto fetcher = makeRetryFetcher(env, receiver, state, FailurePattern::DELIVERED, 1);
    auto global = jsg::JsObject(env.js.v8Context()->Global());
    auto& handler = KJ_REQUIRE_NONNULL(env.js.tryGetTypeHandler<jsg::Ref<Fetcher>>());
    global.set(env.js, "fetcher"_kj, jsg::JsValue(handler.wrap(env.js, fetcher.addRef())));
    KJ_DEFER(global.delete_(env.js, "fetcher"_kj));
    auto result = jsg::NonModuleScript::compile(env.js, R"JS(
      async function rpcCaller() {
        await fetcher.echo(42);
      }
      rpcCaller().catch(error => {
        if (!error.stack.includes("rpcCaller")) throw new Error(error.stack);
      });
    )JS"_kj,
        "jsrpc-call-retry-stack-test.js"_kj)
                      .runAndReturn(env.js);
    return env.context.awaitJs(env.js, env.js.toPromise(result)).attach(kj::mv(fetcher));
  });
}

KJ_TEST("configured retry count limits actor RPC retries") {
  auto io = kj::setupAsyncIo();
  capnp::MallocMessageBuilder flagsMessage;
  RetryTestState state;
  PausingTimerChannel timer;
  TestFixture receiver(makeReceiverParams(io.waitScope));
  TestFixture sender(makeSenderParams(io.waitScope, makeRetryFlags(flagsMessage), timer, state));

  sender.runInIoContext([&](const TestFixture::Environment& env) {
    auto fetcher = makeRetryFetcher(env, receiver, state, FailurePattern::AMBIGUOUS, 3,
        Replacement::RECEIVER, UserDefinedRetryPolicy{.maxRetries = 1});
    auto function = getRpcFunction(env.js, *fetcher, "echo"_kj);
    auto rejected =
        expectDisconnect(env.js, function.call(env.js, env.js.undefined(), env.js.num(42)));
    return env.context.awaitJs(env.js, kj::mv(rejected)).attach(kj::mv(fetcher));
  });

  KJ_EXPECT(state.metadata.size() == 2);
  KJ_EXPECT(state.acceptedRetries == 1);
  KJ_ASSERT(state.outcomes.size() == 1);
  KJ_EXPECT(state.outcomes[0] == ActorRetryOutcome::ATTEMPTS_EXHAUSTED);
  KJ_EXPECT(state.replayMemoryBytes == 0);
}

KJ_TEST("a nested actor RPC reserves its parent property and name before retrying") {
  auto io = kj::setupAsyncIo();
  capnp::MallocMessageBuilder flagsMessage;
  RetryTestState state;
  PausingTimerChannel timer;
  TestFixture receiver(makeReceiverParams(io.waitScope));
  TestFixture sender(makeSenderParams(io.waitScope, makeRetryFlags(flagsMessage), timer, state));

  // Measure the direct call so the boundary doesn't depend on the layout of the retry state.
  state.replayReservationLimit = 0;
  sender.runInIoContext([&](const TestFixture::Environment& env) {
    auto fetcher = makeRetryFetcher(env, receiver, state, FailurePattern::AMBIGUOUS, 1);
    auto function = getRpcFunction(env.js, *fetcher, "echo"_kj);
    auto result = function.call(env.js, env.js.undefined(), env.js.num(41));
    return env.context.awaitJs(env.js, expectDisconnect(env.js, result));
  });
  auto nestedBytes =
      KJ_REQUIRE_NONNULL(state.lastReservationBytes) + sizeof(JsRpcProperty) + "nested"_kj.size();
  // The fixture disconnects the first attempt recorded in metadata.
  state.metadata.clear();
  state.replayReservationLimit = nestedBytes - 1;
  sender.runInIoContext([&](const TestFixture::Environment& env) {
    auto fetcher = makeRetryFetcher(env, receiver, state, FailurePattern::AMBIGUOUS, 1);
    auto function = getRpcFunction(env.js, *fetcher, "nested"_kj, "echo"_kj);
    auto result = function.call(env.js, env.js.undefined(), env.js.num(41));
    return env.context.awaitJs(env.js, expectDisconnect(env.js, result));
  });
  KJ_EXPECT(state.lastReservationBytes == nestedBytes);
  KJ_EXPECT(state.rejectedReservations == 2);
  KJ_EXPECT(state.acceptedRetries == 0);

  state.metadata.clear();
  state.replayReservationLimit = nestedBytes;
  sender.runInIoContext([&](const TestFixture::Environment& env) {
    auto fetcher = makeRetryFetcher(env, receiver, state, FailurePattern::AMBIGUOUS, 1);
    auto function = getRpcFunction(env.js, *fetcher, "nested"_kj, "echo"_kj);
    auto result = function.call(env.js, env.js.undefined(), env.js.num(41));
    auto checked = env.js.toPromise(result).then(env.js, [](jsg::Lock& js, jsg::Value value) {
      // Calling the top-level echo instead would return 41.
      KJ_EXPECT(jsg::JsValue(value.getHandle(js)).strictEquals(js.num(42)));
    });
    return env.context.awaitJs(env.js, kj::mv(checked));
  });

  KJ_ASSERT(state.metadata.size() == 2);
  KJ_EXPECT(state.metadata[0].nonce == state.metadata[1].nonce);
  KJ_EXPECT(state.acceptedRetries == 1);
  KJ_EXPECT(state.reservationAttempts == 3);
  KJ_EXPECT(state.lastTrackedBytes == state.lastReservationBytes);
  KJ_EXPECT(state.replayMemoryBytes == 0);
}

KJ_TEST("zero configured retries disables nested actor RPC retries") {
  auto io = kj::setupAsyncIo();
  capnp::MallocMessageBuilder flagsMessage;
  RetryTestState state;
  PausingTimerChannel timer;
  TestFixture receiver(makeReceiverParams(io.waitScope));
  TestFixture sender(makeSenderParams(io.waitScope, makeRetryFlags(flagsMessage), timer, state));

  sender.runInIoContext([&](const TestFixture::Environment& env) {
    auto fetcher = makeRetryFetcher(env, receiver, state, FailurePattern::AMBIGUOUS, 1,
        Replacement::RECEIVER, UserDefinedRetryPolicy{.maxRetries = 0});
    auto function = getRpcFunction(env.js, *fetcher, "nested"_kj, "echo"_kj);
    auto rejected =
        expectDisconnect(env.js, function.call(env.js, env.js.undefined(), env.js.num(42)));
    return env.context.awaitJs(env.js, kj::mv(rejected)).attach(kj::mv(fetcher));
  });

  KJ_ASSERT(state.metadata.size() == 1);
  KJ_EXPECT(state.metadata[0].retryGateEnabled == ActorRetryGateEnabled::YES);
  KJ_EXPECT(state.acceptedRetries == 0);
  KJ_EXPECT(state.observedRetries == 0);
  // A call that can never retry uses neither the replay budget nor demand.
  KJ_EXPECT(state.reservationAttempts == 0);
  KJ_EXPECT(state.lastTrackedBytes == kj::none);
  KJ_EXPECT(state.replayMemoryBytes == 0);
}

KJ_TEST("configured retry timeout sets the actor RPC retry deadline") {
  auto io = kj::setupAsyncIo();
  capnp::MallocMessageBuilder flagsMessage;
  RetryTestState state;
  RetryTimeoutTimerChannel timer;
  TestFixture receiver(makeReceiverParams(io.waitScope));
  TestFixture sender(makeSenderParams(io.waitScope, makeRetryFlags(flagsMessage), timer, state));

  auto replacementStarted = kj::newPromiseAndFulfiller<void>();
  state.replacementStarted = kj::mv(replacementStarted.fulfiller);
  constexpr auto RETRY_TIMEOUT = 1234 * kj::MILLISECONDS;

  sender.runInIoContext([&](const TestFixture::Environment& env) {
    auto fetcher = makeRetryFetcher(env, receiver, state, FailurePattern::AMBIGUOUS, 1,
        Replacement::HANGING, UserDefinedRetryPolicy{.timeout = RETRY_TIMEOUT});
    auto function = getRpcFunction(env.js, *fetcher, "echo"_kj);
    auto result = function.call(env.js, env.js.undefined(), env.js.num(42));
    auto object = KJ_REQUIRE_NONNULL(result.tryCast<jsg::JsObject>());
    auto promise = KJ_REQUIRE_NONNULL(object.tryUnwrapAs<JsRpcPromise>(env.js));
    auto started = env.context.awaitIo(env.js, kj::mv(replacementStarted.promise));
    return env.context.awaitJs(env.js, kj::mv(started)).attach(kj::mv(promise), kj::mv(fetcher));
  });

  KJ_EXPECT(
      KJ_ASSERT_NONNULL(timer.getRetryDeadline()) == kj::origin<kj::TimePoint>() + RETRY_TIMEOUT);
}

KJ_TEST("actor RPC first attempt is not cancelled by the retry timeout") {
  auto io = kj::setupAsyncIo();
  capnp::MallocMessageBuilder flagsMessage;
  RetryTestState state;
  RetryTimeoutTimerChannel timer;
  timer.expire();
  TestFixture receiver(makeReceiverParams(io.waitScope));
  TestFixture sender(makeSenderParams(io.waitScope, makeRetryFlags(flagsMessage), timer, state));

  sender.runInIoContext([&](const TestFixture::Environment& env) {
    auto fetcher = makeRetryFetcher(env, receiver, state, FailurePattern::AMBIGUOUS, 0);
    auto function = getRpcFunction(env.js, *fetcher, "echo"_kj);
    auto result = function.call(env.js, env.js.undefined(), env.js.num(42));
    auto checked = env.js.toPromise(result).then(env.js, [](jsg::Lock& js, jsg::Value value) {
      KJ_EXPECT(jsg::JsValue(value.getHandle(js)).strictEquals(js.num(42)));
    });
    return env.context.awaitJs(env.js, kj::mv(checked)).attach(kj::mv(fetcher));
  });

  KJ_EXPECT(state.metadata.size() == 1);
  KJ_EXPECT(state.outcomes.size() == 0);
}

KJ_TEST("actor RPC retry in flight at the retry timeout fails with the original disconnect") {
  auto io = kj::setupAsyncIo();
  capnp::MallocMessageBuilder flagsMessage;
  RetryTestState state;
  RetryTimeoutTimerChannel timer;
  TestFixture receiver(makeReceiverParams(io.waitScope));
  TestFixture sender(makeSenderParams(io.waitScope, makeRetryFlags(flagsMessage), timer, state));

  auto replacementStarted = kj::newPromiseAndFulfiller<void>();
  state.replacementStarted = kj::mv(replacementStarted.fulfiller);

  sender.runInIoContext([&](const TestFixture::Environment& env) {
    auto fetcher =
        makeRetryFetcher(env, receiver, state, FailurePattern::AMBIGUOUS, 1, Replacement::HANGING);
    auto function = getRpcFunction(env.js, *fetcher, "echo"_kj);
    auto rejected =
        expectDisconnect(env.js, function.call(env.js, env.js.undefined(), env.js.num(42)));
    auto expired = replacementStarted.promise.then([&timer]() { timer.expire(); });
    return kj::joinPromisesFailFast(
        kj::arr(env.context.awaitJs(env.js, kj::mv(rejected)), kj::mv(expired)))
        .attach(kj::mv(fetcher));
  });

  KJ_EXPECT(state.metadata.size() == 2);
  KJ_EXPECT(state.acceptedRetries == 1);
  KJ_ASSERT(state.outcomes.size() == 1);
  KJ_EXPECT(state.outcomes[0] == ActorRetryOutcome::RETRY_BUDGET_EXHAUSTED);
  KJ_EXPECT(state.replayMemoryBytes == 0);
}

KJ_TEST("retry timeout cancels a pipeline-used actor RPC retry and its pipelined calls") {
  auto io = kj::setupAsyncIo();
  capnp::MallocMessageBuilder flagsMessage;
  RetryTestState state;
  RetryTimeoutTimerChannel timer;
  TestFixture receiver(makeReceiverParams(io.waitScope));
  TestFixture sender(makeSenderParams(io.waitScope, makeRetryFlags(flagsMessage), timer, state));

  auto replacementStarted = kj::newPromiseAndFulfiller<void>();
  state.replacementStarted = kj::mv(replacementStarted.fulfiller);
  auto replacementCanceled = kj::newPromiseAndFulfiller<void>();
  state.replacementCanceled = kj::mv(replacementCanceled.fulfiller);

  sender.runInIoContext([&](const TestFixture::Environment& env) {
    auto fetcher =
        makeRetryFetcher(env, receiver, state, FailurePattern::AMBIGUOUS, 1, Replacement::HANGING);
    auto function = getRpcFunction(env.js, *fetcher, "echo"_kj);
    auto parentValue = function.call(env.js, env.js.undefined(), env.js.num(42));
    auto parentObject = KJ_REQUIRE_NONNULL(parentValue.tryCast<jsg::JsObject>());
    auto parent = KJ_REQUIRE_NONNULL(parentObject.tryUnwrapAs<JsRpcPromise>(env.js));

    auto parentRejected = env.context.awaitJs(env.js, expectDisconnect(env.js, parentValue));
    auto commitThenExpire = env.context.awaitIo(env.js, kj::mv(replacementStarted.promise),
        [parent = parent.addRef(), &timer](jsg::Lock& js) mutable {
      auto childRejected = expectDisconnect(js, callChild(js, *parent));
      timer.expire();
      return childRejected;
    });
    auto childRejected = env.context.awaitJs(env.js, kj::mv(commitThenExpire));
    return kj::joinPromises(
        kj::arr(kj::mv(parentRejected), kj::mv(childRejected), kj::mv(replacementCanceled.promise)))
        .attach(kj::mv(parent), kj::mv(fetcher));
  });

  KJ_EXPECT(state.metadata.size() == 2);
  KJ_EXPECT(state.acceptedRetries == 1);
  KJ_ASSERT(state.outcomes.size() == 1);
  KJ_EXPECT(state.outcomes[0] == ActorRetryOutcome::RETRY_BUDGET_EXHAUSTED);
  KJ_EXPECT(state.canceledReplacementSessions == 1);
  KJ_EXPECT(state.replayMemoryBytes == 0);
}

KJ_TEST("retry timeout cancels an established actor RPC session with a pending call") {
  auto io = kj::setupAsyncIo();
  capnp::MallocMessageBuilder flagsMessage;
  RetryTestState state;
  RetryTimeoutTimerChannel timer;
  HoldingTimerChannel receiverTimer;
  TestFixture receiver(makeReceiverParams(io.waitScope, receiverTimer));
  TestFixture sender(makeSenderParams(io.waitScope, makeRetryFlags(flagsMessage), timer, state));

  auto replacementStarted = kj::newPromiseAndFulfiller<void>();
  state.replacementStarted = kj::mv(replacementStarted.fulfiller);
  auto replacementCanceled = kj::newPromiseAndFulfiller<void>();
  state.replacementCanceled = kj::mv(replacementCanceled.fulfiller);
  auto receiverWaiting = receiverTimer.onWaitStarted();

  sender.runInIoContext([&](const TestFixture::Environment& env) {
    auto fetcher = makeRetryFetcher(env, receiver, state, FailurePattern::AMBIGUOUS, 1);
    auto function = getRpcFunction(env.js, *fetcher, "pendingChild"_kj);
    auto parentValue = function.call(env.js, env.js.undefined());
    auto parentObject = KJ_REQUIRE_NONNULL(parentValue.tryCast<jsg::JsObject>());
    auto parent = KJ_REQUIRE_NONNULL(parentObject.tryUnwrapAs<JsRpcPromise>(env.js));

    auto parentRejected = env.context.awaitJs(env.js, expectDisconnect(env.js, parentValue));
    auto commitReplacement = env.context.awaitIo(env.js, kj::mv(replacementStarted.promise),
        [parent = parent.addRef()](
            jsg::Lock& js) mutable { return expectDisconnect(js, callChild(js, *parent)); });
    auto childRejected = env.context.awaitJs(env.js, kj::mv(commitReplacement));
    auto expireAfterDelivery = kj::mv(receiverWaiting).then([&timer]() { timer.expire(); });
    return kj::joinPromisesFailFast(
        kj::arr(kj::mv(parentRejected), kj::mv(childRejected), kj::mv(expireAfterDelivery),
            kj::mv(replacementCanceled.promise)))
        .attach(kj::mv(parent), kj::mv(fetcher));
  });

  KJ_EXPECT(state.metadata.size() == 2);
  KJ_EXPECT(state.acceptedRetries == 1);
  KJ_ASSERT(state.outcomes.size() == 1);
  KJ_EXPECT(state.outcomes[0] == ActorRetryOutcome::RETRY_BUDGET_EXHAUSTED);
  KJ_EXPECT(state.canceledReplacementSessions == 1);
  KJ_EXPECT(state.replayMemoryBytes == 0);
}

jsg::Promise<void> expectEcho42(jsg::Lock& js, jsg::JsValue result) {
  return js.toPromise(result).then(js, [](jsg::Lock& js, jsg::Value value) {
    KJ_EXPECT(jsg::JsValue(value.getHandle(js)).strictEquals(js.num(42)));
  });
}

KJ_TEST("actor RPC starts the retry timeout after the output gate wait") {
  auto io = kj::setupAsyncIo();
  capnp::MallocMessageBuilder flagsMessage;
  RetryTestState state;
  RetryTimeoutTimerChannel timer;
  TestFixture receiver(makeReceiverParams(io.waitScope));
  TestFixture sender(
      makeActorSenderParams(io.waitScope, makeRetryFlags(flagsMessage), timer, state));
  const auto retryTimeout = ActorRetryPolicy::systemDefault().timeout();
  // Longer than the retry timeout, so a timeout that included it would allow no retry.
  const auto gateWait = retryTimeout + 1 * kj::SECONDS;

  sender.runInIoContext([&](const TestFixture::Environment& env) {
    auto gate = kj::newPromiseAndFulfiller<void>();
    auto gateBlocker =
        env.context.getActorOrThrow().getOutputGate().lockWhile(kj::mv(gate.promise), nullptr);
    auto fetcher = makeRetryFetcher(env, receiver, state, FailurePattern::AMBIGUOUS, 1);
    auto function = getRpcFunction(env.js, *fetcher, "echo"_kj);
    auto checked = expectEcho42(env.js, function.call(env.js, env.js.undefined(), env.js.num(42)));
    timer.advance(gateWait);
    gate.fulfiller->fulfill();
    return env.context.awaitJs(env.js, kj::mv(checked))
        .attach(kj::mv(fetcher), kj::mv(gateBlocker), kj::mv(gate.fulfiller));
  });

  KJ_EXPECT(state.metadata.size() == 2);
  KJ_ASSERT(state.outcomes.size() == 1);
  KJ_EXPECT(state.outcomes[0] == ActorRetryOutcome::RECOVERED);
  KJ_EXPECT(KJ_ASSERT_NONNULL(timer.getRetryDeadline()) ==
      kj::origin<kj::TimePoint>() + gateWait + retryTimeout);
}

KJ_TEST("actor RPC retries do not wait for the output gate") {
  auto io = kj::setupAsyncIo();
  capnp::MallocMessageBuilder flagsMessage;
  RetryTestState state;
  PausingTimerChannel timer;
  TestFixture receiver(makeReceiverParams(io.waitScope));
  TestFixture sender(
      makeActorSenderParams(io.waitScope, makeRetryFlags(flagsMessage), timer, state));

  sender.runInIoContext([&](const TestFixture::Environment& env) {
    auto fetcher = makeRetryFetcher(env, receiver, state, FailurePattern::AMBIGUOUS, 1);
    auto function = getRpcFunction(env.js, *fetcher, "echo"_kj);
    auto checked = expectEcho42(env.js, function.call(env.js, env.js.undefined(), env.js.num(42)));
    // Locked after the call starts, so only later waits are held back. The gate is released only
    // once the call succeeds, so a retry that waited for it would never complete.
    auto gate = kj::newPromiseAndFulfiller<void>();
    auto gateBlocker =
        env.context.getActorOrThrow().getOutputGate().lockWhile(kj::mv(gate.promise), nullptr);
    return env.context.awaitJs(env.js, kj::mv(checked))
        .then([fulfiller = kj::mv(gate.fulfiller), gateBlocker = kj::mv(gateBlocker)]() mutable {
      fulfiller->fulfill();
      return kj::mv(gateBlocker);
    }).attach(kj::mv(fetcher));
  });

  KJ_EXPECT(state.metadata.size() == 2);
  KJ_ASSERT(state.outcomes.size() == 1);
  KJ_EXPECT(state.outcomes[0] == ActorRetryOutcome::RECOVERED);
}

// Asserts that a disconnected actor RPC call never entered retry handling.
void expectNoRetry(const RetryTestState& state) {
  KJ_EXPECT(state.acceptedRetries == 0);
  KJ_EXPECT(state.observedRetries == 0);
  KJ_EXPECT(state.outcomes.empty());
  KJ_EXPECT(state.pendingFailureClassifications == 0);
  KJ_EXPECT(state.reservationAttempts == 0);
  KJ_EXPECT(state.replayMemoryBytes == 0);
}

KJ_TEST("actor RPC does not retry a call with a non-replayable payload") {
  auto io = kj::setupAsyncIo();
  capnp::MallocMessageBuilder flagsMessage;
  RetryTestState state;
  state.allowSingleUseClients = true;
  state.expectedPayload = ActorCallPayloadReplayable::NO;
  PausingTimerChannel timer;
  TestFixture receiver(makeReceiverParams(io.waitScope));
  TestFixture sender(makeSenderParams(io.waitScope, makeRetryFlags(flagsMessage), timer, state));

  sender.runInIoContext([&](const TestFixture::Environment& env) {
    auto fetcher = makeRetryFetcher(env, receiver, state, FailurePattern::AMBIGUOUS, 1);
    auto function = getRpcFunction(env.js, *fetcher, "echo"_kj);
    // A function is passed as a stub bound to the first attempt's session.
    auto callback =
        jsg::NonModuleScript::compile(env.js, "(() => {})"_kj, "jsrpc-call-retry-test.js"_kj)
            .runAndReturn(env.js);
    auto rejected = expectDisconnect(env.js, function.call(env.js, env.js.undefined(), callback));
    return env.context.awaitJs(env.js, kj::mv(rejected)).attach(kj::mv(fetcher));
  });

  KJ_EXPECT(state.singleUseClients == 1);
  KJ_EXPECT(state.metadata.empty());
  expectNoRetry(state);
}

KJ_TEST("actor RPC retry inside blockConcurrencyWhile() completes") {
  auto io = kj::setupAsyncIo();
  capnp::MallocMessageBuilder flagsMessage;
  RetryTestState state;
  PausingTimerChannel timer;
  TestFixture receiver(makeReceiverParams(io.waitScope));
  TestFixture sender(
      makeActorSenderParams(io.waitScope, makeRetryFlags(flagsMessage), timer, state));

  sender.runInIoContext([&](const TestFixture::Environment& env) {
    auto fetcher = makeRetryFetcher(env, receiver, state, FailurePattern::AMBIGUOUS, 1);
    // blockConcurrencyWhile() does not accept a void result.
    auto blocked = env.context.blockConcurrencyWhile(
        env.js, [fetcher = fetcher.addRef()](jsg::Lock& js) mutable {
      auto function = getRpcFunction(js, *fetcher, "echo"_kj);
      return expectEcho42(js, function.call(js, js.undefined(), js.num(42)))
          .then(js, [](jsg::Lock&) { return true; });
    });
    return env.context.awaitJs(env.js, kj::mv(blocked)).ignoreResult().attach(kj::mv(fetcher));
  });

  KJ_EXPECT(state.metadata.size() == 2);
  KJ_ASSERT(state.outcomes.size() == 1);
  KJ_EXPECT(state.outcomes[0] == ActorRetryOutcome::RECOVERED);
  KJ_EXPECT(state.replayMemoryBytes == 0);
}

// Resolves once `value` settles with an RPC stub that has been disposed.
jsg::Promise<void> expectDisposedStub(jsg::Lock& js, jsg::JsValue value) {
  return js.toPromise(value).then(js, [](jsg::Lock& js, jsg::Value result) {
    auto stub = jsg::JsValue(result.getHandle(js));
    auto answer = KJ_REQUIRE_NONNULL(KJ_REQUIRE_NONNULL(stub.tryCast<jsg::JsObject>())
                                         .get(js, "answer"_kj)
                                         .tryCast<jsg::JsFunction>());
    return js.toPromise(answer.call(js, stub)).then(js, [](jsg::Lock&, jsg::Value) {
      KJ_FAIL_ASSERT("disposed RPC result is still usable");
    }, [](jsg::Lock& js, jsg::Value error) {
      auto message = jsg::JsValue(error.getHandle(js)).toString(js);
      KJ_EXPECT(message.contains("disposed"), message);
    });
  });
}

KJ_TEST("disposing an actor RPC promise before failure disposes the retried result") {
  auto io = kj::setupAsyncIo();
  capnp::MallocMessageBuilder flagsMessage;
  RetryTestState state;
  PausingTimerChannel timer;
  TestFixture receiver(makeReceiverParams(io.waitScope));
  TestFixture sender(makeSenderParams(io.waitScope, makeRetryFlags(flagsMessage), timer, state));

  sender.runInIoContext([&](const TestFixture::Environment& env) {
    auto fetcher = makeRetryFetcher(env, receiver, state, FailurePattern::AMBIGUOUS, 1);
    auto function = getRpcFunction(env.js, *fetcher, "makeChild"_kj);
    auto value = function.call(env.js, env.js.undefined());
    auto object = KJ_REQUIRE_NONNULL(value.tryCast<jsg::JsObject>());
    auto promise = KJ_REQUIRE_NONNULL(object.tryUnwrapAs<JsRpcPromise>(env.js));
    promise->dispose(env.js);
    return env.context.awaitJs(env.js, expectDisposedStub(env.js, value))
        .attach(kj::mv(promise), kj::mv(fetcher));
  });

  KJ_EXPECT(state.metadata.size() == 2);
  KJ_ASSERT(state.outcomes.size() == 1);
  KJ_EXPECT(state.outcomes[0] == ActorRetryOutcome::RECOVERED);
  KJ_EXPECT(state.replayMemoryBytes == 0);
}

KJ_TEST("disposing an actor RPC promise during backoff disposes the retried result") {
  auto io = kj::setupAsyncIo();
  capnp::MallocMessageBuilder flagsMessage;
  RetryTestState state;
  PausingTimerChannel timer(1);
  TestFixture receiver(makeReceiverParams(io.waitScope));
  TestFixture sender(makeSenderParams(io.waitScope, makeRetryFlags(flagsMessage), timer, state));

  sender.runInIoContext([&](const TestFixture::Environment& env) {
    auto fetcher = makeRetryFetcher(env, receiver, state, FailurePattern::AMBIGUOUS, 1);
    auto function = getRpcFunction(env.js, *fetcher, "makeChild"_kj);
    auto value = function.call(env.js, env.js.undefined());
    auto object = KJ_REQUIRE_NONNULL(value.tryCast<jsg::JsObject>());
    auto promise = KJ_REQUIRE_NONNULL(object.tryUnwrapAs<JsRpcPromise>(env.js));

    auto disposeDuringBackoff = env.context.awaitIo(env.js, timer.onBackoffStarted(),
        [promise = promise.addRef(), &timer, &state](jsg::Lock& js) mutable {
      promise->dispose(js);
      // The retry still needs its payload.
      KJ_EXPECT(state.replayMemoryBytes > 0);
      timer.resumeBackoff();
    });
    return kj::joinPromises(kj::arr(env.context.awaitJs(env.js, kj::mv(disposeDuringBackoff)),
                                env.context.awaitJs(env.js, expectDisposedStub(env.js, value))))
        .attach(kj::mv(promise), kj::mv(fetcher));
  });

  KJ_EXPECT(state.metadata.size() == 2);
  KJ_ASSERT(state.outcomes.size() == 1);
  KJ_EXPECT(state.outcomes[0] == ActorRetryOutcome::RECOVERED);
  KJ_EXPECT(state.replayMemoryBytes == 0);
}

KJ_TEST("disposing an actor RPC promise after pipeline commitment disposes the result") {
  auto io = kj::setupAsyncIo();
  capnp::MallocMessageBuilder flagsMessage;
  RetryTestState state;
  PausingTimerChannel timer;
  HoldingTimerChannel childTimer;
  TestFixture receiver(makeReceiverParams(io.waitScope, childTimer));
  TestFixture sender(makeSenderParams(io.waitScope, makeRetryFlags(flagsMessage), timer, state));

  auto replacementStarted = kj::newPromiseAndFulfiller<void>();
  state.replacementStarted = kj::mv(replacementStarted.fulfiller);

  sender.runInIoContext([&](const TestFixture::Environment& env) {
    auto fetcher =
        makeRetryFetcher(env, receiver, state, FailurePattern::AMBIGUOUS, 1, Replacement::DEFERRED);
    auto function = getRpcFunction(env.js, *fetcher, "makeChild"_kj);
    auto parentValue = function.call(env.js, env.js.undefined());
    auto parentObject = KJ_REQUIRE_NONNULL(parentValue.tryCast<jsg::JsObject>());
    auto parent = KJ_REQUIRE_NONNULL(parentObject.tryUnwrapAs<JsRpcPromise>(env.js));

    auto parentSettled = env.context.awaitJs(
        env.js, expectDisposedStub(env.js, parentValue).then(env.js, [&childTimer](jsg::Lock&) {
      childTimer.release();
    }));
    auto commitThenDispose = env.context.awaitIo(env.js, kj::mv(replacementStarted.promise),
        [parent = parent.addRef(), &receiver, &state](jsg::Lock& js) mutable {
      auto childValue = callChild(js, *parent);
      KJ_EXPECT(state.replayMemoryBytes == 0);
      parent->dispose(js);
      KJ_ASSERT_NONNULL(state.replacementFulfiller)->fulfill(receiver.makeWorkerEntrypoint());
      state.replacementFulfiller = kj::none;
      return expectEcho42(js, childValue);
    });
    auto childSettled = env.context.awaitJs(env.js, kj::mv(commitThenDispose));
    return kj::joinPromises(kj::arr(kj::mv(parentSettled), kj::mv(childSettled)))
        .attach(kj::mv(parent), kj::mv(fetcher));
  });

  KJ_EXPECT(state.metadata.size() == 2);
  KJ_EXPECT(state.committedAttempts == 1);
  KJ_ASSERT(state.outcomes.size() == 1);
  KJ_EXPECT(state.outcomes[0] == ActorRetryOutcome::RECOVERED);
  KJ_EXPECT(state.replayMemoryBytes == 0);
}

KJ_TEST("concurrent actor RPC calls through one Fetcher retry independently") {
  auto io = kj::setupAsyncIo();
  capnp::MallocMessageBuilder flagsMessage;
  RetryTestState state;
  PausingTimerChannel timer;
  TestFixture receiver(makeReceiverParams(io.waitScope));
  TestFixture sender(makeSenderParams(io.waitScope, makeRetryFlags(flagsMessage), timer, state));

  sender.runInIoContext([&](const TestFixture::Environment& env) {
    // Only the first attempt fails, so only the first call retries.
    auto fetcher = makeRetryFetcher(env, receiver, state, FailurePattern::AMBIGUOUS, 1);
    auto function = getRpcFunction(env.js, *fetcher, "echo"_kj);
    auto expectEcho = [&](double value) {
      auto result = function.call(env.js, env.js.undefined(), env.js.num(value));
      return env.context.awaitJs(
          env.js, env.js.toPromise(result).then(env.js, [value](jsg::Lock& js, jsg::Value echoed) {
        KJ_EXPECT(jsg::JsValue(echoed.getHandle(js)).strictEquals(js.num(value)));
      }));
    };
    auto first = expectEcho(1);
    auto second = expectEcho(2);
    return kj::joinPromises(kj::arr(kj::mv(first), kj::mv(second))).attach(kj::mv(fetcher));
  });

  // Attempts in order: the first call, the second call, then the first call's retry.
  KJ_ASSERT(state.metadata.size() == 3);
  KJ_EXPECT(state.metadata[1].nonce != state.metadata[0].nonce);
  KJ_EXPECT(state.metadata[1].isRetry == IsActorRetry::NO);
  KJ_EXPECT(state.metadata[2].nonce == state.metadata[0].nonce);
  KJ_EXPECT(state.metadata[2].isRetry == IsActorRetry::YES);
  KJ_ASSERT(state.countSubrequests.size() == 3);
  KJ_EXPECT(state.countSubrequests[1] == CountSubrequest::YES);
  KJ_EXPECT(state.countSubrequests[2] == CountSubrequest::NO);
  KJ_EXPECT(state.acceptedRetries == 1);
  KJ_EXPECT(state.observedRetries == 1);
  KJ_ASSERT(state.outcomes.size() == 1);
  KJ_EXPECT(state.outcomes[0] == ActorRetryOutcome::RECOVERED);
  KJ_EXPECT(state.replayMemoryBytes == 0);
}

jsg::Ref<Fetcher> makeReplicaFetcher(const TestFixture::Environment& env,
    TestFixture& receiver,
    RetryTestState& state,
    uint failing) {
  return env.js.alloc<Fetcher>(
      env.context.addObject<Fetcher::OutgoingFactory>(kj::heap<ReplicaActorOutgoingFactory>(
          kj::rc<ReplicaPrimaryChannel>(receiver, state, failing), kj::str("primary"))),
      Fetcher::RequiresHostAndProtocol::YES);
}

KJ_TEST("replica actor RPC retries a request-level disconnect on its primary channel") {
  auto io = kj::setupAsyncIo();
  capnp::MallocMessageBuilder flagsMessage;
  RetryTestState state;
  PausingTimerChannel timer;
  uint checkedSubrequestCount = 0;
  TestFixture receiver(makeReceiverParams(io.waitScope));
  auto senderParams = makeSenderParams(io.waitScope, makeRetryFlags(flagsMessage), timer, state);
  senderParams.checkedSubrequestCount = checkedSubrequestCount;
  TestFixture sender(kj::mv(senderParams));

  sender.runInIoContext([&](const TestFixture::Environment& env) {
    auto fetcher = makeReplicaFetcher(env, receiver, state, 1);
    auto function = getRpcFunction(env.js, *fetcher, "echo"_kj);
    auto result = function.call(env.js, env.js.undefined(), env.js.num(42));
    auto checked = env.js.toPromise(result).then(env.js, [](jsg::Lock& js, jsg::Value value) {
      KJ_EXPECT(jsg::JsValue(value.getHandle(js)).strictEquals(js.num(42)));
    });
    return env.context.awaitJs(env.js, kj::mv(checked)).attach(kj::mv(fetcher));
  });

  KJ_ASSERT(state.metadata.size() == 2);
  KJ_EXPECT(state.metadata[0].nonce == state.metadata[1].nonce);
  KJ_EXPECT(state.metadata[0].isRetry == IsActorRetry::NO);
  KJ_EXPECT(state.metadata[1].isRetry == IsActorRetry::YES);
  KJ_EXPECT(checkedSubrequestCount == 1);
  KJ_EXPECT(state.observedRetries == 1);
  KJ_ASSERT(state.outcomes.size() == 1);
  KJ_EXPECT(state.outcomes[0] == ActorRetryOutcome::RECOVERED);
  KJ_EXPECT(state.replayMemoryBytes == 0);
}

KJ_TEST("replica actor RPC exhausts default attempts on a broken primary channel") {
  auto io = kj::setupAsyncIo();
  capnp::MallocMessageBuilder flagsMessage;
  RetryTestState state;
  PausingTimerChannel timer;
  TestFixture receiver(makeReceiverParams(io.waitScope));
  TestFixture sender(makeSenderParams(io.waitScope, makeRetryFlags(flagsMessage), timer, state));

  sender.runInIoContext([&](const TestFixture::Environment& env) {
    auto fetcher = makeReplicaFetcher(env, receiver, state, kj::maxValue);
    auto function = getRpcFunction(env.js, *fetcher, "echo"_kj);
    auto rejected =
        expectDisconnect(env.js, function.call(env.js, env.js.undefined(), env.js.num(42)));
    return env.context.awaitJs(env.js, kj::mv(rejected)).attach(kj::mv(fetcher));
  });

  // The replica cannot re-resolve its primary, so every attempt reuses the broken channel until the
  // system default of five attempts is spent.
  KJ_ASSERT(state.metadata.size() == 5);
  for (auto& metadata: state.metadata) {
    KJ_EXPECT(metadata.nonce == state.metadata[0].nonce);
  }
  KJ_EXPECT(state.observedRetries == 4);
  KJ_ASSERT(state.outcomes.size() == 1);
  KJ_EXPECT(state.outcomes[0] == ActorRetryOutcome::ATTEMPTS_EXHAUSTED);
  KJ_EXPECT(state.replayMemoryBytes == 0);
}

}  // namespace
}  // namespace workerd::api
