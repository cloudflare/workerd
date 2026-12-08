// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Tests that the first call of a JS RPC session reaches an RPC peer in order with the requests
// made before and after it.

#include "worker-rpc.h"

#include <workerd/io/frankenvalue.h>
#include <workerd/io/worker-interface.h>
#include <workerd/util/autogate.h>

#include <capnp/compat/byte-stream.h>
#include <capnp/compat/http-over-capnp.h>
#include <capnp/membrane.h>
#include <capnp/rpc-twoparty.h>
#include <kj/async-io.h>
#include <kj/compat/http.h>
#include <kj/test.h>

namespace workerd::api {
namespace {

// Records the calls that pass through the membrane towards the peer, in order.
class CallRecorder final: public capnp::MembranePolicy, public kj::Refcounted {
 public:
  explicit CallRecorder(kj::Vector<kj::StringPtr>& calls): calls(calls) {}

  kj::Maybe<capnp::Capability::Client> inboundCall(
      uint64_t interfaceId, uint16_t methodId, capnp::Capability::Client target) override {
    if (interfaceId == capnp::typeId<rpc::EventDispatcher>()) {
      calls.add(methodId == 0 ? "getHttpService"_kj : "jsRpcSession"_kj);
    } else if (interfaceId == capnp::typeId<rpc::JsRpcTarget>()) {
      calls.add("JsRpcTarget.call"_kj);
    } else if (interfaceId == capnp::typeId<capnp::HttpService>()) {
      calls.add("HttpService.request"_kj);
    }
    return kj::none;
  }

  kj::Maybe<capnp::Capability::Client> outboundCall(
      uint64_t interfaceId, uint16_t methodId, capnp::Capability::Client target) override {
    return kj::none;
  }

  kj::Own<capnp::MembranePolicy> addRef() override {
    return kj::addRef(*this);
  }

 private:
  kj::Vector<kj::StringPtr>& calls;
};

class OkHttpService final: public kj::HttpService {
 public:
  explicit OkHttpService(const kj::HttpHeaderTable& headerTable): headerTable(headerTable) {}

  kj::Promise<void> request(kj::HttpMethod method,
      kj::StringPtr url,
      const kj::HttpHeaders& headers,
      kj::AsyncInputStream& requestBody,
      Response& response) override {
    kj::HttpHeaders responseHeaders(headerTable);
    response.send(200, "OK"_kj, responseHeaders, static_cast<uint64_t>(0));
    return kj::READY_NOW;
  }

 private:
  const kj::HttpHeaderTable& headerTable;
};

class NoopTarget final: public rpc::JsRpcTarget::Server {
 public:
  kj::Promise<void> call(CallContext context) override {
    return kj::READY_NOW;
  }
};

// The peer that receives the events. Its sessions never end.
class Peer final: public rpc::EventDispatcher::Server {
 public:
  Peer(capnp::HttpOverCapnpFactory& httpOverCapnpFactory, const kj::HttpHeaderTable& headerTable)
      : httpOverCapnpFactory(httpOverCapnpFactory),
        headerTable(headerTable) {}

  kj::Promise<void> getHttpService(GetHttpServiceContext context) override {
    context.getResults().setHttp(
        httpOverCapnpFactory.kjToCapnp(kj::heap<OkHttpService>(headerTable)));
    return kj::READY_NOW;
  }

  kj::Promise<void> jsRpcSession(JsRpcSessionContext context) override {
    auto results = context.getResults();
    results.setTopLevel(kj::heap<NoopTarget>());
    results.setSession(kj::Promise<rpc::JsRpcSession::Client>(kj::NEVER_DONE));
    return kj::READY_NOW;
  }

 private:
  capnp::HttpOverCapnpFactory& httpOverCapnpFactory;
  const kj::HttpHeaderTable& headerTable;
};

// An intermediary that forwards each event it receives to `peer`, as a process between a caller
// and a Worker does.
class Forwarder final: public rpc::EventDispatcher::Server {
 public:
  Forwarder(capnp::HttpOverCapnpFactory& httpOverCapnpFactory,
      capnp::ByteStreamFactory& byteStreamFactory,
      rpc::EventDispatcher::Client peer)
      : httpOverCapnpFactory(httpOverCapnpFactory),
        byteStreamFactory(byteStreamFactory),
        peer(kj::mv(peer)) {}

