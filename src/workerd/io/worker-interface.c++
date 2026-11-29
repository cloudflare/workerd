// Copyright (c) 2017-2022 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#include "worker-interface.h"

#include <workerd/rust/worker/bridge.h>
#include <workerd/rust/worker/failure.rs.h>
#include <workerd/util/autogate.h>
#include <workerd/util/stream-utils.h>

#include <kj/debug.h>

using kj::byte;
using kj::uint;

namespace workerd {

namespace {
// A WorkerInterface that delays requests until some promise resolves, then forwards them to the
// interface the promise resolved to.
class PromisedWorkerInterface final: public WorkerInterface {
 public:
  PromisedWorkerInterface(kj::Promise<kj::Own<WorkerInterface>> promise)
      : promise(promise.then([this](kj::Own<WorkerInterface> result) { worker = kj::mv(result); })
                    .fork()) {}

  kj::Promise<void> request(kj::HttpMethod method,
      kj::StringPtr url,
      const kj::HttpHeaders& headers,
      kj::AsyncInputStream& requestBody,
      Response& response) override {
    KJ_IF_SOME(w, worker) {
      co_await w->request(method, url, headers, requestBody, response);
    } else {
      co_await promise;
      co_await KJ_ASSERT_NONNULL(worker)->request(method, url, headers, requestBody, response);
    }
  }

  kj::Promise<void> connect(kj::StringPtr host,
      const kj::HttpHeaders& headers,
      kj::AsyncIoStream& connection,
      ConnectResponse& response,
      kj::HttpConnectSettings settings) override {
    KJ_IF_SOME(w, worker) {
      co_await w->connect(host, headers, connection, response, kj::mv(settings));
    } else {
      co_await promise;
      co_await KJ_ASSERT_NONNULL(worker)->connect(
          host, headers, connection, response, kj::mv(settings));
    }
  }

  kj::Promise<void> prewarm(kj::StringPtr url) override {
    KJ_IF_SOME(w, worker) {
      co_return co_await w->prewarm(url);
    } else {
      co_await promise;
      co_return co_await KJ_ASSERT_NONNULL(worker)->prewarm(url);
    }
  }

  kj::Promise<ScheduledResult> runScheduled(kj::Date scheduledTime, kj::StringPtr cron) override {
    KJ_IF_SOME(wrk, worker) {
      co_return co_await wrk->runScheduled(scheduledTime, cron);
    } else {
      co_await promise;
      co_return co_await KJ_ASSERT_NONNULL(worker)->runScheduled(scheduledTime, cron);
    }
  }

  kj::Promise<AlarmResult> runAlarm(kj::Date scheduledTime, uint32_t retryCount) override {
    KJ_IF_SOME(w, worker) {
      co_return co_await w->runAlarm(scheduledTime, retryCount);
    } else {
      co_await promise;
      co_return co_await KJ_ASSERT_NONNULL(worker)->runAlarm(scheduledTime, retryCount);
    }
  }

  kj::Promise<kj::Maybe<kj::Date>> abandonAlarm(kj::Date scheduledTime) override {
    KJ_IF_SOME(w, worker) {
      co_return co_await w->abandonAlarm(scheduledTime);
    } else {
      co_await promise;
      co_return co_await KJ_ASSERT_NONNULL(worker)->abandonAlarm(scheduledTime);
    }
  }

  kj::Promise<CustomEvent::Result> customEvent(kj::Own<CustomEvent> event) override {
    KJ_IF_SOME(w, worker) {
      co_return co_await w->customEvent(kj::mv(event));
    } else {
      try {
        co_await promise;
      } catch (...) {
        // Due to the exception, we're going to discard our CustomEvent. But we should tell it
        // about why it failed first. This is important for JsRpcSessionCustomEvent in
        // particular, as it needs to resolve the RPC client to the correct error.
        auto exception = kj::getCaughtExceptionAsKj();
        event->failed(exception);
        kj::throwException(kj::mv(exception));
      }
      co_return co_await KJ_ASSERT_NONNULL(worker)->customEvent(kj::mv(event));
    }
  }

 private:
  kj::ForkedPromise<void> promise;
  kj::Maybe<kj::Own<WorkerInterface>> worker;
};

// Holds each event until `ready` has resolved, and ends `turn` when the first one has been given
// to `inner` or will not be. See newHeldWorkerInterface().
class HeldWorkerInterface final: public WorkerInterface {
 public:
  HeldWorkerInterface(kj::Promise<void> ready, kj::Own<void> turn, kj::Own<WorkerInterface> inner)
      : ready(ready.fork()),
        turn(kj::mv(turn)),
        inner(kj::mv(inner)) {}

