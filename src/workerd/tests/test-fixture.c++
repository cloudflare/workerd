// Copyright (c) 2023 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#include "test-fixture.h"

#include <workerd/api/actor-state.h>
#include <workerd/api/global-scope.h>
#include <workerd/api/memory-cache.h>
#include <workerd/io/actor-cache.h>
#include <workerd/io/actor-id.h>
#include <workerd/io/io-channels.h>
#include <workerd/io/limit-enforcer.h>
#include <workerd/io/observer.h>
#include <workerd/io/tracer.h>
#include <workerd/io/tracked-wasm-instance.h>
#include <workerd/io/worker-entrypoint.h>
#include <workerd/jsg/jsg.h>
#include <workerd/jsg/setup.h>
#include <workerd/server/workerd-api.h>
#include <workerd/util/autogate.h>
#include <workerd/util/stream-utils.h>

#include <algorithm>
#include <atomic>

namespace workerd {

namespace {

// :test-fixture-expose-gc passes --expose-gc, which lets tests request a GC that skips
// conservative stack scanning (`RequestGarbageCollectionForTesting()` with a `StackState`). The
// default fixture has no flags: V8 rejects code caches built under other flags, and
// per-isolate-compile-cache-test checks that the embedded ones are consumed.
#ifdef WORKERD_TEST_FIXTURE_EXPOSE_GC
jsg::V8System testV8System({"--expose-gc"_kj});
#else
jsg::V8System testV8System;
#endif

class MockCacheClient final: public CacheClient {
  kj::Own<kj::HttpClient> getDefault(CacheClient::SubrequestMetadata metadata) override {
    KJ_FAIL_REQUIRE("Not implemented");
  }

  kj::Own<kj::HttpClient> getNamespace(
      kj::StringPtr name, CacheClient::SubrequestMetadata metadata) override {
    return getDefault(kj::mv(metadata));
  }
};

class MockTimer final: public kj::Timer {
  kj::TimePoint now() const override {
    return kj::systemCoarseMonotonicClock().now();
  }
  kj::Promise<void> atTime(kj::TimePoint time) override {
    return kj::NEVER_DONE;
  }
  kj::Promise<void> afterDelay(kj::Duration delay) override {
    return kj::NEVER_DONE;
  }
};

class DummyErrorHandler final: public kj::TaskSet::ErrorHandler {
  void taskFailed(kj::Exception&& exception) override {}
};

struct MockTimerChannel final: public TimerChannel {
  explicit MockTimerChannel(kj::Maybe<kj::Date> fixedNow): fixedNow(fixedNow) {}

  void syncTime() override {}

  kj::Date now(kj::Maybe<kj::Date>) override {
    KJ_IF_SOME(date, fixedNow) {
      return date;
    }
    return kj::systemPreciseCalendarClock().now();
  }

  kj::Promise<void> atTime(kj::Date when) override {
    return kj::NEVER_DONE;
  }

  kj::Promise<void> afterLimitTimeout(kj::Duration t) override {
    return kj::NEVER_DONE;
  }

  kj::Maybe<kj::Date> fixedNow;
};

// A TimerChannel implementation that uses real timers from the KJ event loop.
// Useful for tests that need actual timer functionality (e.g., benchmarks with
// simulated I/O delays).
struct RealTimerChannel final: public TimerChannel {
  explicit RealTimerChannel(kj::Timer& timer): timer(timer) {}

  void syncTime() override {}

  kj::Date now(kj::Maybe<kj::Date>) override {
    return kj::systemPreciseCalendarClock().now();
  }

  kj::Promise<void> atTime(kj::Date when) override {
    auto nowTime = kj::systemPreciseCalendarClock().now();
    if (when <= nowTime) {
      return kj::READY_NOW;
    }
    return timer.afterDelay(when - nowTime);
  }

  kj::Promise<void> afterLimitTimeout(kj::Duration t) override {
    return timer.afterDelay(t);
  }

