// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#include "queue.h"
#include "r2-bucket.h"
#include "web-socket.h"
#include "worker-rpc.h"

#include <workerd/io/frankenvalue.h>
#include <workerd/io/io-context.h>
#include <workerd/io/worker-interface.h>
#include <workerd/io/worker.h>
#include <workerd/jsg/script.h>
#include <workerd/tests/test-fixture.h>
#include <workerd/util/strong-bool.h>

#include <capnp/compat/byte-stream.h>
#include <capnp/compat/http-over-capnp.h>
#include <kj/test.h>

#include <algorithm>

namespace workerd::api {

// Declared outside the anonymous namespace: inside it, the KJ_STRINGIFY function the macro defines,
// which this file never calls, would fail the build with -Wunused-function.
WD_STRONG_BOOL(HoldOutputGate);

namespace {

// A WorkerInterface whose connect(), prewarm(), runScheduled() and runAlarm() these tests never
// call.
class MockWorkerInterface: public WorkerInterface {
 public:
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
};

class MockHttpWorkerInterface final: public MockWorkerInterface {
 public:
  MockHttpWorkerInterface(uint& requestCount): requestCount(requestCount) {}

  kj::Promise<void> request(kj::HttpMethod method,
      kj::StringPtr url,
      const kj::HttpHeaders& headers,
      kj::AsyncInputStream& requestBody,
      kj::HttpService::Response& response) override {
    // Empty headers bound to the same header table as the request.
    auto responseHeaders = headers.cloneShallow();
    responseHeaders.clear();

    ++requestCount;

    if (headers.isWebSocket()) {
      response.send(500, "Not Upgraded"_kj, responseHeaders, static_cast<uint64_t>(0));
      return kj::READY_NOW;
    }

    return sendQueueResponse(requestBody, response, kj::mv(responseHeaders));
  }

  kj::Promise<CustomEvent::Result> customEvent(kj::Own<CustomEvent> event) override {
    return event->notSupported();
  }

 private:
  static kj::Promise<void> sendQueueResponse(kj::AsyncInputStream& requestBody,
      kj::HttpService::Response& response,
      kj::HttpHeaders responseHeaders) {
    co_await requestBody.readAllBytes();
    constexpr auto body = R"({"metadata":{"metrics":{}}})"_kj;
    auto output = response.send(200, "OK"_kj, responseHeaders, body.size());
    co_await output->write(body.asBytes());
  }

  uint& requestCount;
};

struct HttpTestIoChannelFactory final: public TestFixture::DummyIoChannelFactory {
  HttpTestIoChannelFactory(TimerChannel& timer, uint& requestCount)
      : DummyIoChannelFactory(timer),
        requestCount(requestCount) {}

  kj::Own<WorkerInterface> startSubrequest(uint channel, SubrequestMetadata metadata) override {
    return kj::heap<MockHttpWorkerInterface>(requestCount);
  }

  uint& requestCount;
};

TestFixture makeFixture(uint& requestCount) {
  return TestFixture(TestFixture::SetupParams{
    .actorId = Worker::Actor::Id(kj::str("test-actor")),
    .useRealTimers = false,
    .ioChannelFactory = kj::Function<kj::Rc<IoChannelFactory>(TimerChannel&)>(
        [&](TimerChannel& timer) -> kj::Rc<IoChannelFactory> {
    return kj::rc<HttpTestIoChannelFactory>(timer, requestCount);
  }),
  });
}

// A new Queue binding on subrequest channel 0, as user code receives one.
jsg::JsObject newQueue(jsg::Lock& js) {
  auto& handler = KJ_ASSERT_NONNULL(js.tryGetTypeHandler<jsg::Ref<WorkerQueue>>());
  auto queue = handler.wrap(js, js.alloc<WorkerQueue>(0));
  return KJ_ASSERT_NONNULL(jsg::JsValue(queue).tryCast<jsg::JsObject>());
}

KJ_TEST("queue sends wait for output gate") {
  uint requestCount = 0;
  auto fixture = makeFixture(requestCount);

  fixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto paf = kj::newPromiseAndFulfiller<void>();
    auto blocker =
        env.context.getActorOrThrow().getOutputGate().lockWhile(kj::mv(paf.promise), nullptr);

    // The binding is made by newQueue() and called only through JavaScript, so that another
    // implementation of the binding can run the same test.
    auto& js = env.js;
    auto queue = newQueue(js);
    // The C++ class's methods are native.
    auto send = queue.get(js, "send"_kj).toString(js);
    KJ_EXPECT(send.contains("[native code]"_kj), send);
    auto call = [&](kj::StringPtr method, kj::StringPtr argument) {
      auto function = KJ_ASSERT_NONNULL(queue.get(js, method).tryCast<jsg::JsFunction>());
      auto value = jsg::NonModuleScript::compile(js, argument).runAndReturn(js);
      auto promise = KJ_ASSERT_NONNULL(function.call(js, queue, value).tryCast<jsg::JsPromise>());
      promise.markAsHandled(js);
    };
    call("send"_kj, R"js("message")js"_kj);
    call("sendBatch"_kj, R"js([{ body: "batch message" }])js"_kj);

    co_await kj::evalLater([]() {});
    KJ_EXPECT(requestCount == 0);

    paf.fulfiller->fulfill();
    co_await kj::evalLater([]() {});
    KJ_EXPECT(requestCount == 2);
  });
}