  // Each method takes the turn into its own frame before it waits. The frame then ends the turn
  // when the event has been given to `inner`, and also when the event is canceled, `ready` rejects
  // or `inner` throws, none of which destroys this object.

  kj::Promise<void> request(kj::HttpMethod method,
      kj::StringPtr url,
      const kj::HttpHeaders& headers,
      kj::AsyncInputStream& requestBody,
      Response& response) override {
    auto ownTurn = kj::mv(turn);
    co_await ready.addBranch();
    auto promise = inner->request(method, url, headers, requestBody, response);
    ownTurn = nullptr;
    co_await promise;
  }

  kj::Promise<void> connect(kj::StringPtr host,
      const kj::HttpHeaders& headers,
      kj::AsyncIoStream& connection,
      ConnectResponse& response,
      kj::HttpConnectSettings settings) override {
    auto ownTurn = kj::mv(turn);
    co_await ready.addBranch();
    auto promise = inner->connect(host, headers, connection, response, kj::mv(settings));
    ownTurn = nullptr;
    co_await promise;
  }

  kj::Promise<void> prewarm(kj::StringPtr url) override {
    auto ownTurn = kj::mv(turn);
    co_await ready.addBranch();
    auto promise = inner->prewarm(url);
    ownTurn = nullptr;
    co_await promise;
  }

  kj::Promise<ScheduledResult> runScheduled(kj::Date scheduledTime, kj::StringPtr cron) override {
    auto ownTurn = kj::mv(turn);
    co_await ready.addBranch();
    auto promise = inner->runScheduled(scheduledTime, cron);
    ownTurn = nullptr;
    co_return co_await promise;
  }

  kj::Promise<AlarmResult> runAlarm(kj::Date scheduledTime, uint32_t retryCount) override {
    auto ownTurn = kj::mv(turn);
    co_await ready.addBranch();
    auto promise = inner->runAlarm(scheduledTime, retryCount);
    ownTurn = nullptr;
    co_return co_await promise;
  }

  kj::Promise<kj::Maybe<kj::Date>> abandonAlarm(kj::Date scheduledTime) override {
    auto ownTurn = kj::mv(turn);
    co_await ready.addBranch();
    auto promise = inner->abandonAlarm(scheduledTime);
    ownTurn = nullptr;
    co_return co_await promise;
  }

  kj::Promise<CustomEvent::Result> customEvent(kj::Own<CustomEvent> event) override {
    auto ownTurn = kj::mv(turn);
    try {
      co_await ready.addBranch();
    } catch (...) {
      // As in PromisedWorkerInterface, the event has to learn why it is being discarded.
      auto exception = kj::getCaughtExceptionAsKj();
      event->failed(exception);
      kj::throwException(kj::mv(exception));
    }
    auto promise = inner->customEvent(kj::mv(event));
    ownTurn = nullptr;
    co_return co_await promise;
  }

 private:
  kj::ForkedPromise<void> ready;
  kj::Own<void> turn;
  kj::Own<WorkerInterface> inner;
};
}  // namespace

kj::Own<WorkerInterface> newPromisedWorkerInterface(kj::Promise<kj::Own<WorkerInterface>> promise) {
  return kj::heap<PromisedWorkerInterface>(kj::mv(promise));
}

kj::Own<WorkerInterface> newHeldWorkerInterface(
    kj::Promise<void> ready, kj::Own<void> turn, kj::Own<WorkerInterface> inner) {
  return kj::heap<HeldWorkerInterface>(kj::mv(ready), kj::mv(turn), kj::mv(inner));
}

kj::Own<kj::HttpClient> asHttpClient(kj::Own<WorkerInterface> workerInterface) {
  return kj::newHttpClient(*workerInterface).attach(kj::mv(workerInterface));
}

// =======================================================================================
namespace {
// A Revocable WebSocket wrapper, revoked when revokeProm rejects
class RevocableWebSocket final: public kj::WebSocket {
 public:
  RevocableWebSocket(kj::Own<WebSocket> ws, kj::Promise<void> revokeProm)
      : ws(kj::mv(ws)),
        revokeProm(revokeProm
                       .catch_([this](kj::Exception&& e) -> kj::Promise<void> {
                         canceler.cancel(e.clone());
                         KJ_IF_SOME(ws, this->ws.tryGet<kj::Own<kj::WebSocket>>()) {
                           (ws)->abort();
                         }
                         this->ws = kj::mv(e);
                         return kj::READY_NOW;
                       })
                       .eagerlyEvaluate(nullptr)) {}

