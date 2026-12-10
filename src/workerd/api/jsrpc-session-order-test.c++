// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Tests that the first call of a JS RPC session reaches an RPC peer in order with the requests
// made before and after it, and that a session that fails breaks its capability with its error.
//
// One test makes every sequence of up to three events through chains of up to three
// intermediaries, and checks that the peer's handlers start in the order the events were made.

#include "restore.h"
#include "worker-rpc.h"

#include <workerd/io/frankenvalue.h>
#include <workerd/io/trace-stream.h>
#include <workerd/io/worker-interface.h>
#include <workerd/util/stream-utils.h>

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

// The peer's handlers add the URL of each request and the method name of each JS RPC call to
// `arrivals` as they start.
class OkHttpService final: public kj::HttpService {
 public:
  OkHttpService(const kj::HttpHeaderTable& headerTable, kj::Vector<kj::String>& arrivals)
      : headerTable(headerTable),
        arrivals(arrivals) {}

  kj::Promise<void> request(kj::HttpMethod method,
      kj::StringPtr url,
      const kj::HttpHeaders& headers,
      kj::AsyncInputStream& requestBody,
      Response& response) override {
    arrivals.add(kj::str(url));
    co_await requestBody.readAllBytes();
    kj::HttpHeaders responseHeaders(headerTable);
    response.send(200, "OK"_kj, responseHeaders, static_cast<uint64_t>(0));
  }

 private:
  const kj::HttpHeaderTable& headerTable;
  kj::Vector<kj::String>& arrivals;
};

class RecordingTarget final: public rpc::JsRpcTarget::Server {
 public:
  explicit RecordingTarget(kj::Vector<kj::String>& arrivals): arrivals(arrivals) {}

  kj::Promise<void> call(CallContext context) override {
    arrivals.add(kj::str(context.getParams().getMethodName()));
    return kj::READY_NOW;
  }

 private:
  kj::Vector<kj::String>& arrivals;
};

// The peer that receives the events. Its sessions never end.
class Peer final: public rpc::EventDispatcher::Server {
 public:
  Peer(capnp::HttpOverCapnpFactory& httpOverCapnpFactory,
      const kj::HttpHeaderTable& headerTable,
      kj::Vector<kj::String>& arrivals)
      : httpOverCapnpFactory(httpOverCapnpFactory),
        headerTable(headerTable),
        arrivals(arrivals) {}

  kj::Promise<void> getHttpService(GetHttpServiceContext context) override {
    context.getResults().setHttp(
        httpOverCapnpFactory.kjToCapnp(kj::heap<OkHttpService>(headerTable, arrivals)));
    return kj::READY_NOW;
  }

  kj::Promise<void> jsRpcSession(JsRpcSessionContext context) override {
    auto results = context.getResults();
    results.setTopLevel(kj::heap<RecordingTarget>(arrivals));
    results.setSession(kj::Promise<rpc::JsRpcSession::Client>(kj::NEVER_DONE));
    return kj::READY_NOW;
  }

 private:
  capnp::HttpOverCapnpFactory& httpOverCapnpFactory;
  const kj::HttpHeaderTable& headerTable;
  kj::Vector<kj::String>& arrivals;
};

// Which of the two calls that set an event up an intermediary answers a turn of the event loop
// later than the other.
enum class AnswersLater {
  NEITHER,
  JS_RPC_SESSION,
  GET_HTTP_SERVICE,
};

// An intermediary that forwards each event it receives to `peer`, as a process between a caller
// and a Worker does. Unless told otherwise it answers jsRpcSession() and getHttpService() without
// waiting. The order between a session's call and a request relies on that: they are pipelined on
// two different answers, and Cap'n Proto orders calls on one capability only.
class Forwarder final: public rpc::EventDispatcher::Server {
 public:
  Forwarder(capnp::HttpOverCapnpFactory& httpOverCapnpFactory,
      capnp::ByteStreamFactory& byteStreamFactory,
      rpc::EventDispatcher::Client peer,
      AnswersLater answersLater)
      : httpOverCapnpFactory(httpOverCapnpFactory),
        byteStreamFactory(byteStreamFactory),
        peer(kj::mv(peer)),
        answersLater(answersLater) {}

