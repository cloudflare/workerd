// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#include "worker-factory-impl.h"

#include <workerd/api/worker-rpc.h>
#include <workerd/jsg/setup.h>
#include <workerd/server/bundled-process.h>
#include <workerd/server/compiled-bindings.capnp.h>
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

#include <limits>

namespace workerd::server {

WD_STRONG_BOOL(UseNewModuleRegistry);
WD_STRONG_BOOL(IncludeBundled);

namespace {

jsg::V8System v8System;

class NullEntropySource final: public kj::EntropySource {
 public:
  void generate(kj::ArrayPtr<kj::byte> buffer) override {
    buffer.fill(0);
  }
};

kj::Arc<EncodedConfig> makeEncodedConfig(config::Config::Reader root) {
  capnp::MallocMessageBuilder message;
  message.setRoot(root);
  auto words = capnp::messageToFlatArray(message);
  auto config = kj::arrayPtr(reinterpret_cast<const uint64_t*>(words.begin()), words.size())
                    .as<kj_rs::RustCopy>();
  return encoded_config_new(kj::mv(config));
}

kj::Arc<EncodedConfig> makeEncodedConfig(kj::Maybe<kj::StringPtr> serviceName = kj::none) {
  capnp::MallocMessageBuilder message;
  auto root = message.initRoot<config::Config>();
  KJ_IF_SOME(name, serviceName) {
    auto services = root.initServices(1);
    services[0].setName(name);
  }
  return makeEncodedConfig(root.asReader());
}

// A factory over an empty config by default: enough for RPC clients, which run no worker here.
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

  TestFactory(kj::AsyncIoProvider& provider, config::Config::Reader root)
      : TestFactory(provider, kj::Maybe<kj::Arc<const EncodedConfig>>(makeEncodedConfig(root))) {}