  kj::Promise<void> send(kj::ArrayPtr<const byte> message) override {
    return wrap<void>(getInner().send(message));
  }
  kj::Promise<void> send(kj::ArrayPtr<const char> message) override {
    return wrap<void>(getInner().send(message));
  }

  kj::Promise<void> close(uint16_t code, kj::StringPtr reason) override {
    return wrap<void>(getInner().close(code, reason));
  }

  void disconnect() override {
    KJ_IF_SOME(ws, this->ws.tryGet<kj::Own<kj::WebSocket>>()) {
      return (ws)->disconnect();
    }
  }

  void abort() override {
    KJ_IF_SOME(ws, this->ws.tryGet<kj::Own<kj::WebSocket>>()) {
      return (ws)->abort();
    }
  }

  kj::Promise<void> whenAborted() override {
    return wrap<void>(getInner().whenAborted());
  }

  kj::Promise<Message> receive(size_t maxSize) override {
    return wrap<Message>(getInner().receive(maxSize));
  }

  kj::Promise<void> pumpTo(WebSocket& other) override {
    return wrap<void>(getInner().pumpTo(other));
  }

  kj::Maybe<kj::Promise<void>> tryPumpFrom(WebSocket& other) override {
    return wrap<void>(other.pumpTo(getInner()));
  }

  kj::Maybe<kj::String> getPreferredExtensions(ExtensionsContext ctx) override {
    return getInner().getPreferredExtensions(ctx);
  };

  uint64_t sentByteCount() override {
    return 0;
  }
  uint64_t receivedByteCount() override {
    return 0;
  }

 private:
  template <typename T>
  kj::Promise<T> wrap(kj::Promise<T> prom) {
    // just to fix the revocation promise return type, serves no purpose otherwise
    return canceler.wrap(kj::mv(prom));
  }

  kj::WebSocket& getInner() {
    KJ_SWITCH_ONEOF(ws) {
      KJ_CASE_ONEOF(e, kj::Exception) {
        kj::throwException(e.clone());
      }
      KJ_CASE_ONEOF(ws, kj::Own<kj::WebSocket>) {
        return *ws.get();
      }
    }
    KJ_UNREACHABLE;
  }

  kj::OneOf<kj::Exception, kj::Own<kj::WebSocket>> ws;
  kj::Promise<void> revokeProm;
  kj::Canceler canceler;
};

// The revocation promise shared by everything a RevocableWebSocketWorkerInterface opens. When
// built from a factory, the promise is only created once something needs it.
class RevokePromiseSource {
 public:
  explicit RevokePromiseSource(kj::Promise<void> revokeProm): state(revokeProm.fork()) {}
  explicit RevokePromiseSource(kj::Function<kj::Promise<void>()> makeRevokeProm)
      : state(kj::mv(makeRevokeProm)) {}

  kj::Promise<void> addBranch() {
    KJ_IF_SOME(makeRevokeProm, state.tryGet<kj::Function<kj::Promise<void>()>>()) {
      auto forked = makeRevokeProm().fork();
      state = kj::mv(forked);
    }
    return state.get<kj::ForkedPromise<void>>().addBranch();
  }

 private:
  kj::OneOf<kj::Function<kj::Promise<void>()>, kj::ForkedPromise<void>> state;
};

// A HttpResponse that can revoke long-running websocket connections started as part of the
// response. Ordinary HTTP requests are not revoked.
class RevocableWebSocketHttpResponse final: public kj::HttpService::Response {
 public:
  RevocableWebSocketHttpResponse(kj::HttpService::Response& inner, RevokePromiseSource& revokeProm)
      : inner(inner),
        revokeProm(revokeProm) {}

  kj::Own<kj::AsyncOutputStream> send(uint statusCode,
      kj::StringPtr statusText,
      const kj::HttpHeaders& headers,
      kj::Maybe<uint64_t> expectedBodySize = kj::none) override {
    return inner.send(statusCode, statusText, headers, expectedBodySize);
  }

  kj::Own<kj::WebSocket> acceptWebSocket(const kj::HttpHeaders& headers) override {
    return kj::heap<RevocableWebSocket>(inner.acceptWebSocket(headers), revokeProm.addBranch());
  }

