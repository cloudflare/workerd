// Copyright (c) 2017-2023 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#include "worker-rpc.h"

#include <workerd/tests/test-fixture.h>
#include <workerd/util/autogate.h>
#include <workerd/util/strong-bool.h>

#include <capnp/rpc-twoparty.h>
#include <kj/async-io.h>
#include <kj/test.h>

namespace workerd::api {

WD_STRONG_BOOL(SessionEndsAfterCall);
WD_STRONG_BOOL(EntrypointOwnsTasks);

namespace {

constexpr kj::StringPtr ACTOR_SOURCE = R"JS(
  import { DurableObject, RpcTarget } from "cloudflare:workers";

  class Counter extends RpcTarget {
    #ctx;
    constructor(ctx) {
      super();
      this.#ctx = ctx;
    }
    increment() { return 1; }
    hang() { return new Promise(() => {}); }
    abort() { this.#ctx.abort("the Durable Object was aborted"); }
  }

  export default class extends DurableObject {
    method() {}
    getCounter() { return new Counter(this.ctx); }
    hang() { return new Promise(() => {}); }
  }
)JS"_kj;

// How a session's event ended.
struct SessionEnd final: public kj::Refcounted {
  explicit SessionEnd(kj::Own<kj::PromiseFulfiller<void>> ended): ended(kj::mv(ended)) {}

  // None if the event failed, or if whoever started it dropped it before it completed.
  kj::Maybe<EventOutcome> outcome;

  kj::Own<kj::PromiseFulfiller<void>> ended;

  // Whether the entrypoint that the event ran on has been destroyed, which happens once nothing
  // is left of the event.
  bool entrypointDestroyed = false;
};

// Runs `inner` with `tasks` as the task set that finishes what a request has left when its
// client goes away.
class EventWithTasks final: public WorkerInterface::CustomEvent {
 public:
  EventWithTasks(kj::Own<CustomEvent> inner, kj::TaskSet& tasks)
      : inner(kj::mv(inner)),
        tasks(tasks) {}

  kj::Promise<Result> run(kj::Own<IoContext::IncomingRequest> incomingRequest,
      kj::Maybe<kj::StringPtr> entrypointName,
      kj::Maybe<Worker::VersionInfo> versionInfo,
      Frankenvalue props,
      kj::TaskSet& waitUntilTasks,
      bool isDynamicDispatch) override {
    return inner->run(kj::mv(incomingRequest), entrypointName, kj::mv(versionInfo), kj::mv(props),
        tasks, isDynamicDispatch);
  }
  kj::Promise<Result> sendRpc(capnp::HttpOverCapnpFactory& httpOverCapnpFactory,
      capnp::ByteStreamFactory& byteStreamFactory,
      FrankenvalueHandler& frankenvalueHandler,
      rpc::EventDispatcher::Client dispatcher) override {
    return inner->sendRpc(
        httpOverCapnpFactory, byteStreamFactory, frankenvalueHandler, kj::mv(dispatcher));
  }
  kj::Promise<Result> notSupported() override {
    return inner->notSupported();
  }
  uint16_t getType() override {
    return inner->getType();
  }
  tracing::EventInfo getEventInfo() const override {
    return inner->getEventInfo();
  }
  void failed(const kj::Exception& e) override {
    inner->failed(e);
  }

 private:
  kj::Own<CustomEvent> inner;
  kj::TaskSet& tasks;
};

// Passes a custom event on to `inner` and records how it ended.
//
// With EntrypointOwnsTasks::YES the event runs with a task set that is destroyed with this
// entrypoint, and so as soon as nothing is left of the event: once a session's event is gone,
// nothing keeps the task set that it ran with.
class RecordingEntrypoint final: public WorkerInterface, private kj::TaskSet::ErrorHandler {
 public:
  RecordingEntrypoint(
      kj::Own<WorkerInterface> inner, kj::Rc<SessionEnd> end, EntrypointOwnsTasks ownsTasks)
      : ownTasks(*this),
        inner(kj::mv(inner)),
        end(kj::mv(end)),
        ownsTasks(ownsTasks) {}
  ~RecordingEntrypoint() noexcept(false) {
    end->entrypointDestroyed = true;
  }

