// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Tests hang detection across JS-RPC session lifecycle edges over two-party Cap'n Proto RPC:
// - Throwing top-level calls (sync or async) do not trigger a spurious hang abort while the
//   remote caller has not yet sent Finish or Release.
// - Async rejections dispose argument stubs immediately rather than waiting for V8 GC.
// - Genuine hangs (methods that never settle, leaked argument stubs, and hanging waitUntil()
//   tasks after Finish) still trigger hang detection.

#include "worker-rpc.h"

#include <workerd/io/io-context.h>
#include <workerd/io/worker-interface.h>
#include <workerd/jsg/ser.h>
#include <workerd/tests/test-fixture.h>
#include <workerd/util/stream-utils.h>

#include <capnp/rpc-twoparty.h>
#include <kj/async-io.h>
#include <kj/test.h>

namespace workerd::api {
namespace {

constexpr kj::StringPtr CALLEE_SOURCE = R"JS(
  import { WorkerEntrypoint } from "cloudflare:workers";

  let leakedStub = null;

  export default class extends WorkerEntrypoint {
    async fail() {
      throw new Error("boom");
    }

    syncFail() {
      throw new Error("sync boom");
    }

    async failWithStub(stub) {
      throw new Error("stub boom");
    }

    async failAndLeakStub(stub) {
      leakedStub = stub.dup();
      throw new Error("leaked stub boom");
    }

    async failWithHangingWaitUntil() {
      this.ctx.waitUntil(new Promise(() => {}));
      throw new Error("waitUntil hang boom");
    }

    neverReturn() {
      return new Promise(() => {});
    }
  }
)JS"_kj;

class DummyRpcTarget final: public rpc::JsRpcTarget::Server {
 public:
  kj::Promise<void> call(CallContext) override {
    return kj::READY_NOW;
  }
};

void pumpIdle(kj::WaitScope& ws) {
  for (int i = 0; i < 3; ++i) {
    kj::yieldUntilWouldSleep().wait(ws);
  }
}

template <typename T>
void expectRejectContains(
    kj::Promise<T> promise, kj::WaitScope& ws, kj::StringPtr expectedSubstring) {
  bool threw = false;
  KJ_IF_SOME(exc, kj::runCatchingExceptions([&]() { promise.wait(ws); })) {
    threw = true;
    KJ_EXPECT(
        exc.getDescription().contains(expectedSubstring), exc.getDescription(), expectedSubstring);
  }
  KJ_EXPECT(threw, "expected rejection containing", expectedSubstring);
}

void setSingleStubArg(TestFixture& fixture,
    rpc::JsRpcTarget::CallParams::Builder callParams,
    rpc::JsRpcTarget::Client stubCap) {
  fixture.runInIoContext([&](const TestFixture::Environment& env) {
    auto& js = env.js;
    RpcSerializerExternalHandler externalHandler(
        RpcSerializerExternalHandler::TRANSFER, []() -> rpc::JsValue::ExternalPusher::Client {
      return KJ_EXCEPTION(UNIMPLEMENTED, "not used in test");
    }, []() -> kj::Maybe<TraceContextParent> { return kj::none; });
    jsg::Serializer serializer(js,
        jsg::Serializer::Options{
          .version = 15,
          .omitHeader = false,
          .treatClassInstancesAsPlainObjects = false,
          .externalHandler = externalHandler,
        });
    auto stub = js.alloc<JsRpcStub>(env.context.addObject(kj::heap(kj::mv(stubCap))), kj::none);
    auto& stubHandler = KJ_ASSERT_NONNULL(js.tryGetTypeHandler<jsg::Ref<JsRpcStub>>());
    auto arr = v8::Array::New(js.v8Isolate, 1);
    jsg::check(arr->Set(js.v8Context(), 0, stubHandler.wrap(js, kj::mv(stub))));
    serializer.write(js, jsg::JsValue(arr));
    auto released = serializer.release();

    auto args = callParams.getOperation().initCallWithArgs();
    args.setV8Serialized(released.data);
    auto orphanage = capnp::Orphanage::getForMessageContaining(args);
    args.adoptExternals(externalHandler.build(orphanage));
  });
}

struct SessionResult: public kj::Refcounted {
  kj::Maybe<EventOutcome> outcome;
  kj::Maybe<kj::Exception> error;
  uint drainedRequests = 0;
  kj::Maybe<kj::Own<kj::PromiseFulfiller<void>>> onDrain;
};

class DrainObserver final: public RequestObserver {
 public:
  explicit DrainObserver(kj::Own<SessionResult> result): result(kj::mv(result)) {}
  ~DrainObserver() noexcept(false) override {
    ++result->drainedRequests;
    KJ_IF_SOME(f, result->onDrain) {
      f->fulfill();
    }
  }