 private:
  kj::HttpService::Response& inner;
  RevokePromiseSource& revokeProm;
};

// A WorkerInterface that cancels WebSockets when revokeProm is rejected.
// Currently only supports cancelling for upgrades.
class RevocableWebSocketWorkerInterface final: public WorkerInterface {
 public:
  RevocableWebSocketWorkerInterface(WorkerInterface& worker, RevokePromiseSource revokeProm);
  kj::Promise<void> request(kj::HttpMethod method,
      kj::StringPtr url,
      const kj::HttpHeaders& headers,
      kj::AsyncInputStream& requestBody,
      Response& response) override;
  kj::Promise<void> connect(kj::StringPtr host,
      const kj::HttpHeaders& headers,
      kj::AsyncIoStream& connection,
      ConnectResponse& response,
      kj::HttpConnectSettings settings) override;
  kj::Promise<void> prewarm(kj::StringPtr url) override;
  kj::Promise<ScheduledResult> runScheduled(kj::Date scheduledTime, kj::StringPtr cron) override;
  kj::Promise<AlarmResult> runAlarm(kj::Date scheduledTime, uint32_t retryCount) override;
  kj::Promise<kj::Maybe<kj::Date>> abandonAlarm(kj::Date scheduledTime) override;
  kj::Promise<CustomEvent::Result> customEvent(kj::Own<CustomEvent> event) override;

 private:
  WorkerInterface& worker;
  RevokePromiseSource revokeProm;
};

kj::Promise<void> RevocableWebSocketWorkerInterface::request(kj::HttpMethod method,
    kj::StringPtr url,
    const kj::HttpHeaders& headers,
    kj::AsyncInputStream& requestBody,
    kj::HttpService::Response& response) {
  auto wrappedResponse = kj::heap<RevocableWebSocketHttpResponse>(response, revokeProm);
  return worker.request(method, url, headers, requestBody, *wrappedResponse)
      .attach(kj::mv(wrappedResponse));
}

kj::Promise<void> RevocableWebSocketWorkerInterface::connect(kj::StringPtr host,
    const kj::HttpHeaders& headers,
    kj::AsyncIoStream& connection,
    ConnectResponse& response,
    kj::HttpConnectSettings settings) {
  // We give TCP sockets the same treatment as WebSockets because the purpose here is to
  // disconnect long-running connections, e.g. on a code update for a Durable Object, and that
  // applies equally to TCP sockets.
  auto wrappedConnection = newNeuterableIoStream(connection);
  auto revokeTask =
      revokeProm.addBranch()
          .catch_([&connection, weakWrappedConnection = wrappedConnection.downgrade()](
                      kj::Exception&& e) -> kj::Promise<void> {
    KJ_REQUIRE_NONNULL(
        weakWrappedConnection.tryGet(), "connection wrapper destroyed before revocation")
        .neuter(e.clone());
    connection.abortWrite(kj::mv(e));
    connection.abortRead();
    return kj::READY_NOW;
  }).eagerlyEvaluate(nullptr);

  return worker.connect(host, headers, *wrappedConnection, response, kj::mv(settings))
      .attach(kj::mv(wrappedConnection), kj::mv(revokeTask));
}

RevocableWebSocketWorkerInterface::RevocableWebSocketWorkerInterface(
    WorkerInterface& worker, RevokePromiseSource revokeProm)
    : worker(worker),
      revokeProm(kj::mv(revokeProm)) {}

kj::Promise<void> RevocableWebSocketWorkerInterface::prewarm(kj::StringPtr url) {
  return worker.prewarm(url);
}

kj::Promise<WorkerInterface::ScheduledResult> RevocableWebSocketWorkerInterface::runScheduled(
    kj::Date scheduledTime, kj::StringPtr cron) {
  return worker.runScheduled(scheduledTime, cron);
}

kj::Promise<WorkerInterface::AlarmResult> RevocableWebSocketWorkerInterface::runAlarm(
    kj::Date scheduledTime, uint32_t retryCount) {
  return worker.runAlarm(scheduledTime, retryCount);
}

kj::Promise<kj::Maybe<kj::Date>> RevocableWebSocketWorkerInterface::abandonAlarm(
    kj::Date scheduledTime) {
  return worker.abandonAlarm(scheduledTime);
}

kj::Promise<WorkerInterface::CustomEvent::Result> RevocableWebSocketWorkerInterface::customEvent(
    kj::Own<CustomEvent> event) {
  return worker.customEvent(kj::mv(event));
}

}  // namespace

kj::Own<WorkerInterface> newRevocableWebSocketWorkerInterface(
    kj::Own<WorkerInterface> worker, kj::Promise<void> revokeProm) {
  return kj::heap<RevocableWebSocketWorkerInterface>(
      *worker, RevokePromiseSource(kj::mv(revokeProm)))
      .attach(kj::mv(worker));
}

kj::Own<WorkerInterface> newRevocableWebSocketWorkerInterface(
    kj::Own<WorkerInterface> worker, kj::Function<kj::Promise<void>()> makeRevokeProm) {
  return kj::heap<RevocableWebSocketWorkerInterface>(
      *worker, RevokePromiseSource(kj::mv(makeRevokeProm)))
      .attach(kj::mv(worker));
}

// =======================================================================================

namespace {

class ErrorWorkerInterface final: public WorkerInterface {
 public:
  ErrorWorkerInterface(kj::Exception&& exception): exception(kj::mv(exception)) {}