  kj::Promise<void> request(kj::HttpMethod method,
      kj::StringPtr url,
      const kj::HttpHeaders& headers,
      kj::AsyncInputStream& requestBody,
      kj::HttpService::Response& response) override {
    KJ_UNIMPLEMENTED("not used in this test");
  }
  kj::Promise<void> connect(kj::StringPtr host,
      const kj::HttpHeaders& headers,
      kj::AsyncIoStream& connection,
      ConnectResponse& response,
      kj::HttpConnectSettings settings) override {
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
    KJ_DEFER({ end->ended->fulfill(); });
    if (ownsTasks) {
      event = kj::heap<EventWithTasks>(kj::mv(event), ownTasks);
    }
    auto result = co_await inner->customEvent(kj::mv(event));
    end->outcome = result.outcome;
    co_return result;
  }

 private:
  // Destroyed after `inner`, as a worker's task set outlives its entrypoints.
  kj::TaskSet ownTasks;
  kj::Own<WorkerInterface> inner;
  kj::Rc<SessionEnd> end;
  EntrypointOwnsTasks ownsTasks;

  void taskFailed(kj::Exception&& exception) override {}
};

// Serves one jsRpcSession() as a process that receives a session over RPC does: the session's
// event owns the entrypoint that it runs on.
class SessionDispatcher final: public rpc::EventDispatcher::Server {
 public:
  explicit SessionDispatcher(kj::Own<WorkerInterface> entrypoint): entrypoint(kj::mv(entrypoint)) {}

  kj::Promise<void> jsRpcSession(JsRpcSessionContext context) override {
    return JsRpcSessionCustomEvent::receiveRpc(context, kj::mv(entrypoint));
  }

 private:
  kj::Own<WorkerInterface> entrypoint;
};

// A session with a Durable Object, opened over an RPC connection the way sendRpc() opens one.
struct RemoteSession {
  explicit RemoteSession(
      TestFixture& fixture, EntrypointOwnsTasks ownsTasks = EntrypointOwnsTasks::NO)
      : endPromise(kj::newPromiseAndFulfiller<void>()),
        end(kj::rc<SessionEnd>(kj::mv(endPromise.fulfiller))),
        pipe(kj::newTwoWayPipe()),
        server(kj::heap<SessionDispatcher>(kj::heap<RecordingEntrypoint>(
            fixture.makeWorkerEntrypoint(), end.addRef(), ownsTasks))),
        serverTask(server.accept(*pipe.ends[0]).eagerlyEvaluate(nullptr)),
        client(kj::heap<capnp::TwoPartyClient>(*pipe.ends[1])) {
    auto sent = client->bootstrap().castAs<rpc::EventDispatcher>().jsRpcSessionRequest().send();
    topLevel = sent.getTopLevel();
    session = sent.getSession();
  }

  auto call(kj::StringPtr method) {
    auto request = topLevel.callRequest();
    request.setMethodName(method);
    return request.send();
  }

