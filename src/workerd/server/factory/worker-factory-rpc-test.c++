// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#include "worker-factory-impl.h"

#include <workerd/api/worker-rpc.h>
#include <workerd/jsg/setup.h>
#include <workerd/server/factory/worker-factory.h>
#include <workerd/server/workerd.capnp.h>

#include <kj-rs/convert.h>

#include <capnp/message.h>
#include <capnp/rpc-twoparty.h>
#include <capnp/serialize.h>
#include <kj/async-io.h>
#include <kj/compat/http.h>
#include <kj/filesystem.h>
#include <kj/test.h>

namespace workerd::server {
namespace {

jsg::V8System v8System;

class NullEntropySource final: public kj::EntropySource {
 public:
  void generate(kj::ArrayPtr<kj::byte> buffer) override {
    buffer.fill(0);
  }
};

kj::Arc<EncodedConfig> makeEncodedConfig(kj::Maybe<kj::StringPtr> serviceName = kj::none) {
  capnp::MallocMessageBuilder message;
  auto root = message.initRoot<config::Config>();
  KJ_IF_SOME(name, serviceName) {
    auto services = root.initServices(1);
    services[0].setName(name);
  }
  auto words = capnp::messageToFlatArray(message);
  auto config = kj::arrayPtr(reinterpret_cast<const uint64_t*>(words.begin()), words.size())
                    .as<kj_rs::RustCopy>();
  return encoded_config_new(kj::mv(config));
}

// A factory over an empty config: enough for RPC clients, which run no worker here.
struct TestFactory {
  explicit TestFactory(
      kj::AsyncIoProvider& provider, kj::Maybe<kj::Arc<const EncodedConfig>> config = kj::none) {
    kj::Arc<const EncodedConfig> encoded = [&]() -> kj::Arc<const EncodedConfig> {
      KJ_IF_SOME(shared, config) {
        return kj::mv(shared);
      }
      return makeEncodedConfig();
    }();
    factory = kj::heap<WorkerFactory>(v8System, provider.getTimer(),
        kj::systemPreciseMonotonicClock(), provider.getNetwork(), entropy, *fs,
        kj::heap<WorkerFactory::Options>(), kj::mv(encoded));
  }

