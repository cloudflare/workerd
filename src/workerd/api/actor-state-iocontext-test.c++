// Copyright (c) 2017-2023 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#include <workerd/api/actor-state.h>
#include <workerd/api/actor.h>
#include <workerd/api/export-loopback.h>
#include <workerd/io/actor-id.h>
#include <workerd/io/io-channels.h>
#include <workerd/io/io-context.h>
#include <workerd/io/stored-value.h>
#include <workerd/jsg/script.h>
#include <workerd/tests/test-fixture.h>

#include <kj/encoding.h>
#include <kj/test.h>

#include <algorithm>

namespace workerd::api {
namespace {

using workerd::TestFixture;

bool contains(kj::StringPtr haystack, kj::StringPtr needle) {
  return std::search(haystack.begin(), haystack.end(), needle.begin(), needle.end()) !=
      haystack.end();
}

class MockActorId: public ActorIdFactory::ActorId {
 public:
  MockActorId(kj::String id): id(kj::mv(id)) {}
  kj::String toString() const override {
    return kj::str("MockActorId<", id, ">");
  }

  kj::Maybe<kj::StringPtr> getName() const override {
    return kj::none;
  }

  kj::Maybe<kj::StringPtr> getJurisdiction() const override {
    return kj::none;
  }

  bool equals(const ActorId& other) const override {
    return false;
  }

  kj::Own<ActorId> clone() const override {
    return kj::heap<MockActorId>(kj::heapString(id));
  }

  virtual ~MockActorId() {};

 private:
  kj::String id;
};

void runBadDeserialization(jsg::Lock& lock, kj::StringPtr expectedId) {
  // FF = kVersion token, 0E = version 15, 06 = an unknown tag value
  kj::StringPtr invalidV8Hex = "FF0E06"_kj;
  auto invalidV8Value = kj::decodeHex(invalidV8Hex.asArray());
  try {
    deserializeV8Value(lock, "some-key"_kj, invalidV8Value);
    KJ_FAIL_ASSERT("deserializeV8Value should have failed.");
  } catch (kj::Exception& ex) {
    if (ex.getDescription().startsWith("actor storage deserialization failed")) {
      KJ_ASSERT(contains(ex.getDescription(), expectedId));
    } else {
      throw;
    }
  }
}

void runBadDeserializationInIoContext(TestFixture& fixture, kj::StringPtr expectedId) {
  fixture.runInIoContext(
      [expectedId](const workerd::TestFixture::Environment& env) -> kj::Promise<void> {
    runBadDeserialization(env.lock, expectedId);
    return kj::READY_NOW;
  });
}

// TODO(maybe) It would be nice to have a test that tests the case when there's no IoContext,
// but that's a royal pain to set up in this test file we'd basically only test that we don't
// crash, which the actor-state-test.c++ does for us.

KJ_TEST("no actor specified") {
  TestFixture fixture;
  runBadDeserializationInIoContext(fixture, "actorId = ;"_kj);
}

KJ_TEST("actor specified with string id") {
  Worker::Actor::Id id = kj::str("testActorId");
  TestFixture fixture(TestFixture::SetupParams{.actorId = kj::mv(id)});
  runBadDeserializationInIoContext(fixture, "actorId = testActorId;"_kj);
}

KJ_TEST("actor specified with ActorId object") {
  kj::Own<ActorIdFactory::ActorId> mockActorId = kj::heap<MockActorId>(kj::str("testActorId"));
  Worker::Actor::Id id = kj::mv(mockActorId);
  TestFixture fixture(TestFixture::SetupParams{
    .actorId = kj::mv(id),
  });
  runBadDeserializationInIoContext(fixture, "actorId = MockActorId<testActorId>;"_kj);
}

// An ActorClassChannel that owns a heap KJ async object so finalizing it inside V8 garbage
// collection trips DISALLOW_KJ_IO_DESTRUCTORS_SCOPE.
class AsyncGuardedActorClassChannel final: public IoChannelFactory::ActorClassChannel {
 public:
  AsyncGuardedActorClassChannel(bool& created, bool& destroyed): destroyed(destroyed) {
    created = true;
  }
  ~AsyncGuardedActorClassChannel() noexcept(false) {
    destroyed = true;
  }

