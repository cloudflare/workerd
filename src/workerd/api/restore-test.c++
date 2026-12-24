// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#include "http.h"
#include "restore.h"
#include "worker-rpc.h"

#include <workerd/io/frankenvalue.h>
#include <workerd/io/io-channels.h>
#include <workerd/io/io-context.h>
#include <workerd/io/worker-interface.capnp.h>
#include <workerd/io/worker-interface.h>
#include <workerd/jsg/script.h>
#include <workerd/tests/test-fixture.h>

#include <kj/test.h>

namespace workerd::api {
namespace {

struct NoopTaskErrorHandler final: public kj::TaskSet::ErrorHandler {
  void taskFailed(kj::Exception&&) override {}
};

// A SubrequestChannel that owns a heap KJ async object so finalizing it inside V8 garbage
// collection trips DISALLOW_KJ_IO_DESTRUCTORS_SCOPE.
class AsyncGuardedSubrequestChannel final: public IoChannelFactory::SubrequestChannel {
 public:
  AsyncGuardedSubrequestChannel(bool& created, bool& destroyed): destroyed(destroyed) {
    created = true;
  }
  ~AsyncGuardedSubrequestChannel() noexcept(false) {
    destroyed = true;
  }

  kj::Own<WorkerInterface> startRequest(IoChannelFactory::SubrequestMetadata) override {
    KJ_UNIMPLEMENTED("not used in this test");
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

struct ChannelTestIoChannelFactory final: public TestFixture::DummyIoChannelFactory {
  ChannelTestIoChannelFactory(TimerChannel& timer, bool& channelCreated, bool& channelDestroyed)
      : DummyIoChannelFactory(timer),
        channelCreated(channelCreated),
        channelDestroyed(channelDestroyed) {}

  kj::Rc<SubrequestChannel> getSubrequestChannelResolved(
      uint, kj::Maybe<Frankenvalue>, kj::Maybe<VersionRequest>, Persistent) override {
    return kj::rc<AsyncGuardedSubrequestChannel>(channelCreated, channelDestroyed);
  }

  bool& channelCreated;
  bool& channelDestroyed;
};

// A JsRpcTarget::Server that owns a heap KJ async object so finalizing it inside V8 garbage
// collection trips DISALLOW_KJ_IO_DESTRUCTORS_SCOPE.
class AsyncGuardedRpcTarget final: public rpc::JsRpcTarget::Server {
 public:
  explicit AsyncGuardedRpcTarget(bool& destroyed): destroyed(destroyed) {}
  ~AsyncGuardedRpcTarget() noexcept(false) {
    destroyed = true;
  }

 private:
  bool& destroyed;
  kj::PromiseFulfillerPair<void> asyncGuard = kj::newPromiseAndFulfiller<void>();
};

KJ_TEST("restoreCurrentEntrypoint releases captured cap-table channels with its IoContext") {
  TestFixture fixture;
  auto context = fixture.newStatelessIoContext();
  auto request = fixture.newIncomingRequest(*context);
  bool channelCreated = false;
  bool channelDestroyed = false;

  fixture.enterContext(*request, [&](const TestFixture::Environment& env) {
    auto& js = env.js;
    auto handlerObj = js.obj();
    auto pendingFn = KJ_ASSERT_NONNULL(
        jsg::NonModuleScript::compile(js, "() => new Promise(() => {})"_kj, "pending.js"_kj)
            .runAndReturn(js)
            .tryCast<jsg::JsFunction>());
    handlerObj.set(
        js, jsg::JsValue(js.symbolInternal("cloudflare:workers:restore")), jsg::JsValue(pendingFn));
    env.context.setEntrypointHandler(js, handlerObj);

    auto stub = js.alloc<Fetcher>(env.context.addObject<IoChannelFactory::SubrequestChannel>(
        kj::rc<AsyncGuardedSubrequestChannel>(channelCreated, channelDestroyed)));
    auto& fetcherHandler = KJ_ASSERT_NONNULL(js.tryGetTypeHandler<jsg::Ref<Fetcher>>());
    auto params = js.obj();
    params.set(js, "service"_kj, jsg::JsValue(fetcherHandler.wrap(js, kj::mv(stub))));

    auto& rpcStubHandler = KJ_ASSERT_NONNULL(js.tryGetTypeHandler<jsg::Ref<JsRpcStub>>());
    auto promise = restoreCurrentEntrypoint(js, params, rpcStubHandler);
    promise.markAsHandled(js);
  });

  context->abort(KJ_EXCEPTION(FAILED, "request canceled"));
  request = nullptr;
  context = nullptr;
  fixture.pollEventLoop();

  // The Frankenvalue captured by restoreCurrentEntrypoint()'s continuation must be owned by the
  // IoContext rather than left on the V8 heap until garbage collection.
  KJ_EXPECT(channelDestroyed);

  fixture.expectNoKjIoOnV8Heap();
}

KJ_TEST("RestoreServiceCustomEvent does not strand SubrequestChannel on V8 heap on termination") {
  TerminationTrigger termination;
  bool channelCreated = false;
  bool channelDestroyed = false;
  static constexpr auto SCRIPT = R"JS(
    import { restore } from "cloudflare:workers";
    export default {
      [restore]() {
        // The first two turns let restore coercion and capability extraction run. Terminate
        // before the extra awaitJs reaction that the old implementation needed for handoff.
        queueMicrotask(() => queueMicrotask(() => queueMicrotask(() => {
          globalThis.triggerTerminate();
          for (;;) {}
        })));
        return globalThis.restoredService;
      },
    };
  )JS"_kj;

  TestFixture fixture(TestFixture::SetupParams{
    .mainModuleSource = SCRIPT,
    .ioChannelFactory = kj::Function<kj::Rc<IoChannelFactory>(TimerChannel&)>(
        [&](TimerChannel& timer) -> kj::Rc<IoChannelFactory> {
    return kj::rc<ChannelTestIoChannelFactory>(timer, channelCreated, channelDestroyed);
  }),
  });

  fixture.enterWorkerLockSynchronously([&](Worker::Lock& lock) {
    JSG_WITHIN_CONTEXT_SCOPE(lock, lock.getContext(), [&](jsg::Lock& js) {
      termination.install(js);
      auto stub = js.alloc<Fetcher>(0, Fetcher::RequiresHostAndProtocol::YES);
      auto& fetcherHandler = KJ_ASSERT_NONNULL(js.tryGetTypeHandler<jsg::Ref<Fetcher>>());
      js.global().set(
          js, "restoredService"_kj, jsg::JsValue(fetcherHandler.wrap(js, kj::mv(stub))));
    });
  });

  {
    NoopTaskErrorHandler errorHandler;
    kj::TaskSet waitUntilTasks(errorHandler);
    auto context = fixture.newStatelessIoContext();
    auto request = fixture.newUndeliveredIncomingRequest(*context);
    auto event = kj::refcounted<RestoreServiceCustomEvent>(
        RestoreServiceCustomEvent::RESTORE_SERVICE_EVENT_TYPE, Frankenvalue());
    auto runPromise =
        event->run(kj::mv(request), kj::none, kj::none, Frankenvalue(), waitUntilTasks, false)
            .eagerlyEvaluate(nullptr);
    fixture.pollEventLoop();
    KJ_EXPECT(termination.wasCalled());
    context->abort(KJ_EXCEPTION(FAILED, "terminated"));
    runPromise = nullptr;
    event = nullptr;
    waitUntilTasks.clear();
    context = nullptr;
    fixture.pollEventLoop();
  }

  KJ_EXPECT(channelCreated);
  KJ_EXPECT(channelDestroyed);

  fixture.expectNoKjIoOnV8Heap();
}

KJ_TEST("RestoreRpcStubCustomEvent does not strand JsRpcTarget::Client on V8 heap on termination") {
  TerminationTrigger termination;
  static bool targetDestroyed = false;
  targetDestroyed = false;
  static constexpr auto SCRIPT = R"JS(
    import { restore } from "cloudflare:workers";
    export default {
      [restore]() {
        const stub = globalThis.makeRpcStub();
        // The first two turns let restore coercion and capability extraction run. Terminate
        // before the extra awaitJs reaction that the old implementation needed for handoff.
        queueMicrotask(() => queueMicrotask(() => queueMicrotask(() => {
          globalThis.triggerTerminate();
          for (;;) {}
        })));
        return stub;
      },
    };
  )JS"_kj;