  kj::Timer& timer;
};

static constexpr kj::StringPtr mainModuleSource = R"SCRIPT(
  export default {
    fetch(request) { return new Response("OK"); },
  };
)SCRIPT"_kj;
static constexpr kj::StringPtr mainModuleName = "main"_kj;

static constexpr kj::StringPtr scriptId = "script"_kj;

class MockEntropySource final: public kj::EntropySource {
 public:
  ~MockEntropySource() {}
  void generate(kj::ArrayPtr<kj::byte> buffer) override {
    for (kj::byte& b: buffer) {
      b = counter++;
    }
  }

 private:
  kj::byte counter = 0;
};

struct MockLimitEnforcer final: public LimitEnforcer {
  MockLimitEnforcer(kj::Maybe<uint&> checkedSubrequestCount,
      kj::Maybe<uint&> topUpCount,
      kj::Maybe<TestFixture::ActorCallReplayMemoryReserver>& actorCallReplayMemoryReserver,
      kj::Maybe<TestFixture::KvRequestCheck>& kvRequestCheck,
      kj::Maybe<EventOutcome>& limitsExceeded,
      kj::Maybe<EventOutcome>& limitsExceededOnLeavingJs,
      size_t bufferingLimit)
      : checkedSubrequestCount(checkedSubrequestCount),
        topUpCount(topUpCount),
        actorCallReplayMemoryReserver(actorCallReplayMemoryReserver),
        kvRequestCheck(kvRequestCheck),
        limitsExceeded(limitsExceeded),
        limitsExceededOnLeavingJs(limitsExceededOnLeavingJs),
        bufferingLimit(bufferingLimit) {}

  kj::Own<void> enterJs(jsg::Lock& lock, IoContext& context) override {
    return kj::heap(kj::defer([this]() {
      KJ_IF_SOME(outcome, limitsExceededOnLeavingJs) {
        limitsExceeded = outcome;
        limitsExceededOnLeavingJs = kj::none;
      }
    }));
  }
  void topUpActor() override {
    KJ_IF_SOME(count, topUpCount) {
      ++count;
    }
  }
  void newSubrequest(bool isInHouse) override {
    KJ_IF_SOME(count, checkedSubrequestCount) {
      ++count;
    }
  }
  void newKvRequest(KvOpType op) override {
    KJ_IF_SOME(check, kvRequestCheck) {
      check(op);
    }
  }
  void newAnalyticsEngineRequest() override {}
  kj::Promise<void> limitDrain() override {
    return kj::NEVER_DONE;
  }
  kj::Promise<void> limitScheduled() override {
    return kj::NEVER_DONE;
  }
  kj::Duration getAlarmLimit() override {
    return 15 * kj::MINUTES;
  }
  size_t getBufferingLimit() override {
    return bufferingLimit;
  }
  kj::Maybe<kj::Own<void>> tryReserveActorCallReplayMemory(size_t bytes) override {
    KJ_IF_SOME(reserve, actorCallReplayMemoryReserver) {
      return reserve(bytes);
    }
    return kj::none;
  }
  kj::Maybe<EventOutcome> getLimitsExceeded() override {
    return limitsExceeded;
  }
  kj::Promise<void> onLimitsExceeded() override {
    return kj::NEVER_DONE;
  }
  void setCpuLimitNearlyExceededCallback(kj::Function<void()> cb) override {}
  void requireLimitsNotExceeded() override {
    KJ_REQUIRE(limitsExceeded == kj::none, "the test exceeded its limits");
  }
  void reportMetrics(RequestObserver& requestMetrics) override {}
  kj::Duration consumeTimeElapsedForPeriodicLogging() override {
    return 0 * kj::SECONDS;
  }
  size_t getSqliteMemoryUsage() const override {
    return 0;
  }