  kj::Promise<void> getHttpService(GetHttpServiceContext context) override {
    if (answersLater == AnswersLater::GET_HTTP_SERVICE) co_await kj::yield();
    context.getResults().setHttp(httpOverCapnpFactory.kjToCapnp(newWorker()));
  }

  kj::Promise<void> jsRpcSession(JsRpcSessionContext context) override {
    if (answersLater == AnswersLater::JS_RPC_SESSION) co_await kj::yield();
    co_await JsRpcSessionCustomEvent::receiveRpc(context, newWorker());
  }

 private:
  kj::Own<WorkerInterface> newWorker() {
    return kj::heap<RpcWorkerInterface>(
        httpOverCapnpFactory, byteStreamFactory, getUnsupportedFrankenvalueHandler(), peer);
  }

  capnp::HttpOverCapnpFactory& httpOverCapnpFactory;
  capnp::ByteStreamFactory& byteStreamFactory;
  rpc::EventDispatcher::Client peer;
  AnswersLater answersLater;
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

struct Fixture {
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
  // The requests and JS RPC calls whose handlers started at the peer, in order.
  kj::Vector<kj::String> arrivals;
  rpc::EventDispatcher::Client peer = capnp::membrane(
      rpc::EventDispatcher::Client(kj::heap<Peer>(httpOverCapnpFactory, *headerTable, arrivals)),
      kj::refcounted<CallRecorder>(calls));

  kj::Own<WorkerInterface> newWorker(rpc::EventDispatcher::Client dispatcher) {
    return kj::heap<RpcWorkerInterface>(httpOverCapnpFactory, byteStreamFactory,
        getUnsupportedFrankenvalueHandler(), kj::mv(dispatcher));
  }

  // Makes a GET request through `worker` and returns the promise for its completion.
  kj::Promise<void> get(
      kj::Own<WorkerInterface> worker, kj::StringPtr url = "http://example.com/"_kj) {
    return request(kj::mv(worker), kj::HttpMethod::GET, url, kj::heap<kj::NullStream>());
  }

  // Makes a POST request through `worker` with a body that is already in memory.
  kj::Promise<void> post(kj::Own<WorkerInterface> worker, kj::StringPtr url) {
    return request(kj::mv(worker), kj::HttpMethod::POST, url,
        newMemoryInputStream(kj::rc<kj::Array<kj::byte>>(kj::heapArray("x = 1"_kjb))));
  }

  kj::Promise<void> request(kj::Own<WorkerInterface> worker,
      kj::HttpMethod method,
      kj::StringPtr url,
      kj::Own<kj::AsyncInputStream> body) {
    auto headers = kj::heap<kj::HttpHeaders>(*headerTable);
    auto response = kj::heap<DiscardingResponse>();
    auto promise = worker->request(method, url, *headers, *body, *response);
    return promise.attach(kj::mv(worker), kj::mv(headers), kj::mv(body), kj::mv(response));
  }

  void expectCalls(std::initializer_list<kj::StringPtr> expected) {
    KJ_EXPECT(calls.asPtr() == kj::arrayPtr(expected.begin(), expected.size()),
        kj::strArray(calls, ", "));
  }
};

// A `Forwarder` in front of `target`, which is the fixture's peer unless given, reached over a
// connection.
struct ForwarderConnection {
  explicit ForwarderConnection(Fixture& fixture): ForwarderConnection(fixture, fixture.peer) {}