  kj::PromiseFulfillerPair<void> endPromise;
  kj::Rc<SessionEnd> end;
  kj::TwoWayPipe pipe;
  capnp::TwoPartyServer server;
  kj::Promise<void> serverTask;
  kj::Own<capnp::TwoPartyClient> client;
  rpc::JsRpcTarget::Client topLevel = nullptr;
  rpc::JsRpcSession::Client session = nullptr;
};

// Turns jsrpc-session-ends-after-call on or off for the rest of the test case, whatever the
// test variant.
void setSessionEndsAfterCall(SessionEndsAfterCall enabled) {
  if (enabled) {
    util::Autogate::initAutogateNamesForTest(
        {"jsrpc-session-ends-after-call"_kj}, util::IgnoreAllAutogatesEnv::YES);
  } else {
    util::Autogate::initAutogateNamesForTest({}, util::IgnoreAllAutogatesEnv::YES);
  }
}

TestFixture::SetupParams actorParams() {
  return {
    .mainModuleSource = ACTOR_SOURCE,
    .actorId = Worker::Actor::Id(kj::str("jsrpc-session-end-test")),
    .actorClassName = "default"_kj,
  };
}

KJ_TEST("a session whose caller drops `topLevel` and then `session` ends normally") {
  TestFixture fixture(actorParams());
  setSessionEndsAfterCall(SessionEndsAfterCall::YES);
  KJ_DEFER(util::Autogate::deinitAutogate());
  RemoteSession remote(fixture);
  remote.call("method"_kj).wait(fixture.getWaitScope());

  remote.topLevel = nullptr;
  remote.session = nullptr;
  remote.endPromise.promise.wait(fixture.getWaitScope());

  KJ_EXPECT(remote.end->outcome == EventOutcome::OK);
}

KJ_TEST("a session whose caller drops `session` and then `topLevel` ends normally") {
  TestFixture fixture(actorParams());
  setSessionEndsAfterCall(SessionEndsAfterCall::YES);
  KJ_DEFER(util::Autogate::deinitAutogate());
  RemoteSession remote(fixture);
  remote.call("method"_kj).wait(fixture.getWaitScope());

  remote.session = nullptr;
  remote.topLevel = nullptr;
  remote.endPromise.promise.wait(fixture.getWaitScope());

  KJ_EXPECT(remote.end->outcome == EventOutcome::OK);
}

KJ_TEST("a session whose connection closes after its call completed ends normally") {
  TestFixture fixture(actorParams());
  setSessionEndsAfterCall(SessionEndsAfterCall::YES);
  KJ_DEFER(util::Autogate::deinitAutogate());
  RemoteSession remote(fixture);
  remote.call("method"_kj).wait(fixture.getWaitScope());

  // The callee releases everything the caller held at once, in no particular order.
  remote.client = nullptr;
  remote.pipe.ends[1] = nullptr;
  remote.endPromise.promise.wait(fixture.getWaitScope());

  KJ_EXPECT(remote.end->outcome == EventOutcome::OK);
}

KJ_TEST("a session dropped after its call completed ends normally, whatever the caller holds") {
  TestFixture fixture(actorParams());
  setSessionEndsAfterCall(SessionEndsAfterCall::YES);
  KJ_DEFER(util::Autogate::deinitAutogate());
  RemoteSession remote(fixture);
  auto response = remote.call("getCounter"_kj).wait(fixture.getWaitScope());
  auto counter = response.getCallPipeline();

  remote.session = nullptr;
  remote.endPromise.promise.wait(fixture.getWaitScope());

  KJ_EXPECT(remote.end->outcome == EventOutcome::OK);
}

KJ_TEST("a session dropped while a call on a returned stub is running ends as its call did") {
  TestFixture fixture(actorParams());
  setSessionEndsAfterCall(SessionEndsAfterCall::YES);
  KJ_DEFER(util::Autogate::deinitAutogate());
  RemoteSession remote(fixture);
  auto response = remote.call("getCounter"_kj).wait(fixture.getWaitScope());
  auto request = response.getCallPipeline().callRequest();
  request.setMethodName("hang"_kj);
  auto hanging = request.send();
  // Let the call reach the Durable Object.
  fixture.getWaitScope().poll();

  remote.session = nullptr;
  remote.endPromise.promise.wait(fixture.getWaitScope());

  KJ_EXPECT(remote.end->outcome == EventOutcome::OK);
}

KJ_TEST("a session that is still ending when its worker's tasks are destroyed goes with them") {
  auto io = kj::setupAsyncIo();
  auto params = actorParams();
  params.waitScope = io.waitScope;
  kj::Maybe<kj::Rc<SessionEnd>> end;
  {
    // The fixture stands for the server that the session's worker belongs to.
    TestFixture fixture(kj::mv(params));
    setSessionEndsAfterCall(SessionEndsAfterCall::YES);
    KJ_DEFER(util::Autogate::deinitAutogate());
    RemoteSession remote(fixture);
    end = remote.end.addRef();
    auto response = remote.call("getCounter"_kj).wait(io.waitScope);
    auto counter = response.getCallPipeline();

    // The connection is destroyed here, and `session` with it, and the event loop does not run
    // again before the fixture is destroyed.
  }

  // Nothing of the session is left to be destroyed with the event loop, after what it uses.
  KJ_EXPECT(KJ_ASSERT_NONNULL(end)->entrypointDestroyed);
}

KJ_TEST("a session that completes while its caller holds `session` leaves its tasks alone") {
  TestFixture fixture(actorParams());
  setSessionEndsAfterCall(SessionEndsAfterCall::YES);
  KJ_DEFER(util::Autogate::deinitAutogate());
  RemoteSession remote(fixture, EntrypointOwnsTasks::YES);
  remote.call("method"_kj).wait(fixture.getWaitScope());

  remote.topLevel = nullptr;
  remote.session.whenResolved().wait(fixture.getWaitScope());

  KJ_EXPECT(remote.end->outcome == EventOutcome::OK);
  KJ_EXPECT(remote.end->entrypointDestroyed);
  // The caller finds no event left to finish when it drops `session`.
  remote.session = nullptr;
  fixture.getWaitScope().poll();
}

KJ_TEST("a session that fails while its caller holds `session` leaves its tasks alone") {
  TestFixture fixture(actorParams());
  setSessionEndsAfterCall(SessionEndsAfterCall::YES);
  KJ_DEFER(util::Autogate::deinitAutogate());
  RemoteSession remote(fixture, EntrypointOwnsTasks::YES);
  auto response = remote.call("getCounter"_kj).wait(fixture.getWaitScope());
  auto request = response.getCallPipeline().callRequest();
  request.setMethodName("abort"_kj);

  // The top-level call has completed. The Durable Object aborts, so the event fails, and
  // `session` breaks rather than resolving.
  KJ_EXPECT_THROW_MESSAGE(
      "the Durable Object was aborted", request.sendIgnoringResult().wait(fixture.getWaitScope()));
  KJ_EXPECT_THROW_MESSAGE(
      "the Durable Object was aborted", remote.session.whenResolved().wait(fixture.getWaitScope()));

  KJ_EXPECT(remote.end->outcome == kj::none);
  KJ_EXPECT(remote.end->entrypointDestroyed);
  // The caller finds no event left to finish when it drops `session`.
  remote.session = nullptr;
  fixture.getWaitScope().poll();
}

KJ_TEST("a session dropped while its call is running is canceled") {
  TestFixture fixture(actorParams());
  setSessionEndsAfterCall(SessionEndsAfterCall::YES);
  KJ_DEFER(util::Autogate::deinitAutogate());
  RemoteSession remote(fixture);
  auto call = remote.call("hang"_kj);
  // Let the call reach the Durable Object.
  fixture.getWaitScope().poll();

  { auto drop = kj::mv(call); }
  remote.session = nullptr;
  remote.topLevel = nullptr;
  remote.endPromise.promise.wait(fixture.getWaitScope());

  // A canceled event has no outcome.
  KJ_EXPECT(remote.end->outcome == kj::none);
}

KJ_TEST("without jsrpc-session-ends-after-call, dropping `session` first cancels the session") {
  TestFixture fixture(actorParams());
  setSessionEndsAfterCall(SessionEndsAfterCall::NO);
  KJ_DEFER(util::Autogate::deinitAutogate());
  RemoteSession remote(fixture);
  remote.call("method"_kj).wait(fixture.getWaitScope());

  remote.session = nullptr;
  remote.topLevel = nullptr;
  remote.endPromise.promise.wait(fixture.getWaitScope());

  KJ_EXPECT(remote.end->outcome == kj::none);
}

}  // namespace
}  // namespace workerd::api