  kj::Maybe<uint&> checkedSubrequestCount;
  kj::Maybe<uint&> topUpCount;
  kj::Maybe<TestFixture::ActorCallReplayMemoryReserver>& actorCallReplayMemoryReserver;
  kj::Maybe<TestFixture::KvRequestCheck>& kvRequestCheck;
  kj::Maybe<EventOutcome>& limitsExceeded;
  kj::Maybe<EventOutcome>& limitsExceededOnLeavingJs;
  size_t bufferingLimit;
};

// The number of startup limit scopes that the calling thread is in.
thread_local uint startupLimitScopeDepth = 0;

kj::Own<void> enterStartupLimitScope() {
  ++startupLimitScopeDepth;
  return kj::heap(kj::defer([]() { --startupLimitScopeDepth; }));
}

struct MockIsolateLimitEnforcer final: public IsolateLimitEnforcer {
  v8::Isolate::CreateParams getCreateParams() override {
    return {};
  }
  void customizeIsolate(v8::Isolate* isolate) override {}
  ActorCacheSharedLruOptions getActorCacheLruOptions() override {
    return {.softLimit = 16 * (1ull << 20),  // 16 MiB
      .hardLimit = 128 * (1ull << 20),       // 128 MiB
      .staleTimeout = 30 * kj::SECONDS,
      .dirtyListByteLimit = 8 * (1ull << 20),  // 8 MiB
      .maxKeysPerRpc = 128,
      .neverFlush = !flushActorStorage};
  }
  kj::Own<void> enterStartupJs(
      jsg::Lock& lock, kj::OneOf<kj::Exception, kj::Duration>&) const override {
    return enterStartupLimitScope();
  }
  kj::Own<void> enterStartupPython(
      jsg::Lock& lock, kj::OneOf<kj::Exception, kj::Duration>&) const override {
    return enterStartupLimitScope();
  }
  kj::Own<void> enterDynamicImportJs(
      jsg::Lock& lock, kj::OneOf<kj::Exception, kj::Duration>&) const override {
    return {};
  }
  kj::Own<void> enterLoggingJs(
      jsg::Lock& lock, kj::OneOf<kj::Exception, kj::Duration>&) const override {
    return {};
  }
  kj::Own<void> enterInspectorJs(
      jsg::Lock& loc, kj::OneOf<kj::Exception, kj::Duration>&) const override {
    return {};
  }
  void completedRequest(kj::StringPtr id) const override {}
  bool exitJs(jsg::Lock& lock) const override {
    return false;
  }
  void reportMetrics(IsolateObserver& isolateMetrics) const override {}
  kj::Maybe<size_t> checkPbkdfIterations(jsg::Lock& lock, size_t iterations) const override {
    return kj::none;
  }
  bool hasExcessivelyExceededHeapLimit() const override {
    KJ_IF_SOME(f, heapLimitFlag) {
      return f->excessivelyExceeded.load(std::memory_order_relaxed);
    }
    return false;
  }
  const TrackedWasmInstanceList& getTrackedWasmInstances() const override {
    return trackedWasmInstances;
  }

  MockIsolateLimitEnforcer() = default;
  MockIsolateLimitEnforcer(kj::Own<const HeapLimitFlag> heapLimitFlag, bool flushActorStorage)
      : heapLimitFlag(kj::mv(heapLimitFlag)),
        flushActorStorage(flushActorStorage) {}

 private:
  // When present, drives hasExcessivelyExceededHeapLimit(). Lets tests simulate an isolate that
  // has been condemned for excessively exceeding its heap limit. Shared (refcounted) with the
  // owning TestFixture.
  kj::Maybe<kj::Own<const HeapLimitFlag>> heapLimitFlag;
  bool flushActorStorage = false;
  TrackedWasmInstanceList trackedWasmInstances;
};

struct MockErrorReporter final: public Worker::ValidationErrorReporter {
  void addError(kj::String error) override {
    KJ_FAIL_REQUIRE("unexpected error", error);
  }