  ForwarderConnection(Fixture& fixture,
      rpc::EventDispatcher::Client target,
      AnswersLater answersLater = AnswersLater::NEITHER)
      : server(kj::heap<Forwarder>(
            fixture.httpOverCapnpFactory, fixture.byteStreamFactory, kj::mv(target), answersLater)),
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

enum class Failure { THROWN, RETURNED };

// A worker that drops every event it is given without telling it why, then fails, either by
// throwing from customEvent() or with the promise it returns.
class DroppingWorker final: public WorkerInterface {
 public:
  explicit DroppingWorker(Failure failure): failure(failure) {}

  kj::Promise<void> request(kj::HttpMethod method,
      kj::StringPtr url,
      const kj::HttpHeaders& headers,
      kj::AsyncInputStream& requestBody,
      kj::HttpService::Response& response) override {
    KJ_UNIMPLEMENTED("not an HTTP test");
  }
  kj::Promise<void> connect(kj::StringPtr host,
      const kj::HttpHeaders& headers,
      kj::AsyncIoStream& connection,
      ConnectResponse& response,
      kj::HttpConnectSettings settings) override {
    KJ_UNIMPLEMENTED("not an HTTP test");
  }
  kj::Promise<void> prewarm(kj::StringPtr url) override {
    KJ_UNIMPLEMENTED("not a prewarm test");
  }
  kj::Promise<ScheduledResult> runScheduled(kj::Date scheduledTime, kj::StringPtr cron) override {
    KJ_UNIMPLEMENTED("not a scheduled test");
  }
  kj::Promise<AlarmResult> runAlarm(kj::Date scheduledTime, uint32_t retryCount) override {
    KJ_UNIMPLEMENTED("not an alarm test");
  }
  kj::Promise<CustomEvent::Result> customEvent(kj::Own<CustomEvent> event) override {
    auto exception = KJ_EXCEPTION(FAILED, "the worker is gone");
    if (failure == Failure::THROWN) {
      kj::throwException(kj::mv(exception));
    }
    return kj::mv(exception);
  }

