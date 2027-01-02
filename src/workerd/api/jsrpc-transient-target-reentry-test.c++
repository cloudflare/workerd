// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Pins how the server of a transient target (an RpcTarget that a method returned, or that a call
// received) enters its IoContext and disposes of the stubs a call receives as arguments. In C++
// this is TransientJsRpcTarget, which enters through IoContext::makeReentryCallback<TOP_UP>(). A
// replacement server must behave the same: it adds a value to `Server` and selects itself in
// paramsFor(), and every case runs against it too.

#include "worker-rpc.h"

#include <workerd/io/actor-id.h>
#include <workerd/io/io-context.h>
#include <workerd/io/worker-interface.h>
#include <workerd/jsg/ser.h>
#include <workerd/jsg/util.h>
#include <workerd/tests/test-fixture.h>

#include <capnp/message.h>
#include <kj/async-io.h>
#include <kj/test.h>

namespace workerd::api {
namespace {

constexpr kj::StringPtr SOURCE = R"JS(
  import { DurableObject, RpcTarget } from "cloudflare:workers";
  globalThis.calls = 0;
  globalThis.holds = 0;
  globalThis.held = [];
  class Counter extends RpcTarget {
    increment() { return ++globalThis.calls; }
    async cancelDuringSerialization() {
      await new Promise(resolve => { globalThis.resume = resolve; });
      return {
        get value() {
          globalThis.cancelCall();
          return 42;
        }
      };
    }
    hold(...stubs) {
      ++globalThis.holds;
      // Kept reachable, so that GC can't end the call while a test still holds it.
      const pending = new Promise(() => {});
      globalThis.held.push(pending);
      return pending;
    }
    reject(...stubs) { return Promise.reject(new Error("rejected")); }
    throwNow(...stubs) { throw new Error("thrown"); }
  }
  globalThis.makeCounter = () => new Counter();
  export default class extends DurableObject {}
)JS"_kj;

// Which server serves the transient target.
enum class Server { CPP };

constexpr Server SERVERS[] = {Server::CPP};

kj::StringPtr KJ_STRINGIFY(Server server) {
  switch (server) {
    case Server::CPP:
      return "C++"_kj;
  }
  KJ_UNREACHABLE;
}

TestFixture::SetupParams paramsFor(Server server) {
  TestFixture::SetupParams params;
  params.mainModuleSource = SOURCE;
  switch (server) {
    case Server::CPP:
      // The only server today, in every test variant.
      break;
  }
  return params;
}

class MockActorId final: public ActorIdFactory::ActorId {
 public:
  kj::String toString() const override {
    return kj::str("transient-target-reentry-test");
  }
  kj::Maybe<kj::StringPtr> getName() const override {
    return kj::none;
  }
  kj::Maybe<kj::StringPtr> getJurisdiction() const override {
    return kj::none;
  }
  bool equals(const ActorId& other) const override {
    return toString() == other.toString();
  }
  kj::Own<ActorId> clone() const override {
    return kj::heap<MockActorId>();
  }
};

// The actor has a real id, so that the server can annotate errors with it.
TestFixture::SetupParams actorParamsFor(Server server) {
  auto params = paramsFor(server);
  params.actorId = Worker::Actor::Id(kj::Own<ActorIdFactory::ActorId>(kj::heap<MockActorId>()));
  params.actorClassName = "default"_kj;
  return params;
}

class ErrorHandlerImpl final: public kj::TaskSet::ErrorHandler {
 public:
  void taskFailed(kj::Exception&& exception) override {
    KJ_FAIL_EXPECT(exception);
  }
};

// Runs the event loop until nothing is left to do. Everything these tests wait for is driven by
// the loop alone, with no timer or other thread.
void pumpIdle(kj::WaitScope& ws) {
  for (int i = 0; i < 3; ++i) {
    kj::yieldUntilWouldSleep().wait(ws);
  }
}

// Expects the requests whose drain() added a task to `tasks` to have finished draining, once the
// loop is idle. Fails, rather than waits forever, if one has not.
void expectDrained(kj::TaskSet& tasks, kj::WaitScope& ws, Server server) {
  auto empty = tasks.onEmpty();
  KJ_ASSERT(empty.poll(ws), "the request did not drain", server);
  empty.wait(ws);
}

kj::Promise<void> increment(rpc::JsRpcTarget::Client& counter) {
  auto request = counter.callRequest();
  request.setMethodName("increment");
  return request.sendIgnoringResult();
}

kj::Exception expectFailure(kj::Promise<void> promise, kj::WaitScope& ws, Server server) {
  KJ_IF_SOME(e, kj::runCatchingExceptions([&]() { promise.wait(ws); })) {
    return kj::mv(e);
  }
  KJ_FAIL_ASSERT("call unexpectedly succeeded", server);
}

// Expects the call to fail as it is made, before entering the isolate, with `expected`. Such a
// failure is annotated neither as remote nor with the Durable Object's id: the reentry callback
// throws synchronously, before JsRpcTargetBase::call() attaches the handler that annotates. In a
// debug build, the description of a JSG_REQUIRE() starts with its condition.
//
// TODO(bug?): The missing Durable Object id may be unintended. The id is captured when the target
//   is created, and a failure of the method itself carries it (see expectFailureInIsolate()).
void expectFailureBeforeIsolate(
    kj::Promise<void> promise, kj::WaitScope& ws, kj::StringPtr expected, Server server) {
  auto e = expectFailure(kj::mv(promise), ws, server);
  KJ_EXPECT(e.getDescription().endsWith(expected), server, e.getDescription(), expected);
  KJ_EXPECT(!e.getDescription().contains("remote."), server, e.getDescription());
  KJ_EXPECT(jsg::getDurableObjectId(e) == kj::none, server, e);
}

// Expects the call to fail in the isolate with `expected`, annotated as remote and with the
// Durable Object's id.
void expectFailureInIsolate(
    kj::Promise<void> promise, kj::WaitScope& ws, kj::StringPtr expected, Server server) {
  auto e = expectFailure(kj::mv(promise), ws, server);
  KJ_EXPECT(e.getDescription() == kj::str("remote.", expected), server, e.getDescription());
  KJ_EXPECT(
      KJ_ASSERT_NONNULL(jsg::getDurableObjectId(e)) == "transient-target-reentry-test", server, e);
}

struct DrainCount: public kj::Refcounted {
  uint drained = 0;
};

// Counts the requests whose IoContext::IncomingRequest has been destroyed, which happens once
// drain() has finished waiting for the request's tasks.
class DrainObserver final: public RequestObserver {
 public:
  explicit DrainObserver(kj::Own<DrainCount> count): count(kj::mv(count)) {}
  ~DrainObserver() noexcept(false) override {
    ++count->drained;
  }