  kj::Promise<void> getHttpService(GetHttpServiceContext context) override {
    context.getResults().setHttp(httpOverCapnpFactory.kjToCapnp(newWorker()));
    return kj::READY_NOW;
  }

  kj::Promise<void> jsRpcSession(JsRpcSessionContext context) override {
    return JsRpcSessionCustomEvent::receiveRpc(context, newWorker());
  }

 private:
  kj::Own<WorkerInterface> newWorker() {
    return kj::heap<RpcWorkerInterface>(
        httpOverCapnpFactory, byteStreamFactory, getUnsupportedFrankenvalueHandler(), peer);
  }

  capnp::HttpOverCapnpFactory& httpOverCapnpFactory;
  capnp::ByteStreamFactory& byteStreamFactory;
  rpc::EventDispatcher::Client peer;
};

class DiscardingResponse final: public kj::HttpService::Response {
 public:
  kj::Own<kj::AsyncOutputStream> send(uint statusCode,
      kj::StringPtr statusText,
      const kj::HttpHeaders& headers,
      kj::Maybe<uint64_t> expectedBodySize) override {
    return kj::heap<kj::NullStream>();
  }

  kj::Own<kj::WebSocket> acceptWebSocket(const kj::HttpHeaders& headers) override {
    KJ_UNIMPLEMENTED("not a WebSocket test");
  }
};

constexpr kj::StringPtr DIRECT_CAPABILITY_AUTOGATE = "jsrpc-session-direct-capability"_kj;

// Turns the named autogates on for as long as it lives, and every other one off, whatever the
// test variant.
struct AutogateScope {
  explicit AutogateScope(kj::ArrayPtr<const kj::StringPtr> names) {
    util::Autogate::initAutogateNamesForTest(names, util::IgnoreAllAutogatesEnv::YES);
  }
  ~AutogateScope() noexcept(false) {
    util::Autogate::deinitAutogate();
  }
  KJ_DISALLOW_COPY_AND_MOVE(AutogateScope);
};

struct Fixture {
  // The tests are about the order with the autogate on.
  explicit Fixture(
      kj::ArrayPtr<const kj::StringPtr> autogates = kj::arrayPtr(DIRECT_CAPABILITY_AUTOGATE))
      : autogates(autogates) {}

  AutogateScope autogates;
  kj::EventLoop loop;
  kj::WaitScope waitScope{loop};
  capnp::ByteStreamFactory byteStreamFactory;
  kj::HttpHeaderTable::Builder headerTableBuilder;
  capnp::HttpOverCapnpFactory httpOverCapnpFactory{byteStreamFactory,
    capnp::HttpOverCapnpFactory::HeaderIdBundle(headerTableBuilder),
    capnp::HttpOverCapnpFactory::LEVEL_2};
  kj::Own<kj::HttpHeaderTable> headerTable = headerTableBuilder.build();

  // The calls that reached the peer's side of the membrane, in order.
  kj::Vector<kj::StringPtr> calls;
  rpc::EventDispatcher::Client peer = capnp::membrane(
      rpc::EventDispatcher::Client(kj::heap<Peer>(httpOverCapnpFactory, *headerTable)),
      kj::refcounted<CallRecorder>(calls));

  kj::Own<WorkerInterface> newWorker(rpc::EventDispatcher::Client dispatcher) {
    return kj::heap<RpcWorkerInterface>(httpOverCapnpFactory, byteStreamFactory,
        getUnsupportedFrankenvalueHandler(), kj::mv(dispatcher));
  }

  // Makes a GET request through `worker` and returns the promise for its completion.
  kj::Promise<void> get(kj::Own<WorkerInterface> worker) {
    auto headers = kj::heap<kj::HttpHeaders>(*headerTable);
    auto body = kj::heap<kj::NullStream>();
    auto response = kj::heap<DiscardingResponse>();
    auto promise =
        worker->request(kj::HttpMethod::GET, "http://example.com/"_kj, *headers, *body, *response);
    return promise.attach(kj::mv(worker), kj::mv(headers), kj::mv(body), kj::mv(response));
  }

