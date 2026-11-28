// Copyright (c) 2017-2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#include "basics.h"
#include "http.h"
#include "worker-rpc.h"

#include <workerd/tests/test-fixture.h>
#include <workerd/util/autogate.h>
#include <workerd/util/strong-bool.h>

#include <capnp/capability.h>
#include <kj/async-io.h>
#include <kj/test.h>

namespace workerd::api {

WD_STRONG_BOOL(CallPipelineOptional);

namespace {

using Replayability = RpcSerializerExternalHandler::Replayability;

class CountingJsRpcTarget final: public rpc::JsRpcTarget::Server {
 public:
  explicit CountingJsRpcTarget(uint& callCount): callCount(callCount) {}

  kj::Promise<void> call(CallContext) override {
    ++callCount;
    return kj::READY_NOW;
  }

 private:
  uint& callCount;
};

class RecordingFailingOutgoingFactory final: public Fetcher::OutgoingFactory {
 public:
  RecordingFailingOutgoingFactory(uint& singleUseCount,
      uint& actorAttemptCount,
      kj::Maybe<IoChannelFactory::ActorRetryRequestMetadata>& metadata)
      : singleUseCount(singleUseCount),
        actorAttemptCount(actorAttemptCount),
        metadata(metadata) {}

  Result newSingleUseClient(kj::Maybe<kj::String>, MakeUserSpanParent) override {
    ++singleUseCount;
    KJ_FAIL_REQUIRE("destination failed");
  }

  kj::Maybe<ActorCallTargetRetryable> getActorTargetRetryability() const override {
    return ActorCallTargetRetryable::YES;
  }

  Result newActorCallAttempt(
      kj::Maybe<kj::String>, ActorCallRetryState::Attempt attempt, MakeUserSpanParent) override {
    ++actorAttemptCount;
    metadata = attempt.takeMetadata();
    KJ_FAIL_REQUIRE("destination failed");
  }