  NullEntropySource entropy;
  kj::Own<kj::Filesystem> fs = kj::newDiskFilesystem();
  kj::Own<WorkerFactory> factory;
};

KJ_TEST("lazy compilation binds tasks to the requesting loop and stops before publication") {
  auto io = kj::setupAsyncIo();
  capnp::MallocMessageBuilder message;
  auto root = message.initRoot<config::Config>();
  auto service = root.initServices(1)[0];
  service.setName("test");
  auto worker = service.initWorker();
  worker.setCompatibilityDate("2025-06-01");
  auto module = worker.initModules(1)[0];
  module.setName("main.js");
  module.setEsModule("export default { fetch() { return new Response('ok'); } };");
  TestFactory test(*io.provider, root.asReader());
  capnp::MallocMessageBuilder globals;
  globals.initRoot<Globals>();
  auto words = capnp::messageToFlatArray(globals);
  WorkerSpec spec{};
  spec.name = "test";
  spec.globals = kj::arrayPtr(reinterpret_cast<const uint64_t*>(words.begin()), words.size())
                     .as<kj_rs::RustCopy>();
  auto compile = [&]() {
    return factory_compile_lazy_worker(*test.factory, spec, 0,
        ::rust::Slice<const uint64_t>(spec.globals.data(), spec.globals.size()));
  };
  auto compiled = compile().wait(io.waitScope);
  KJ_EXPECT(worker_info(*compiled).lazy_eligible);
  KJ_EXPECT(compiled->getImpl().ctxExportsHandle == kj::none);
  compiled->getImpl().waitUntilTasks.add(kj::READY_NOW);
  compiled->getImpl().waitUntilTasks.onEmpty().wait(io.waitScope);
  worker_unlink(*compiled);

  // Even if the compiler finishes first, the loop cannot publish the result after stop.
  auto pending = compile();
  factory_stop_compiler(*test.factory);
  KJ_EXPECT_THROW_MESSAGE("server stopped", pending.wait(io.waitScope));
  KJ_EXPECT_THROW_MESSAGE("server stopped", compile().wait(io.waitScope));
}

KJ_TEST("worker_is_idle tracks impl, waitUntilTasks, worker, script, and isolate references") {
  auto io = kj::setupAsyncIo();
  capnp::MallocMessageBuilder message;
  auto root = message.initRoot<config::Config>();
  auto service = root.initServices(1)[0];
  service.setName("idle-check");
  auto worker = service.initWorker();
  worker.setCompatibilityDate("2025-06-01");
  worker.initLimits().setMemoryMb(128);
  auto module = worker.initModules(1)[0];
  module.setName("main.js");
  module.setEsModule("export default { fetch() { return new Response('ok'); } };");
  TestFactory test(*io.provider, root.asReader());

  capnp::MallocMessageBuilder globals;
  globals.initRoot<Globals>();
  auto words = capnp::messageToFlatArray(globals);
  WorkerSpec spec{};
  spec.name = "idle-check";
  spec.memory_limit_mb = 128;
  spec.globals = kj::arrayPtr(reinterpret_cast<const uint64_t*>(words.begin()), words.size())
                     .as<kj_rs::RustCopy>();
  auto compiled = factory_compile_lazy_worker(*test.factory, spec, 0,
      ::rust::Slice<const uint64_t>(spec.globals.data(), spec.globals.size()))
                      .wait(io.waitScope);

  auto& impl = compiled->getImpl();
  KJ_EXPECT(worker_is_idle(*compiled));

  // Watching the memory-limit termination promise via `worker_watch_termination` must not make an
  // otherwise idle worker appear busy.
  KJ_EXPECT(impl.termination != kj::none);
  worker_watch_termination(*compiled, empty_worker_handle_for_test());
  KJ_EXPECT(impl.terminationWatcher != kj::none);
  KJ_EXPECT(worker_is_idle(*compiled));

  // Pending waitUntilTasks mark the worker busy until drained.
  auto paf = kj::newPromiseAndFulfiller<void>();
  impl.waitUntilTasks.add(kj::mv(paf.promise));
  KJ_EXPECT(!worker_is_idle(*compiled));
  paf.fulfiller->fulfill();
  impl.waitUntilTasks.onEmpty().wait(io.waitScope);
  KJ_EXPECT(worker_is_idle(*compiled));

  // Extra references to Impl, Worker, Script, or Isolate each mark the worker busy.
  {
    auto implRef = kj::addRef(impl);
    KJ_EXPECT(!worker_is_idle(*compiled));
  }
  KJ_EXPECT(worker_is_idle(*compiled));

  {
    auto workerRef = kj::atomicAddRef(impl.getWorker());
    KJ_EXPECT(!worker_is_idle(*compiled));
  }
  KJ_EXPECT(worker_is_idle(*compiled));

  {
    auto scriptRef = kj::atomicAddRef(impl.getWorker().getScript());
    KJ_EXPECT(!worker_is_idle(*compiled));
  }
  KJ_EXPECT(worker_is_idle(*compiled));

  {
    auto isolateRef = kj::atomicAddRef(impl.getWorker().getIsolate());
    KJ_EXPECT(!worker_is_idle(*compiled));
  }
  KJ_EXPECT(worker_is_idle(*compiled));

  worker_unlink(*compiled);
  KJ_EXPECT(impl.terminationWatcher == kj::none);
}

KJ_TEST("ActorHandle and addRef keep CompiledWorker::Impl alive and non-idle") {
  auto io = kj::setupAsyncIo();
  capnp::MallocMessageBuilder message;
  auto root = message.initRoot<config::Config>();
  auto service = root.initServices(1)[0];
  service.setName("actor-idle-check");
  auto worker = service.initWorker();
  worker.setCompatibilityDate("2025-06-01");
  auto module = worker.initModules(1)[0];
  module.setName("main.js");
  module.setEsModule("export class Counter { fetch() { return new Response('ok'); } }\n"
                     "export default { fetch() { return new Response('ok'); } };");
  TestFactory test(*io.provider, root.asReader());

  capnp::MallocMessageBuilder globals;
  globals.initRoot<Globals>();
  auto words = capnp::messageToFlatArray(globals);
  WorkerSpec spec{};
  spec.name = "actor-idle-check";
  spec.globals = kj::arrayPtr(reinterpret_cast<const uint64_t*>(words.begin()), words.size())
                     .as<kj_rs::RustCopy>();
  auto compile = [&]() {
    return factory_compile_lazy_worker(*test.factory, spec, 0,
        ::rust::Slice<const uint64_t>(spec.globals.data(), spec.globals.size()))
        .wait(io.waitScope);
  };
  auto storage =
      factory_new_actor_storage(*test.factory, "", "", empty_actor_namespace_handle_for_test());
  auto newActor = [&](const CompiledWorker& compiled) {
    ActorStorageSpec storageSpec{
      .durable = false,
      .enable_sql = false,
      .root_key = "a",
      .facet_id = kj::none,
      .replicated = false,
    };
    return worker_new_actor(compiled, "Counter", kj::none, actor_id_from_name("a"), *storage,
        storageSpec, empty_actor_hooks_for_test(), kj::none, kj::none, kj::none);
  };

  // Both ActorHandle and ActorHandle::addRef() mark CompiledWorker::Impl shared and non-idle.
  {
    auto compiled = compile();
    auto& impl = compiled->getImpl();
    KJ_EXPECT(!impl.isShared());
    KJ_EXPECT(worker_is_idle(*compiled));

    auto actor = newActor(*compiled);
    KJ_EXPECT(impl.isShared());
    KJ_EXPECT(!worker_is_idle(*compiled));

    auto actorRef = actor->addRef();
    actor = nullptr;
    KJ_EXPECT(impl.isShared());
    KJ_EXPECT(!worker_is_idle(*compiled));

    actorRef = nullptr;
    KJ_EXPECT(!impl.isShared());
    KJ_EXPECT(worker_is_idle(*compiled));
  }

  // Dropping CompiledWorker while ActorHandle outlives it keeps CompiledWorker::Impl alive.
  {
    auto compiled = compile();
    auto actor = newActor(*compiled);
    bool implDestroyed = false;
    compiled->getImpl().waitUntilTasks.add(
        kj::Promise<void>(kj::NEVER_DONE).attach(kj::defer([&]() { implDestroyed = true; })));
    compiled = nullptr;
    KJ_EXPECT(!implDestroyed);
    actor = nullptr;
    KJ_EXPECT(implDestroyed);
  }

  // Dropping CompiledWorker and ActorHandle while an addRef() reference outlives both still
  // keeps CompiledWorker::Impl alive until the addRef() reference drops.
  {
    auto compiled = compile();
    auto actor = newActor(*compiled);
    bool implDestroyed = false;
    compiled->getImpl().waitUntilTasks.add(
        kj::Promise<void>(kj::NEVER_DONE).attach(kj::defer([&]() { implDestroyed = true; })));
    auto actorRef = actor->addRef();
    compiled = nullptr;
    KJ_EXPECT(!implDestroyed);
    actor = nullptr;
    KJ_EXPECT(!implDestroyed);
    actorRef = nullptr;
    KJ_EXPECT(implDestroyed);
  }
}

// Pauses a lazy compile at the `stopAt`th boundary of its startup JS scopes, counted from zero.
class BoundaryPause {
 public:
  explicit BoundaryPause(kj::Maybe<uint> stopAt): stopAt(stopAt) {}