 private:
  kj::Own<DrainCount> count;
};

kj::Function<kj::Own<RequestObserver>()> drainObserverFactory(DrainCount& count) {
  return [&count]() -> kj::Own<RequestObserver> {
    return kj::refcounted<DrainObserver>(kj::addRef(count));
  };
}

// Serializes the value `make` returns, in `context`, into `value`, as an RPC message carries it.
void serializeIn(TestFixture& fixture,
    IoContext& context,
    rpc::JsValue::Builder value,
    kj::FunctionParam<jsg::JsValue(jsg::Lock&, IoContext&)> make) {
  context
      .run([&](Worker::Lock& lock, IoContext& ctx) {
    jsg::Lock& js = lock;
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
    serializer.write(js, make(js, ctx));
    auto released = serializer.release();
    value.setV8Serialized(released.data);
    value.adoptExternals(externalHandler.build(capnp::Orphanage::getForMessageContaining(value)));
  }).wait(fixture.getWaitScope());
}

// Makes a counter in `context` and returns the transient target that serializing it exports, as
// returning it from a method would.
rpc::JsRpcTarget::Client exportCounter(TestFixture& fixture, IoContext& context) {
  capnp::MallocMessageBuilder message;
  auto value = message.initRoot<rpc::JsValue>();
  serializeIn(fixture, context, value, [](jsg::Lock& js, IoContext&) {
    auto make = KJ_ASSERT_NONNULL(js.global().get(js, "makeCounter"_kj).tryCast<jsg::JsFunction>());
    return make.call(js, js.undefined());
  });
  auto externals = value.asReader().getExternals();
  KJ_ASSERT(externals.size() == 1);
  return externals[0].getRpcTarget().getCap();
}

// Returns the value of the module's global counter `name`.
double readCounter(TestFixture& fixture, IoContext& context, kj::StringPtr name) {
  return context
      .run([name](Worker::Lock& lock, IoContext&) {
    jsg::Lock& js = lock;
    return KJ_ASSERT_NONNULL(js.global().get(js, name).tryCast<jsg::JsNumber>())
        .value(js)
        .orDefault(0);
  }).wait(fixture.getWaitScope());
}

// Returns how many times the counter's hold() has been entered.
double holdsStarted(TestFixture& fixture, IoContext& context) {
  return readCounter(fixture, context, "holds"_kj);
}

// Returns how many times the counter's increment() has run.
double incrementsRun(TestFixture& fixture, IoContext& context) {
  return readCounter(fixture, context, "calls"_kj);
}

// A capability whose destruction shows that the stub of it a call received was disposed of. The
// flag must outlive the fixture, since a stub that is never disposed of is destroyed with it.
class ObservedTarget final: public rpc::JsRpcTarget::Server {
 public:
  explicit ObservedTarget(bool& destroyed): destroyed(destroyed) {}
  ~ObservedTarget() noexcept(false) {
    destroyed = true;
  }