 private:
  uint& singleUseCount;
  uint& actorAttemptCount;
  kj::Maybe<IoChannelFactory::ActorRetryRequestMetadata>& metadata;
};

capnp::Capability::Client brokenCap() {
  return capnp::Capability::Client(KJ_EXCEPTION(FAILED, "test cap"));
}

jsg::JsRef<jsg::JsFunction> wrapMethod(jsg::Lock& js, jsg::Ref<JsRpcProperty> method) {
  auto& handler = KJ_REQUIRE_NONNULL(js.tryGetTypeHandler<jsg::Ref<JsRpcProperty>>());
  auto function =
      KJ_REQUIRE_NONNULL(jsg::JsValue(handler.wrap(js, kj::mv(method))).tryCast<jsg::JsFunction>());
  return jsg::JsRef<jsg::JsFunction>(js, function);
}

jsg::JsRef<jsg::JsFunction> wrapMethod(jsg::Lock& js, Fetcher& fetcher, kj::StringPtr name) {
  return wrapMethod(js, KJ_REQUIRE_NONNULL(fetcher.getRpcMethodForTestOnly(js, kj::str(name))));
}

template <typename Func>
JsRpcCallPlan makePlan(Func populate,
    kj::Array<const byte> serializedData = kj::heapArray<const byte>(0),
    Replayability replayability = Replayability::REPLAYABLE,
    kj::Maybe<size_t> serializedDataCapacity = kj::none) {
  auto message = kj::heap<capnp::MallocMessageBuilder>(
      JsRpcCallPlan::METADATA_SEGMENT_WORDS, capnp::AllocationStrategy::FIXED_SIZE);
  populate(message->initRoot<rpc::JsRpcTarget::CallParams>());
  auto capacity = serializedDataCapacity.orDefault(serializedData.size());
  return JsRpcCallPlan(kj::mv(message), kj::mv(serializedData), capacity, replayability);
}

// Builds a plan for a call whose arguments produced `externalHandler`'s externals, so that a test
// asserts on the plan's classification of them rather than on serializer-side state.
JsRpcCallPlan makePlanWithExternals(RpcSerializerExternalHandler& externalHandler) {
  return makePlan([&](rpc::JsRpcTarget::CallParams::Builder builder) {
    auto args = builder.getOperation().initCallWithArgs();
    args.adoptExternals(externalHandler.build(capnp::Orphanage::getForMessageContaining(args)));
  }, kj::heapArray<const byte>(1), externalHandler.getReplayability());
}

KJ_TEST("JS RPC call plan copies calls and property accesses") {
  auto noArgs = makePlan(
      [](rpc::JsRpcTarget::CallParams::Builder builder) { builder.setMethodName("ping"); });
  KJ_EXPECT(noArgs.getReplayable());
  capnp::MallocMessageBuilder noArgsAttempt;
  noArgs.copyTo(noArgsAttempt.initRoot<rpc::JsRpcTarget::CallParams>());
  auto noArgsParams = noArgsAttempt.getRoot<rpc::JsRpcTarget::CallParams>();
  KJ_EXPECT(noArgsParams.getMethodName() == "ping");
  KJ_EXPECT(noArgsParams.getOperation().isCallWithArgs());
  KJ_EXPECT(!noArgsParams.getOperation().hasCallWithArgs());

  auto property = makePlan([](rpc::JsRpcTarget::CallParams::Builder builder) {
    builder.setMethodName("value");
    builder.getOperation().setGetProperty();
  });
  KJ_EXPECT(property.getReplayable());
  capnp::MallocMessageBuilder propertyAttempt;
  property.copyTo(propertyAttempt.initRoot<rpc::JsRpcTarget::CallParams>());
  auto propertyParams = propertyAttempt.getRoot<rpc::JsRpcTarget::CallParams>();
  KJ_EXPECT(propertyParams.getMethodName() == "value");
  KJ_EXPECT(propertyParams.getOperation().isGetProperty());

  static constexpr byte SERIALIZED[] = {1, 2, 3, 4};
  auto plain = makePlan([](rpc::JsRpcTarget::CallParams::Builder builder) {
    auto path = builder.initMethodPath(3);
    path.set(0, "foo");
    path.set(1, "bar");
    path.set(2, "baz");
    builder.getOperation().initCallWithArgs();
  }, kj::heapArray<const byte>(kj::arrayPtr(SERIALIZED)));
  KJ_EXPECT(plain.getReplayable());

  for (uint attempt = 0; attempt < 2; ++attempt) {
    capnp::MallocMessageBuilder attemptMessage;
    plain.copyTo(attemptMessage.initRoot<rpc::JsRpcTarget::CallParams>());
    auto params = attemptMessage.getRoot<rpc::JsRpcTarget::CallParams>();
    KJ_EXPECT(params.getMethodPath().size() == 3);
    KJ_EXPECT(params.getMethodPath()[0] == "foo");
    KJ_EXPECT(params.getMethodPath()[1] == "bar");
    KJ_EXPECT(params.getMethodPath()[2] == "baz");
    auto data = params.getOperation().getCallWithArgs().getV8Serialized();
    KJ_EXPECT(data == kj::arrayPtr(SERIALIZED));
  }
}

KJ_TEST("JS RPC call plan reserves serialized buffer capacity") {
  static constexpr byte SERIALIZED[] = {1, 2, 3, 4};
  auto makeArgsPlan = [](kj::Maybe<size_t> capacity) {
    return makePlan([](rpc::JsRpcTarget::CallParams::Builder builder) {
      builder.getOperation().initCallWithArgs();
    }, kj::heapArray<const byte>(kj::arrayPtr(SERIALIZED)), Replayability::REPLAYABLE, capacity);
  };
  auto plan = makeArgsPlan(64);

  KJ_EXPECT(plan.getReplayReservationBytes() ==
      makeArgsPlan(kj::none).getReplayReservationBytes() + 64 - kj::size(SERIALIZED));
  capnp::MallocMessageBuilder attemptMessage;
  plan.copyTo(attemptMessage.initRoot<rpc::JsRpcTarget::CallParams>());
  KJ_EXPECT(attemptMessage.getRoot<rpc::JsRpcTarget::CallParams>()
                .getOperation()
                .getCallWithArgs()
                .getV8Serialized() == kj::arrayPtr(SERIALIZED));
}

KJ_TEST("serializer reports the capacity of its released buffer") {
  TestFixture fixture;
  fixture.runInIoContext([](const TestFixture::Environment& env) {
    jsg::Serializer serializer(env.js);
    serializer.write(env.js, jsg::JsValue(env.js.str("x"_kj)));
    auto released = serializer.release();

    KJ_EXPECT(
        released.dataCapacity > released.data.size(), released.dataCapacity, released.data.size());
  });
}

KJ_TEST("JS RPC call plan copies usable external capabilities but rejects replay") {
  kj::EventLoop loop;
  kj::WaitScope waitScope(loop);
  uint callCount = 0;
  auto plan = makePlan([&](rpc::JsRpcTarget::CallParams::Builder builder) {
    auto args = builder.getOperation().initCallWithArgs();
    auto external = args.initExternals(1)[0].initRpcTarget();
    external.setCap(kj::heap<CountingJsRpcTarget>(callCount));
  }, kj::heapArray<const byte>(1), Replayability::INELIGIBLE);
  KJ_EXPECT(!plan.getReplayable());

  for (uint attempt = 0; attempt < 2; ++attempt) {
    capnp::MallocMessageBuilder attemptMessage;
    plan.copyTo(attemptMessage.initRoot<rpc::JsRpcTarget::CallParams>());
    auto externals = attemptMessage.getRoot<rpc::JsRpcTarget::CallParams>()
                         .getOperation()
                         .getCallWithArgs()
                         .getExternals();
    KJ_EXPECT(externals.size() == 1);
    KJ_EXPECT(externals[0].isRpcTarget());
    auto request = externals[0].getRpcTarget().getCap().callRequest();
    request.send().wait(waitScope);
  }
  KJ_EXPECT(callCount == 2);
}

KJ_TEST("JS RPC call plan rejects replay for every external kind") {
  // The serializer reports REPLAYABLE so that the plan's own classifier is what rejects each kind.
  auto expectIneligible = [](auto populate) {
    auto plan = makePlan([&](rpc::JsRpcTarget::CallParams::Builder builder) {
      auto external = builder.getOperation().initCallWithArgs().initExternals(1)[0];
      populate(external);
    }, kj::heapArray<const byte>(1), Replayability::REPLAYABLE);
    KJ_EXPECT(!plan.getReplayable());
  };

  expectIneligible([](auto external) { external.setInvalid(); });
  expectIneligible([](auto external) { external.initRpcTarget(); });
  expectIneligible([](auto external) { external.initWritableStream(); });
  expectIneligible([](auto external) { external.initReadableStream(); });
  expectIneligible([](auto external) { external.setObsolete7(); });
  expectIneligible([](auto external) {
    external.setAbortSignal(brokenCap().castAs<rpc::JsValue::ExternalPusher::AbortSignal>());
  });
  expectIneligible([](auto external) { external.initSubrequestChannelToken(0); });
  expectIneligible([](auto external) { external.initActorClassChannelToken(0); });
  expectIneligible([](auto external) {
    external.setDelayedSubrequestChannelToken(
        brokenCap().castAs<rpc::JsValue::ExternalPusher::DelayedChannelToken>());
  });
  expectIneligible([](auto external) {
    external.setDelayedActorClassChannelToken(
        brokenCap().castAs<rpc::JsValue::ExternalPusher::DelayedChannelToken>());
  });
  expectIneligible([](auto external) { external.initSocket(); });
}

KJ_TEST("JS RPC call plan honors serializer ineligibility without an external entry") {
  auto plan = makePlan([](rpc::JsRpcTarget::CallParams::Builder builder) {
    builder.getOperation().initCallWithArgs();
  }, kj::heapArray<const byte>(1), Replayability::INELIGIBLE);
  KJ_EXPECT(!plan.getReplayable());
}

KJ_TEST("native RPC stub serialization is replay-ineligible in both ownership modes") {
  TestFixture fixture;
  fixture.runInIoContext([](const TestFixture::Environment& env) {
    for (auto stubOwnership:
        {RpcSerializerExternalHandler::DUPLICATE, RpcSerializerExternalHandler::TRANSFER}) {
      auto cap = brokenCap().castAs<rpc::JsRpcTarget>();
      auto stub = env.js.alloc<JsRpcStub>(env.context.addObject(kj::heap(kj::mv(cap))), kj::none);
      RpcSerializerExternalHandler externalHandler(
          stubOwnership, brokenCap().castAs<rpc::JsValue::ExternalPusher>(), kj::none);
      jsg::Serializer serializer(env.js, {.externalHandler = externalHandler});
      stub->serialize(env.js, serializer);
      KJ_EXPECT(externalHandler.size() == 1);
      KJ_EXPECT(externalHandler.getReplayability() == Replayability::REPLAYABLE);
      KJ_EXPECT(!makePlanWithExternals(externalHandler).getReplayable());
    }
  });
}

KJ_TEST("JavaScript RPC targets, functions, and proxies dup() once and stay ineligible") {
  TestFixture fixture;
  fixture.runInIoContext([](const TestFixture::Environment& env) {
    auto& targetHandler = KJ_REQUIRE_NONNULL(
        env.js.tryGetTypeHandler<jsg::Ref<JsRpcTarget>>(), "JsRpcTarget type handler is missing");
    auto makeTarget = [&]() {
      return KJ_REQUIRE_NONNULL(
          jsg::JsValue(targetHandler.wrap(env.js, env.js.alloc<JsRpcTarget>()))
              .tryCast<jsg::JsObject>());
    };
    auto expectSingleIneligibleExternal = [&](jsg::JsValue value) {
      RpcSerializerExternalHandler externalHandler(RpcSerializerExternalHandler::DUPLICATE,
          brokenCap().castAs<rpc::JsValue::ExternalPusher>(), kj::none);
      jsg::Serializer serializer(env.js, {.externalHandler = externalHandler});
      serializer.write(env.js, value);
      serializer.release();
      KJ_EXPECT(externalHandler.size() == 1);
      KJ_EXPECT(externalHandler.getReplayability() == Replayability::REPLAYABLE);
      KJ_EXPECT(!makePlanWithExternals(externalHandler).getReplayable());
    };
    auto addDup = [&](jsg::JsObject object, uint& dupCount) {
      auto ref = jsg::JsRef<jsg::JsObject>(env.js, object);
      object.set(env.js, "dup"_kj,
          jsg::JsValue(env.js.wrapReturningFunction(env.js.v8Context(),
              [&dupCount, ref = kj::mv(ref)](
                  jsg::Lock& js, const v8::FunctionCallbackInfo<v8::Value>&) mutable {
        ++dupCount;
        return v8::Local<v8::Value>(ref.getHandle(js));
      })));
    };

    // A target without dup() falls back to taking ownership.
    expectSingleIneligibleExternal(jsg::JsValue(makeTarget()));

    uint dupCount = 0;
    auto original = makeTarget();
    addDup(original, dupCount);
    expectSingleIneligibleExternal(jsg::JsValue(original));
    KJ_EXPECT(dupCount == 1);

    // Destination failure is checked before dup() can consume the source.
    RpcSerializerExternalHandler failingHandler(RpcSerializerExternalHandler::DUPLICATE,
        RpcSerializerExternalHandler::GetExternalPusher(
            []() { return brokenCap().castAs<rpc::JsValue::ExternalPusher>(); }),
        RpcSerializerExternalHandler::ResolveDestinationAndGetSpanParents(
            []() -> kj::Maybe<TraceContextParent> { KJ_FAIL_REQUIRE("destination failed"); }));
    jsg::Serializer failingSerializer(env.js, {.externalHandler = failingHandler});
    bool threw = false;
    KJ_EXPECT_LOG(ERROR, "destination failed");
    JSG_TRY(env.js) {
      failingSerializer.write(env.js, jsg::JsValue(original));
    }
    JSG_CATCH(exception KJ_UNUSED) {
      threw = true;
    }
    KJ_EXPECT(threw);
    KJ_EXPECT(dupCount == 1);

    uint functionDupCount = 0;
    auto function = jsg::JsObject(env.js.wrapReturningFunction(
        env.js.v8Context(), [](jsg::Lock& js, const v8::FunctionCallbackInfo<v8::Value>&) {
      return v8::Local<v8::Value>(js.undefined());
    }));
    addDup(function, functionDupCount);
    expectSingleIneligibleExternal(jsg::JsValue(function));
    KJ_EXPECT(functionDupCount == 1);

    uint proxyDupCount = 0;
    auto proxyTarget = makeTarget();
    addDup(proxyTarget, proxyDupCount);
    auto proxy = jsg::check(v8::Proxy::New(env.js.v8Context(), v8::Local<v8::Object>(proxyTarget),
        v8::Local<v8::Object>(env.js.obj())));
    expectSingleIneligibleExternal(jsg::JsValue(proxy));
    KJ_EXPECT(proxyDupCount == 1);
  });
}

KJ_TEST("RPC stub transfer waits for destination resolution") {
  TestFixture fixture;
  fixture.runInIoContext([](const TestFixture::Environment& env) {
    auto cap = brokenCap().castAs<rpc::JsRpcTarget>();
    auto stub = env.js.alloc<JsRpcStub>(env.context.addObject(kj::heap(kj::mv(cap))), kj::none);
    RpcSerializerExternalHandler externalHandler(RpcSerializerExternalHandler::TRANSFER,
        RpcSerializerExternalHandler::GetExternalPusher(
            []() { return brokenCap().castAs<rpc::JsValue::ExternalPusher>(); }),
        RpcSerializerExternalHandler::ResolveDestinationAndGetSpanParents(
            []() -> kj::Maybe<TraceContextParent> { KJ_FAIL_REQUIRE("destination failed"); }));
    jsg::Serializer serializer(env.js, {.externalHandler = externalHandler});

    KJ_EXPECT_THROW_MESSAGE("destination failed", stub->serialize(env.js, serializer));
    auto duplicate KJ_UNUSED = stub->dup(env.js);
  });
}

KJ_TEST("retry-capable RPC calls resolve the destination only after safe serialization") {
  capnp::MallocMessageBuilder flagsMessage;
  auto flags = flagsMessage.initRoot<CompatibilityFlags>();
  flags.setFetcherRpc(true);
  flags.setRpcParamsDupStubs(false);
  TestFixture fixture({.featureFlags = flags.asReader()});

  uint singleUseCount = 0;
  uint actorAttemptCount = 0;
  kj::Maybe<IoChannelFactory::ActorRetryRequestMetadata> metadata;
  fixture.runInIoContext([&](const TestFixture::Environment& env) {
    auto fetcher = env.js.alloc<Fetcher>(
        env.context.addObject<Fetcher::OutgoingFactory>(
            kj::heap<RecordingFailingOutgoingFactory>(singleUseCount, actorAttemptCount, metadata)),
        Fetcher::RequiresHostAndProtocol::YES);
    auto method = wrapMethod(env.js, *fetcher, "method"_kj);
    auto startRejectedCall = [&](v8::Local<v8::Value> arg) {
      v8::LocalVector<v8::Value> args(env.js.v8Isolate);
      args.push_back(arg);
      auto result =
          jsg::JsFunction(method.getHandle(env.js)).call(env.js, env.js.undefined(), args);
      return env.context.awaitJs(env.js, env.js.toPromise(result)).ignoreResult().then([]() {
        KJ_FAIL_ASSERT("RPC call unexpectedly succeeded");
      }, [](kj::Exception&&) {});
    };

    auto serializationFailure =
        startRejectedCall(v8::Local<v8::Value>(v8::Symbol::New(env.js.v8Isolate)));
    KJ_EXPECT(singleUseCount == 0);
    KJ_EXPECT(actorAttemptCount == 0);

    auto cap = brokenCap().castAs<rpc::JsRpcTarget>();
    auto stub = env.js.alloc<JsRpcStub>(env.context.addObject(kj::heap(kj::mv(cap))), kj::none);
    auto& stubHandler = KJ_REQUIRE_NONNULL(env.js.tryGetTypeHandler<jsg::Ref<JsRpcStub>>());
    KJ_EXPECT_LOG(ERROR, "destination failed");
    auto destinationFailure = startRejectedCall(stubHandler.wrap(env.js, stub.addRef()));
    KJ_EXPECT(singleUseCount == 1);
    KJ_EXPECT(actorAttemptCount == 0);
    KJ_EXPECT(metadata == kj::none);
    auto duplicate KJ_UNUSED = stub->dup(env.js);

    return kj::joinPromises(kj::arr(kj::mv(serializationFailure), kj::mv(destinationFailure)))
        .attach(kj::mv(method), kj::mv(stub), kj::mv(fetcher));
  });
}

constexpr kj::StringPtr RECEIVER_SOURCE = R"JS(
  import { RpcTarget, WorkerEntrypoint } from "cloudflare:workers";