  // Runs on the compiler thread.
  void reached() const {
    auto lock = state.lockExclusive();
    auto boundary = lock->reached++;
    KJ_IF_SOME(s, stopAt) {
      if (boundary == s) {
        lock.wait([](const State& state) { return state.resumed; });
      }
    }
  }

  void waitUntilPaused() const {
    auto index = KJ_ASSERT_NONNULL(stopAt);
    auto paused = [index](const State& state) { return state.reached > index; };
    KJ_REQUIRE(state.when(paused, paused, 10 * kj::SECONDS), "never reached boundary", index);
  }
  void resume() const {
    state.lockExclusive()->resumed = true;
  }
  uint count() const {
    return state.lockShared()->reached;
  }

 private:
  struct State {
    uint reached = 0;
    bool resumed = false;
  };
  kj::Maybe<uint> stopAt;
  kj::MutexGuarded<State> state;
};

KJ_TEST("stopping the lazy compiler at any point interrupts spinning startup JS") {
  auto io = kj::setupAsyncIo();
  capnp::MallocMessageBuilder message;
  auto root = message.initRoot<config::Config>();
  auto services = root.initServices(3);
  auto addService = [&](uint i, kj::StringPtr name, kj::StringPtr source) {
    services[i].setName(name);
    auto worker = services[i].initWorker();
    worker.setCompatibilityDate("2025-06-01");
    auto module = worker.initModules(1)[0];
    module.setName("main.js");
    module.setEsModule(source);
  };
  addService(0, "spin-top", "for (;;) {}");
  // Inspecting the exports runs the trap after the last startup JS scope, under the same lock.
  addService(1, "spin-proxy",
      "export default { fetch() { return new Response('ok'); } };\n"
      "export const Trap = new Proxy(class {}, { getPrototypeOf() { for (;;) {} } });");
  // Compiles as "spin-proxy" does, but to the end.
  addService(2, "benign",
      "export default { fetch() { return new Response('ok'); } };\n"
      "export const Trap = new Proxy(class {}, {\n"
      "  getPrototypeOf(target) { return Object.getPrototypeOf(target); }\n"
      "});");
  capnp::MallocMessageBuilder globals;
  globals.initRoot<Globals>();
  auto words = capnp::messageToFlatArray(globals);
  auto globalsRust = kj::arrayPtr(reinterpret_cast<const uint64_t*>(words.begin()), words.size())
                         .as<kj_rs::RustCopy>();
  auto specs = KJ_MAP(service, services) {
    WorkerSpec spec{};
    spec.name = service.getName().cStr();
    spec.globals = globalsRust;
    return spec;
  };
  auto compile = [&](TestFactory& test, uint service) {
    return factory_compile_lazy_worker(*test.factory, specs[service], service,
        ::rust::Slice<const uint64_t>(globalsRust.data(), globalsRust.size()));
  };

  uint boundaries;
  {
    BoundaryPause pause(kj::none);
    TestFactory test(*io.provider, root.asReader());
    setLazyCompilerBoundaryHookForTest(*test.factory, [&]() { pause.reached(); });
    worker_unlink(*compile(test, 2).wait(io.waitScope));
    boundaries = pause.count();
  }
  // One scope compiles the module and another evaluates it, with three boundaries each.
  KJ_ASSERT(boundaries >= 6);

  auto stopAt = [&](uint service, uint boundary) {
    KJ_CONTEXT(service, boundary);
    BoundaryPause pause(boundary);
    TestFactory test(*io.provider, root.asReader());
    setLazyCompilerBoundaryHookForTest(*test.factory, [&]() { pause.reached(); });
    // Declared after `test`, whose destructor joins the compiler thread.
    KJ_DEFER(pause.resume());
    auto spinning = compile(test, service);
    auto queued = compile(test, 2);
    pause.waitUntilPaused();
    // Neither this nor failing the queued job waits for the paused compile.
    factory_stop_compiler(*test.factory);
    KJ_EXPECT_THROW_MESSAGE("server stopped", queued.wait(io.waitScope));
    pause.resume();
    // The factory's destructor interrupts JS repeatedly, so the compile has to fail before it.
    KJ_EXPECT_THROW_MESSAGE("server stopped",
        io.provider->getTimer()
            .timeoutAfter(10 * kj::SECONDS, kj::mv(spinning))
            .wait(io.waitScope));
  };

  for (auto boundary: kj::zeroTo(boundaries)) {
    stopAt(1, boundary);
  }
  // The fourth boundary is the entry to the scope that evaluates the module. This Worker never
  // leaves it.
  for (auto boundary: kj::zeroTo(4u)) {
    stopAt(0, boundary);
  }
}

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

// Encodes an empty `Globals` message for `WorkerSpec.globals`.
::rust::Vec<uint64_t> emptyGlobals() {
  capnp::MallocMessageBuilder message;
  message.initRoot<Globals>();
  auto words = capnp::messageToFlatArray(message);
  return kj::arrayPtr(reinterpret_cast<const uint64_t*>(words.begin()), words.size())
      .as<kj_rs::RustCopy>();
}

// Builds a `WorkerFactory` whose config defines bundled services (`svc-a` with a nested module
// path and `svc-b` with a flat module path) and one regular service (`plain`), each importing
// `workerd:bundled`.
kj::Own<WorkerFactory> makeBundledTestFactory(kj::AsyncIoProvider& provider,
    kj::EntropySource& entropy,
    kj::Filesystem& fs,
    kj::Maybe<const BundledProcessState&> sharedState,
    UseNewModuleRegistry useNewModuleRegistry) {
  static constexpr kj::StringPtr PROBE_SCRIPT = R"(
    import bundled from 'workerd:bundled';
    globalThis.__bundled = bundled;
    export default { fetch() { return new Response('ok'); } };
  )"_kj;