 private:
  kj::Own<SessionResult> result;
};

class SessionDispatcher final: public rpc::EventDispatcher::Server {
 public:
  SessionDispatcher(TestFixture& fixture, kj::Own<SessionResult> result)
      : fixture(fixture),
        result(kj::mv(result)) {}

  kj::Promise<void> jsRpcSession(JsRpcSessionContext context) override {
    auto worker = fixture.makeWorkerEntrypoint();
    auto event = kj::refcounted<JsRpcSessionCustomEvent>(
        JsRpcSessionCustomEvent::WORKER_RPC_EVENT_TYPE, kj::none);
    auto promise = worker->customEvent(kj::addRef(*event));

    auto results = context.getResults();
    results.setTopLevel(event->getCap());
    results.setSession(promise.then(
        [res = kj::addRef(*result), worker = kj::mv(worker), event = kj::mv(event)](
            WorkerInterface::CustomEvent::Result r) mutable {
      res->outcome = r.outcome;
      return rpc::JsRpcSession::Client(nullptr);
    },
        [res = kj::addRef(*result)](kj::Exception&& e) mutable -> rpc::JsRpcSession::Client {
      res->error = kj::mv(e);
      kj::throwException(KJ_ASSERT_NONNULL(res->error).clone());
    }));
    return kj::READY_NOW;
  }

 private:
  TestFixture& fixture;
  kj::Own<SessionResult> result;
};

// Connects a client and callee Worker over a real two-party Cap'n Proto pipe so that Finish and
// Release cross RpcConnectionState asynchronously, as in production.
struct RpcSessionHarness {
  kj::Own<SessionResult> result;
  TestFixture fixture;
  kj::TwoWayPipe pipe;
  capnp::TwoPartyServer server;
  capnp::TwoPartyClient client;
  rpc::JsRpcTarget::Client topLevel;
  rpc::JsRpcSession::Client session;

  RpcSessionHarness()
      : result(kj::refcounted<SessionResult>()),
        fixture({
          .mainModuleSource = CALLEE_SOURCE,
          .requestObserverFactory = kj::Function<kj::Own<RequestObserver>()>(
              [res = kj::addRef(*result)]() mutable -> kj::Own<RequestObserver> {
                return kj::refcounted<DrainObserver>(kj::addRef(*res));
              }),
        }),
        pipe(kj::newTwoWayPipe()),
        server(kj::heap<SessionDispatcher>(fixture, kj::addRef(*result))),
        client(*pipe.ends[1]),
        topLevel(nullptr),
        session(nullptr) {
    server.accept(kj::mv(pipe.ends[0]));
    auto dispatcher = client.bootstrap().castAs<rpc::EventDispatcher>();
    auto sent = dispatcher.jsRpcSessionRequest().send();
    topLevel = sent.getTopLevel();
    session = sent.getSession();
  }

  kj::WaitScope& ws() {
    return fixture.getWaitScope();
  }