  TestFixture fixture(TestFixture::SetupParams{.mainModuleSource = SCRIPT});

  fixture.enterWorkerLockSynchronously([&](Worker::Lock& lock) {
    JSG_WITHIN_CONTEXT_SCOPE(lock, lock.getContext(), [&](jsg::Lock& js) {
      termination.install(js);
      auto makeStub = jsg::check(
          v8::Function::New(js.v8Context(), [](const v8::FunctionCallbackInfo<v8::Value>& info) {
        auto& js = jsg::Lock::from(info.GetIsolate());
        auto& ioctx = IoContext::current();
        rpc::JsRpcTarget::Client client = kj::heap<AsyncGuardedRpcTarget>(targetDestroyed);
        auto stub = js.alloc<JsRpcStub>(ioctx.addObject(kj::heap(kj::mv(client))), kj::none);
        auto& rpcStubHandler = KJ_ASSERT_NONNULL(js.tryGetTypeHandler<jsg::Ref<JsRpcStub>>());
        info.GetReturnValue().Set(rpcStubHandler.wrap(js, kj::mv(stub)));
      }));
      js.global().set(js, "makeRpcStub"_kj, jsg::JsValue(makeStub));
    });
  });

  {
    NoopTaskErrorHandler errorHandler;
    kj::TaskSet waitUntilTasks(errorHandler);
    auto context = fixture.newStatelessIoContext();
    auto request = fixture.newUndeliveredIncomingRequest(*context);
    auto event = kj::refcounted<RestoreRpcStubCustomEvent>(
        RestoreRpcStubCustomEvent::RESTORE_RPC_STUB_EVENT_TYPE, Frankenvalue());
    auto runPromise =
        event->run(kj::mv(request), kj::none, kj::none, Frankenvalue(), waitUntilTasks, false)
            .eagerlyEvaluate(nullptr);
    fixture.pollEventLoop();
    KJ_EXPECT(termination.wasCalled());
    context->abort(KJ_EXCEPTION(FAILED, "terminated"));
    runPromise = nullptr;
    event = nullptr;
    waitUntilTasks.clear();
    context = nullptr;
    fixture.pollEventLoop();
  }

  KJ_EXPECT(targetDestroyed);

  fixture.expectNoKjIoOnV8Heap();
}

}  // namespace
}  // namespace workerd::api