  class Counter extends RpcTarget {
    constructor(value) {
      super();
      this.value = value;
    }

    increment(amount) { return this.value += amount; }
  }

  export default class extends WorkerEntrypoint {
    echo(value) { return value.x; }
    get nested() { return { echo(value) { return value.x; } }; }
    makeCounter(value) { return new Counter(value); }
  }
)JS"_kj;

class ReceiverOutgoingFactory final: public Fetcher::OutgoingFactory {
 public:
  explicit ReceiverOutgoingFactory(TestFixture& receiver): receiver(receiver) {}

  Result newSingleUseClient(kj::Maybe<kj::String>, MakeUserSpanParent) override {
    return {.client = receiver.makeWorkerEntrypoint(), .spanParents = kj::none};
  }

  kj::Maybe<ActorCallTargetRetryable> getActorTargetRetryability() const override {
    return ActorCallTargetRetryable::YES;
  }

  Result newActorCallAttempt(kj::Maybe<kj::String> cfStr,
      ActorCallRetryState::Attempt,
      MakeUserSpanParent makeUserSpanParent) override {
    return newSingleUseClient(kj::mv(cfStr), kj::mv(makeUserSpanParent));
  }

 private:
  TestFixture& receiver;
};

class GatedReceiverOutgoingFactory final: public Fetcher::OutgoingFactory {
 public:
  GatedReceiverOutgoingFactory(
      TestFixture& receiver, kj::Promise<void> gate, uint& destinationCallCount)
      : receiver(receiver),
        gate(gate.fork()),
        destinationCallCount(destinationCallCount) {}

  Result newSingleUseClient(kj::Maybe<kj::String>, MakeUserSpanParent) override {
    ++destinationCallCount;
    auto destination = receiver.makeWorkerEntrypoint();
    return {
      .client = newPromisedWorkerInterface(gate.addBranch().then(
          [destination = kj::mv(destination)]() mutable { return kj::mv(destination); })),
      .spanParents = kj::none,
    };
  }

  kj::Maybe<ActorCallTargetRetryable> getActorTargetRetryability() const override {
    return ActorCallTargetRetryable::YES;
  }

  Result newActorCallAttempt(kj::Maybe<kj::String> cfStr,
      ActorCallRetryState::Attempt,
      MakeUserSpanParent makeUserSpanParent) override {
    return newSingleUseClient(kj::mv(cfStr), kj::mv(makeUserSpanParent));
  }

 private:
  TestFixture& receiver;
  kj::ForkedPromise<void> gate;
  uint& destinationCallCount;
};

KJ_TEST("the sender serializes a structured-clone argument once per call") {
  auto io = kj::setupAsyncIo();
  capnp::MallocMessageBuilder flagsMessage;
  auto flags = flagsMessage.initRoot<CompatibilityFlags>();
  flags.setFetcherRpc(true);
  TestFixture receiver(TestFixture::SetupParams{
    .waitScope = io.waitScope,
    .mainModuleSource = RECEIVER_SOURCE,
    .useRealTimers = false,
  });
  TestFixture sender(TestFixture::SetupParams{
    .waitScope = io.waitScope,
    .featureFlags = flags.asReader(),
    .useRealTimers = false,
  });

  uint getterCount = 0;
  kj::Pin<uint> resultCount{};  // Value-initialized to 0.
  sender.runInIoContext([&](const TestFixture::Environment& env) {
    auto fetcher = env.js.alloc<Fetcher>(env.context.addObject<Fetcher::OutgoingFactory>(
                                             kj::heap<ReceiverOutgoingFactory>(receiver)),
        Fetcher::RequiresHostAndProtocol::YES);

    // Serializing `arg` reads `x` through this getter, so the count is the serialization count.
    auto arg = env.js.obj();
    auto getter = env.js.wrapReturningFunction(env.js.v8Context(),
        [&getterCount](jsg::Lock& js, const v8::FunctionCallbackInfo<v8::Value>&) {
      ++getterCount;
      return v8::Local<v8::Value>(js.num(42));
    });
    v8::Local<v8::Object>(arg)->SetAccessorProperty(
        v8::Local<v8::Name>(v8::Local<v8::String>(env.js.str("x"_kj))), getter);

    auto call = [&](jsg::Ref<JsRpcProperty> method) {
      v8::LocalVector<v8::Value> args(env.js.v8Isolate);
      args.push_back(arg);
      auto function = wrapMethod(env.js, kj::mv(method));
      auto result =
          jsg::JsFunction(function.getHandle(env.js)).call(env.js, env.js.undefined(), args);
      auto checked = env.js.toPromise(result).then(
          env.js, [resultCount = resultCount.addWeak()](jsg::Lock& js, jsg::Value value) {
        KJ_EXPECT(jsg::JsValue(value.getHandle(js)).strictEquals(js.num(42)));
        ++KJ_REQUIRE_NONNULL(resultCount.tryGet(), "test counter destroyed");
      });
      return env.context.awaitJs(env.js, kj::mv(checked));
    };

    auto direct =
        call(KJ_REQUIRE_NONNULL(fetcher->getRpcMethodForTestOnly(env.js, kj::str("echo"))));
    KJ_EXPECT(getterCount == 1);
    auto nested = KJ_REQUIRE_NONNULL(fetcher->getRpcMethodForTestOnly(env.js, kj::str("nested")));
    auto viaPath = call(KJ_REQUIRE_NONNULL(nested->getProperty(env.js, kj::str("echo"))));
    KJ_EXPECT(getterCount == 2);

    return kj::joinPromises(kj::arr(kj::mv(direct), kj::mv(viaPath))).attach(kj::mv(fetcher));
  });
  KJ_EXPECT(getterCount == 2);
  KJ_EXPECT(*resultCount == 2);
}

KJ_TEST("an unresolved retry-capable destination supports promise pipelining") {
  auto io = kj::setupAsyncIo();
  capnp::MallocMessageBuilder flagsMessage;
  auto flags = flagsMessage.initRoot<CompatibilityFlags>();
  flags.setFetcherRpc(true);
  TestFixture receiver(TestFixture::SetupParams{
    .waitScope = io.waitScope,
    .mainModuleSource = RECEIVER_SOURCE,
    .useRealTimers = false,
  });
  TestFixture sender(TestFixture::SetupParams{
    .waitScope = io.waitScope,
    .featureFlags = flags.asReader(),
    .useRealTimers = false,
  });

  auto gate = kj::newPromiseAndFulfiller<void>();
  uint destinationCallCount = 0;
  sender.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto fetcher = env.js.alloc<Fetcher>(
        env.context.addObject<Fetcher::OutgoingFactory>(kj::heap<GatedReceiverOutgoingFactory>(
            receiver, kj::mv(gate.promise), destinationCallCount)),
        Fetcher::RequiresHostAndProtocol::YES);

    v8::LocalVector<v8::Value> makeCounterArgs(env.js.v8Isolate);
    makeCounterArgs.push_back(env.js.num(12));
    auto makeCounter = wrapMethod(env.js, *fetcher, "makeCounter"_kj);
    auto counterValue = jsg::JsFunction(makeCounter.getHandle(env.js))
                            .call(env.js, env.js.undefined(), makeCounterArgs);
    auto& promiseHandler = KJ_REQUIRE_NONNULL(env.js.tryGetTypeHandler<jsg::Ref<JsRpcPromise>>());
    auto counter = KJ_REQUIRE_NONNULL(promiseHandler.tryUnwrap(env.js, counterValue));

    v8::LocalVector<v8::Value> incrementArgs(env.js.v8Isolate);
    incrementArgs.push_back(env.js.num(3));
    auto increment =
        wrapMethod(env.js, KJ_REQUIRE_NONNULL(counter->getProperty(env.js, kj::str("increment"))));
    auto incrementValue = jsg::JsFunction(increment.getHandle(env.js))
                              .call(env.js, env.js.undefined(), incrementArgs);
    auto checked =
        env.js.toPromise(incrementValue).then(env.js, [](jsg::Lock& js, jsg::Value value) {
      KJ_EXPECT(jsg::JsValue(value.getHandle(js)).strictEquals(js.num(15)));
    });
    KJ_EXPECT(destinationCallCount == 1);
    gate.fulfiller->fulfill();
    return env.context.awaitJs(env.js, kj::mv(checked))
        .attach(kj::mv(increment), kj::mv(counter), kj::mv(makeCounter), kj::mv(fetcher));
  });

  KJ_EXPECT(destinationCallCount == 1);
}

// Makes one failing replayable actor RPC call, recording how the sender dispatched it.
struct ActorCallDispatch {
  uint singleUseCount = 0;
  uint actorAttemptCount = 0;
  kj::Maybe<IoChannelFactory::ActorRetryRequestMetadata> metadata;
};
ActorCallDispatch makeReplayableActorCall() {
  capnp::MallocMessageBuilder flagsMessage;
  auto flags = flagsMessage.initRoot<CompatibilityFlags>();
  flags.setFetcherRpc(true);
  TestFixture fixture({.featureFlags = flags.asReader()});
  util::Autogate::initAutogateNamesForTest({}, util::IgnoreAllAutogatesEnv::YES);

  ActorCallDispatch dispatch;
  auto& singleUseCount = dispatch.singleUseCount;
  auto& actorAttemptCount = dispatch.actorAttemptCount;
  auto& metadata = dispatch.metadata;
  fixture.runInIoContext([&](const TestFixture::Environment& env) {
    auto fetcher = env.js.alloc<Fetcher>(
        env.context.addObject<Fetcher::OutgoingFactory>(
            kj::heap<RecordingFailingOutgoingFactory>(singleUseCount, actorAttemptCount, metadata)),
        Fetcher::RequiresHostAndProtocol::YES);
    auto method = wrapMethod(env.js, *fetcher, "method"_kj);
    v8::LocalVector<v8::Value> args(env.js.v8Isolate);
    args.push_back(v8::Number::New(env.js.v8Isolate, 123));
    KJ_EXPECT_LOG(ERROR, "destination failed");
    auto result = jsg::JsFunction(method.getHandle(env.js)).call(env.js, env.js.undefined(), args);
    return env.context.awaitJs(env.js, env.js.toPromise(result)).ignoreResult().then([]() {
      KJ_FAIL_ASSERT("RPC call unexpectedly succeeded");
    }, [](kj::Exception&&) {});
  });
  return dispatch;
}