  capnp::MallocMessageBuilder message;
  auto config = message.initRoot<config::Config>();
  auto services = config.initServices(3);

  auto initService = [&](uint idx, kj::StringPtr name, kj::StringPtr mainName,
                         IncludeBundled includeBundled,
                         kj::StringPtr bundledName = "ratelimit.js"_kj) {
    auto svc = services[idx];
    svc.setName(name);
    auto worker = svc.initWorker();
    worker.setCompatibilityDate("2026-01-01");
    if (useNewModuleRegistry) {
      auto flags = worker.initCompatibilityFlags(1);
      flags.set(0, "new_module_registry");
    }
    auto modules = worker.initModules(includeBundled ? 2 : 1);
    modules[0].setName(mainName);
    modules[0].setEsModule(PROBE_SCRIPT);
    if (includeBundled) {
      modules[1].setName(bundledName);
      modules[1].setBundled("/workerd/ratelimit.js");
    }
  };

  initService(0, "svc-a", "services/main.js", IncludeBundled::YES, "services/ratelimit.js");
  initService(1, "svc-b", "main.js", IncludeBundled::YES);
  initService(2, "plain", "main.js", IncludeBundled::NO);

  auto words = capnp::messageToFlatArray(message);
  auto configWords = kj::arrayPtr(reinterpret_cast<const uint64_t*>(words.begin()), words.size())
                         .as<kj_rs::RustCopy>();
  auto options = kj::heap<WorkerFactory::Options>();
  options->experimental = true;
  options->bundledProcessState = sharedState;
  return kj::heap<WorkerFactory>(v8System, provider.getTimer(), kj::systemPreciseMonotonicClock(),
      provider.getNetwork(), entropy, fs, kj::mv(options), encoded_config_new(kj::mv(configWords)));
}