  void addEntrypoint(kj::Maybe<kj::StringPtr> exportName, kj::Array<kj::String> methods) override {}
  void addActorClass(kj::StringPtr exportName) override {}
  void addWorkflowClass(kj::StringPtr exportName, kj::Array<kj::String> methods) override {}
};

inline server::config::Worker::Reader buildConfig(
    TestFixture::SetupParams& params, capnp::MallocMessageBuilder& arena) {
  auto config = arena.initRoot<server::config::Worker>();
  auto modules = config.initModules(1);
  modules[0].setName(mainModuleName);
  modules[0].setEsModule(params.mainModuleSource.orDefault(mainModuleSource));

  // Initialize autogates (with an empty config unless the test supplied gates).
  //
  // This needs to happen here because `buildConfig` is called early in the construction of
  // `TestFixture`.
  kj::Vector<kj::StringPtr> gates;
  KJ_IF_SOME(names, params.autogates) {
    gates.addAll(names);
  }
  for (auto key: params.autogateKeys) {
    gates.add(kj::toCharSequence(key));
  }
  util::Autogate::initAutogateNamesForTest(gates.asPtr(),
      util::IgnoreAllAutogatesEnv(params.ignoreAllAutogatesEnv), params.excludedFromAllAutogates);

  return config;
}

struct MemoryOutputStream final: kj::AsyncOutputStream, public kj::Refcounted {
  kj::Vector<byte> content;

  kj::Promise<void> write(kj::ArrayPtr<const byte> buffer) override {
    content.addAll(buffer);
    return kj::READY_NOW;
  }

  kj::Promise<void> write(kj::ArrayPtr<const kj::ArrayPtr<const byte>> pieces) override {
    KJ_FAIL_REQUIRE("NOT IMPLEMENTED");
  }

  kj::Promise<void> whenWriteDisconnected() override {
    return kj::NEVER_DONE;
  }

  kj::String str() {
    return kj::str(content.asPtr().asChars());
  }
};

struct MockResponse final: public kj::HttpService::Response {
  uint statusCode = 0;
  kj::StringPtr statusText;
  kj::Own<MemoryOutputStream> body = kj::refcounted<MemoryOutputStream>();

  kj::Own<kj::AsyncOutputStream> send(uint statusCode,
      kj::StringPtr statusText,
      const kj::HttpHeaders& headers,
      kj::Maybe<uint64_t> expectedBodySize = kj::none) override {
    this->statusCode = statusCode;
    this->statusText = kj::mv(statusText);
    return kj::addRef(*body);
  }

  kj::Own<kj::WebSocket> acceptWebSocket(const kj::HttpHeaders& headers) override {
    KJ_FAIL_REQUIRE("NOT SUPPORTED");
  }
};

class MockActorLoopback: public Worker::Actor::Loopback, public kj::Refcounted {
 public:
  kj::Own<WorkerInterface> getWorker(IoChannelFactory::SubrequestMetadata metadata) override {
    return WorkerInterface::fromException(
        KJ_EXCEPTION(FAILED, "MockActorLoopback::getWorker() not available in test fixture"));
  };

  kj::Own<Worker::Actor::Loopback> addRef() override {
    return kj::addRef(*this);
  };
};

}  // namespace

// Out-of-line because it references file-local MockCacheClient from the anonymous namespace above.
kj::Own<CacheClient> TestFixture::DummyIoChannelFactory::getCache() {
  return kj::heap<MockCacheClient>();
}

using api::pyodide::PythonConfig;

const PythonConfig defaultPythonConfig{.createSnapshot = false, .createBaselineSnapshot = false};