  NullEntropySource entropy;
  kj::Own<kj::Filesystem> fs = kj::newDiskFilesystem();
  kj::Own<WorkerFactory> factory;
};

// Bootstrapping the session again over the failed connection would throw from capnp ("expected
// idle != this->idle") instead of failing the actor's calls as disconnected.
KJ_TEST("a peer session whose connection failed with a call out fails later actors' calls") {
  auto io = kj::setupAsyncIo();
  TestFactory test(*io.provider);
  auto pipe = io.provider->newTwoWayPipe();
  auto session = new_rpc_client(*test.factory, kj::mv(pipe.ends[0]));

  // A getActor on the session, which the peer reads and never answers.
  auto first = rpc_client_debug_actor(*session, "service", "Class", "id", kj::none);
  auto buffer = kj::heapArray<kj::byte>(4096);
  KJ_ASSERT(pipe.ends[1]->tryRead(buffer.begin(), 1, buffer.size()).wait(io.waitScope) > 0);

  // The peer goes away with that call out, and the session sees its connection fail.
  pipe.ends[1] = nullptr;
  auto lost = kj::runCatchingExceptions(
      [&]() { first->getImpl().target.whenResolved().wait(io.waitScope); });
  KJ_ASSERT(KJ_ASSERT_NONNULL(lost).getType() == kj::Exception::Type::DISCONNECTED);

  // An actor obtained over the session afterwards fails its calls as disconnected too.
  auto second = rpc_client_debug_actor(*session, "service", "Class", "id", kj::none);
  auto failed = kj::runCatchingExceptions(
      [&]() { second->getImpl().target.whenResolved().wait(io.waitScope); });
  KJ_EXPECT(KJ_ASSERT_NONNULL(failed).getType() == kj::Exception::Type::DISCONNECTED);
}

KJ_TEST("rpc_client_debug_actor distinguishes empty actorName from omitted actorName") {
  struct RecordedCall {
    bool hasName;
    kj::String name;
  };
  kj::Vector<RecordedCall> recorded;

  class RecordingDebugPort final: public rpc::WorkerdDebugPort::Server {
   public:
    explicit RecordingDebugPort(kj::Vector<RecordedCall>& recorded): recorded(recorded) {}

    kj::Promise<void> getActor(GetActorContext context) override {
      auto params = context.getParams();
      bool hasName = params.hasActorName();
      kj::String name = hasName ? kj::str(params.getActorName()) : kj::str();
      recorded.add(RecordedCall{hasName, kj::mv(name)});
      context.initResults();
      return kj::READY_NOW;
    }

   private:
    kj::Vector<RecordedCall>& recorded;
  };

  auto io = kj::setupAsyncIo();
  TestFactory test(*io.provider);
  auto pipe = io.provider->newTwoWayPipe();
  capnp::TwoPartyServer server(
      rpc::WorkerdDebugPort::Client(kj::heap<RecordingDebugPort>(recorded)));
  auto acceptTask = server.accept(*pipe.ends[1]);

  auto session = new_rpc_client(*test.factory, kj::mv(pipe.ends[0]));

  auto unnamed = rpc_client_debug_actor(*session, "svc", "Counter", "id-unnamed", kj::none);
  ::rust::Slice<const uint8_t> emptySlice;
  auto emptyNamed = rpc_client_debug_actor(*session, "svc", "Counter", "id-empty", emptySlice);
  const char alpha[] = "alpha";
  ::rust::Slice<const uint8_t> alphaSlice(reinterpret_cast<const uint8_t*>(alpha), 5);
  auto alphaNamed = rpc_client_debug_actor(*session, "svc", "Counter", "id-alpha", alphaSlice);

  unnamed->getImpl().target.whenResolved().wait(io.waitScope);
  emptyNamed->getImpl().target.whenResolved().wait(io.waitScope);
  alphaNamed->getImpl().target.whenResolved().wait(io.waitScope);

  KJ_ASSERT(recorded.size() == 3);
  KJ_EXPECT(!recorded[0].hasName);
  KJ_EXPECT(recorded[1].hasName);
  KJ_EXPECT(recorded[1].name == "");
  KJ_EXPECT(recorded[2].hasName);
  KJ_EXPECT(recorded[2].name == "alpha");
}

// A service that records the span each request continues, and fails it.
class RecordingChannel final: public IoChannelFactory::SubrequestChannel {
 public:
  kj::Own<WorkerInterface> startRequest(IoChannelFactory::SubrequestMetadata metadata) override {
    userSpans.add(metadata.userSpanParent.toSpanContext());
    return WorkerInterface::fromException(KJ_EXCEPTION(FAILED, "recorded"));
  }
  void requireAllowsTransfer() override {}
  kj::OneOf<kj::Array<byte>, kj::Promise<kj::Array<byte>>> getTokenMaybeSync(
      IoChannelFactory::ChannelTokenUsage) override {
    KJ_UNIMPLEMENTED("not used in this test");
  }

  kj::Vector<kj::Maybe<tracing::SpanContext>> userSpans;
};

// A session with a `WorkerdBootstrapImpl` whose service is `channel`.
struct TestSession {
  TestSession(kj::AsyncIoProvider& provider,
      TestFactory& test,
      kj::Rc<RecordingChannel>& channel,
      TrustCallerTrace trustCallerTrace = TrustCallerTrace::YES)
      : pipe(provider.newTwoWayPipe()),
        server(kj::heap<WorkerdBootstrapImpl>(
            channel.addRef(), test.factory->getImpl().httpOverCapnpFactory, trustCallerTrace)) {
    server.accept(kj::mv(pipe.ends[1]));
    client = new_rpc_client(*test.factory, kj::mv(pipe.ends[0]));
  }