  void requireAllowsTransfer() override {}

  kj::OneOf<kj::Array<kj::byte>, kj::Promise<kj::Array<kj::byte>>> getTokenMaybeSync(
      IoChannelFactory::ChannelTokenUsage) override {
    return kj::Array<kj::byte>();
  }

 private:
  bool& destroyed;
  kj::PromiseFulfillerPair<void> asyncGuard = kj::newPromiseAndFulfiller<void>();
};

class DummyActorChannel final: public IoChannelFactory::ActorChannel {
 public:
  kj::Own<WorkerInterface> startRequest(IoChannelFactory::SubrequestMetadata) override {
    KJ_UNIMPLEMENTED("not used in this test");
  }
  void requireAllowsTransfer() override {}
  kj::OneOf<kj::Array<kj::byte>, kj::Promise<kj::Array<kj::byte>>> getTokenMaybeSync(
      IoChannelFactory::ChannelTokenUsage) override {
    return kj::Array<kj::byte>();
  }
};

struct ActorClassTestIoChannelFactory final: public TestFixture::DummyIoChannelFactory {
  ActorClassTestIoChannelFactory(TimerChannel& timer, bool& channelCreated, bool& channelDestroyed)
      : DummyIoChannelFactory(timer),
        channelCreated(channelCreated),
        channelDestroyed(channelDestroyed) {}

  kj::Rc<ActorClassChannel> getActorClassResolved(
      uint, kj::Maybe<Frankenvalue>, Persistent) override {
    return kj::rc<AsyncGuardedActorClassChannel>(channelCreated, channelDestroyed);
  }

  bool& channelCreated;
  bool& channelDestroyed;
};

class CapturingFacetManager final: public Worker::Actor::FacetManager {
 public:
  uint getDepth() const override {
    return 0;
  }

  kj::Rc<IoChannelFactory::ActorChannel> getFacet(
      kj::StringPtr, kj::Function<kj::Promise<StartInfo>()> getStartInfo) override {
    capturedGetStartInfo = kj::mv(getStartInfo);
    return kj::rc<DummyActorChannel>();
  }

  void abortFacet(kj::StringPtr, kj::Exception) override {}
  kj::Promise<void> deleteFacet(kj::StringPtr) override {
    return addPendingCommit();
  }
  kj::Promise<void> cloneFacet(kj::StringPtr, kj::StringPtr) override {
    return addPendingCommit();
  }

  // The commits of deleteFacet() and cloneFacet() calls, in order.
  kj::Vector<kj::Own<kj::PromiseFulfiller<void>>> pendingCommits;

  kj::Maybe<kj::Function<kj::Promise<StartInfo>()>> capturedGetStartInfo;