ActorCallDispatch makeActorPropertyRead() {
  capnp::MallocMessageBuilder flagsMessage;
  auto flags = flagsMessage.initRoot<CompatibilityFlags>();
  flags.setFetcherRpc(true);
  TestFixture fixture({.featureFlags = flags.asReader()});
  util::Autogate::initAutogateNamesForTest({}, util::IgnoreAllAutogatesEnv::YES);

  ActorCallDispatch dispatch;
  auto& singleUseCount = dispatch.singleUseCount;
  auto& actorAttemptCount = dispatch.actorAttemptCount;
  auto& metadata = dispatch.metadata;
  fixture.runInIoContext([&](const TestFixture::Environment& env) {
    auto fetcher = env.js.alloc<Fetcher>(
        env.context.addObject<Fetcher::OutgoingFactory>(
            kj::heap<RecordingFailingOutgoingFactory>(singleUseCount, actorAttemptCount, metadata)),
        Fetcher::RequiresHostAndProtocol::YES);
    auto property = KJ_REQUIRE_NONNULL(fetcher->getRpcMethodForTestOnly(env.js, kj::str("value")));
    auto handler = env.js.wrapReturningFunction(
        env.js.v8Context(), [](jsg::Lock& js, const v8::FunctionCallbackInfo<v8::Value>&) {
      return v8::Local<v8::Value>(js.undefined());
    });
    KJ_EXPECT_LOG(ERROR, "destination failed");
    auto result = property->then(env.js, handler, {});
    return env.context.awaitJs(env.js, env.js.toPromise(result)).ignoreResult().then([]() {
      KJ_FAIL_ASSERT("RPC property read unexpectedly succeeded");
    }, [](kj::Exception&&) {});
  });
  return dispatch;
}

KJ_TEST("actor RPC retries stay disabled when replay memory is not reserved") {
  auto dispatch = makeReplayableActorCall();

  KJ_EXPECT(dispatch.singleUseCount == 0);
  KJ_EXPECT(dispatch.actorAttemptCount == 1);
  auto recordedMetadata = KJ_ASSERT_NONNULL(dispatch.metadata);
  KJ_EXPECT(recordedMetadata.isRetry == IsActorRetry::NO);
  KJ_EXPECT(recordedMetadata.retryGateEnabled == ActorRetryGateEnabled::NO);
}

KJ_TEST("actor RPC property reads carry retry metadata") {
  auto dispatch = makeActorPropertyRead();

  KJ_EXPECT(dispatch.singleUseCount == 0);
  KJ_EXPECT(dispatch.actorAttemptCount == 1);
  KJ_EXPECT(KJ_ASSERT_NONNULL(dispatch.metadata).retryGateEnabled == ActorRetryGateEnabled::NO);
}

// A Durable Object whose methods fail in the ways the receiver must classify as delivered.
constexpr kj::StringPtr ACTOR_SOURCE = R"JS(
  import { DurableObject } from "cloudflare:workers";
  export default class extends DurableObject {
    fail() { throw new Error("method failed"); }
    get failingGetter() { throw new Error("getter failed"); }
    // An outbound disconnect reaches user code as an Error with `retryable` set; rethrowing it
    // is how such a failure propagates through a method.
    rethrowDisconnect() {
      const error = new Error("outbound disconnected");
      error.retryable = true;
      throw error;
    }
    hang() { return new Promise(() => {}); }
    abortSelf() {
      this.ctx.abort("test abort");
      return new Promise(() => {});
    }
  }
)JS"_kj;

struct StartedSession {
  rpc::JsRpcTarget::Client cap;
  kj::Promise<WorkerInterface::CustomEvent::Result> session;
};

StartedSession startSession(WorkerInterface& entrypoint) {
  auto event =
      kj::refcounted<JsRpcSessionCustomEvent>(JsRpcSessionCustomEvent::WORKER_RPC_EVENT_TYPE);
  auto session = entrypoint.customEvent(kj::addRef(*event)).eagerlyEvaluate(nullptr);
  return {event->getCap(), kj::mv(session)};
}

enum class Operation { CALL, GET_PROPERTY };

kj::Exception expectCallFailure(rpc::JsRpcTarget::Client& cap,
    kj::StringPtr name,
    kj::WaitScope& waitScope,
    Operation operation = Operation::CALL) {
  auto request = cap.callRequest();
  request.setMethodName(name);
  if (operation == Operation::GET_PROPERTY) {
    request.getOperation().setGetProperty();
  }
  return KJ_ASSERT_NONNULL(kj::runCatchingExceptions([&]() { request.send().wait(waitScope); }),
      "call unexpectedly succeeded", name);
}

void expectDeliveredDetails(const kj::Exception& exception) {
  KJ_EXPECT(exception.getDetail(WORKER_REQUEST_DELIVERED_DETAIL_ID) != kj::none, exception);
  KJ_EXPECT(exception.getDetail(jsg::REQUEST_DELIVERED_TO_ACTOR_DETAIL_ID) != kj::none, exception);
  KJ_EXPECT(
      exception.getDetail(jsg::REQUEST_NOT_DELIVERED_TO_ACTOR_DETAIL_ID) == kj::none, exception);
  KJ_EXPECT(exception.getDetail(jsg::ACTOR_RETRY_CLAIM_REJECTED_DETAIL_ID) == kj::none, exception);
}

// An actor that appends to `globalThis.events` from its constructor, getter and methods.
constexpr kj::StringPtr RETRY_CLAIM_ACTOR_SOURCE = R"JS(
  import { DurableObject, RpcTarget } from "cloudflare:workers";
  globalThis.events = "";
  class Counter extends RpcTarget {
    increment() { globalThis.events += "increment;"; }
  }
  export default class extends DurableObject {
    constructor(ctx, env) {
      super(ctx, env);
      globalThis.events += "constructor;";
    }
    method() { globalThis.events += "method;"; }
    get methodFromGetter() {
      globalThis.events += "getter;";
      return () => { globalThis.events += "method;"; };
    }
    getCounter() { return new Counter(); }
  }
)JS"_kj;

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

// Records the script's events when the claim fires, and rejects the claim if asked to.
class RetryClaimObserver final: public RequestObserver {
 public:
  void claimRetryTokenBeforeUserCode(IsRetryableHandler retryable) override {
    ++claimCount;
    retryableAtClaim = retryable;
    jsEventsAtClaim = getJsEvents(jsg::Lock::current());
    KJ_IF_SOME(e, rejection) {
      kj::throwException(e.clone());
    }
  }

  uint claimCount = 0;
  IsRetryableHandler retryableAtClaim = IsRetryableHandler::NO;
  kj::String jsEventsAtClaim;
  kj::Maybe<kj::Exception> rejection;
};

TestFixture::SetupParams retryClaimActorParams(RetryClaimObserver& observer) {
  return {
    .mainModuleSource = RETRY_CLAIM_ACTOR_SOURCE,
    .actorId = Worker::Actor::Id(kj::str("jsrpc-claim-test")),
    .actorClassName = "default"_kj,
    .requestObserverFactory = kj::Function<kj::Own<RequestObserver>()>(
        [&observer]() -> kj::Own<RequestObserver> { return kj::addRef(observer); }),
  };
}

void call(rpc::JsRpcTarget::Client& cap, kj::StringPtr name, kj::WaitScope& waitScope) {
  auto request = cap.callRequest();
  request.setMethodName(name);
  request.send().wait(waitScope);
}

KJ_TEST("JSRPC claims after construction and before the method is looked up") {
  auto observer = kj::refcounted<RetryClaimObserver>();
  TestFixture fixture(retryClaimActorParams(*observer));
  auto entrypoint = fixture.makeWorkerEntrypoint();
  auto [cap, session] = startSession(*entrypoint);

  call(cap, "methodFromGetter", fixture.getWaitScope());

  KJ_EXPECT(observer->claimCount == 1);
  KJ_EXPECT(observer->jsEventsAtClaim == "constructor;", observer->jsEventsAtClaim);
  KJ_EXPECT(getJsEvents(fixture) == "constructor;getter;method;");

  cap = nullptr;
  session.wait(fixture.getWaitScope());
}

KJ_TEST("a JSRPC session without calls does not claim") {
  // A caller can open a session and drop it without calling a method, for example when serializing
  // the arguments fails. No method runs, so the session's token stays unclaimed.
  auto observer = kj::refcounted<RetryClaimObserver>();
  TestFixture fixture(retryClaimActorParams(*observer));
  auto entrypoint = fixture.makeWorkerEntrypoint();
  auto [cap, session] = startSession(*entrypoint);

  cap = nullptr;
  session.wait(fixture.getWaitScope());

  KJ_EXPECT(observer->claimCount == 0);
}

KJ_TEST("calls on a stub returned by the top-level JSRPC call do not claim") {
  // The token covers the session's top-level call, the only call a sender retries. A stub returned
  // by that call exists only if it succeeded, and calls on it are never retried on their own.
  auto observer = kj::refcounted<RetryClaimObserver>();
  TestFixture fixture(retryClaimActorParams(*observer));
  auto entrypoint = fixture.makeWorkerEntrypoint();
  auto [cap, session] = startSession(*entrypoint);

  auto request = cap.callRequest();
  request.setMethodName("getCounter");
  auto result = request.send();
  auto counter = result.getCallPipeline();
  call(counter, "increment", fixture.getWaitScope());
  call(counter, "increment", fixture.getWaitScope());

  KJ_EXPECT(observer->claimCount == 1);
  KJ_EXPECT(getJsEvents(fixture) == "constructor;increment;increment;");

  { auto drop = kj::mv(result); }
  counter = nullptr;
  cap = nullptr;
  session.wait(fixture.getWaitScope());
}

// Makes the session's top-level call to `method`, and returns whether the results have a
// `callPipeline`.
bool returnsCallPipeline(
    TestFixture& fixture, kj::StringPtr method, CallPipelineOptional callPipelineOptional) {
  auto entrypoint = fixture.makeWorkerEntrypoint();
  auto [cap, session] = startSession(*entrypoint);

  auto request = cap.callRequest();
  request.setMethodName(method);
  request.setCallPipelineOptional(callPipelineOptional.toBool());
  auto response = request.send().wait(fixture.getWaitScope());
  auto result = response.hasCallPipeline();

  { auto drop = kj::mv(response); }
  cap = nullptr;
  session.wait(fixture.getWaitScope());
  return result;
}