 private:
  Failure failure;
};

capnp::RemotePromise<rpc::JsRpcTarget::CallResults> callMethod(
    rpc::JsRpcTarget::Client& cap, kj::StringPtr methodName = "method"_kj) {
  auto request = cap.callRequest();
  request.setMethodName(methodName);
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

// The kinds of event that a sequence is made of.
enum class EventKind {
  GET,
  // A POST whose body is in memory when the request is made.
  POST,
  // A POST whose body is written once every event of the sequence has been made, so that its
  // writes are sent after the events that follow it.
  POST_LATE_BODY,
  JS_RPC,
};
constexpr EventKind EVENT_KINDS[] = {
  EventKind::GET, EventKind::POST, EventKind::POST_LATE_BODY, EventKind::JS_RPC};

kj::StringPtr KJ_STRINGIFY(EventKind kind) {
  switch (kind) {
    case EventKind::GET:
      return "get"_kj;
    case EventKind::POST:
      return "post"_kj;
    case EventKind::POST_LATE_BODY:
      return "post-late-body"_kj;
    case EventKind::JS_RPC:
      return "rpc"_kj;
  }
  KJ_UNREACHABLE;
}

// Makes the events one after another, without waiting in between, through `intermediaryCount`
// intermediaries in a row. Returns the order in which the peer's handlers started, if that was
// not the order in which the events were made.
kj::Maybe<kj::String> makeEvents(kj::ArrayPtr<const EventKind> kinds, uint intermediaryCount) {
  Fixture fixture;
  kj::Vector<kj::Own<ForwarderConnection>> intermediaries;
  auto dispatcher = fixture.peer;
  for (uint i = 0; i < intermediaryCount; i++) {
    dispatcher = intermediaries.add(kj::heap<ForwarderConnection>(fixture, dispatcher))->forwarder;
  }

  kj::Vector<kj::String> labels;
  kj::Vector<Session> sessions;
  kj::Vector<kj::Own<kj::AsyncOutputStream>> lateBodies;
  kj::Vector<kj::Promise<void>> promises;
  for (auto i: kj::indices(kinds)) {
    auto& label = labels.add(kj::str(i, ":", kinds[i]));
    auto worker = fixture.newWorker(dispatcher);
    switch (kinds[i]) {
      case EventKind::GET:
        promises.add(fixture.get(kj::mv(worker), label));
        break;
      case EventKind::POST:
        promises.add(fixture.post(kj::mv(worker), label));
        break;
      case EventKind::POST_LATE_BODY: {
        auto pipe = kj::newOneWayPipe();
        promises.add(fixture.request(kj::mv(worker), kj::HttpMethod::POST, label, kj::mv(pipe.in)));
        lateBodies.add(kj::mv(pipe.out));
        break;
      }
      case EventKind::JS_RPC: {
        auto& session = sessions.add(startSession(kj::mv(worker)));
        promises.add(callMethod(session.cap, label).ignoreResult());
        break;
      }
    }
  }
  for (auto& body: lateBodies) {
    auto& stream = *body;
    // Dropping the stream ends the body. joinPromises() keeps what a promise has attached to it
    // until every promise is done, so the continuation drops it instead.
    promises.add(
        stream.write("x = 1"_kjb).then([body = kj::mv(body)]() mutable { body = nullptr; }));
  }
  kj::joinPromisesFailFast(promises.releaseAsArray()).wait(fixture.waitScope);

  auto made = kj::strArray(labels, " ");
  auto arrived = kj::strArray(fixture.arrivals, " ");
  if (made == arrived) return kj::none;
  return kj::mv(arrived);
}

// Checks every sequence of `length` events that starts with `prefix`, until `failuresLeft` of
// them have failed. One cause breaks the order of many sequences.
void checkSequences(
    kj::Vector<EventKind>& prefix, uint length, uint intermediaryCount, uint& failuresLeft) {
  if (failuresLeft == 0) return;
  if (prefix.size() == length) {
    KJ_IF_SOME(arrived, makeEvents(prefix, intermediaryCount)) {
      KJ_FAIL_EXPECT("events did not arrive in the order they were made", kj::strArray(prefix, " "),
          arrived, intermediaryCount);
      failuresLeft--;
      if (failuresLeft == 0) {
        KJ_FAIL_EXPECT("not checking any more sequences after this many failures");
      }
    }
    return;
  }
  for (auto kind: EVENT_KINDS) {
    prefix.add(kind);
    checkSequences(prefix, length, intermediaryCount, failuresLeft);
    prefix.removeLast();
  }
}

KJ_TEST("short sequences of events arrive in the order made through up to three intermediaries") {
  uint failuresLeft = 5;
  for (uint intermediaryCount = 0; intermediaryCount <= 3; intermediaryCount++) {
    for (uint length = 1; length <= 3; length++) {
      kj::Vector<EventKind> prefix;
      checkSequences(prefix, length, intermediaryCount, failuresLeft);
    }
  }
}

KJ_TEST("a call and a request stay in order through an intermediary that answers one later") {
  // The intermediary takes one more turn of the event loop to answer jsRpcSession(), or
  // getHttpService(), than to answer the other. A session's call and a request are pipelined on
  // those two answers, and nothing in Cap'n Proto orders them. One turn does not reorder them. An
  // intermediary that waits longer, such as for the callee to start, is not modelled here.
  for (auto answersLater: {AnswersLater::JS_RPC_SESSION, AnswersLater::GET_HTTP_SERVICE}) {
    for (bool callFirst: {true, false}) {
      Fixture fixture;
      ForwarderConnection connection(fixture, fixture.peer, answersLater);

      kj::Vector<kj::Promise<void>> promises;
      kj::Maybe<Session> session;
      auto makeCall = [&]() {
        auto& started = session.emplace(startSession(fixture.newWorker(connection.forwarder)));
        promises.add(callMethod(started.cap, "call"_kj).ignoreResult());
      };
      if (callFirst) makeCall();
      promises.add(fixture.get(fixture.newWorker(connection.forwarder), "request"_kj));
      if (!callFirst) makeCall();
      kj::joinPromisesFailFast(promises.releaseAsArray()).wait(fixture.waitScope);

      KJ_EXPECT(
          kj::strArray(fixture.arrivals, " ") == (callFirst ? "call request" : "request call"),
          fixture.arrivals, callFirst, answersLater == AnswersLater::JS_RPC_SESSION);
    }
  }
}

KJ_TEST("a session dropped without being told why fails its calls with the event's error") {
  Fixture fixture;
  DroppingWorker worker(Failure::RETURNED);

  auto event =
      kj::refcounted<JsRpcSessionCustomEvent>(JsRpcSessionCustomEvent::WORKER_RPC_EVENT_TYPE);
  auto done = worker.customEventReportingFailure(*event).eagerlyEvaluate(nullptr);
  auto cap = event->getCap();
  event = nullptr;

  KJ_EXPECT_THROW_MESSAGE("the worker is gone", callMethod(cap).wait(fixture.waitScope));
  KJ_EXPECT_THROW_MESSAGE("the worker is gone", done.wait(fixture.waitScope));
}

KJ_TEST("a restored stub dropped without being told why fails its calls with the event's error") {
  Fixture fixture;
  DroppingWorker worker(Failure::RETURNED);

  auto event = kj::refcounted<RestoreRpcStubCustomEvent>(
      RestoreRpcStubCustomEvent::RESTORE_RPC_STUB_EVENT_TYPE, Frankenvalue());
  auto cap = event->getCap();
  auto done = worker.customEventReportingFailure(*event).eagerlyEvaluate(nullptr);
  event = nullptr;

  KJ_EXPECT_THROW_MESSAGE("the worker is gone", callMethod(cap).wait(fixture.waitScope));
  KJ_EXPECT_THROW_MESSAGE("the worker is gone", done.wait(fixture.waitScope));
}

KJ_TEST("a restored service dropped without being told why fails its requests with the error") {
  Fixture fixture;
  DroppingWorker worker(Failure::RETURNED);

  auto event = kj::refcounted<RestoreServiceCustomEvent>(
      RestoreServiceCustomEvent::RESTORE_SERVICE_EVENT_TYPE, Frankenvalue());
  auto channel = event->getChannel();
  auto done = worker.customEventReportingFailure(*event).eagerlyEvaluate(nullptr);
  event = nullptr;

  KJ_EXPECT_THROW_MESSAGE("the worker is gone",
      fixture.get(channel->startRequest(IoChannelFactory::SubrequestMetadata()))
          .wait(fixture.waitScope));
  KJ_EXPECT_THROW_MESSAGE("the worker is gone", done.wait(fixture.waitScope));
}

KJ_TEST("a tail stream dropped without being told why fails its reports with the event's error") {
  Fixture fixture;
  DroppingWorker worker(Failure::RETURNED);

  auto event = kj::refcounted<tracing::TailStreamCustomEvent>();
  auto cap = event->getCap();
  auto done = worker.customEventReportingFailure(*event).eagerlyEvaluate(nullptr);
  event = nullptr;

  KJ_EXPECT_THROW_MESSAGE("the worker is gone", cap.reportRequest().send().wait(fixture.waitScope));
  KJ_EXPECT_THROW_MESSAGE("the worker is gone", done.wait(fixture.waitScope));
}

KJ_TEST("a tail stream whose worker throws while dispatching it fails its reports with the error") {
  Fixture fixture;
  DroppingWorker worker(Failure::THROWN);

  auto event = kj::refcounted<tracing::TailStreamCustomEvent>();
  auto cap = event->getCap();
  KJ_EXPECT_THROW_MESSAGE(
      "the worker is gone", static_cast<void>(worker.customEventReportingFailure(*event)));
  event = nullptr;

  KJ_EXPECT_THROW_MESSAGE("the worker is gone", cap.reportRequest().send().wait(fixture.waitScope));
}

}  // namespace
}  // namespace workerd::api