kj::Own<CompiledWorker> compileService(
    kj::WaitScope& waitScope, const WorkerFactory& factory, kj::StringPtr name, uint32_t index) {
  WorkerSpec spec{
    .name = ::rust::String(name.cStr()),
    .inbound_listeners = {},
    .globals = emptyGlobals(),
    .access_blob_header = kj::none,
    .memory_limit_mb = 0,
  };
  auto compiled = compileConfigWorker(factory, spec, index).wait(waitScope);
  compiled->getImpl().getWorker().runInLockScope(Worker::Lock::TakeSynchronously(kj::none),
      [&](Worker::Lock&) { compiled->getImpl().ctxExportsHandle = kj::none; });
  return compiled;
}

kj::Own<CompiledWorker> compileServiceLazy(
    kj::WaitScope& waitScope, const WorkerFactory& factory, kj::StringPtr name, uint32_t index) {
  auto globals = emptyGlobals();
  WorkerSpec spec{
    .name = ::rust::String(name.cStr()),
    .inbound_listeners = {},
    .globals = globals,
    .access_blob_header = kj::none,
    .memory_limit_mb = 0,
  };
  return factory_compile_lazy_worker(
      factory, spec, index, ::rust::Slice<const uint64_t>(globals.data(), globals.size()))
      .wait(waitScope);
}