KJ_TEST("a Durable Object returns no callPipeline for a primitive if the caller allows that") {
  auto observer = kj::refcounted<RetryClaimObserver>();
  TestFixture fixture(retryClaimActorParams(*observer));
  util::Autogate::initAutogateNamesForTest(
      {"jsrpc-session-ends-after-call"_kj}, util::IgnoreAllAutogatesEnv::YES);
  KJ_DEFER(util::Autogate::deinitAutogate());

  KJ_EXPECT(returnsCallPipeline(fixture, "method"_kj, CallPipelineOptional::NO));
  KJ_EXPECT(!returnsCallPipeline(fixture, "method"_kj, CallPipelineOptional::YES));

  // A result that can be pipelined on always comes with its pipeline.
  KJ_EXPECT(returnsCallPipeline(fixture, "getCounter"_kj, CallPipelineOptional::YES));
}

KJ_TEST("a Durable Object returns a callPipeline where a dropped session is canceled") {
  // Without jsrpc-session-ends-after-call, releasing the pipeline is what keeps the caller's last
  // messages in the order that ends the session.
  auto observer = kj::refcounted<RetryClaimObserver>();
  TestFixture fixture(retryClaimActorParams(*observer));
  util::Autogate::initAutogateNamesForTest({}, util::IgnoreAllAutogatesEnv::YES);
  KJ_DEFER(util::Autogate::deinitAutogate());

  KJ_EXPECT(returnsCallPipeline(fixture, "method"_kj, CallPipelineOptional::YES));
}

KJ_TEST("a call marked onResultWithoutPipeline fails as on an empty object and runs nothing") {
  auto observer = kj::refcounted<RetryClaimObserver>();
  TestFixture fixture(retryClaimActorParams(*observer));
  auto entrypoint = fixture.makeWorkerEntrypoint();
  auto [cap, session] = startSession(*entrypoint);

  auto expectFailure = [&](auto request, kj::StringPtr message) {
    request.setOnResultWithoutPipeline(true);
    auto exception = KJ_ASSERT_NONNULL(
        kj::runCatchingExceptions([&]() { request.send().wait(fixture.getWaitScope()); }),
        "call unexpectedly succeeded");
    KJ_EXPECT(exception.getDescription().contains(message), exception);
  };

  {
    // The object has a method of this name. The result of an earlier call does not.
    auto request = cap.callRequest();
    request.setMethodName("method"_kj);
    expectFailure(kj::mv(request),
        "jsg.TypeError: The RPC receiver does not implement the method \"method\"."_kj);
  }
  {
    auto request = cap.callRequest();
    auto path = request.initMethodPath(2);
    path.set(0, "foo");
    path.set(1, "bar");
    request.getOperation().setGetProperty();
    expectFailure(kj::mv(request),
        "jsg.TypeError: The RPC receiver does not implement the method \"foo\"."_kj);
  }
  {
    auto request = cap.callRequest();
    request.initMethodPath(0);
    expectFailure(kj::mv(request), "jsg.TypeError: \"(this)\" is not a function."_kj);
  }

  // Neither the session's claim nor the object's method ran: the session's one top-level call is
  // still to come.
  KJ_EXPECT(observer->claimCount == 0);
  call(cap, "method", fixture.getWaitScope());
  KJ_EXPECT(observer->claimCount == 1);
  KJ_EXPECT(getJsEvents(fixture) == "constructor;method;", getJsEvents(fixture));

  cap = nullptr;
  session.wait(fixture.getWaitScope());
}

constexpr kj::StringPtr STATELESS_RECEIVER_SOURCE = R"JS(
  import { WorkerEntrypoint } from "cloudflare:workers";

  export default class extends WorkerEntrypoint {
    method() {}
  }
)JS"_kj;

KJ_TEST(
    "a stateless Worker returns a callPipeline for a primitive even if the caller allows none") {
  // Until the caller drops the pipeline, the pipeline is what keeps the Worker from being
  // canceled as hung.
  TestFixture fixture(TestFixture::SetupParams{.mainModuleSource = STATELESS_RECEIVER_SOURCE});

  KJ_EXPECT(returnsCallPipeline(fixture, "method"_kj, CallPipelineOptional::NO));
  KJ_EXPECT(returnsCallPipeline(fixture, "method"_kj, CallPipelineOptional::YES));
}

KJ_TEST("a rejected JSRPC claim runs neither getter nor method, and stays rejected") {
  auto observer = kj::refcounted<RetryClaimObserver>();
  auto rejection = KJ_EXCEPTION(FAILED, "retry claim rejected");
  rejection.setDetail(jsg::ACTOR_RETRY_CLAIM_REJECTED_DETAIL_ID, kj::heapArray<kj::byte>(0));
  observer->rejection = kj::mv(rejection);
  TestFixture fixture(retryClaimActorParams(*observer));
  auto entrypoint = fixture.makeWorkerEntrypoint();
  auto [cap, session] = startSession(*entrypoint);

  // The rejection is a disconnect so that a call pipelined on the rejected call, which the sender
  // does not retry, does not surface the claim rejection as an application error.
  auto expectClaimRejected = [](const kj::Exception& e) {
    KJ_EXPECT(e.getType() == kj::Exception::Type::DISCONNECTED, e);
    KJ_EXPECT(e.getDetail(jsg::ACTOR_RETRY_CLAIM_REJECTED_DETAIL_ID) != kj::none, e);
  };
  auto request = cap.callRequest();
  request.setMethodName("getCounter");
  auto parent = request.send();
  auto childRequest = parent.getCallPipeline().callRequest();
  childRequest.setMethodName("increment");
  auto child = childRequest.send();
  expectClaimRejected(
      KJ_ASSERT_NONNULL(kj::runCatchingExceptions([&]() { child.wait(fixture.getWaitScope()); })));
  expectClaimRejected(
      KJ_ASSERT_NONNULL(kj::runCatchingExceptions([&]() { parent.wait(fixture.getWaitScope()); })));

  // A production observer consumes its claim context before rejecting, so claiming again would
  // succeed. A second top-level call must still be rejected.
  observer->rejection = kj::none;
  expectClaimRejected(expectCallFailure(cap, "methodFromGetter", fixture.getWaitScope()));

  KJ_EXPECT(observer->claimCount == 1);
  KJ_EXPECT(getJsEvents(fixture) == "constructor;");

  { auto drop = kj::mv(parent); }
  { auto drop = kj::mv(child); }
  cap = nullptr;
  session.wait(fixture.getWaitScope());
}

constexpr kj::StringPtr RETRYABLE_JSRPC_ACTOR_SOURCE = R"JS(
  import { DurableObject } from "cloudflare:workers";
  import { retryable } from "cloudflare:durable-objects";
  globalThis.events = "";
  class Base extends DurableObject {
    static {
      retryable(this.prototype.overridden, this.prototype.inherited);
    }
    inherited() {}
    overridden() {}
  }
  class Actor extends Base {
    constructor(ctx, env) {
      super(ctx, env);
      this.ownRetryable = this.retryableMethod;
    }
    static {
      retryable(this.prototype.retryableMethod);
    }
    retryableMethod() {}
    plainMethod() {}
    overridden() {}
    static {
      retryable(this.prototype.wrapped);
    }
    wrapped() {}
    markedAfterClass() {}
    rejectedMark() {}
    get retryableFromGetter() {
      globalThis.events += "getter;";
      return this.retryableMethod;
    }
  }
  retryable(Actor.prototype.markedAfterClass);
  try {
    retryable(Actor.prototype.rejectedMark, null);
  } catch {}
  const wrapped = Actor.prototype.wrapped;
  Actor.prototype.wrapped = function(...args) { return wrapped.apply(this, args); };
  Actor.prototype.bound = Actor.prototype.retryableMethod.bind(null);
  export default Actor;
)JS"_kj;

// Owns a worker running `source`. The call target is the actor, or the default export for
// PLAIN_OBJECT.
struct RetryableClaimTest {
  enum class Target { ACTOR, PLAIN_OBJECT };

  explicit RetryableClaimTest(kj::StringPtr source, Target target = Target::ACTOR)
      : fixture([&]() {
          auto params = retryClaimActorParams(*observer);
          params.mainModuleSource = source;
          if (target == Target::PLAIN_OBJECT) {
            params.actorId = kj::none;
            params.actorClassName = kj::none;
          }
          return params;
        }()) {}

  enum class CallOutcome { SUCCEEDS, FAILS };

  // Makes one top-level call in a new session, checks that it claimed once and had the expected
  // outcome, and returns how it claimed.
  template <typename SetUp>
  IsRetryableHandler claimFor(CallOutcome expected, SetUp&& setUp) {
    auto claimsBefore = observer->claimCount;
    auto entrypoint = fixture.makeWorkerEntrypoint();
    auto [cap, session] = startSession(*entrypoint);
    auto request = cap.callRequest();
    setUp(request);
    KJ_IF_SOME(e,
        kj::runCatchingExceptions([&]() { request.send().wait(fixture.getWaitScope()); })) {
      KJ_EXPECT(expected == CallOutcome::FAILS, e);
    } else {
      KJ_EXPECT(expected == CallOutcome::SUCCEEDS);
    }
    cap = nullptr;
    session.wait(fixture.getWaitScope());
    KJ_EXPECT(observer->claimCount == claimsBefore + 1);
    return observer->retryableAtClaim;
  }

  IsRetryableHandler claimForMethod(kj::StringPtr name, CallOutcome expected) {
    return claimFor(expected, [&](auto& request) { request.setMethodName(name); });
  }

  // Declared before `fixture`, whose initializer uses it.
  kj::Own<RetryClaimObserver> observer = kj::refcounted<RetryClaimObserver>();
  TestFixture fixture;
};

using CallOutcome = RetryableClaimTest::CallOutcome;