  kj::Promise<void> call(CallContext) override {
    return kj::READY_NOW;
  }

 private:
  bool& destroyed;
};

// Prepares a call of `method` on `counter` whose arguments are one stub per element of
// `disposed`, each of an ObservedTarget that sets that element when it is destroyed.
capnp::Request<rpc::JsRpcTarget::CallParams, rpc::JsRpcTarget::CallResults> callWithStubs(
    TestFixture& fixture,
    IoContext& context,
    rpc::JsRpcTarget::Client& counter,
    kj::StringPtr method,
    kj::ArrayPtr<bool> disposed) {
  auto request = counter.callRequest();
  request.setMethodName(method);
  serializeIn(fixture, context, request.getOperation().initCallWithArgs(),
      [&](jsg::Lock& js, IoContext& ctx) {
    auto& stubHandler = KJ_ASSERT_NONNULL(js.tryGetTypeHandler<jsg::Ref<JsRpcStub>>());
    auto args = v8::Array::New(js.v8Isolate, disposed.size());
    for (auto i: kj::indices(disposed)) {
      rpc::JsRpcTarget::Client cap = kj::heap<ObservedTarget>(disposed[i]);
      auto stub = js.alloc<JsRpcStub>(ctx.addObject(kj::heap(kj::mv(cap))), kj::none);
      jsg::check(args->Set(js.v8Context(), i, stubHandler.wrap(js, kj::mv(stub))));
    }
    return jsg::JsValue(args);
  });
  return request;
}

KJ_TEST("a transient target keeps its Durable Object's request open until it is dropped") {
  for (auto server: SERVERS) {
    auto count = kj::refcounted<DrainCount>();
    auto params = actorParamsFor(server);
    params.requestObserverFactory = drainObserverFactory(*count);
    TestFixture fixture(kj::mv(params));
    auto& ws = fixture.getWaitScope();
    auto context = fixture.newIoContext();
    auto request = fixture.newIncomingRequest(*context);
    // As if the request passed the counter to a call it made, whose callee keeps it.
    auto counter = exportCounter(fixture, *context);

    ErrorHandlerImpl errorHandler;
    kj::TaskSet waitUntilTasks(errorHandler);
    request->drain(waitUntilTasks, kj::mv(request));
    pumpIdle(ws);
    // The request has returned, but the target holds it open, and with it keeps the Durable Object
    // from hibernating: the reentry callback adds a task, which an actor's request waits for as
    // it drains.
    KJ_EXPECT(count->drained == 0, server);

    // Calls on it still run.
    increment(counter).wait(ws);
    increment(counter).wait(ws);
    KJ_EXPECT(incrementsRun(fixture, *context) == 2, server);
    KJ_EXPECT(count->drained == 0, server);

    counter = nullptr;
    expectDrained(waitUntilTasks, ws, server);
    KJ_EXPECT(count->drained == 1, server);
  }
}

KJ_TEST("a result getter can synchronously cancel the incoming call during serialization") {
  for (auto server: SERVERS) {
    kj::Canceler canceler;
    TestFixture fixture(paramsFor(server));
    auto& ws = fixture.getWaitScope();
    auto context = fixture.newIoContext();
    auto request = fixture.newIncomingRequest(*context);
    auto counter = exportCounter(fixture, *context);
    auto call = counter.callRequest();
    call.setMethodName("cancelDuringSerialization");
    auto result = canceler.wrap(call.sendIgnoringResult());
    KJ_ASSERT(!result.poll(ws));

    // Resume from a separate entry into JS so the incoming call is suspended in awaitJs().
    // Unlike JsRpcPromise.dispose(), this drops the native call inside the getter itself.
    context
        ->run([&](Worker::Lock& lock, IoContext&) {
      jsg::Lock& js = lock;
      js.global().set(js, "cancelCall"_kj,
          jsg::JsValue(js.wrapSimpleFunction(
              js.v8Context(), [&canceler](jsg::Lock&, const v8::FunctionCallbackInfo<v8::Value>&) {
        canceler.cancel("canceled in getter");
      })));
      auto resume = KJ_ASSERT_NONNULL(js.global().get(js, "resume"_kj).tryCast<jsg::JsFunction>());
      resume.call(js, js.undefined());
    }).wait(ws);
    KJ_EXPECT_THROW_MESSAGE("canceled in getter", result.wait(ws));
    increment(counter).wait(ws);
    KJ_EXPECT(incrementsRun(fixture, *context) == 1, server);
  }
}

KJ_TEST("a call on a transient target fails once its non-actor IoContext is gone") {
  for (auto server: SERVERS) {
    auto count = kj::refcounted<DrainCount>();
    auto params = paramsFor(server);
    params.requestObserverFactory = drainObserverFactory(*count);
    TestFixture fixture(kj::mv(params));
    auto& ws = fixture.getWaitScope();
    auto context = fixture.newIoContext();
    auto request = fixture.newIncomingRequest(*context);
    auto counter = exportCounter(fixture, *context);

    // Outside an actor, the request drains without waiting for the target.
    ErrorHandlerImpl errorHandler;
    kj::TaskSet waitUntilTasks(errorHandler);
    request->drain(waitUntilTasks, kj::mv(request));
    expectDrained(waitUntilTasks, ws, server);
    KJ_EXPECT(count->drained == 1, server);

    // While something else holds the IoContext, a call fails as it is made: there is no request
    // to run it in.
    expectFailureBeforeIsolate(increment(counter), ws,
        "jsg.Error: Couldn't complete operation because the execution context has no request in "
        "progress."_kj,
        server);

    // The IoContext goes away with its last request, as it does in production.
    context = nullptr;
    expectFailureBeforeIsolate(increment(counter), ws,
        "jsg.Error: The execution context which hosts this callback is no longer running."_kj,
        server);
  }
}

KJ_TEST("a call on a transient target fails once its Durable Object hibernates") {
  for (auto server: SERVERS) {
    TestFixture fixture(actorParamsFor(server));
    auto& ws = fixture.getWaitScope();
    auto context = fixture.newIoContext();
    auto request = fixture.newIncomingRequest(*context);
    auto counter = exportCounter(fixture, *context);
    increment(counter).wait(ws);

    request->cancelPendingWorkForHibernation();
    expectFailureBeforeIsolate(
        increment(counter), ws, "jsg.Error: The Durable Object is hibernating."_kj, server);

    counter = nullptr;
    fixture.drainAndDestroy(kj::mv(request));
  }
}

KJ_TEST("a failure in a transient target's isolate is annotated as remote, with the actor's id") {
  for (auto server: SERVERS) {
    TestFixture fixture(actorParamsFor(server));
    auto& ws = fixture.getWaitScope();
    auto context = fixture.newIoContext();
    auto request = fixture.newIncomingRequest(*context);
    auto counter = exportCounter(fixture, *context);

    // The method is not found.
    auto missing = counter.callRequest();
    missing.setMethodName("missing");
    expectFailureInIsolate(missing.sendIgnoringResult(), ws,
        "jsg.TypeError: The RPC receiver does not implement the method \"missing\"."_kj, server);

    // The method rejects.
    auto rejecting = counter.callRequest();
    rejecting.setMethodName("reject");
    expectFailureInIsolate(rejecting.sendIgnoringResult(), ws, "jsg.Error: rejected"_kj, server);

    counter = nullptr;
    fixture.drainAndDestroy(kj::mv(request));
  }
}

KJ_TEST("each call on a transient target tops up its Durable Object before taking the lock") {
  for (auto server: SERVERS) {
    auto io = kj::setupAsyncIo();
    uint topUpCount = 0;
    auto params = actorParamsFor(server);
    params.waitScope = io.waitScope;
    params.topUpCount = topUpCount;
    TestFixture fixture(kj::mv(params));
    auto& ws = fixture.getWaitScope();
    auto context = fixture.newIoContext();
    auto request = fixture.newIncomingRequest(*context);
    auto counter = exportCounter(fixture, *context);
    // Making the request and the counter may top up too.
    uint before = topUpCount;

    // Holding another isolate's lock holds up the call, since a thread takes one at a time. (A
    // second lock on the fixture's own isolate would share the call's turn.) The call tops up,
    // then waits for the lock.
    TestFixture other({.waitScope = io.waitScope});
    auto lock = other.takeAsyncLock();
    auto call = increment(counter);
    pumpIdle(ws);
    KJ_EXPECT(topUpCount - before == 1, server, topUpCount, before);
    KJ_EXPECT(!call.poll(ws), server);
    { auto released = kj::mv(lock); }
    call.wait(ws);
    KJ_EXPECT(topUpCount - before == 1, server, topUpCount, before);

    increment(counter).wait(ws);
    increment(counter).wait(ws);
    KJ_EXPECT(topUpCount - before == 3, server, topUpCount, before);

    counter = nullptr;
    fixture.drainAndDestroy(kj::mv(request));
  }
}

KJ_TEST("a call on a transient target disposes of its argument stubs when it is canceled") {
  for (auto server: SERVERS) {
    bool disposed[2] = {false, false};
    TestFixture fixture(actorParamsFor(server));
    auto& ws = fixture.getWaitScope();
    auto context = fixture.newIoContext();
    auto request = fixture.newIncomingRequest(*context);
    auto counter = exportCounter(fixture, *context);

    {
      auto call = callWithStubs(fixture, *context, counter, "hold"_kj, disposed).send();
      pumpIdle(ws);
      // The method has started, so the stubs were decoded and handed to it, rather than released
      // with a call still queued.
      KJ_ASSERT(holdsStarted(fixture, *context) == 1, server);
      // The method holds the stubs until it settles, which it never does.
      KJ_EXPECT(!disposed[0] && !disposed[1], server);
      // So the call is still pending as it is canceled.
      KJ_ASSERT(!call.poll(ws), server);
    }
    // Canceling the call disposes of the stubs, although the method still runs. The disposal
    // runs in a waitUntil task, as it needs the isolate lock.
    pumpIdle(ws);
    KJ_EXPECT(disposed[0] && disposed[1], server);

    counter = nullptr;
    fixture.drainAndDestroy(kj::mv(request));
  }
}

KJ_TEST("a call on a transient target disposes of its argument stubs when its method rejects") {
  for (auto server: SERVERS) {
    bool disposed[2] = {false, false};
    TestFixture fixture(actorParamsFor(server));
    auto& ws = fixture.getWaitScope();
    auto context = fixture.newIoContext();
    auto request = fixture.newIncomingRequest(*context);
    auto counter = exportCounter(fixture, *context);

    auto call = callWithStubs(fixture, *context, counter, "reject"_kj, disposed).send();
    KJ_EXPECT_THROW_MESSAGE("rejected", call.wait(ws));
    pumpIdle(ws);
    KJ_EXPECT(disposed[0] && disposed[1], server);

    counter = nullptr;
    fixture.drainAndDestroy(kj::mv(request));
  }
}

KJ_TEST("a call on a transient target disposes of its argument stubs when its method throws") {
  for (auto server: SERVERS) {
    bool disposed[2] = {false, false};
    TestFixture fixture(actorParamsFor(server));
    auto& ws = fixture.getWaitScope();
    auto context = fixture.newIoContext();
    auto request = fixture.newIncomingRequest(*context);
    auto counter = exportCounter(fixture, *context);

    auto call = callWithStubs(fixture, *context, counter, "throwNow"_kj, disposed);
    expectFailureInIsolate(call.sendIgnoringResult(), ws, "jsg.Error: thrown"_kj, server);
    pumpIdle(ws);
    KJ_EXPECT(disposed[0] && disposed[1], server);

    counter = nullptr;
    fixture.drainAndDestroy(kj::mv(request));
  }
}

KJ_TEST("a transient target's call whose arguments fail to decode disposes of earlier stubs") {
  for (auto server: SERVERS) {
    bool disposed[2] = {false, false};
    TestFixture fixture(actorParamsFor(server));
    auto& ws = fixture.getWaitScope();
    auto context = fixture.newIoContext();
    auto request = fixture.newIncomingRequest(*context);
    auto counter = exportCounter(fixture, *context);

    // A method that returns at once, so that a decoder that wrongly accepted the arguments fails
    // the test with "call unexpectedly succeeded" rather than hanging it.
    auto call = callWithStubs(fixture, *context, counter, "increment"_kj, disposed);
    // The first stub decodes; the second's external no longer matches its serialization tag.
    call.getOperation().getCallWithArgs().getExternals()[1].setInvalid();
    // The decoder's KJ_REQUIRE() reaches the caller as an internal error, logged where it is
    // converted to a JavaScript error, in the isolate.
    kj::Maybe<kj::Exception> failure;
    {
      KJ_EXPECT_LOG(ERROR, "external table slot type doesn't match serialization tag");
      failure = expectFailure(call.sendIgnoringResult(), ws, server);
    }
    auto& e = KJ_ASSERT_NONNULL(failure);
    KJ_EXPECT(e.getDescription().startsWith("remote.jsg.Error: internal error"), server, e);
    KJ_EXPECT(KJ_ASSERT_NONNULL(jsg::getDurableObjectId(e)) == "transient-target-reentry-test",
        server, e);
    pumpIdle(ws);
    KJ_EXPECT(disposed[0], server);

    counter = nullptr;
    fixture.drainAndDestroy(kj::mv(request));
  }
}

}  // namespace
}  // namespace workerd::api