KJ_TEST("outbound WebSocket handshake waits for output gate") {
  uint requestCount = 0;
  auto fixture = makeFixture(requestCount);

  fixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto paf = kj::newPromiseAndFulfiller<void>();
    auto blocker =
        env.context.getActorOrThrow().getOutputGate().lockWhile(kj::mv(paf.promise), nullptr);

    auto webSocket = WebSocket::constructor(env.js, kj::str("wss://example.com"), kj::none);

    co_await kj::evalLater([]() {});
    KJ_EXPECT(requestCount == 0);

    paf.fulfiller->fulfill();
    co_await kj::evalLater([]() {});
    KJ_EXPECT(requestCount == 1);
  });
}

// Records each JS RPC call's method name when it arrives, and rejects it. The test only checks
// when calls arrive, and rejecting saves building a serialized result for each one.
class R2RpcTarget final: public rpc::JsRpcTarget::Server {
 public:
  explicit R2RpcTarget(kj::Vector<kj::String>& methods): methods(methods) {}

  kj::Promise<void> call(CallContext context) override {
    methods.add(kj::str("rpc:", context.getParams().getMethodName()));
    return JSG_KJ_EXCEPTION(FAILED, Error, "The mock R2 service answers no calls.");
  }

 private:
  kj::Vector<kj::String>& methods;
};

// Serves each JS RPC session with an R2RpcTarget. Its sessions never end.
class R2RpcDispatcher final: public rpc::EventDispatcher::Server {
 public:
  explicit R2RpcDispatcher(kj::Vector<kj::String>& methods): methods(methods) {}

  kj::Promise<void> jsRpcSession(JsRpcSessionContext context) override {
    auto results = context.getResults();
    results.setTopLevel(kj::heap<R2RpcTarget>(methods));
    results.setSession(kj::Promise<rpc::JsRpcSession::Client>(kj::NEVER_DONE));
    return kj::READY_NOW;
  }

 private:
  kj::Vector<kj::String>& methods;
};

// The R2 service behind the binding, over HTTP or JS RPC. `methods` lists the R2 method of each
// request and JS RPC call, in the order they arrived, prefixed with "http:" or "rpc:" for the
// transport it came over. `httpRequestsStarted` counts the HTTP requests that have reached the
// service, including writes whose body it is still reading.
struct R2Service {
  kj::Vector<kj::String> methods;
  uint httpRequestsStarted = 0;
  capnp::ByteStreamFactory byteStreamFactory;
  kj::HttpHeaderTable::Builder headerTableBuilder;
  capnp::HttpOverCapnpFactory httpOverCapnpFactory{byteStreamFactory,
    capnp::HttpOverCapnpFactory::HeaderIdBundle(headerTableBuilder),
    capnp::HttpOverCapnpFactory::LEVEL_2};
  kj::Own<kj::HttpHeaderTable> headerTable = headerTableBuilder.build();
  rpc::EventDispatcher::Client dispatcher = kj::heap<R2RpcDispatcher>(methods);
};

// Answers each R2 request as the R2 service would, and records its method, read from the request
// metadata, once its body has been read. Passes each JS RPC session to the service's dispatcher.
class R2MockWorkerInterface final: public MockWorkerInterface {
 public:
  R2MockWorkerInterface(R2Service& service): service(service) {}