  void waitForDrain() {
    if (result->drainedRequests > 0) return;
    auto [promise, fulfiller] = kj::newPromiseAndFulfiller<void>();
    result->onDrain = kj::mv(fulfiller);
    promise.wait(ws());
  }
};

KJ_TEST("JS-RPC async and sync throws do not hang-abort while waiting for Finish or Release") {
  struct MethodCase {
    kj::StringPtr method;
    kj::StringPtr expectedError;
  };
  for (const auto& [method, expectedError]:
      {MethodCase{"fail"_kj, "boom"_kj}, MethodCase{"syncFail"_kj, "sync boom"_kj}}) {
    // Release(topLevel) before Return/Finish so only the answer pipeline keeps the session open
    // until Finish arrives over the two-party pipe.
    {
      RpcSessionHarness h;
      auto req = h.topLevel.callRequest();
      req.setMethodName(method);
      auto sent = req.send();
      h.topLevel = nullptr;

      expectRejectContains(kj::mv(sent), h.ws(), expectedError);
      h.session.whenResolved().wait(h.ws());
      KJ_EXPECT(h.result->error == kj::none);
      KJ_EXPECT(KJ_ASSERT_NONNULL(h.result->outcome) == EventOutcome::OK);
    }

    // Finish(pipeline) first, then hold Release(topLevel) across idle.
    {
      RpcSessionHarness h;
      {
        auto req = h.topLevel.callRequest();
        req.setMethodName(method);
        expectRejectContains(req.send(), h.ws(), expectedError);
      }

      pumpIdle(h.ws());
      KJ_EXPECT(h.result->error == kj::none);
      KJ_EXPECT(h.result->outcome == kj::none);
      KJ_EXPECT(h.result->drainedRequests == 0);

      h.topLevel = nullptr;
      h.session.whenResolved().wait(h.ws());
      KJ_EXPECT(h.result->error == kj::none);
      KJ_EXPECT(KJ_ASSERT_NONNULL(h.result->outcome) == EventOutcome::OK);
    }
  }
}

KJ_TEST("JS-RPC async throw disposes argument stubs and still detects leaked stubs") {
  // Non-leaked argument stub is disposed on rejection without waiting for GC.
  {
    RpcSessionHarness h;
    auto req = h.topLevel.callRequest();
    req.setMethodName("failWithStub");
    setSingleStubArg(h.fixture, req, kj::heap<DummyRpcTarget>());

    expectRejectContains(req.send(), h.ws(), "stub boom"_kj);
    h.topLevel = nullptr;
    h.session.whenResolved().wait(h.ws());
    KJ_EXPECT(h.result->error == kj::none);
    KJ_EXPECT(KJ_ASSERT_NONNULL(h.result->outcome) == EventOutcome::OK);
  }

  // Leaked argument stub (via dup()) still triggers hang detection after Finish and Release.
  {
    RpcSessionHarness h;
    auto req = h.topLevel.callRequest();
    req.setMethodName("failAndLeakStub");
    setSingleStubArg(h.fixture, req, kj::heap<DummyRpcTarget>());

    expectRejectContains(req.send(), h.ws(), "leaked stub boom"_kj);
    h.topLevel = nullptr;
    expectRejectContains(h.session.whenResolved(), h.ws(), "hung"_kj);
  }
}

KJ_TEST("JS-RPC hanging method and hanging waitUntil still trigger hang detection") {
  // Initial hanging call triggers hang detection immediately.
  {
    RpcSessionHarness h;
    auto req = h.topLevel.callRequest();
    req.setMethodName("neverReturn");
    auto callPromise = req.send();

    expectRejectContains(kj::mv(callPromise), h.ws(), "hung"_kj);
    expectRejectContains(h.session.whenResolved(), h.ws(), "hung"_kj);
  }

  // Throwing with a hanging waitUntil() stays alive while topLevel is held, then drains cleanly via
  // hang abort once Release arrives.
  {
    RpcSessionHarness h;
    {
      auto req = h.topLevel.callRequest();
      req.setMethodName("failWithHangingWaitUntil");
      expectRejectContains(req.send(), h.ws(), "waitUntil hang boom"_kj);
    }

    pumpIdle(h.ws());
    KJ_EXPECT(h.result->error == kj::none);
    KJ_EXPECT(h.result->outcome == kj::none);
    KJ_EXPECT(h.result->drainedRequests == 0);

    h.topLevel = nullptr;
    h.session.whenResolved().wait(h.ws());
    KJ_EXPECT(h.result->error == kj::none);
    KJ_EXPECT(KJ_ASSERT_NONNULL(h.result->outcome) == EventOutcome::OK);
    // Confirm IncomingRequest::drain() actually finishes via hang abort rather than leaving the
    // hanging waitUntil() pending.
    h.waitForDrain();
    KJ_EXPECT(h.result->drainedRequests == 1);
  }
}

}  // namespace
}  // namespace workerd::api