KJ_TEST("JSRPC claims as retryable only for a retryable() method found without user code") {
  RetryableClaimTest test(RETRYABLE_JSRPC_ACTOR_SOURCE);

  KJ_EXPECT(
      test.claimForMethod("retryableMethod", CallOutcome::SUCCEEDS) == IsRetryableHandler::YES);
  KJ_EXPECT(test.claimForMethod("inherited", CallOutcome::SUCCEEDS) == IsRetryableHandler::YES);
  KJ_EXPECT(
      test.claimForMethod("markedAfterClass", CallOutcome::SUCCEEDS) == IsRetryableHandler::YES);
  KJ_EXPECT(test.claimFor(CallOutcome::SUCCEEDS, [](auto& request) {
    request.initMethodPath(1).set(0, "retryableMethod");
  }) == IsRetryableHandler::YES);

  KJ_EXPECT(test.claimForMethod("plainMethod", CallOutcome::SUCCEEDS) == IsRetryableHandler::NO);
  // A retryable() call that throws marks none of its arguments.
  KJ_EXPECT(test.claimForMethod("rejectedMark", CallOutcome::SUCCEEDS) == IsRetryableHandler::NO);
  // An unmarked override masks the marked base method.
  KJ_EXPECT(test.claimForMethod("overridden", CallOutcome::SUCCEEDS) == IsRetryableHandler::NO);
  // The mark is on the function, so a wrapper or bound copy installed in its place is unmarked.
  KJ_EXPECT(test.claimForMethod("wrapped", CallOutcome::SUCCEEDS) == IsRetryableHandler::NO);
  KJ_EXPECT(test.claimForMethod("bound", CallOutcome::SUCCEEDS) == IsRetryableHandler::NO);
  // Own properties cannot be called over RPC.
  KJ_EXPECT(test.claimForMethod("ownRetryable", CallOutcome::FAILS) == IsRetryableHandler::NO);
  KJ_EXPECT(test.claimFor(CallOutcome::FAILS, [](auto& request) {
    auto path = request.initMethodPath(2);
    path.set(0, "retryableMethod");
    path.set(1, "call");
  }) == IsRetryableHandler::NO);
  KJ_EXPECT(test.claimFor(CallOutcome::SUCCEEDS, [](auto& request) {
    request.setMethodName("retryableMethod");
    request.getOperation().setGetProperty();
  }) == IsRetryableHandler::NO);

  KJ_EXPECT(
      test.claimForMethod("retryableFromGetter", CallOutcome::SUCCEEDS) == IsRetryableHandler::NO);
  KJ_EXPECT(!test.observer->jsEventsAtClaim.contains("getter;"), test.observer->jsEventsAtClaim);
  KJ_EXPECT(getJsEvents(test.fixture).contains("getter;"));
}

KJ_TEST("JSRPC treats a method shadowing an Object.prototype getter as not retryable") {
  // The method lookup also reads Object.prototype's property of the same name, running the getter.
  RetryableClaimTest test(R"JS(
    import { DurableObject } from "cloudflare:workers";
    import { retryable } from "cloudflare:durable-objects";
    globalThis.events = "";
    class Actor extends DurableObject {
      shadowing() {}
    }
    retryable(Actor.prototype.shadowing);
    Object.defineProperty(Object.prototype, "shadowing", {
      get() { globalThis.events += "getter;"; },
      configurable: true,
    });
    export default Actor;
  )JS"_kj);

  KJ_EXPECT(test.claimForMethod("shadowing", CallOutcome::SUCCEEDS) == IsRetryableHandler::NO);
  KJ_EXPECT(!test.observer->jsEventsAtClaim.contains("getter;"), test.observer->jsEventsAtClaim);
  KJ_EXPECT(getJsEvents(test.fixture).contains("getter;"));
}

KJ_TEST("JSRPC treats a retryable() method also on Object.prototype as not retryable") {
  // The method lookup rejects a method that is the same value as Object.prototype's property.
  RetryableClaimTest test(R"JS(
    import { DurableObject } from "cloudflare:workers";
    import { retryable } from "cloudflare:durable-objects";
    class Actor extends DurableObject {
      shared() {}
    }
    retryable(Actor.prototype.shared);
    Object.prototype.shared = Actor.prototype.shared;
    export default Actor;
  )JS"_kj);

  KJ_EXPECT(test.claimForMethod("shared", CallOutcome::FAILS) == IsRetryableHandler::NO);
}

KJ_TEST("JSRPC claims only a plain object's own retryable() method as retryable") {
  // tryGetProperty() does not look up a plain object's prototype chain.
  RetryableClaimTest test(R"JS(
    import { retryable } from "cloudflare:durable-objects";
    const handler = Object.create({ inherited() {} });
    handler.own = function() {};
    retryable(Object.getPrototypeOf(handler).inherited, handler.own);
    export default handler;
  )JS"_kj,
      RetryableClaimTest::Target::PLAIN_OBJECT);

  // The call fails only because a plain object's method must receive exactly one argument.
  KJ_EXPECT(test.claimForMethod("own", CallOutcome::FAILS) == IsRetryableHandler::YES);
  KJ_EXPECT(test.claimForMethod("inherited", CallOutcome::FAILS) == IsRetryableHandler::NO);
}

KJ_TEST("JSRPC treats a method reached through a Proxy prototype as not retryable") {
  RetryableClaimTest test(R"JS(
    import { DurableObject } from "cloudflare:workers";
    import { retryable } from "cloudflare:durable-objects";
    globalThis.events = "";
    class Base extends DurableObject {
      inherited() {}
    }
    retryable(Base.prototype.inherited);
    class Actor extends Base {}
    Object.setPrototypeOf(Actor.prototype, new Proxy(Base.prototype, {
      getOwnPropertyDescriptor(target, key) {
        globalThis.events += "trap;";
        return Reflect.getOwnPropertyDescriptor(target, key);
      },
    }));
    export default Actor;
  )JS"_kj);

  KJ_EXPECT(test.claimForMethod("inherited", CallOutcome::SUCCEEDS) == IsRetryableHandler::NO);
  KJ_EXPECT(!test.observer->jsEventsAtClaim.contains("trap;"), test.observer->jsEventsAtClaim);
}

KJ_TEST("after a retryable JSRPC claim, the session can only call retryable() methods") {
  RetryableClaimTest test(RETRYABLE_JSRPC_ACTOR_SOURCE);
  auto entrypoint = test.fixture.makeWorkerEntrypoint();
  auto [cap, session] = startSession(*entrypoint);

  call(cap, "retryableMethod", test.fixture.getWaitScope());
  call(cap, "inherited", test.fixture.getWaitScope());
  auto e = expectCallFailure(cap, "plainMethod", test.fixture.getWaitScope());

  KJ_EXPECT(e.getDescription().contains("can only call methods marked with retryable()"), e);
  KJ_EXPECT(test.observer->claimCount == 1);

  cap = nullptr;
  session.wait(test.fixture.getWaitScope());
}

KJ_TEST("JSRPC preserves not-delivered for a predecessor rejection") {
  // The caller retries a predecessor rejection against the replacement actor, but only while it is
  // marked not delivered. Session failures are otherwise marked delivered, so this one must be
  // exempt.
  auto observer = kj::refcounted<RetryClaimObserver>();
  auto rejection = KJ_EXCEPTION(DISCONNECTED, "request rejected before user code");
  jsg::markActorRequestNotDelivered(rejection);
  rejection.setDetail(jsg::ACTOR_PREDECESSOR_REJECTED_DETAIL_ID, kj::heapArray<kj::byte>(0));
  observer->rejection = kj::mv(rejection);
  TestFixture fixture(retryClaimActorParams(*observer));
  auto entrypoint = fixture.makeWorkerEntrypoint();
  auto [cap, session] = startSession(*entrypoint);

  auto e = expectCallFailure(cap, "method", fixture.getWaitScope());

  KJ_EXPECT(e.getType() == kj::Exception::Type::DISCONNECTED, e);
  KJ_EXPECT(e.getDetail(jsg::REQUEST_NOT_DELIVERED_TO_ACTOR_DETAIL_ID) != kj::none, e);
  KJ_EXPECT(e.getDetail(jsg::REQUEST_DELIVERED_TO_ACTOR_DETAIL_ID) == kj::none, e);
  KJ_EXPECT(e.getDetail(jsg::ACTOR_PREDECESSOR_REJECTED_DETAIL_ID) != kj::none, e);
  KJ_EXPECT(getJsEvents(fixture) == "constructor;");

  cap = nullptr;
  session.wait(fixture.getWaitScope());
}

KJ_TEST("actor JSRPC method and getter failures carry delivered details") {
  TestFixture fixture(TestFixture::SetupParams{
    .mainModuleSource = ACTOR_SOURCE,
    .actorId = Worker::Actor::Id(kj::str("jsrpc-delivery-test")),
    .actorClassName = "default"_kj,
  });
  auto entrypoint = fixture.makeWorkerEntrypoint();
  auto [cap, session] = startSession(*entrypoint);

  auto methodFailure = expectCallFailure(cap, "fail", fixture.getWaitScope());
  KJ_EXPECT(methodFailure.getDescription().contains("method failed"), methodFailure);
  expectDeliveredDetails(methodFailure);

  auto getterFailure =
      expectCallFailure(cap, "failingGetter", fixture.getWaitScope(), Operation::GET_PROPERTY);
  KJ_EXPECT(getterFailure.getDescription().contains("getter failed"), getterFailure);
  expectDeliveredDetails(getterFailure);

  cap = nullptr;
  session.wait(fixture.getWaitScope());
}

KJ_TEST("a disconnect rethrown by an actor JSRPC method stays DISCONNECTED and delivered") {
  TestFixture fixture(TestFixture::SetupParams{
    .mainModuleSource = ACTOR_SOURCE,
    .actorId = Worker::Actor::Id(kj::str("jsrpc-rethrow-test")),
    .actorClassName = "default"_kj,
  });
  auto entrypoint = fixture.makeWorkerEntrypoint();
  auto [cap, session] = startSession(*entrypoint);

  // The sender's classifier keys on the DISCONNECTED type and the delivery details, and the
  // tunneled description is what lets it tell a remote JS failure from a local transport one.
  auto failure = expectCallFailure(cap, "rethrowDisconnect", fixture.getWaitScope());
  KJ_EXPECT(failure.getType() == kj::Exception::Type::DISCONNECTED, failure);
  KJ_EXPECT(jsg::isTunneledException(failure.getDescription()), failure);
  KJ_EXPECT(failure.getDescription().contains("outbound disconnected"), failure);
  expectDeliveredDetails(failure);

  cap = nullptr;
  session.wait(fixture.getWaitScope());
}