KJ_TEST("workerd:bundled shares processId and clockSkew across services and factories") {
  auto io = kj::setupAsyncIo();
  NullEntropySource entropy;
  auto fs = kj::newDiskFilesystem();

  BundledProcessState shared;
  auto factory1 =
      makeBundledTestFactory(*io.provider, entropy, *fs, shared, UseNewModuleRegistry::NO);
  auto factory2 =
      makeBundledTestFactory(*io.provider, entropy, *fs, shared, UseNewModuleRegistry::NO);
  auto isolatedFactory =
      makeBundledTestFactory(*io.provider, entropy, *fs, kj::none, UseNewModuleRegistry::NO);
  auto factoryNewReg =
      makeBundledTestFactory(*io.provider, entropy, *fs, shared, UseNewModuleRegistry::YES);

  auto svcA1 = compileService(io.waitScope, *factory1, "svc-a", 0);
  auto svcA2 = compileServiceLazy(io.waitScope, *factory2, "svc-a", 0);
  auto svcB2 = compileService(io.waitScope, *factory2, "svc-b", 1);
  auto svcAIsolated = compileService(io.waitScope, *isolatedFactory, "svc-a", 0);
  auto svcBIsolated = compileService(io.waitScope, *isolatedFactory, "svc-b", 1);
  auto plain = compileService(io.waitScope, *factory1, "plain", 2);
  auto svcANewReg = compileService(io.waitScope, *factoryNewReg, "svc-a", 0);
  auto plainNewReg = compileService(io.waitScope, *factoryNewReg, "plain", 2);

  KJ_EXPECT(worker_info(*svcA1).errors.empty());
  KJ_EXPECT(worker_info(*svcA2).errors.empty());
  KJ_EXPECT(worker_info(*svcB2).errors.empty());
  KJ_EXPECT(worker_info(*svcAIsolated).errors.empty());
  KJ_EXPECT(worker_info(*svcBIsolated).errors.empty());
  KJ_EXPECT(worker_info(*svcANewReg).errors.empty());
  // Non-bundled workers must not be able to import workerd:bundled under either module registry.
  for (const auto* rejected: {plain.get(), plainNewReg.get()}) {
    auto plainErrors = worker_info(*rejected).errors;
    KJ_ASSERT(!plainErrors.empty());
    KJ_EXPECT(kj::str(plainErrors[0]).contains("workerd:bundled"_kj), plainErrors[0]);
  }

  auto readId = [](const CompiledWorker& w) -> kj::String {
    kj::String result;
    w.getImpl().getWorker().runInLockScope(
        Worker::Lock::TakeSynchronously(kj::none), [&](Worker::Lock& lock) {
      JSG_WITHIN_CONTEXT_SCOPE(lock, lock.getContext(), [&](jsg::Lock& js) {
        auto bundled = js.v8Get(lock.getContext()->Global(), "__bundled").As<v8::Object>();
        v8::String::Utf8Value utf8(js.v8Isolate, js.v8Get(bundled, "processId"));
        result = kj::str(kj::StringPtr(*utf8, utf8.length()));
      });
    });
    return result;
  };

  auto readSkew = [](const CompiledWorker& w) -> double {
    double result = 0;
    w.getImpl().getWorker().runInLockScope(
        Worker::Lock::TakeSynchronously(kj::none), [&](Worker::Lock& lock) {
      JSG_WITHIN_CONTEXT_SCOPE(lock, lock.getContext(), [&](jsg::Lock& js) {
        auto bundled = js.v8Get(lock.getContext()->Global(), "__bundled").As<v8::Object>();
        result = js.v8Get(bundled, "clockSkew").As<v8::Number>()->Value();
      });
    });
    return result;
  };

  auto advance = [](const CompiledWorker& w, double deltaMs) -> kj::Maybe<kj::String> {
    kj::Maybe<kj::String> error;
    w.getImpl().getWorker().runInLockScope(
        Worker::Lock::TakeSynchronously(kj::none), [&](Worker::Lock& lock) {
      JSG_WITHIN_CONTEXT_SCOPE(lock, lock.getContext(), [&](jsg::Lock& js) {
        auto bundled = js.v8Get(lock.getContext()->Global(), "__bundled").As<v8::Object>();
        auto fn = js.v8Get(bundled, "advanceClock").As<v8::Function>();
        v8::Local<v8::Value> arg = v8::Number::New(js.v8Isolate, deltaMs);
        js.tryCatch([&]() { jsg::check(fn->Call(lock.getContext(), bundled, 1, &arg)); },
            [&](jsg::Value exception) {
          error = jsg::JsValue(exception.getHandle(js)).toString(js);
        });
      });
    });
    return error;
  };

  auto idA1 = readId(*svcA1);
  auto idA2 = readId(*svcA2);
  auto idB2 = readId(*svcB2);
  auto idANewReg = readId(*svcANewReg);
  auto idIsolated = readId(*svcAIsolated);
  KJ_EXPECT(idA1.size() == 36);
  KJ_EXPECT(idA1 == idA2);
  KJ_EXPECT(idA1 == idB2);
  KJ_EXPECT(idA1 == idANewReg);
  KJ_EXPECT(idA1 != idIsolated);
  KJ_EXPECT(idIsolated == readId(*svcBIsolated));

  KJ_EXPECT(readSkew(*svcA1) == 0.0);
  KJ_EXPECT(readSkew(*svcA2) == 0.0);
  KJ_EXPECT(readSkew(*svcB2) == 0.0);
  KJ_EXPECT(readSkew(*svcANewReg) == 0.0);
  KJ_EXPECT(readSkew(*svcAIsolated) == 0.0);
  KJ_EXPECT(readSkew(*svcBIsolated) == 0.0);

  // Advancing on one service is visible to all services on factories sharing `BundledProcessState`.
  KJ_EXPECT(advance(*svcA1, 5000.0) == kj::none);
  KJ_EXPECT(readSkew(*svcA1) == 5000.0);
  KJ_EXPECT(readSkew(*svcA2) == 5000.0);
  KJ_EXPECT(readSkew(*svcB2) == 5000.0);
  KJ_EXPECT(readSkew(*svcANewReg) == 5000.0);
  KJ_EXPECT(readSkew(*svcAIsolated) == 0.0);
  KJ_EXPECT(readSkew(*svcBIsolated) == 0.0);

  KJ_EXPECT(advance(*svcB2, -1500.0) == kj::none);
  KJ_EXPECT(readSkew(*svcA1) == 3500.0);
  KJ_EXPECT(readSkew(*svcA2) == 3500.0);
  KJ_EXPECT(readSkew(*svcB2) == 3500.0);
  KJ_EXPECT(readSkew(*svcANewReg) == 3500.0);

  // Fractional advances accumulate without truncation across services and module registries.
  KJ_EXPECT(advance(*svcA1, 0.5) == kj::none);
  KJ_EXPECT(advance(*svcANewReg, 0.5) == kj::none);
  KJ_EXPECT(readSkew(*svcA1) == 3501.0);
  KJ_EXPECT(readSkew(*svcA2) == 3501.0);
  KJ_EXPECT(readSkew(*svcB2) == 3501.0);
  KJ_EXPECT(readSkew(*svcANewReg) == 3501.0);

  // A factory without shared process state shares clockSkew across its own services while staying
  // isolated from other factories.
  KJ_EXPECT(advance(*svcAIsolated, 2500.0) == kj::none);
  KJ_EXPECT(readSkew(*svcAIsolated) == 2500.0);
  KJ_EXPECT(readSkew(*svcBIsolated) == 2500.0);
  KJ_EXPECT(readSkew(*svcA1) == 3501.0);

  for (double bad: {std::numeric_limits<double>::quiet_NaN(),
         std::numeric_limits<double>::infinity(), -std::numeric_limits<double>::infinity()}) {
    auto err = KJ_ASSERT_NONNULL(advance(*svcA1, bad));
    KJ_EXPECT(
        err.startsWith("RangeError: clock advance must be a finite number of milliseconds"), err);
  }
  KJ_EXPECT(readSkew(*svcA1) == 3501.0);

  // Overflowing the accumulated double throws RangeError without mutating skew.
  KJ_EXPECT(advance(*svcAIsolated, std::numeric_limits<double>::max()) == kj::none);
  auto overflowErr = KJ_ASSERT_NONNULL(advance(*svcBIsolated, std::numeric_limits<double>::max()));
  KJ_EXPECT(overflowErr.startsWith("RangeError: clock skew overflow"), overflowErr);
  KJ_EXPECT(readSkew(*svcBIsolated) == std::numeric_limits<double>::max());
  KJ_EXPECT(readSkew(*svcA1) == 3501.0);
}