  kj::TwoWayPipe pipe;
  capnp::TwoPartyServer server;
  kj::Own<RpcClient> client;
};

// Starts a GET on `worker` and waits for it to answer or fail.
void get(kj::WaitScope& waitScope, kj::Own<WorkerInterface> worker) {
  kj::HttpHeaderTable table;
  auto client = kj::newHttpClient(*worker);
  client->request(
            kj::HttpMethod::GET, "http://x/", kj::HttpHeaders(table), static_cast<uint64_t>(0))
      .response.then([](auto) {}, [](kj::Exception&&) {
  }).wait(waitScope);
}

// Starts a JS RPC session on `worker` and waits for it to answer or fail.
void jsRpcSession(kj::WaitScope& waitScope, kj::Own<WorkerInterface> worker) {
  worker
      ->customEvent(kj::refcounted<api::JsRpcSessionCustomEvent>(
          api::JsRpcSessionCustomEvent::WORKER_RPC_EVENT_TYPE))
      .then([](auto) {}, [](kj::Exception&&) {
  }).wait(waitScope);
}

// A Durable Object or service that a cluster peer or another loop runs continues the trace of
// the request that called it, as one in the caller's own process does: the session carries the
// caller's user span, which the target gets for an HTTP request as for a JS RPC session, across
// both cluster (`rpc_client_start_request`) and multithreaded loop
// (`rpc_client_start_loop_request`) calls.
KJ_TEST("an event continues its caller's trace across a trusted session") {
  auto io = kj::setupAsyncIo();
  TestFactory test(*io.provider);
  auto channel = kj::rc<RecordingChannel>();
  TestSession session(*io.provider, test, channel, TrustCallerTrace::YES);
  const tracing::TraceId traceId(0x1111, 0x2222);
  const tracing::SpanId spanId(0x3333);
  auto metadata = [&](kj::Maybe<tracing::SpanContext> context) {
    auto metadata = kj::heap<RequestMetadata>();
    KJ_IF_SOME(ctx, context) {
      metadata->userSpanParent = SpanParent::fromSpanContext(kj::mv(ctx));
    }
    return metadata;
  };

  using StartFn = kj::Own<WorkerInterface> (*)(const RpcClient&, kj::Own<RequestMetadata>);
  for (StartFn start: {&rpc_client_start_request, &rpc_client_start_loop_request}) {
    get(io.waitScope,
        start(*session.client,
            metadata(tracing::SpanContext(traceId, spanId, tracing::TraceFlags(1)))));
    get(io.waitScope, start(*session.client, metadata(kj::none)));
    jsRpcSession(io.waitScope,
        start(*session.client,
            metadata(tracing::SpanContext(traceId, spanId, tracing::TraceFlags(1)))));
    get(io.waitScope,
        start(*session.client,
            metadata(tracing::SpanContext(traceId, spanId, tracing::TraceFlags(0)))));
    get(io.waitScope,
        start(*session.client, metadata(tracing::SpanContext(traceId, spanId, kj::none))));
  }

  KJ_ASSERT(channel->userSpans.size() == 10);
  for (size_t base: {0, 5}) {
    for (size_t offset: {0, 2}) {
      auto& context = KJ_ASSERT_NONNULL(channel->userSpans[base + offset]);
      KJ_EXPECT(context.getTraceId() == traceId);
      KJ_EXPECT(KJ_ASSERT_NONNULL(context.getSpanId()) == spanId);
      KJ_EXPECT(KJ_ASSERT_NONNULL(context.getTraceFlags()).isSampled());
    }
    KJ_EXPECT(channel->userSpans[base + 1] == kj::none);
    {
      auto& unsampled = KJ_ASSERT_NONNULL(channel->userSpans[base + 3]);
      KJ_EXPECT(unsampled.getTraceId() == traceId);
      KJ_EXPECT(KJ_ASSERT_NONNULL(unsampled.getSpanId()) == spanId);
      KJ_EXPECT(!KJ_ASSERT_NONNULL(unsampled.getTraceFlags()).isSampled());
    }
    {
      auto& noFlags = KJ_ASSERT_NONNULL(channel->userSpans[base + 4]);
      KJ_EXPECT(noFlags.getTraceId() == traceId);
      KJ_EXPECT(KJ_ASSERT_NONNULL(noFlags.getSpanId()) == spanId);
      KJ_EXPECT(noFlags.getTraceFlags() == kj::none);
    }
  }
}

// External Cap'n Proto sockets and the debug port do not trust caller-supplied trace contexts,
// so external clients cannot choose trace IDs or force sampling.
KJ_TEST("an untrusted bootstrap ignores the caller's trace") {
  auto io = kj::setupAsyncIo();
  TestFactory test(*io.provider);
  auto channel = kj::rc<RecordingChannel>();
  TestSession session(*io.provider, test, channel, TrustCallerTrace::NO);
  const tracing::TraceId traceId(0x1111, 0x2222);
  const tracing::SpanId spanId(0x3333);

  auto metadata = [&]() {
    auto metadata = kj::heap<RequestMetadata>();
    metadata->userSpanParent =
        SpanParent::fromSpanContext(tracing::SpanContext(traceId, spanId, tracing::TraceFlags(1)));
    return metadata;
  };
  get(io.waitScope, rpc_client_start_request(*session.client, metadata()));
  jsRpcSession(io.waitScope, rpc_client_start_request(*session.client, metadata()));
  {
    auto start = session.client->getImpl().target.startEventRequest();
    tracing::SpanContext(traceId, spanId, tracing::TraceFlags(1))
        .toCapnp(start.initUserSpanContext());
    auto http = start.send().getDispatcher().getHttpServiceRequest().send();
    http.then([](auto) {}, [](kj::Exception&&) {}).wait(io.waitScope);
  }

  KJ_ASSERT(channel->userSpans.size() == 3);
  for (auto& context: channel->userSpans) KJ_EXPECT(context == kj::none);
}

// A peer or caller may have a span context with a null trace id or no span: the target continues
// no trace, as an in-process caller without a trace passes none, rather than one with trace id 0.
KJ_TEST("a session's span context without a trace or a span continues none") {
  auto io = kj::setupAsyncIo();
  TestFactory test(*io.provider);
  auto channel = kj::rc<RecordingChannel>();
  TestSession session(*io.provider, test, channel, TrustCallerTrace::YES);
  const tracing::TraceId traceId(0x1111, 0x2222);
  const tracing::SpanId spanId(0x3333);

  tracing::SpanContext contexts[] = {
    tracing::SpanContext(tracing::TraceId::nullId, spanId),
    tracing::SpanContext(traceId, kj::none),
    tracing::SpanContext(traceId, tracing::SpanId::nullId),
  };
  for (auto& context: contexts) {
    // Raw wire startEvent exercises server-side filtering in WorkerdBootstrapImpl::startEvent.
    auto start = session.client->getImpl().target.startEventRequest();
    context.toCapnp(start.initUserSpanContext());
    auto http = start.send().getDispatcher().getHttpServiceRequest().send();
    http.then([](auto) {}, [](kj::Exception&&) {}).wait(io.waitScope);
  }
  KJ_ASSERT(channel->userSpans.size() == 3);
  for (auto& context: channel->userSpans) KJ_EXPECT(context == kj::none);

  // Inspect raw startEvent wire params to verify sender-side filtering directly (independent of
  // WorkerdBootstrapImpl::startEvent's receiver-side check).
  kj::Vector<bool> wireHasUserSpanContext;
  class RecordingBootstrap final: public rpc::WorkerdBootstrap::Server {
   public:
    explicit RecordingBootstrap(kj::Vector<bool>& seen): seen(seen) {}

    kj::Promise<void> startEvent(StartEventContext context) override {
      seen.add(context.getParams().hasUserSpanContext());
      KJ_FAIL_REQUIRE("recorded");
    }

   private:
    kj::Vector<bool>& seen;
  };
  auto pipe = io.provider->newTwoWayPipe();
  capnp::TwoPartyServer wireServer(
      rpc::WorkerdBootstrap::Client(kj::heap<RecordingBootstrap>(wireHasUserSpanContext)));
  auto acceptTask = wireServer.accept(*pipe.ends[1]);
  auto wireClient = new_rpc_client(*test.factory, kj::mv(pipe.ends[0]));

  for (auto& context: contexts) {
    for (auto fn: {&rpc_client_start_request, &rpc_client_start_loop_request}) {
      auto metadata = kj::heap<RequestMetadata>();
      metadata->userSpanParent = SpanParent::fromSpanContext(tracing::SpanContext::clone(context));
      get(io.waitScope, fn(*wireClient, kj::mv(metadata)));
    }
  }
  // Control check: a valid span context is sent on the wire.
  {
    auto metadata = kj::heap<RequestMetadata>();
    metadata->userSpanParent =
        SpanParent::fromSpanContext(tracing::SpanContext(traceId, spanId, tracing::TraceFlags(1)));
    get(io.waitScope, rpc_client_start_request(*wireClient, kj::mv(metadata)));
  }

  KJ_ASSERT(wireHasUserSpanContext.size() == 7);
  for (size_t i = 0; i < 6; ++i) KJ_EXPECT(!wireHasUserSpanContext[i]);
  KJ_EXPECT(wireHasUserSpanContext[6]);
}

KJ_TEST("WorkerFactory instances share EncodedConfig without copying and drop in either order") {
  auto io = kj::setupAsyncIo();

  // Drop first before second.
  {
    auto shared = makeEncodedConfig("shared-svc"_kj);
    auto first = kj::heap<TestFactory>(*io.provider, shared.addRef());
    auto second = kj::heap<TestFactory>(*io.provider, kj::mv(shared));

    auto firstBytes = factory_config(*first->factory);
    auto secondBytes = factory_config(*second->factory);
    KJ_ASSERT(firstBytes.size() > 0);
    KJ_EXPECT(firstBytes.data() == secondBytes.data());
    KJ_EXPECT(firstBytes.size() == secondBytes.size());
    KJ_EXPECT(first->factory->getImpl().config.getServices()[0].getName() == "shared-svc"_kj);
    KJ_EXPECT(second->factory->getImpl().config.getServices()[0].getName() == "shared-svc"_kj);

    first = nullptr;
    auto remainingBytes = factory_config(*second->factory);
    KJ_EXPECT(remainingBytes.data() == secondBytes.data());
    KJ_EXPECT(second->factory->getImpl().config.getServices()[0].getName() == "shared-svc"_kj);
  }

  // Drop second before first.
  {
    auto shared = makeEncodedConfig("reverse-svc"_kj);
    auto first = kj::heap<TestFactory>(*io.provider, shared.addRef());
    auto second = kj::heap<TestFactory>(*io.provider, kj::mv(shared));

    auto firstBytes = factory_config(*first->factory);
    auto secondBytes = factory_config(*second->factory);
    KJ_EXPECT(firstBytes.data() == secondBytes.data());

    second = nullptr;
    auto remainingBytes = factory_config(*first->factory);
    KJ_EXPECT(remainingBytes.data() == firstBytes.data());
    KJ_EXPECT(first->factory->getImpl().config.getServices()[0].getName() == "reverse-svc"_kj);
  }
}

}  // namespace
}  // namespace workerd::server