KJ_TEST("a KJ exception decoding an actor's RPC arguments propagates unchanged") {
  TestFixture fixture(TestFixture::SetupParams{
    .mainModuleSource = ACTOR_SOURCE,
    .actorId = Worker::Actor::Id(kj::str("jsrpc-bad-args-test")),
    .actorClassName = "default"_kj,
  });
  auto entrypoint = fixture.makeWorkerEntrypoint();
  auto [cap, session] = startSession(*entrypoint);

  // Arguments must decode to an array. A number fails a KJ_REQUIRE before the method runs, so
  // the exception is not the method's and must not round-trip through JavaScript, which would
  // reduce it to a tunneled internal error.
  kj::Array<kj::byte> notAnArray;
  fixture.runInIoContext([&](const TestFixture::Environment& env) {
    jsg::Serializer serializer(env.js);
    serializer.write(env.js, jsg::JsValue(env.js.num(1)));
    notAnArray = kj::heapArray(serializer.release().data.asPtr());
  });
  auto request = cap.callRequest();
  request.setMethodName("fail");
  request.getOperation().initCallWithArgs().setV8Serialized(notAnArray);
  auto e = KJ_ASSERT_NONNULL(
      kj::runCatchingExceptions([&]() { request.send().wait(fixture.getWaitScope()); }));

  KJ_EXPECT(e.getType() == kj::Exception::Type::FAILED, e);
  KJ_EXPECT(e.getDescription().contains("expected JsArray when deserializing arguments"), e);
  KJ_EXPECT(!jsg::isTunneledException(e.getDescription()), e);

  cap = nullptr;
  session.wait(fixture.getWaitScope());
}

KJ_TEST("actor JSRPC session abort marks in-flight calls delivered") {
  TestFixture fixture(TestFixture::SetupParams{
    .mainModuleSource = ACTOR_SOURCE,
    .actorId = Worker::Actor::Id(kj::str("jsrpc-abort-test")),
    .actorClassName = "default"_kj,
  });
  auto entrypoint = fixture.makeWorkerEntrypoint();
  auto [cap, session] = startSession(*entrypoint);

  auto abortedCall = expectCallFailure(cap, "abortSelf", fixture.getWaitScope());
  expectDeliveredDetails(abortedCall);

  auto sessionException =
      kj::runCatchingExceptions([&]() { session.wait(fixture.getWaitScope()); });
  KJ_ASSERT_NONNULL(sessionException);
}

KJ_TEST("a native disconnect aborting the actor loses its not-delivered marker after delivery") {
  TestFixture fixture(TestFixture::SetupParams{
    .mainModuleSource = ACTOR_SOURCE,
    .actorId = Worker::Actor::Id(kj::str("jsrpc-native-abort-test")),
    .actorClassName = "default"_kj,
  });
  auto entrypoint = fixture.makeWorkerEntrypoint();
  auto [cap, session] = startSession(*entrypoint);

  auto hangRequest = cap.callRequest();
  hangRequest.setMethodName("hang");
  auto hangPromise = hangRequest.send();
  // Let the call reach user code before the actor's own outbound dependency disconnects.
  fixture.getWaitScope().poll();

  // Such a disconnect is marked not-delivered at its origin; once it aborts an actor that already
  // received this call, the call's result must report delivery instead.
  auto reason = KJ_EXCEPTION(DISCONNECTED, "storage disconnected");
  jsg::markActorRequestNotDelivered(reason);
  fixture.getActor().abort(reason);

  auto abortedCall = KJ_ASSERT_NONNULL(
      kj::runCatchingExceptions([&]() { hangPromise.wait(fixture.getWaitScope()); }));
  KJ_EXPECT(abortedCall.getType() == kj::Exception::Type::DISCONNECTED, abortedCall);
  expectDeliveredDetails(abortedCall);

  cap = nullptr;
  kj::runCatchingExceptions([&]() { session.wait(fixture.getWaitScope()); });
}

class RecordingSink final: public WritableStreamSink {
 public:
  explicit RecordingSink(bool& wrote): wrote(wrote) {}

  kj::Promise<void> write(kj::ArrayPtr<const byte> buffer) override {
    wrote = true;
    return kj::READY_NOW;
  }

  kj::Promise<void> write(kj::ArrayPtr<const kj::ArrayPtr<const byte>> pieces) override {
    wrote = true;
    return kj::READY_NOW;
  }

  kj::Promise<void> end() override {
    return kj::READY_NOW;
  }

  void abort(kj::Exception reason) override {}

 private:
  bool& wrote;
};

void expectWritableStreamUsableAfterDestinationFailure(TestFixture& fixture) {
  bool wrote = false;
  fixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto stream =
        JsWritableStream::create(env.js, env.context, kj::heap<RecordingSink>(wrote), kj::none);
    RpcSerializerExternalHandler externalHandler(RpcSerializerExternalHandler::DUPLICATE,
        RpcSerializerExternalHandler::GetExternalPusher(
            []() { return brokenCap().castAs<rpc::JsValue::ExternalPusher>(); }),
        RpcSerializerExternalHandler::ResolveDestinationAndGetSpanParents(
            []() -> kj::Maybe<TraceContextParent> { KJ_FAIL_REQUIRE("destination failed"); }));
    jsg::Serializer serializer(env.js, {.externalHandler = externalHandler});

    KJ_EXPECT_THROW_MESSAGE("destination failed", stream.serialize(env.js, serializer));
    auto writePromise =
        stream.writeForTest(env.js, jsg::JsValue(jsg::JsUint8Array::create(env.js, "test"_kjb)));
    return env.context.awaitJs(env.js, kj::mv(writePromise)).attach(kj::mv(stream));
  });
  KJ_EXPECT(wrote);
}

KJ_TEST("writable RPC serialization resolves its destination before consuming the stream") {
  {
    TestFixture legacyFixture;
    expectWritableStreamUsableAfterDestinationFailure(legacyFixture);
  }

  capnp::MallocMessageBuilder flagsMessage;
  auto flags = flagsMessage.initRoot<CompatibilityFlags>();
  flags.setTypeScriptImplementedStreams(true);
  TestFixture tsFixture({.featureFlags = flags.asReader()});
  expectWritableStreamUsableAfterDestinationFailure(tsFixture);
}

KJ_TEST("terminal abort signals mark RPC serialization ineligible") {
  capnp::MallocMessageBuilder flagsMessage;
  auto flags = flagsMessage.initRoot<CompatibilityFlags>();
  flags.setAbortSignalRpc(true);
  TestFixture fixture({.featureFlags = flags.asReader()});

  fixture.runInIoContext([](const TestFixture::Environment& env) {
    auto expectIneligible = [&](AbortSignal& signal) {
      RpcSerializerExternalHandler externalHandler(RpcSerializerExternalHandler::DUPLICATE,
          brokenCap().castAs<rpc::JsValue::ExternalPusher>(), kj::none);
      jsg::Serializer serializer(env.js, {.externalHandler = externalHandler});
      signal.serialize(env.js, serializer);
      KJ_EXPECT(serializer.release().data.size() > 0);
      KJ_EXPECT(externalHandler.size() == 0);
      KJ_EXPECT(externalHandler.getReplayability() == Replayability::INELIGIBLE);
    };

    auto aborted = AbortSignal::abort(env.js, kj::none);
    expectIneligible(*aborted);
    auto neverAborts =
        env.js.alloc<AbortSignal>(kj::none, kj::none, AbortSignal::Flag::NEVER_ABORTS);
    expectIneligible(*neverAborts);
  });
}

constexpr kj::StringPtr GATED_RECEIVER_SOURCE = R"JS(
  import { WorkerEntrypoint } from "cloudflare:workers";

  export default class extends WorkerEntrypoint {
    succeed() { return "ok"; }
    fail() { throw new Error("method failed"); }
    async failLater() {
      await null;
      throw new Error("method failed");
    }
  }
)JS"_kj;

// An actor's reply to an RPC call must not leave while its output gate is locked, whether the
// method returned or threw: a thrown error can carry unconfirmed state as well as a result can.
void expectReplyWaitsForOutputGate(kj::StringPtr method, bool succeeds) {
  auto io = kj::setupAsyncIo();
  capnp::MallocMessageBuilder flagsMessage;
  auto flags = flagsMessage.initRoot<CompatibilityFlags>();
  flags.setFetcherRpc(true);
  TestFixture receiver(TestFixture::SetupParams{
    .waitScope = io.waitScope,
    .mainModuleSource = GATED_RECEIVER_SOURCE,
    .actorId = Worker::Actor::Id(kj::str("gated-receiver")),
    .useRealTimers = false,
  });
  TestFixture sender(TestFixture::SetupParams{
    .waitScope = io.waitScope,
    .featureFlags = flags.asReader(),
    .useRealTimers = false,
  });

  auto gate = kj::newPromiseAndFulfiller<void>();
  auto blocker = receiver.getActor().getOutputGate().lockWhile(kj::mv(gate.promise), nullptr);

  kj::Maybe<bool> settled;
  sender.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto fetcher = env.js.alloc<Fetcher>(env.context.addObject<Fetcher::OutgoingFactory>(
                                             kj::heap<ReceiverOutgoingFactory>(receiver)),
        Fetcher::RequiresHostAndProtocol::YES);
    auto function = wrapMethod(env.js, *fetcher, method);
    v8::LocalVector<v8::Value> args(env.js.v8Isolate);
    auto result =
        jsg::JsFunction(function.getHandle(env.js)).call(env.js, env.js.undefined(), args);
    auto reply = env.context.awaitJs(
        env.js, env.js.toPromise(result).then(env.js, [&settled](jsg::Lock&, jsg::Value) {
      settled = true;
    }, [&settled](jsg::Lock&, jsg::Value) { settled = false; }));

    co_await kj::yieldUntilWouldSleep();
    KJ_EXPECT(settled == kj::none, "the reply left while the output gate was locked", method);

    gate.fulfiller->fulfill();
    co_await reply;
    KJ_EXPECT(settled == succeeds, method);
  });
  blocker.wait(io.waitScope);
}

KJ_TEST("an actor's RPC result waits for its output gate") {
  expectReplyWaitsForOutputGate("succeed"_kj, true);
}

KJ_TEST("an actor's synchronous RPC exception waits for its output gate") {
  expectReplyWaitsForOutputGate("fail"_kj, false);
}

KJ_TEST("an actor's asynchronous RPC exception waits for its output gate") {
  expectReplyWaitsForOutputGate("failLater"_kj, false);
}

// A channel whose token is issued asynchronously, as in a process sandbox, where the channel's
// owner is asked for it over RPC and may refuse.
class DelayedTokenChannel final: public IoChannelFactory::SubrequestChannel {
 public:
  explicit DelayedTokenChannel(kj::Promise<kj::Array<byte>> token): token(kj::mv(token)) {}