KJ_TEST("workerd:bundled shares blob cache byte admission across factories") {
  auto io = kj::setupAsyncIo();
  NullEntropySource entropy;
  auto fs = kj::newDiskFilesystem();

  BundledProcessState shared;
  auto factory1 =
      makeBundledTestFactory(*io.provider, entropy, *fs, shared, UseNewModuleRegistry::NO);
  auto factory2 =
      makeBundledTestFactory(*io.provider, entropy, *fs, shared, UseNewModuleRegistry::NO);

  auto svcA1 = compileService(io.waitScope, *factory1, "svc-a", 0);
  auto svcA2 = compileServiceLazy(io.waitScope, *factory2, "svc-a", 0);

  auto tryReserve = [](const CompiledWorker& w, double bytes, double maxBytes,
                        kj::StringPtr slot) -> bool {
    bool result = false;
    w.getImpl().getWorker().runInLockScope(
        Worker::Lock::TakeSynchronously(kj::none), [&](Worker::Lock& lock) {
      JSG_WITHIN_CONTEXT_SCOPE(lock, lock.getContext(), [&](jsg::Lock& js) {
        auto bundled = js.v8Get(lock.getContext()->Global(), "__bundled").As<v8::Object>();
        auto fn = js.v8Get(bundled, "tryReserveBlobCache").As<v8::Function>();
        v8::Local<v8::Value> args[2];
        args[0] = v8::Number::New(js.v8Isolate, bytes);
        args[1] = v8::Number::New(js.v8Isolate, maxBytes);
        auto ret = jsg::check(fn->Call(lock.getContext(), bundled, 2, args));
        result = !ret->IsNullOrUndefined();
        if (result) {
          js.v8Set(lock.getContext()->Global(), slot, ret);
        }
      });
    });
    return result;
  };

  auto finish = [](const CompiledWorker& w, kj::StringPtr slot, kj::StringPtr method) {
    w.getImpl().getWorker().runInLockScope(
        Worker::Lock::TakeSynchronously(kj::none), [&](Worker::Lock& lock) {
      JSG_WITHIN_CONTEXT_SCOPE(lock, lock.getContext(), [&](jsg::Lock& js) {
        auto res = js.v8Get(lock.getContext()->Global(), slot).As<v8::Object>();
        auto fn = js.v8Get(res, method).As<v8::Function>();
        jsg::check(fn->Call(lock.getContext(), res, 0, nullptr));
      });
    });
  };

  KJ_EXPECT(shared.getBlobCacheBytes() == 0);
  KJ_EXPECT(shared.getCommittedBlobCacheBytes() == 0);
  KJ_EXPECT(shared.getInFlightBlobCacheBytes() == 0);

  // Shared budget across two factories up to the exact boundary, then over-budget rejection.
  KJ_EXPECT(tryReserve(*svcA1, 600.0, 1000.0, "r1"));
  KJ_EXPECT(shared.getInFlightBlobCacheBytes() == 600);
  KJ_EXPECT(shared.getCommittedBlobCacheBytes() == 0);
  KJ_EXPECT(shared.getBlobCacheBytes() == 600);
  KJ_EXPECT(tryReserve(*svcA2, 400.0, 1000.0, "r2"));
  KJ_EXPECT(shared.getInFlightBlobCacheBytes() == 1000);
  KJ_EXPECT(shared.getBlobCacheBytes() == 1000);
  KJ_EXPECT(!tryReserve(*svcA1, 1.0, 1000.0, "rBad"));
  KJ_EXPECT(shared.getBlobCacheBytes() == 1000);
  KJ_EXPECT(tryReserve(*svcA1, 0.0, 1000.0, "rZero"));
  finish(*svcA1, "rZero", "commit");
  KJ_EXPECT(!tryReserve(*svcA2, 1001.0, 1000.0, "rBad"));
  KJ_EXPECT(shared.getBlobCacheBytes() == 1000);

  // Invalid / non-finite / negative / above-MAX_SAFE_INTEGER inputs are rejected without mutation.
  const double nan = std::numeric_limits<double>::quiet_NaN();
  const double inf = std::numeric_limits<double>::infinity();
  const double tooLarge = 9007199254740992.0;  // 2^53 (MAX_SAFE_INTEGER + 1)
  for (double bad: {nan, inf, -inf, -1.0, tooLarge}) {
    KJ_EXPECT(!tryReserve(*svcA1, bad, 1000.0, "rBad"));
    KJ_EXPECT(!tryReserve(*svcA1, 1.0, bad, "rBad"));
  }
  KJ_EXPECT(shared.getBlobCacheBytes() == 1000);

  // Commit moves bytes from inFlight to committed; release drops inFlight; both are idempotent.
  finish(*svcA1, "r1", "commit");
  finish(*svcA1, "r1", "commit");
  finish(*svcA1, "r1", "release");
  KJ_EXPECT(shared.getCommittedBlobCacheBytes() == 600);
  KJ_EXPECT(shared.getInFlightBlobCacheBytes() == 400);
  KJ_EXPECT(shared.getBlobCacheBytes() == 1000);

  finish(*svcA2, "r2", "release");
  finish(*svcA2, "r2", "release");
  finish(*svcA2, "r2", "commit");
  KJ_EXPECT(shared.getCommittedBlobCacheBytes() == 600);
  KJ_EXPECT(shared.getInFlightBlobCacheBytes() == 0);
  KJ_EXPECT(shared.getBlobCacheBytes() == 600);

  // Reconcile preserves both in-flight PUT reservations (started before or during scan) and
  // concurrent commits, and a post-sweep PUT failure only releases its own in-flight bytes.
  KJ_EXPECT(tryReserve(*svcA2, 300.0, 1000.0, "rInFlight"));
  KJ_EXPECT(tryReserve(*svcA1, 100.0, 1000.0, "rMidScanCommit"));
  KJ_EXPECT(shared.getCommittedBlobCacheBytes() == 600);
  KJ_EXPECT(shared.getInFlightBlobCacheBytes() == 400);

  uint64_t committedBefore = factory_committed_blob_cache_bytes(*factory1);
  KJ_EXPECT(committedBefore == 600);
  // Simulate `rMidScanCommit` committing while the disk sweep runs and evicts older blobs to 200.
  finish(*svcA1, "rMidScanCommit", "commit");
  factory_reconcile_blob_cache_bytes(*factory1, committedBefore, 200);
  // Committed is 200 (disk) + 100 (mid-scan commit) = 300; inFlight still holds 300.
  KJ_EXPECT(shared.getCommittedBlobCacheBytes() == 300);
  KJ_EXPECT(shared.getInFlightBlobCacheBytes() == 300);
  KJ_EXPECT(shared.getBlobCacheBytes() == 600);
  KJ_EXPECT(!tryReserve(*svcA2, 401.0, 1000.0, "rBad"));
  // A post-sweep failure of `rInFlight` subtracts only from inFlight, never from committed.
  finish(*svcA2, "rInFlight", "release");
  KJ_EXPECT(shared.getCommittedBlobCacheBytes() == 300);
  KJ_EXPECT(shared.getInFlightBlobCacheBytes() == 0);
  KJ_EXPECT(shared.getBlobCacheBytes() == 300);

  // Quiet sweep reconciles committed back to exact disk total.
  uint64_t committedBefore2 = factory_committed_blob_cache_bytes(*factory2);
  factory_reconcile_blob_cache_bytes(*factory2, committedBefore2, 0);
  KJ_EXPECT(shared.getCommittedBlobCacheBytes() == 0);
  KJ_EXPECT(shared.getBlobCacheBytes() == 0);

  // Direct uint64_t overflow safety at UINT64_MAX.
  constexpr uint64_t maxU64 = std::numeric_limits<uint64_t>::max();
  KJ_EXPECT(shared.tryReserveBlobCache(maxU64, maxU64));
  KJ_EXPECT(shared.getInFlightBlobCacheBytes() == maxU64);
  KJ_EXPECT(!shared.tryReserveBlobCache(1, maxU64));
  shared.commitBlobCache(maxU64);
  KJ_EXPECT(shared.getCommittedBlobCacheBytes() == maxU64);
  KJ_EXPECT(shared.getInFlightBlobCacheBytes() == 0);
  KJ_EXPECT(!shared.tryReserveBlobCache(1, maxU64));
  shared.reconcileBlobCacheBytes(maxU64, 0);
  KJ_EXPECT(shared.getBlobCacheBytes() == 0);
}

}  // namespace
}  // namespace workerd::server