  kj::Promise<void> request(kj::HttpMethod method,
      kj::StringPtr url,
      const kj::HttpHeaders& headers,
      kj::AsyncInputStream& requestBody,
      Response& response) override {
    kj::throwException(kj::mv(exception));
  }

  kj::Promise<void> connect(kj::StringPtr host,
      const kj::HttpHeaders& headers,
      kj::AsyncIoStream& connection,
      ConnectResponse& response,
      kj::HttpConnectSettings settings) override {
    kj::throwException(kj::mv(exception));
  }

  kj::Promise<void> prewarm(kj::StringPtr url) override {
    // ignore
    return kj::READY_NOW;
  }

  kj::Promise<ScheduledResult> runScheduled(kj::Date scheduledTime, kj::StringPtr cron) override {
    kj::throwException(kj::mv(exception));
  }

  kj::Promise<AlarmResult> runAlarm(kj::Date scheduledTime, uint32_t retryCount) override {
    kj::throwException(kj::mv(exception));
  }

  kj::Promise<kj::Maybe<kj::Date>> abandonAlarm(kj::Date scheduledTime) override {
    kj::throwException(kj::mv(exception));
  }

  kj::Promise<CustomEvent::Result> customEvent(kj::Own<CustomEvent> event) override {
    event->failed(exception);
    kj::throwException(kj::mv(exception));
  }