  kj::Own<WorkerInterface> startRequest(IoChannelFactory::SubrequestMetadata) override {
    KJ_UNREACHABLE;
  }
  void requireAllowsTransfer() override {}
  kj::OneOf<kj::Array<byte>, kj::Promise<kj::Array<byte>>> getTokenMaybeSync(
      IoChannelFactory::ChannelTokenUsage) override {
    auto result = kj::mv(KJ_ASSERT_NONNULL(token, "token requested twice"));
    token = kj::none;
    return kj::mv(result);
  }

 private:
  kj::Maybe<kj::Promise<kj::Array<byte>>> token;
};

constexpr kj::StringPtr DELAYED_TOKEN_RECEIVER_SOURCE = R"JS(
  import { WorkerEntrypoint } from "cloudflare:workers";

  export default class extends WorkerEntrypoint {
    describe(value) { return typeof value.fetch; }
    async callBackThenReturn(value, callback) {
      await callback();
      return "returned";
    }
  }
)JS"_kj;

// Calls `method` with a service stub whose token is `token`, followed by `extraArgs`, and returns
// the settled result: the returned string, or "rejected: <name>: <message>". If `pipelinedOn` is
// given, the call is made on the result of a call to that method, before the result arrives.
kj::Promise<kj::String> callWithDelayedTokenStub(const TestFixture::Environment& env,
    TestFixture& receiver,
    kj::StringPtr method,
    kj::Promise<kj::Array<byte>> token,
    kj::ArrayPtr<v8::Local<v8::Value>> extraArgs = nullptr,
    kj::Maybe<kj::StringPtr> pipelinedOn = kj::none) {
  auto& js = env.js;
  auto fetcher = js.alloc<Fetcher>(
      env.context.addObject<Fetcher::OutgoingFactory>(kj::heap<ReceiverOutgoingFactory>(receiver)),
      Fetcher::RequiresHostAndProtocol::YES);
  auto stub = js.alloc<Fetcher>(env.context.addObject<IoChannelFactory::SubrequestChannel>(
      kj::rc<DelayedTokenChannel>(kj::mv(token)).toOwn()));
  auto& fetcherHandler = KJ_REQUIRE_NONNULL(js.tryGetTypeHandler<jsg::Ref<Fetcher>>());

  auto function = [&]() {
    KJ_IF_SOME(first, pipelinedOn) {
      auto pending =
          jsg::JsFunction(wrapMethod(js, *fetcher, first).getHandle(js)).call(js, js.undefined());
      auto& promiseHandler = KJ_REQUIRE_NONNULL(js.tryGetTypeHandler<jsg::Ref<JsRpcPromise>>());
      auto promise = KJ_REQUIRE_NONNULL(promiseHandler.tryUnwrap(js, pending));
      return wrapMethod(js, KJ_REQUIRE_NONNULL(promise->getProperty(js, kj::str(method))));
    }
    return wrapMethod(js, *fetcher, method);
  }();
  v8::LocalVector<v8::Value> args(js.v8Isolate);
  args.push_back(fetcherHandler.wrap(js, kj::mv(stub)));
  for (auto arg: extraArgs) {
    args.push_back(arg);
  }
  auto result = jsg::JsFunction(function.getHandle(js)).call(js, js.undefined(), args);
  auto settled = js.toPromise(result).then(js, [](jsg::Lock& js, jsg::Value value) {
    return kj::str(jsg::JsValue(value.getHandle(js)));
  }, [](jsg::Lock& js, jsg::Value error) {
    auto object = KJ_REQUIRE_NONNULL(jsg::JsValue(error.getHandle(js)).tryCast<jsg::JsObject>());
    return kj::str("rejected: ", object.get(js, "name"_kj), ": ", object.get(js, "message"_kj));
  });
  return env.context.awaitJs(js, kj::mv(settled)).attach(kj::mv(function), kj::mv(fetcher));
}

KJ_TEST("an RPC argument with a delayed channel token is delivered once the token arrives") {
  auto io = kj::setupAsyncIo();
  capnp::MallocMessageBuilder flagsMessage;
  auto flags = flagsMessage.initRoot<CompatibilityFlags>();
  flags.setFetcherRpc(true);
  TestFixture receiver(TestFixture::SetupParams{
    .waitScope = io.waitScope,
    .mainModuleSource = DELAYED_TOKEN_RECEIVER_SOURCE,
    .useRealTimers = false,
  });
  TestFixture sender(TestFixture::SetupParams{
    .waitScope = io.waitScope,
    .featureFlags = flags.asReader(),
    .useRealTimers = false,
  });

  sender.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto token = kj::newPromiseAndFulfiller<kj::Array<byte>>();
    auto result = callWithDelayedTokenStub(env, receiver, "describe"_kj, kj::mv(token.promise));
    co_await kj::yieldUntilWouldSleep();
    token.fulfiller->fulfill(kj::heapArray<byte>({1, 2, 3}));
    KJ_EXPECT(co_await result == "function");
  });
}

constexpr kj::StringPtr DELAYED_TOKEN_ACTOR_SOURCE = R"JS(
  import { DurableObject } from "cloudflare:workers";

  export default class extends DurableObject {
    describe(value) { return typeof value.fetch; }
    number() { return 5; }
  }
)JS"_kj;

KJ_TEST("a Durable Object that has returned a primitive still receives a delayed channel token") {
  // The object's method returns, with a result that needs no pipeline, before the caller has the
  // token to deliver. The session has to stay usable until the caller has delivered it.
  auto io = kj::setupAsyncIo();
  capnp::MallocMessageBuilder flagsMessage;
  auto flags = flagsMessage.initRoot<CompatibilityFlags>();
  flags.setFetcherRpc(true);
  TestFixture receiver(TestFixture::SetupParams{
    .waitScope = io.waitScope,
    .mainModuleSource = DELAYED_TOKEN_ACTOR_SOURCE,
    .actorId = Worker::Actor::Id(kj::str("delayed-token-receiver")),
    .actorClassName = "default"_kj,
    .useRealTimers = false,
  });
  TestFixture sender(TestFixture::SetupParams{
    .waitScope = io.waitScope,
    .featureFlags = flags.asReader(),
    .useRealTimers = false,
  });

  util::Autogate::initAutogateNamesForTest(
      {"jsrpc-optional-call-pipeline"_kj, "jsrpc-session-ends-after-call"_kj},
      util::IgnoreAllAutogatesEnv::YES);
  KJ_DEFER(util::Autogate::deinitAutogate());

  sender.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto token = kj::newPromiseAndFulfiller<kj::Array<byte>>();
    auto result = callWithDelayedTokenStub(env, receiver, "describe"_kj, kj::mv(token.promise));
    co_await kj::yieldUntilWouldSleep();
    token.fulfiller->fulfill(kj::heapArray<byte>({1, 2, 3}));
    KJ_EXPECT(co_await result == "function");
  });
}

KJ_TEST("a call pipelined on a primitive fails as on an empty object even if a delayed channel "
        "token was pushed for it") {
  // The token is pushed to the pipeline of the result, ahead of the call. A result without a
  // pipeline has nothing to push to, so the push fails in the RPC system, as the call does. The
  // error to report is the one that the call is failed with when it is sent again.
  auto io = kj::setupAsyncIo();
  capnp::MallocMessageBuilder flagsMessage;
  auto flags = flagsMessage.initRoot<CompatibilityFlags>();
  flags.setFetcherRpc(true);
  TestFixture receiver(TestFixture::SetupParams{
    .waitScope = io.waitScope,
    .mainModuleSource = DELAYED_TOKEN_ACTOR_SOURCE,
    .actorId = Worker::Actor::Id(kj::str("delayed-token-receiver")),
    .actorClassName = "default"_kj,
    .useRealTimers = false,
  });
  TestFixture sender(TestFixture::SetupParams{
    .waitScope = io.waitScope,
    .featureFlags = flags.asReader(),
    .useRealTimers = false,
  });
  util::Autogate::initAutogateNamesForTest(
      {"jsrpc-optional-call-pipeline"_kj, "jsrpc-session-ends-after-call"_kj},
      util::IgnoreAllAutogatesEnv::YES);
  KJ_DEFER(util::Autogate::deinitAutogate());

  constexpr auto EXPECTED =
      "rejected: TypeError: The RPC receiver does not implement the method \"describe\"."_kj;
  sender.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
    // One token is pushed before the receiver's result arrives, and one is still to come when it
    // does.
    auto early = callWithDelayedTokenStub(env, receiver, "describe"_kj,
        kj::Promise<kj::Array<byte>>(kj::heapArray<byte>({1, 2, 3})), nullptr, "number"_kj);
    auto token = kj::newPromiseAndFulfiller<kj::Array<byte>>();
    auto late = callWithDelayedTokenStub(
        env, receiver, "describe"_kj, kj::mv(token.promise), nullptr, "number"_kj);
    auto earlyResult = co_await early;
    KJ_EXPECT(earlyResult == EXPECTED, earlyResult);
    auto lateResult = co_await late;
    KJ_EXPECT(lateResult == EXPECTED, lateResult);
  });
}

KJ_TEST("an RPC call fails with the error of a channel token its argument's owner refused") {
  auto io = kj::setupAsyncIo();
  capnp::MallocMessageBuilder flagsMessage;
  auto flags = flagsMessage.initRoot<CompatibilityFlags>();
  flags.setFetcherRpc(true);
  TestFixture receiver(TestFixture::SetupParams{
    .waitScope = io.waitScope,
    .mainModuleSource = DELAYED_TOKEN_RECEIVER_SOURCE,
    .useRealTimers = false,
  });
  TestFixture sender(TestFixture::SetupParams{
    .waitScope = io.waitScope,
    .featureFlags = flags.asReader(),
    .useRealTimers = false,
  });

  sender.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
    // The owner refuses only once the receiver is running the call, so the call has been
    // delivered, and would return, by the time the refusal reaches the sender.
    auto token = kj::newPromiseAndFulfiller<kj::Array<byte>>();
    v8::Local<v8::Value> refuse = env.js.wrapReturningFunction(env.js.v8Context(),
        [&fulfiller = *token.fulfiller](jsg::Lock& js, const v8::FunctionCallbackInfo<v8::Value>&) {
      fulfiller.reject(JSG_KJ_EXCEPTION(FAILED, DOMDataCloneError, "owner refused"));
      return v8::Local<v8::Value>(js.undefined());
    });
    auto result = callWithDelayedTokenStub(
        env, receiver, "callBackThenReturn"_kj, kj::mv(token.promise), kj::arr(refuse));
    KJ_EXPECT(co_await result == "rejected: DataCloneError: owner refused");
  });
}

}  // namespace
}  // namespace workerd::api