 private:
  kj::Promise<void> addPendingCommit() {
    auto paf = kj::newPromiseAndFulfiller<void>();
    pendingCommits.add(kj::mv(paf.fulfiller));
    return kj::mv(paf.promise);
  }
};

KJ_TEST("DurableObjectFacets::delete and clone hold the output gate until they are durable") {
  TestFixture fixture(
      TestFixture::SetupParams{.actorId = Worker::Actor::Id(kj::str("parent-actor"))});

  CapturingFacetManager facetManager;
  auto context = fixture.newIoContext();
  auto request = fixture.newIncomingRequest(*context);
  auto& gate = context->getActorOrThrow().getOutputGate();

  auto change = [&](auto func) {
    fixture.enterContext(*request, [&](const TestFixture::Environment& env) {
      auto facets = env.js.alloc<DurableObjectFacets>(
          env.context.addObject<Worker::Actor::FacetManager>(facetManager), IsReplica::NO);
      func(env.js, *facets);
    });
    return gate.wait(nullptr);
  };

  auto afterDelete = change(
      [](jsg::Lock& js, DurableObjectFacets& facets) { facets.delete_(js, kj::str("child")); });
  KJ_ASSERT(facetManager.pendingCommits.size() == 1);
  KJ_EXPECT(!afterDelete.poll(fixture.getWaitScope()));
  facetManager.pendingCommits[0]->fulfill();
  afterDelete.wait(fixture.getWaitScope());

  auto afterClone = change([](jsg::Lock& js, DurableObjectFacets& facets) {
    facets.clone(js, kj::str("child"), kj::str("copy"));
  });
  KJ_ASSERT(facetManager.pendingCommits.size() == 2);
  KJ_EXPECT(!afterClone.poll(fixture.getWaitScope()));
  facetManager.pendingCommits[1]->reject(KJ_EXCEPTION(FAILED, "commit failed"));
  KJ_EXPECT_THROW_MESSAGE("commit failed", afterClone.wait(fixture.getWaitScope()));
  KJ_EXPECT(gate.isBroken());
}

KJ_TEST("DurableObjectFacets::delete and clone fail at once on a replica") {
  TestFixture fixture(
      TestFixture::SetupParams{.actorId = Worker::Actor::Id(kj::str("parent-actor"))});

  CapturingFacetManager facetManager;
  fixture.runInIoContext([&](const TestFixture::Environment& env) {
    auto facets = env.js.alloc<DurableObjectFacets>(
        env.context.addObject<Worker::Actor::FacetManager>(facetManager), IsReplica::YES);
    KJ_EXPECT_THROW_MESSAGE("jsg.Error: Replica Durable Objects cannot call facets.delete().",
        facets->delete_(env.js, kj::str("child")));
    KJ_EXPECT_THROW_MESSAGE("jsg.Error: Replica Durable Objects cannot call facets.clone().",
        facets->clone(env.js, kj::str("child"), kj::str("copy")));
  });
  KJ_EXPECT(facetManager.pendingCommits.empty());
}

KJ_TEST("DurableObjectFacets::get does not strand ActorClassChannel on V8 heap on termination") {
  TerminationTrigger termination;
  bool channelCreated = false;
  bool channelDestroyed = false;

  TestFixture fixture(TestFixture::SetupParams{
    .actorId = Worker::Actor::Id(kj::str("parent-actor")),
    .ioChannelFactory = kj::Function<kj::Rc<IoChannelFactory>(TimerChannel&)>(
        [&](TimerChannel& timer) -> kj::Rc<IoChannelFactory> {
    return kj::rc<ActorClassTestIoChannelFactory>(timer, channelCreated, channelDestroyed);
  }),
  });

  CapturingFacetManager facetManager;
  auto context = fixture.newIoContext();
  auto request = fixture.newIncomingRequest(*context);

  fixture.enterContext(*request, [&](const TestFixture::Environment& env) {
    auto& js = env.js;
    termination.install(js);
    auto scheduleTerminate = KJ_ASSERT_NONNULL(jsg::NonModuleScript::compile(js,
        "() => { queueMicrotask(() => queueMicrotask(() => { "
        "globalThis.triggerTerminate(); for (;;) {} })); }"_kj,
        "term.js"_kj)
                                                   .runAndReturn(js)
                                                   .tryCast<jsg::JsFunction>());

    auto facets = js.alloc<DurableObjectFacets>(
        env.context.addObject<Worker::Actor::FacetManager>(facetManager), IsReplica::NO);
    auto actorClass = js.alloc<DurableObjectClass>(0);
    auto stub = facets->get(js, kj::str("child"),
        jsg::Function<jsg::Promise<DurableObjectFacets::StartupOptions>()>(
            [scheduleTerminate = js.v8Ref(v8::Local<v8::Function>(scheduleTerminate)),
                actorClass = kj::mv(actorClass)](
                jsg::Lock& js) mutable -> jsg::Promise<DurableObjectFacets::StartupOptions> {
      // Queue a microtask that schedules termination right after the first microtask turn so
      // an intermediate .then() reaction would strand StartInfo on the V8 heap before awaitJs()
      // could unwrap it.
      jsg::JsFunction(scheduleTerminate.getHandle(js)).call(js, js.undefined());
      return js.resolvedPromise(DurableObjectFacets::StartupOptions{
        .$class = actorClass.addRef(),
        .id = kj::str("child-id"),
      });
    }));

    // Trigger FacetOutgoingFactory::getOrCreateActorChannel() so FacetManager captures
    // getStartInfo.
    (void)stub.getServiceTarget().getSubrequestChannel(env.context);
  });

  auto startInfoPromise = KJ_ASSERT_NONNULL(facetManager.capturedGetStartInfo)()
                              .then([](Worker::Actor::FacetManager::StartInfo) {
  }).eagerlyEvaluate(nullptr);
  fixture.pollEventLoop();

  KJ_EXPECT(termination.wasCalled());
  KJ_EXPECT(channelCreated);

  context->abort(KJ_EXCEPTION(FAILED, "terminated"));
  startInfoPromise = nullptr;
  facetManager.capturedGetStartInfo = kj::none;
  request = nullptr;
  context = nullptr;
  fixture.pollEventLoop();

  KJ_EXPECT(channelDestroyed);

  fixture.expectNoKjIoOnV8Heap();
}

KJ_TEST("DurableObjectFacets::get handles async startup, rejection, and cancellation") {
  bool channelCreated = false;
  bool channelDestroyed = false;

  TestFixture fixture(TestFixture::SetupParams{
    .actorId = Worker::Actor::Id(kj::str("parent-actor")),
    .ioChannelFactory = kj::Function<kj::Rc<IoChannelFactory>(TimerChannel&)>(
        [&](TimerChannel& timer) -> kj::Rc<IoChannelFactory> {
    return kj::rc<ActorClassTestIoChannelFactory>(timer, channelCreated, channelDestroyed);
  }),
  });

  CapturingFacetManager facetManager;
  auto context = fixture.newIoContext();
  auto request = fixture.newIncomingRequest(*context);

  // 1. Async resolution inheriting parent actor ID.
  {
    kj::Maybe<jsg::Promise<DurableObjectFacets::StartupOptions>::Resolver> pendingResolver;
    kj::Maybe<jsg::Ref<DurableObjectClass>> savedClass;

    fixture.enterContext(*request, [&](const TestFixture::Environment& env) {
      auto& js = env.js;
      auto facets = js.alloc<DurableObjectFacets>(
          env.context.addObject<Worker::Actor::FacetManager>(facetManager), IsReplica::NO);
      savedClass = js.alloc<DurableObjectClass>(0);
      auto stub = facets->get(js, kj::str("child-inherit"),
          jsg::Function<jsg::Promise<DurableObjectFacets::StartupOptions>()>(
              [&](jsg::Lock& js) -> jsg::Promise<DurableObjectFacets::StartupOptions> {
        auto [promise, resolver] = js.newPromiseAndResolver<DurableObjectFacets::StartupOptions>();
        pendingResolver = kj::mv(resolver);
        return kj::mv(promise);
      }));
      (void)stub.getServiceTarget().getSubrequestChannel(env.context);
    });

    auto startInfoPromise = KJ_ASSERT_NONNULL(facetManager.capturedGetStartInfo)();
    fixture.pollEventLoop();
    KJ_EXPECT(!channelCreated);

    fixture.enterContext(*request, [&](const TestFixture::Environment& env) {
      KJ_ASSERT_NONNULL(pendingResolver)
          .resolve(env.js,
              DurableObjectFacets::StartupOptions{
                .$class = KJ_ASSERT_NONNULL(savedClass).addRef(),
                .id = kj::none,
              });
      pendingResolver = kj::none;
      savedClass = kj::none;
    });

    auto startInfo = startInfoPromise.wait(fixture.getWaitScope());
    KJ_EXPECT(channelCreated);
    KJ_EXPECT(KJ_ASSERT_NONNULL(startInfo.id.tryGet<kj::String>()) == "parent-actor");
  }
  KJ_EXPECT(channelDestroyed);

  // 2. Async rejection propagates to the StartInfo promise.
  {
    kj::Maybe<jsg::Promise<DurableObjectFacets::StartupOptions>::Resolver> pendingResolver;

    fixture.enterContext(*request, [&](const TestFixture::Environment& env) {
      auto& js = env.js;
      auto facets = js.alloc<DurableObjectFacets>(
          env.context.addObject<Worker::Actor::FacetManager>(facetManager), IsReplica::NO);
      auto stub = facets->get(js, kj::str("child-reject"),
          jsg::Function<jsg::Promise<DurableObjectFacets::StartupOptions>()>(
              [&](jsg::Lock& js) -> jsg::Promise<DurableObjectFacets::StartupOptions> {
        auto [promise, resolver] = js.newPromiseAndResolver<DurableObjectFacets::StartupOptions>();
        pendingResolver = kj::mv(resolver);
        return kj::mv(promise);
      }));
      (void)stub.getServiceTarget().getSubrequestChannel(env.context);
    });

    auto startInfoPromise = KJ_ASSERT_NONNULL(facetManager.capturedGetStartInfo)();
    fixture.pollEventLoop();

    fixture.enterContext(*request, [&](const TestFixture::Environment& env) {
      KJ_ASSERT_NONNULL(pendingResolver).reject(env.js, env.js.error("startup options failed"_kj));
      pendingResolver = kj::none;
    });

    auto result =
        kj::runCatchingExceptions([&]() { (void)startInfoPromise.wait(fixture.getWaitScope()); });
    KJ_EXPECT(KJ_ASSERT_NONNULL(result).getDescription().contains("startup options failed"));
  }

  // 3. Cancellation before startup options resolve skips conversion.
  {
    channelCreated = false;
    channelDestroyed = false;
    kj::Maybe<jsg::Promise<DurableObjectFacets::StartupOptions>::Resolver> pendingResolver;
    kj::Maybe<jsg::Ref<DurableObjectClass>> savedClass;

    fixture.enterContext(*request, [&](const TestFixture::Environment& env) {
      auto& js = env.js;
      auto facets = js.alloc<DurableObjectFacets>(
          env.context.addObject<Worker::Actor::FacetManager>(facetManager), IsReplica::NO);
      savedClass = js.alloc<DurableObjectClass>(0);
      auto stub = facets->get(js, kj::str("child-cancel"),
          jsg::Function<jsg::Promise<DurableObjectFacets::StartupOptions>()>(
              [&](jsg::Lock& js) -> jsg::Promise<DurableObjectFacets::StartupOptions> {
        auto [promise, resolver] = js.newPromiseAndResolver<DurableObjectFacets::StartupOptions>();
        pendingResolver = kj::mv(resolver);
        return kj::mv(promise);
      }));
      (void)stub.getServiceTarget().getSubrequestChannel(env.context);
    });

    {
      auto startInfoPromise = KJ_ASSERT_NONNULL(facetManager.capturedGetStartInfo)();
      fixture.pollEventLoop();
      // Drop startInfoPromise before resolving getStartupOptions.
    }

    fixture.enterContext(*request, [&](const TestFixture::Environment& env) {
      KJ_ASSERT_NONNULL(pendingResolver)
          .resolve(env.js,
              DurableObjectFacets::StartupOptions{
                .$class = KJ_ASSERT_NONNULL(savedClass).addRef(),
                .id = kj::str("canceled-child"),
              });
      pendingResolver = kj::none;
      savedClass = kj::none;
    });
    fixture.pollEventLoop();
    KJ_EXPECT(!channelCreated);
  }

  facetManager.capturedGetStartInfo = kj::none;
  fixture.drainAndDestroy(kj::mv(request));
  context = nullptr;
}

}  // namespace
}  // namespace workerd::api