  void expectCalls(std::initializer_list<kj::StringPtr> expected) {
    KJ_EXPECT(calls.asPtr() == kj::arrayPtr(expected.begin(), expected.size()),
        kj::strArray(calls, ", "));
  }
};

// A `Forwarder` in front of the fixture's peer, reached over a connection.
struct ForwarderConnection {
  explicit ForwarderConnection(Fixture& fixture)
      : server(kj::heap<Forwarder>(
            fixture.httpOverCapnpFactory, fixture.byteStreamFactory, fixture.peer)),
        serverTask(server.accept(*pipe.ends[0]).eagerlyEvaluate(nullptr)),
        client(*pipe.ends[1]),
        forwarder(client.bootstrap().castAs<rpc::EventDispatcher>()) {}

  kj::TwoWayPipe pipe = kj::newTwoWayPipe();
  capnp::TwoPartyServer server;
  kj::Promise<void> serverTask;
  capnp::TwoPartyClient client;
  rpc::EventDispatcher::Client forwarder;
};

struct Session {
  rpc::JsRpcTarget::Client cap;
  kj::Promise<WorkerInterface::CustomEvent::Result> done;
};

// Starts a JS RPC session through `worker`, the way a stub does for a call.
Session startSession(kj::Own<WorkerInterface> worker) {
  auto event =
      kj::refcounted<JsRpcSessionCustomEvent>(JsRpcSessionCustomEvent::WORKER_RPC_EVENT_TYPE);
  auto done = worker->customEvent(kj::addRef(*event)).attach(kj::mv(worker));
  return {event->getCap(), kj::mv(done)};
}

capnp::RemotePromise<rpc::JsRpcTarget::CallResults> callMethod(rpc::JsRpcTarget::Client& cap) {
  auto request = cap.callRequest();
  request.setMethodName("method");
  return request.send();
}

KJ_TEST("the call of a session sent to an RPC peer is sent before a request made after it") {
  Fixture fixture;

  auto session = startSession(fixture.newWorker(fixture.peer));
  auto call = callMethod(session.cap);
  auto fetch = fixture.get(fixture.newWorker(fixture.peer));

  // The call was sent as it was made, not turns of the event loop later, which is what keeps it
  // ahead of the request.
  fixture.expectCalls(
      {"jsRpcSession"_kj, "JsRpcTarget.call"_kj, "getHttpService"_kj, "HttpService.request"_kj});

  call.wait(fixture.waitScope);
  fetch.wait(fixture.waitScope);
}

KJ_TEST("a request sent to an RPC peer is sent before the call of a session made after it") {
  Fixture fixture;

  auto fetch = fixture.get(fixture.newWorker(fixture.peer));
  auto session = startSession(fixture.newWorker(fixture.peer));
  auto call = callMethod(session.cap);

  fetch.wait(fixture.waitScope);
  call.wait(fixture.waitScope);
  fixture.expectCalls(
      {"getHttpService"_kj, "HttpService.request"_kj, "jsRpcSession"_kj, "JsRpcTarget.call"_kj});
}

KJ_TEST("an intermediary forwards the call of a session before a request that follows it") {
  Fixture fixture;
  ForwarderConnection connection(fixture);

  auto session = startSession(fixture.newWorker(connection.forwarder));
  auto call = callMethod(session.cap);
  auto fetch = fixture.get(fixture.newWorker(connection.forwarder));

  call.wait(fixture.waitScope);
  fetch.wait(fixture.waitScope);
  fixture.expectCalls(
      {"jsRpcSession"_kj, "JsRpcTarget.call"_kj, "getHttpService"_kj, "HttpService.request"_kj});
}

KJ_TEST("an intermediary forwards a request before the call of a session that follows it") {
  Fixture fixture;
  ForwarderConnection connection(fixture);

  auto fetch = fixture.get(fixture.newWorker(connection.forwarder));
  auto session = startSession(fixture.newWorker(connection.forwarder));
  auto call = callMethod(session.cap);

  fetch.wait(fixture.waitScope);
  call.wait(fixture.waitScope);
  fixture.expectCalls(
      {"getHttpService"_kj, "HttpService.request"_kj, "jsRpcSession"_kj, "JsRpcTarget.call"_kj});
}

KJ_TEST("without the autogate, a session's call is not sent as it is made") {
  Fixture fixture(nullptr);

  auto session = startSession(fixture.newWorker(fixture.peer));
  auto call = callMethod(session.cap);
  auto fetch = fixture.get(fixture.newWorker(fixture.peer));

  // The call waits in the promise capability until the event loop runs.
  fixture.expectCalls({"jsRpcSession"_kj, "getHttpService"_kj, "HttpService.request"_kj});

  call.wait(fixture.waitScope);
  fetch.wait(fixture.waitScope);
  fixture.expectCalls(
      {"jsRpcSession"_kj, "getHttpService"_kj, "HttpService.request"_kj, "JsRpcTarget.call"_kj});
}

KJ_TEST("a capability taken before the session is set up passes calls on once it is") {
  Fixture fixture;

  auto event =
      kj::refcounted<JsRpcSessionCustomEvent>(JsRpcSessionCustomEvent::WORKER_RPC_EVENT_TYPE);
  auto cap = event->getCap();
  auto call = callMethod(cap);
  fixture.expectCalls({});

  auto worker = fixture.newWorker(fixture.peer);
  auto done = worker->customEvent(kj::addRef(*event));
  call.wait(fixture.waitScope);
  fixture.expectCalls({"jsRpcSession"_kj, "JsRpcTarget.call"_kj});
}

KJ_TEST("a session that failed before its capability was taken fails its calls") {
  Fixture fixture;

  auto event =
      kj::refcounted<JsRpcSessionCustomEvent>(JsRpcSessionCustomEvent::WORKER_RPC_EVENT_TYPE);
  event->failed(KJ_EXCEPTION(OVERLOADED, "no session for you"));
  auto cap = event->getCap();

  KJ_EXPECT_THROW_MESSAGE("no session for you", callMethod(cap).wait(fixture.waitScope));
}

// A worker that does not take a JS RPC session, as the port of a container does not. The event
// throws.
class UnsupportingWorker final: public WorkerInterface {
 public:
  kj::Promise<void> request(kj::HttpMethod,
      kj::StringPtr,
      const kj::HttpHeaders&,
      kj::AsyncInputStream&,
      Response&) override {
    KJ_UNIMPLEMENTED("not used in this test");
  }
  kj::Promise<void> connect(kj::StringPtr,
      const kj::HttpHeaders&,
      kj::AsyncIoStream&,
      ConnectResponse&,
      kj::HttpConnectSettings) override {
    KJ_UNIMPLEMENTED("not used in this test");
  }
  kj::Promise<void> prewarm(kj::StringPtr) override {
    KJ_UNIMPLEMENTED("not used in this test");
  }
  kj::Promise<ScheduledResult> runScheduled(kj::Date, kj::StringPtr) override {
    KJ_UNIMPLEMENTED("not used in this test");
  }
  kj::Promise<AlarmResult> runAlarm(kj::Date, uint32_t) override {
    KJ_UNIMPLEMENTED("not used in this test");
  }
  kj::Promise<CustomEvent::Result> customEvent(kj::Own<CustomEvent> event) override {
    return event->notSupported();
  }
};

KJ_TEST("a call on a session that a promised worker does not support fails with its error") {
  // Without a promise in between, the session fails where it is started, with the same error.
  // With one, nothing watches the promise that customEvent() returns, so the call learns of the
  // failure from the event.
  Fixture fixture;
  auto paf = kj::newPromiseAndFulfiller<kj::Own<WorkerInterface>>();
  auto worker = newPromisedWorkerInterface(kj::mv(paf.promise));

  // Started while the worker is still a promise.
  auto pendingEvent =
      kj::refcounted<JsRpcSessionCustomEvent>(JsRpcSessionCustomEvent::WORKER_RPC_EVENT_TYPE);
  auto pendingDone = worker->customEvent(kj::addRef(*pendingEvent));
  auto pendingCap = pendingEvent->getCap();
  pendingEvent = nullptr;
  auto pendingCall = callMethod(pendingCap);

  paf.fulfiller->fulfill(kj::heap<UnsupportingWorker>());
  KJ_EXPECT_THROW_MESSAGE("The receiver is not an RPC object", pendingCall.wait(fixture.waitScope));

  // Started once the worker is known.
  auto event =
      kj::refcounted<JsRpcSessionCustomEvent>(JsRpcSessionCustomEvent::WORKER_RPC_EVENT_TYPE);
  auto done = worker->customEvent(kj::addRef(*event));
  auto cap = event->getCap();
  event = nullptr;
  KJ_EXPECT_THROW_MESSAGE(
      "The receiver is not an RPC object", callMethod(cap).wait(fixture.waitScope));
}

}  // namespace
}  // namespace workerd::api