TestFixture::TestFixture(SetupParams&& params)
    : waitScope(params.waitScope),
      config(buildConfig(params, configArena)),
      io(params.waitScope == kj::none ? kj::Maybe(kj::setupAsyncIo())
                                      : kj::Maybe<kj::AsyncIoContext>(kj::none)),
      timer(kj::heap<MockTimer>()),
      timerChannel(params.useRealTimers && io != kj::none
              ? kj::Own<TimerChannel>(
                    kj::heap<RealTimerChannel>(KJ_ASSERT_NONNULL(io).provider->getTimer()))
              : kj::Own<TimerChannel>(kj::heap<MockTimerChannel>(params.fixedNow))),
      entropySource(kj::heap<MockEntropySource>()),
      threadContextHeaderBundle(headerTableBuilder),
      httpOverCapnpFactory(byteStreamFactory,
          capnp::HttpOverCapnpFactory::HeaderIdBundle(headerTableBuilder),
          capnp::HttpOverCapnpFactory::LEVEL_2),
      threadContext(*timer,
          *entropySource,
          threadContextHeaderBundle,
          httpOverCapnpFactory,
          byteStreamFactory),
      errorReporter(kj::heap<MockErrorReporter>()),
      memoryCacheProvider(kj::heap<api::MemoryCacheProvider>()),
      isolateGroup(jsg::newIsolateGroup()),
      api(kj::heap<server::WorkerdApi>(testV8System,
          params.featureFlags.orDefault(CompatibilityFlags::Reader()),
          capnp::List<server::config::Extension>::Reader{},
          kj::rc<MockIsolateLimitEnforcer>()->getCreateParams(),
          isolateGroup,
          kj::mv(params.jsgIsolateObserver).orDefault(kj::atomicRefcounted<JsgIsolateObserver>()),
          *memoryCacheProvider,
          defaultPythonConfig,
          /*inboundListeners=*/nullptr,
          /*snapshotConfig=*/kj::none,
          params.embedderBootstrap)),
      heapLimitFlag(kj::atomicRefcounted<HeapLimitFlag>()),
      workerIsolate(kj::atomicRefcounted<Worker::Isolate>(kj::mv(api),
          kj::mv(params.isolateObserver).orDefault(kj::atomicRefcounted<IsolateObserver>()),
          scriptId,
          kj::rc<MockIsolateLimitEnforcer>(
              kj::atomicAddRef(*heapLimitFlag), params.flushActorStorage)
              .toOwn(),
          Worker::Isolate::InspectorPolicy::DISALLOW)),
      workerScript(kj::atomicRefcounted<Worker::Script>(kj::atomicAddRef(*workerIsolate),
          scriptId,
          server::WorkerdApi::extractSource(mainModuleName, config, *errorReporter),
          IsolateObserver::StartType::COLD,
          kj::none,
          kj::none,
          SpanParent(nullptr),
          newWorkerFileSystem(kj::heap<FsMap>(), getTmpDirectoryImpl()),
          kj::mv(params.newModuleRegistry))),
      worker(kj::atomicRefcounted<Worker>(kj::atomicAddRef(*workerScript),
          kj::atomicRefcounted<WorkerObserver>(),
          [](jsg::Lock&, const Worker::Api&, v8::Local<v8::Object>, v8::Local<v8::Object>) {
            // no bindings, nothing to do
          },
          IsolateObserver::StartType::COLD,
          SpanParent(nullptr),
          Worker::LockType(Worker::Lock::TakeSynchronously(kj::none)))),
      errorHandler(kj::heap<DummyErrorHandler>()),
      waitUntilTasks(*errorHandler),
      headerTable(headerTableBuilder.build()),
      ioChannelFactory(kj::mv(params.ioChannelFactory)),
      requestObserverFactory(kj::mv(params.requestObserverFactory)),
      waitUntilTaskTrackerFactory(kj::mv(params.waitUntilTaskTrackerFactory)),
      checkedSubrequestCount(params.checkedSubrequestCount),
      topUpCount(params.topUpCount),
      actorCallReplayMemoryReserver(kj::mv(params.actorCallReplayMemoryReserver)),
      kvRequestCheck(kj::mv(params.kvRequestCheck)),
      bufferingLimit(params.bufferingLimit) {
  KJ_IF_SOME(id, params.actorId) {
    KJ_IF_SOME(provided, params.actorLoopback) {
      savedActorLoopback = kj::mv(provided);
    } else {
      savedActorLoopback = kj::refcounted<MockActorLoopback>();
    }
    savedHibernationManager = kj::mv(params.hibernationManager);
    savedHolderToken = params.holderToken;
    blockActorStoragePuts = params.blockActorStoragePuts;
    savedActorClassName =
        params.actorClassName.map([](kj::StringPtr name) { return kj::str(name); });
    actor = makeActor(kj::mv(id));
  }
}