  kj::Promise<void> request(kj::HttpMethod method,
      kj::StringPtr url,
      const kj::HttpHeaders& headers,
      kj::AsyncInputStream& requestBody,
      kj::HttpService::Response& response) override {
    ++service.httpRequestsStarted;
    kj::String metadata;
    if (method == kj::HttpMethod::GET) {
      headers.forEach([&](kj::StringPtr name, kj::StringPtr value) {
        if (name == "CF-R2-Request") metadata = kj::str(value);
      });
    } else {
      metadata = co_await requestBody.readAllText();
    }
    auto op = methodOf(metadata);
    service.methods.add(kj::str("http:", op));

    constexpr auto object = R"({"name":"k","version":"v","size":"0","etag":"e","uploaded":"0",)"
                            R"("storageClass":"Standard"})"_kj;
    kj::StringPtr reply = ""_kj;
    if (op == "head" || op == "get" || op == "put" || op == "completeMultipartUpload") {
      reply = object;
    } else if (op == "list") {
      reply = R"({"objects":[],"truncated":false})"_kj;
    } else if (op == "createMultipartUpload") {
      reply = R"({"uploadId":"u"})"_kj;
    } else if (op == "uploadPart") {
      reply = R"({"etag":"p"})"_kj;
    }

    auto responseHeaders = headers.cloneShallow();
    responseHeaders.clear();
    auto size = kj::str(reply.size());
    if (method == kj::HttpMethod::GET) {
      responseHeaders.addPtrPtr("CF-R2-Metadata-Size", size);
    }
    auto output = response.send(200, "OK"_kj, responseHeaders, reply.size());
    co_await output->write(reply.asBytes());
  }

  kj::Promise<CustomEvent::Result> customEvent(kj::Own<CustomEvent> event) override {
    return event->sendRpc(service.httpOverCapnpFactory, service.byteStreamFactory,
        getUnsupportedFrankenvalueHandler(), service.dispatcher);
  }

 private:
  // The value of the request metadata's "method" field.
  static kj::String methodOf(kj::StringPtr metadata) {
    constexpr auto key = "\"method\":\""_kj;
    for (size_t i = 0; i + key.size() <= metadata.size(); ++i) {
      if (metadata.slice(i).startsWith(key)) {
        auto rest = metadata.slice(i + key.size());
        return kj::str(rest.first(KJ_ASSERT_NONNULL(rest.findFirst('"'))));
      }
    }
    KJ_FAIL_ASSERT("R2 request without a method", metadata);
  }

  R2Service& service;
};

struct R2TestIoChannelFactory final: public TestFixture::DummyIoChannelFactory {
  R2TestIoChannelFactory(TimerChannel& timer, R2Service& service)
      : DummyIoChannelFactory(timer),
        service(service) {}

  kj::Own<WorkerInterface> startSubrequest(uint channel, SubrequestMetadata metadata) override {
    return kj::heap<R2MockWorkerInterface>(service);
  }

  R2Service& service;
};

// A new R2 bucket binding on subrequest channel 0, as user code receives one.
jsg::JsObject newBucket(jsg::Lock& js, CompatibilityFlags::Reader flags) {
  auto& handler = KJ_ASSERT_NONNULL(js.tryGetTypeHandler<jsg::Ref<public_beta::R2Bucket>>());
  auto bucket = handler.wrap(js, js.alloc<public_beta::R2Bucket>(flags, 0));
  return KJ_ASSERT_NONNULL(jsg::JsValue(bucket).tryCast<jsg::JsObject>());
}

// Makes every R2 call on the bucket it is given, writes first, then reads.
constexpr auto CALL_EVERY_METHOD = R"js(((bucket) => {
  const upload = bucket.resumeMultipartUpload("k", "u");
  const calls = [
    // Writes, in this order.
    bucket.put("k", "v"),
    bucket.delete("k"),
    bucket.createMultipartUpload("k"),
    upload.uploadPart(1, "p"),
    upload.complete([]),
    upload.abort(),
    // Reads, in this order.
    bucket.head("k"),
    bucket.get("k"),
    bucket.list(),
  ];
  for (const call of calls) call.catch(() => {});
})
)js"_kj;

// The number of calls CALL_EVERY_METHOD makes.
constexpr size_t CALL_COUNT = 9;

// The R2 methods that arrived at the service within the first 20 turns after the calls were made,
// while the output gate was held if it was, and after that, each as a sorted comma-separated list.
// Sorting pins which calls went through but not their order: another implementation of the
// binding may send them in a different order, and put and uploadPart read their body first.
struct Arrivals {
  kj::String beforeRelease;
  size_t beforeReleaseCount = 0;
  kj::String afterRelease;
};

// `methods` sorted, as a comma-separated list.
kj::String sortedList(kj::ArrayPtr<const kj::String> methods) {
  kj::Vector<kj::StringPtr> sorted;
  for (auto& method: methods) {
    sorted.add(method);
  }
  std::sort(sorted.begin(), sorted.end());
  return kj::strArray(sorted, ",");
}