 private:
  kj::Exception exception;
};

}  // namespace

kj::Own<WorkerInterface> WorkerInterface::fromException(kj::Exception&& e) {
  if (util::Autogate::isEnabled(util::AutogateKey::RUST_FAILURE_WORKER_INTERFACE)) {
    return kj::from<kj_rs::Rust>(rust::worker::new_failure_worker(kj::mv(e)));
  }
  return kj::heap<ErrorWorkerInterface>(kj::mv(e));
}

// =======================================================================================

RpcWorkerInterface::RpcWorkerInterface(capnp::HttpOverCapnpFactory& httpOverCapnpFactory,
    capnp::ByteStreamFactory& byteStreamFactory,
    FrankenvalueHandler& frankenvalueHandler,
    rpc::EventDispatcher::Client dispatcher)
    : httpOverCapnpFactory(httpOverCapnpFactory),
      byteStreamFactory(byteStreamFactory),
      frankenvalueHandler(frankenvalueHandler),
      dispatcher(kj::mv(dispatcher)) {}

kj::Promise<void> RpcWorkerInterface::request(kj::HttpMethod method,
    kj::StringPtr url,
    const kj::HttpHeaders& headers,
    kj::AsyncInputStream& requestBody,
    Response& response) {
  // The HttpService is used for this one request and then dropped, so the call that fetches it
  // is sent for pipelining only: the dispatcher need not send its result back.
  auto inner = httpOverCapnpFactory.capnpToKj(
      dispatcher.getHttpServiceRequest().sendForPipeline().getHttp());
  auto promise = inner->request(method, url, headers, requestBody, response);
  return promise.attach(kj::mv(inner));
}

kj::Promise<void> RpcWorkerInterface::connect(kj::StringPtr host,
    const kj::HttpHeaders& headers,
    kj::AsyncIoStream& connection,
    ConnectResponse& tunnel,
    kj::HttpConnectSettings settings) {
  auto inner = httpOverCapnpFactory.capnpToKj(
      dispatcher.getHttpServiceRequest().sendForPipeline().getHttp());
  auto promise = inner->connect(host, headers, connection, tunnel, kj::mv(settings));
  return promise.attach(kj::mv(inner));
}

kj::Promise<void> RpcWorkerInterface::prewarm(kj::StringPtr url) {
  auto req = dispatcher.prewarmRequest(capnp::MessageSize{url.size() / sizeof(capnp::word) + 4, 0});
  req.setUrl(url);
  return req.sendIgnoringResult();
}

kj::Promise<WorkerInterface::ScheduledResult> RpcWorkerInterface::runScheduled(
    kj::Date scheduledTime, kj::StringPtr cron) {
  auto req = dispatcher.runScheduledRequest();
  req.setScheduledTime((scheduledTime - kj::UNIX_EPOCH) / kj::SECONDS);
  req.setCron(cron);
  return req.send().then([](auto resp) {
    auto respResult = resp.getResult();
    return WorkerInterface::ScheduledResult{
      .retry = respResult.getRetry(), .outcome = respResult.getOutcome()};
  });
}

kj::Promise<WorkerInterface::AlarmResult> RpcWorkerInterface::runAlarm(
    kj::Date scheduledTime, uint32_t retryCount) {
  auto req = dispatcher.runAlarmRequest();
  req.setScheduledTime((scheduledTime - kj::UNIX_EPOCH) / kj::MILLISECONDS);
  req.setRetryCount(retryCount);
  return req.send().then([](auto resp) {
    auto respResult = resp.getResult();
    kj::Maybe<kj::String> errorDescription;
    if (respResult.hasErrorDescription()) {
      errorDescription = kj::str(respResult.getErrorDescription());
    }
    return WorkerInterface::AlarmResult{.retry = respResult.getRetry(),
      .retryCountsAgainstLimit = respResult.getRetryCountsAgainstLimit(),
      .outcome = respResult.getOutcome(),
      .errorDescription = kj::mv(errorDescription)};
  });
}

kj::Promise<kj::Maybe<kj::Date>> RpcWorkerInterface::abandonAlarm(kj::Date scheduledTime) {
  auto req = dispatcher.abandonAlarmRequest();
  req.setScheduledTimeMs((scheduledTime - kj::UNIX_EPOCH) / kj::MILLISECONDS);
  auto response = co_await req.send();
  auto storedAlarmTimeMs = response.getStoredAlarmTimeMs();
  if (storedAlarmTimeMs != 0) {
    co_return kj::UNIX_EPOCH + storedAlarmTimeMs* kj::MILLISECONDS;
  }
  co_return kj::Maybe<kj::Date>(kj::none);
}

kj::Promise<WorkerInterface::CustomEvent::Result> RpcWorkerInterface::customEvent(
    kj::Own<CustomEvent> event) {
  return event->sendRpc(httpOverCapnpFactory, byteStreamFactory, frankenvalueHandler, dispatcher)
      .attach(kj::mv(event));
}

// ======================================================================================
WorkerInterface::AlarmFulfiller::AlarmFulfiller(
    kj::Own<kj::PromiseFulfiller<AlarmOutcome>> fulfiller)
    : maybeFulfiller(kj::mv(fulfiller)) {}

WorkerInterface::AlarmFulfiller::~AlarmFulfiller() noexcept(false) {
  KJ_IF_SOME(fulfiller, getFulfiller()) {
    fulfiller.reject(KJ_EXCEPTION(FAILED, "AlarmFulfiller destroyed without resolution"));
  }
}

void WorkerInterface::AlarmFulfiller::fulfill(const AlarmOutcome& result) {
  KJ_IF_SOME(fulfiller, getFulfiller()) {
    fulfiller.fulfill(kj::cp(result));
  }
}

void WorkerInterface::AlarmFulfiller::reject(const kj::Exception& e) {
  KJ_IF_SOME(fulfiller, getFulfiller()) {
    fulfiller.reject(e.clone());
  }
}

void WorkerInterface::AlarmFulfiller::cancel() {
  KJ_IF_SOME(fulfiller, getFulfiller()) {
    fulfiller.fulfill(AlarmOutcome{
      .retry = false,
      .outcome = EventOutcome::CANCELED,
    });
  }
}

kj::Maybe<kj::PromiseFulfiller<WorkerInterface::AlarmOutcome>&> WorkerInterface::AlarmFulfiller::
    getFulfiller() {
  KJ_IF_SOME(fulfiller, maybeFulfiller) {
    if (fulfiller.get()->isWaiting()) {
      return *fulfiller;
    }
  }

  return kj::none;
}

}  // namespace workerd