namespace {

class BlockedPutActorStorage final: public rpc::ActorStorage::Stage::Server {
 public:
  kj::Promise<void> put(PutContext context) override {
    return kj::NEVER_DONE;
  }
};

Worker::Actor::MakeActorCacheFunc actorCacheFactory(bool blockPuts) {
  return [blockPuts](const ActorCache::SharedLru& sharedLru, OutputGate& outputGate,
             ActorCache::Hooks& hooks, SqliteObserver&) -> kj::Maybe<kj::Own<ActorCacheInterface>> {
    kj::Own<rpc::ActorStorage::Stage::Server> storage =
        blockPuts ? kj::heap<BlockedPutActorStorage>() : server::newEmptyReadOnlyActorStorage();
    return kj::heap<ActorCache>(kj::mv(storage), sharedLru, outputGate, hooks);
  };
}

// Passed by name (decays to a function pointer) into a kj::Function-typed parameter.
jsg::Ref<api::DurableObjectStorage> storageFactory(
    jsg::Lock& js, const Worker::Api& api, ActorCacheInterface& actorCache) {
  return js.alloc<api::DurableObjectStorage>(
      js, IoContext::current().addObject(actorCache), /*enableSql=*/false);
}

}  // namespace

kj::Own<Worker::Actor> TestFixture::makeActor(Worker::Actor::Id id) {
  auto& loopback = KJ_ASSERT_NONNULL(savedActorLoopback);
  return kj::refcounted<Worker::Actor>(*worker, /*tracker=*/kj::none, kj::mv(id),
      /*hasTransient=*/false, actorCacheFactory(blockActorStoragePuts), savedActorClassName,
      /*props=*/Frankenvalue(), storageFactory, loopback->addRef(), *timerChannel,
      kj::refcounted<ActorObserver>(),
      savedHibernationManager.map(
          [](kj::Rc<Worker::Actor::HibernationManager>& m) { return m.addRef(); }),
      /*hibernationEventType=*/kj::none, /*container=*/kj::none,
      /*containerImages=*/jsg::Dict<kj::String>{}, /*facetManager=*/kj::none,
      /*version=*/kj::none, savedHolderToken,
      waitUntilTaskTrackerFactory.map(
          [](kj::Function<kj::Own<Worker::Actor::WaitUntilTaskTracker>()>& factory) {
    return factory();
  }));
}

void TestFixture::resetActor() {
  resetActor(KJ_ASSERT_NONNULL(actor)->cloneId());
}

void TestFixture::resetActor(Worker::Actor::Id id) {
  actor = kj::none;  // Drop the old Actor (and its OutputGate / InputGate / ActorCache).
  actor = makeActor(kj::mv(id));
}

void TestFixture::runInIoContext(kj::Function<kj::Promise<void>(const Environment&)>&& callback,
    const kj::ArrayPtr<const kj::StringPtr> errorsToIgnore) {
  auto ignoreDescription = [&errorsToIgnore](kj::StringPtr description) {
    return std::any_of(errorsToIgnore.begin(), errorsToIgnore.end(),
        [&description](auto error) { return description.contains(error); });
  };

  try {
    runInIoContext([callback = kj::mv(callback), &ignoreDescription](
                       const TestFixture::Environment& env) mutable -> kj::Promise<void> {
      // NOLINTNEXTLINE(custom-raw-v8-trycatch): test: ToDetailString() runs no JavaScript.
      v8::TryCatch tryCatch(env.isolate);
      try {
        return callback(env);
      } catch (jsg::JsExceptionThrown&) {
        if (!tryCatch.CanContinue()) {
          throw;
        }
        if (ignoreDescription(kj::str(tryCatch.Exception()))) {
          return kj::READY_NOW;
        }
        tryCatch.ReThrow();
        throw;
      }
    });
  } catch (kj::Exception& e) {
    if (!ignoreDescription(e.getDescription())) {
      throw kj::mv(e);
    }
  }
}