// Makes every R2 call on a bucket, holding the actor's output gate for the first 20 turns if
// `holdOutputGate` is set.
Arrivals runEveryR2Call(
    kj::Maybe<CompatibilityFlags::Reader> featureFlags, HoldOutputGate holdOutputGate) {
  R2Service service;
  auto fixture = TestFixture(TestFixture::SetupParams{
    .featureFlags = featureFlags,
    .actorId = Worker::Actor::Id(kj::str("test-actor")),
    .useRealTimers = false,
    .ioChannelFactory = kj::Function<kj::Rc<IoChannelFactory>(TimerChannel&)>(
        [&](TimerChannel& timer) -> kj::Rc<IoChannelFactory> {
    return kj::rc<R2TestIoChannelFactory>(timer, service);
  }),
  });

  Arrivals arrivals;
  fixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto& js = env.js;
    auto paf = kj::newPromiseAndFulfiller<void>();
    kj::Maybe<kj::Promise<void>> blocker;
    if (holdOutputGate) {
      blocker =
          env.context.getActorOrThrow().getOutputGate().lockWhile(kj::mv(paf.promise), nullptr);
    }

    auto bucket = newBucket(js, env.features);
    // The C++ class's methods are native.
    auto put = bucket.get(js, "put"_kj).toString(js);
    KJ_EXPECT(put.contains("[native code]"_kj), put);
    auto callEveryMethod = KJ_ASSERT_NONNULL(jsg::NonModuleScript::compile(js, CALL_EVERY_METHOD)
                                                 .runAndReturn(js)
                                                 .tryCast<jsg::JsFunction>());
    callEveryMethod.call(js, js.undefined(), bucket);

    // Without the gate held, every call reaches the service within these 20 turns on either
    // backend, as the "without the output gate" tests check. That includes put and uploadPart,
    // which read their body before sending.
    for (auto i = 0; i < 20; ++i) {
      co_await kj::evalLater([]() {});
    }
    auto heldCount = service.methods.size();
    arrivals.beforeRelease = sortedList(service.methods.slice(0, heldCount));
    arrivals.beforeReleaseCount = heldCount;
    // A write that reached the service while the gate was held but only finished sending its
    // body after the gate opened would be recorded late. Counting HTTP requests when they start
    // catches it.
    uint heldHttpCount = 0;
    for (auto& method: service.methods) {
      if (method.startsWith("http:"_kj)) ++heldHttpCount;
    }
    KJ_EXPECT(service.httpRequestsStarted == heldHttpCount, service.httpRequestsStarted,
        arrivals.beforeRelease);

    paf.fulfiller->fulfill();
    // Waits for every call to arrive, up to a bound in case some never do.
    for (auto i = 0; i < 100 && service.methods.size() < CALL_COUNT; ++i) {
      co_await kj::evalLater([]() {});
    }
    arrivals.afterRelease = sortedList(service.methods.slice(heldCount, service.methods.size()));
  });
  return arrivals;
}

CompatibilityFlags::Reader jsrpcFlags(capnp::MallocMessageBuilder& message) {
  auto flags = message.initRoot<CompatibilityFlags>();
  flags.setR2BindingsJsrpc(true);
  return flags.asReader();
}

KJ_TEST("R2 calls over HTTP all arrive within 20 turns without the output gate") {
  auto arrivals = runEveryR2Call(kj::none, HoldOutputGate::NO);
  KJ_EXPECT(arrivals.beforeReleaseCount == CALL_COUNT, arrivals.beforeRelease);
}

KJ_TEST("R2 calls over JS RPC all arrive within 20 turns without the output gate") {
  capnp::MallocMessageBuilder message;
  auto arrivals = runEveryR2Call(jsrpcFlags(message), HoldOutputGate::NO);
  KJ_EXPECT(arrivals.beforeReleaseCount == CALL_COUNT, arrivals.beforeRelease);
}

KJ_TEST("R2 writes wait for output gate, and R2 reads don't") {
  auto arrivals = runEveryR2Call(kj::none, HoldOutputGate::YES);
  KJ_EXPECT(arrivals.beforeRelease == "http:get,http:head,http:list", arrivals.beforeRelease);
  KJ_EXPECT(arrivals.afterRelease ==
          "http:abortMultipartUpload,http:completeMultipartUpload,http:createMultipartUpload,"
          "http:delete,http:put,http:uploadPart",
      arrivals.afterRelease);
}

KJ_TEST("R2 calls over JS RPC all wait for output gate, reads included") {
  capnp::MallocMessageBuilder message;
  auto arrivals = runEveryR2Call(jsrpcFlags(message), HoldOutputGate::YES);
  KJ_EXPECT(arrivals.beforeRelease == "", arrivals.beforeRelease);
  KJ_EXPECT(arrivals.afterRelease ==
          "rpc:abortMultipartUpload,rpc:completeMultipartUpload,rpc:createMultipartUpload,"
          "rpc:delete,rpc:get,rpc:head,rpc:list,rpc:put,rpc:uploadPart",
      arrivals.afterRelease);
}

}  // namespace
}  // namespace workerd::api