kj::Own<IoContext> TestFixture::newIoContext() {
  return newIoContextFor(actor);
}

kj::Own<IoContext> TestFixture::newStatelessIoContext() {
  return newIoContextFor(kj::none);
}

kj::Own<IoContext> TestFixture::newIoContextFor(kj::Maybe<Worker::Actor&> maybeActor) {
  return kj::refcounted<IoContext>(threadContext, kj::atomicAddRef(*worker), maybeActor,
      kj::heap<MockLimitEnforcer>(checkedSubrequestCount, topUpCount, actorCallReplayMemoryReserver,
          kvRequestCheck, limitsExceeded, limitsExceededOnLeavingJs, bufferingLimit));
}

kj::Own<IoContext::IncomingRequest> TestFixture::newIncomingRequest() {
  auto context = newIoContext();
  return newIncomingRequest(*context);
}

kj::Own<IoContext::IncomingRequest> TestFixture::newIncomingRequest(IoContext& context) {
  auto incomingRequest = newUndeliveredIncomingRequest(context);
  incomingRequest->delivered();
  return incomingRequest;
}

kj::Own<IoContext::IncomingRequest> TestFixture::newUndeliveredIncomingRequest(
    IoContext& context, kj::Maybe<kj::Rc<BaseTracer>> workerTracer) {
  kj::Rc<IoChannelFactory> channelFactory;
  KJ_IF_SOME(factory, ioChannelFactory) {
    channelFactory = factory(*timerChannel);
  } else {
    channelFactory = kj::rc<DummyIoChannelFactory>(*timerChannel);
  }
  kj::Own<RequestObserver> observer;
  KJ_IF_SOME(factory, requestObserverFactory) {
    observer = factory();
  } else {
    observer = kj::refcounted<RequestObserver>();
  }
  auto incomingRequest = kj::heap<IoContext::IncomingRequest>(kj::addRef(context),
      kj::mv(channelFactory), kj::mv(observer), kj::mv(workerTracer), kj::none);
  return incomingRequest;
}

TestFixture::Response TestFixture::runRequest(
    kj::HttpMethod method, kj::StringPtr url, kj::StringPtr body) {
  kj::HttpHeaders requestHeaders(*headerTable);
  MockResponse response;
  auto requestBody = newMemoryInputStream(
      kj::rc<kj::String>(kj::str(body)).project([](auto& str) { return str.asBytes(); }));

  runInIoContext([&](const TestFixture::Environment& env) {
    auto& globalScope = env.lock.getGlobalScope();
    return globalScope.request(method, url, requestHeaders, *requestBody, response, "{}"_kj,
        env.lock,
        env.lock.getExportedHandler(/*entryPointName=*/kj::none, /*versionInfo=*/kj::none,
            /*props=*/{}, /*actor=*/kj::none, /*access=*/kj::none),
        /*abortSignal=*/kj::none);
  });

  return {.statusCode = response.statusCode, .body = response.body->str()};
}

kj::Own<WorkerInterface> TestFixture::makeWorkerEntrypoint(
    kj::Maybe<kj::Rc<BaseTracer>> workerTracer) {
  kj::Rc<IoChannelFactory> channelFactory;
  KJ_IF_SOME(factory, ioChannelFactory) {
    channelFactory = factory(*timerChannel);
  } else {
    channelFactory = kj::rc<DummyIoChannelFactory>(*timerChannel);
  }

  kj::Own<RequestObserver> observer;
  KJ_IF_SOME(factory, requestObserverFactory) {
    observer = factory();
  } else {
    observer = kj::refcounted<RequestObserver>();
  }

  kj::Maybe<kj::Own<Worker::Actor>> actorRef;
  KJ_IF_SOME(a, actor) {
    actorRef = kj::addRef(*a);
  }

  return newWorkerEntrypoint(threadContext, kj::atomicAddRef(*worker), kj::none, Frankenvalue(),
      kj::mv(actorRef),
      kj::heap<MockLimitEnforcer>(kj::none, topUpCount, actorCallReplayMemoryReserver,
          kvRequestCheck, limitsExceeded, limitsExceededOnLeavingJs, bufferingLimit),
      kj::Own<void>(), kj::mv(channelFactory), kj::mv(observer), waitUntilTasks, false,
      kj::mv(workerTracer), kj::none, kj::none);
}

bool TestFixture::isInStartupLimitScope() {
  return startupLimitScopeDepth > 0;
}

namespace {

class SpanRecorder final: public SpanObserver {
 public:
  SpanRecorder(kj::Rc<RecordedSpans> records, kj::Maybe<size_t> parent)
      : records(kj::mv(records)),
        index(this->records->spans.size()) {
    this->records->spans.add(RecordedSpan{.name = kj::str(), .parent = parent, .tags = kj::str()});
  }

  kj::Rc<SpanObserver> newChild() override {
    return kj::rc<SpanRecorder>(records.addRef(), index);
  }
  void onOpen(kj::ConstString operationName, kj::Date) override {
    records->spans[index].name = kj::str(operationName);
  }
  void onClose(kj::Date, Span::TagMap&& tags, kj::Vector<Span::Log>&&) override {
    auto arrayToText = [](const auto& array) {
      auto elements = KJ_MAP(element, array) -> kj::String {
        KJ_IF_SOME(value, element) {
          return kj::str(value);
        }
        return kj::str("null");
      };
      return kj::str("[", kj::strArray(elements, ", "), "]");
    };
    auto entries = KJ_MAP(entry, tags) {
      KJ_SWITCH_ONEOF(entry.value) {
        KJ_CASE_ONEOF(str, kj::ConstString) {
          return kj::str(entry.key, "=str:", str);
        }
        KJ_CASE_ONEOF(b, bool) {
          return kj::str(entry.key, "=bool:", b);
        }
        KJ_CASE_ONEOF(d, double) {
          return kj::str(entry.key, "=float:", d);
        }
        KJ_CASE_ONEOF(i, int64_t) {
          return kj::str(entry.key, "=int:", i);
        }
        KJ_CASE_ONEOF(array, tracing::AttributeStringArray) {
          return kj::str(entry.key, "=str[]:", arrayToText(array));
        }
        KJ_CASE_ONEOF(array, tracing::AttributeBoolArray) {
          return kj::str(entry.key, "=bool[]:", arrayToText(array));
        }
        KJ_CASE_ONEOF(array, tracing::AttributeDoubleArray) {
          return kj::str(entry.key, "=float[]:", arrayToText(array));
        }
      }
      KJ_UNREACHABLE;
    };
    std::sort(entries.begin(), entries.end());
    records->spans[index].tags = kj::strArray(entries, " ");
    records->spans[index].ended = true;
    records->endOrder.add(index);
  }

 private:
  kj::Rc<RecordedSpans> records;
  size_t index;
};

class SpanRequestObserver final: public RequestObserver {
 public:
  explicit SpanRequestObserver(kj::Rc<RecordedSpans> records)
      : span(kj::rc<SpanRecorder>(kj::mv(records), kj::none), "request"_kjc) {}

  SpanParent getSpan() override {
    return SpanParent(span);
  }

 private:
  SpanBuilder span;
};

}  // namespace

kj::Maybe<RecordedSpan&> RecordedSpans::find(kj::StringPtr name) {
  for (auto& span: spans) {
    if (span.name == name) return span;
  }
  return kj::none;
}

kj::StringPtr RecordedSpans::parentName(const RecordedSpan& span) const {
  KJ_IF_SOME(parent, span.parent) {
    return spans[parent].name;
  }
  return "none"_kj;
}

kj::Function<kj::Own<RequestObserver>()> RecordedSpans::requestObserverFactory() {
  return [records = addRefToThis()]() mutable -> kj::Own<RequestObserver> {
    return kj::refcounted<SpanRequestObserver>(records.addRef());
  };
}

}  // namespace workerd
