// Copyright (c) 2023 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#pragma once

#include <workerd/api/memory-cache.h>
#include <workerd/io/io-context.h>
#include <workerd/io/tracer.h>
#include <workerd/io/worker.h>
#include <workerd/jsg/jsg.h>
#include <workerd/server/workerd.capnp.h>
#include <workerd/tests/termination-trigger.h>
#include <workerd/util/autogate.h>

#include <capnp/message.h>
#include <kj/function.h>
#include <kj/test.h>

#include <atomic>

namespace workerd {

// Shared, refcounted flag driving the test fixture's MockIsolateLimitEnforcer. Held by both the
// fixture and the enforcer so neither outlives the other's view of it (avoids handing the
// enforcer a bare reference).
struct HeapLimitFlag: public kj::AtomicRefcounted {
  std::atomic<bool> excessivelyExceeded{false};
};

// TestFixture is responsible for creating workerd environment during tests.
// All the infrastructure is started in the constructor. It is accessed through run() method.
struct TestFixture {
  using ActorCallReplayMemoryReserver = kj::Function<kj::Maybe<kj::Own<void>>(size_t bytes)>;
  using KvRequestCheck = kj::Function<void(LimitEnforcer::KvOpType op)>;

  struct SetupParams {
    // waitScope of outer IO loop. New IO will be set up if missing.
    kj::Maybe<kj::WaitScope&> waitScope;
    kj::Maybe<CompatibilityFlags::Reader> featureFlags;
    // If set, the named autogates (bare names, without the "workerd-autogate-" prefix)
    // are enabled for the test. Otherwise autogates are initialized empty.
    kj::Maybe<kj::Array<kj::StringPtr>> autogates;
    // Autogates enabled for the test, like those named in `autogates`.
    kj::Array<util::AutogateKey> autogateKeys;
    // If true, only the autogates above are enabled, even under WORKERD_ALL_AUTOGATES (as in the
    // @all-autogates test variant), e.g. to test the behavior with a gate disabled.
    bool ignoreAllAutogatesEnv = false;
    // Autogates that stay disabled under WORKERD_ALL_AUTOGATES, unless enabled above, while every
    // other autogate is enabled: for a test of the behavior the gate replaces.
    kj::Array<util::AutogateKey> excludedFromAllAutogates;
    kj::Maybe<kj::StringPtr> mainModuleSource;
    // If set, make a stub of an Actor with the given id.
    kj::Maybe<Worker::Actor::Id> actorId;
    // If set, the actor is an instance of this exported Durable Object class (e.g. "default"),
    // constructed on the first incoming request. Otherwise the actor has no class.
    kj::Maybe<kj::StringPtr> actorClassName;
    // If true, use real timers instead of mock timers that never advance.
    // Requires waitScope to be kj::none (so that the fixture creates its own AsyncIoContext).
    bool useRealTimers = false;
    // What the LimitEnforcer of every IoContext reports from getBufferingLimit().
    size_t bufferingLimit = kj::maxValue;
    // If true, the actor's storage cache flushes writes to its stage, which is read-only, so a
    // write fails at flush time. Otherwise writes stay in the cache, as in a preview session.
    bool flushActorStorage = false;
    // If true, with flushActorStorage, the stage never answers a put, so its flush stays in flight.
    bool blockActorStoragePuts = false;
    // If set, used instead of the default DummyIoChannelFactory when creating incoming requests.
    // The factory receives the TimerChannel reference.
    kj::Maybe<kj::Function<kj::Rc<IoChannelFactory>(TimerChannel&)>> ioChannelFactory;
    // If set, used as the actor's Loopback (only meaningful when actorId is set). Defaults to a
    // MockActorLoopback that throws on getWorker(). Tests that need to intercept hibernation
    // event dispatch can supply a custom Loopback here, then later retrieve it (or a fresh ref
    // to it) via actor.getLoopback(). This way the actor and the HibernationManager share a
    // single Loopback, mirroring production.
    kj::Maybe<kj::Own<Worker::Actor::Loopback>> actorLoopback;
    // If set, supplied to the actor's constructor, as whatever holds a manager across generations
    // does in production. What an actor does with a manager it is handed differs from what
    // setHibernationManager() does with one it adopts.
    kj::Maybe<kj::Rc<Worker::Actor::HibernationManager>> hibernationManager;
    // If set, supplied to the actor's constructor as its holder token. Actors of one holder share a
    // token; sibling facets do not.
    kj::Maybe<uint64_t> holderToken;
    // If set, called to create the RequestObserver for each IncomingRequest instead of the default
    // no-op base RequestObserver. Lets tests observe metrics hooks (e.g. recording the values
    // passed to setNextSubrequestRetryEligibility()).
    kj::Maybe<kj::Function<kj::Own<RequestObserver>()>> requestObserverFactory;
    // If set, creates the wait-until task tracker for each actor created by this fixture.
    kj::Maybe<kj::Function<kj::Own<Worker::Actor::WaitUntilTaskTracker>()>>
        waitUntilTaskTrackerFactory;
    // If set, incremented whenever the fixture's limit enforcer checks a new subrequest.
    kj::Maybe<uint&> checkedSubrequestCount;
    // If set, incremented whenever the fixture's limit enforcer tops up an actor.
    kj::Maybe<uint&> topUpCount;
    // If set, the fixture's limit enforcer delegates tryReserveActorCallReplayMemory() to this.
    // Otherwise it refuses every reservation.
    kj::Maybe<ActorCallReplayMemoryReserver> actorCallReplayMemoryReserver;
    // If set, called whenever the fixture's limit enforcer checks a new KV operation, which it
    // fails by throwing.
    kj::Maybe<KvRequestCheck> kvRequestCheck;
    // If set, used as the jsg::IsolateObserver for the worker's isolate instead of a no-op one.
    // Lets tests observe compilation hooks (e.g. onCompileCacheFound / onCompileCacheRejected).
    kj::Maybe<kj::Own<JsgIsolateObserver>> jsgIsolateObserver;
    // If set, used as the worker isolate's IsolateObserver instead of a no-op one. Lets tests
    // observe isolate-level hooks, e.g. enable async tracing and register its sinks.
    kj::Maybe<kj::Own<IsolateObserver>> isolateObserver;
    // If set, passed to the Script. The feature flags must enable the new module registry,
    // and the registry must contain the fixture's main module, named "main".
    kj::Maybe<kj::Arc<jsg::modules::ModuleRegistry>> newModuleRegistry;
    // If set, returned by the Api's getEmbedderBootstrap(), so that the per-isolate bootstrap runs
    // these scripts after workerd's. Must outlive the fixture.
    kj::Maybe<const EmbedderBootstrap&> embedderBootstrap;
    // If set, and useRealTimers is not, the time the request clock always reads, so a test can
    // tell it from the system clock. Otherwise the mock timer reads the system clock.
    kj::Maybe<kj::Date> fixedNow;
  };

  // A default argument here would need SetupParams' member initializers before TestFixture is
  // complete, so the parameterless constructor delegates instead.
  TestFixture(): TestFixture(SetupParams()) {}
  TestFixture(SetupParams&& params);

  struct V8Environment {
    v8::Isolate* isolate;
  };

  struct Environment: public V8Environment {
    IoContext& context;
    Worker::Lock& lock;
    jsg::Lock& js;
    CompatibilityFlags::Reader features;
  };

  template <typename T>
  struct RunReturnType {
    using Type = T;
  };
  template <typename T>
  struct RunReturnType<kj::Promise<T>> {
    using Type = T;
  };

  // Setup the incoming request and run given callback in worker's IO context.
  // callback should accept const Environment& parameter and return Promise<T>|void.
  // For void callbacks run waits for their completion, for promises waits for their resolution
  // and returns the result.
  template <typename Callback>
  auto runInIoContext(Callback&& callback)
      -> RunReturnType<decltype(callback(kj::instance<const Environment&>()))>::Type {
    auto request = newIncomingRequest();
    kj::WaitScope* waitScope;
    KJ_IF_SOME(ws, this->waitScope) {
      waitScope = &ws;
    } else {
      waitScope = &KJ_REQUIRE_NONNULL(io).waitScope;
    }

    return request->getContext()
        .run([&](Worker::Lock& lock, IoContext& context) {
      // auto features = workerBundle.getFeatureFlags();
      auto& js = jsg::Lock::from(lock.getIsolate());
      Environment env = {{.isolate = lock.getIsolate()}, context, lock, js};
      KJ_ASSERT(env.isolate == v8::Isolate::TryGetCurrent());
      return callback(env);
    }).wait(*waitScope);
  }

  // Special void version of runInIoContext that ignores exceptions with given descriptions.
  void runInIoContext(kj::Function<kj::Promise<void>(const Environment&)>&& callback,
      kj::ArrayPtr<const kj::StringPtr> errorsToIgnore);

  struct Response {
    uint statusCode;
    kj::String body;
  };

  // Performs HTTP request on the default module handler, and waits for full response.
  Response runRequest(kj::HttpMethod method, kj::StringPtr url, kj::StringPtr body);

  // Constructs the same WorkerEntrypoint wrapper used in production. Its request reports to
  // `workerTracer`, if given.
  kj::Own<WorkerInterface> makeWorkerEntrypoint(
      kj::Maybe<kj::Rc<BaseTracer>> workerTracer = kj::none);

  // Whether the calling thread is inside the startup CPU limit scope (enterStartupJs() or
  // enterStartupPython()) of a fixture's isolate.
  static bool isInStartupLimitScope();

  // Create a new IoContext, owned by the caller. Use this when you need an IoContext that
  // outlives a single IncomingRequest, e.g. to model an actor receiving multiple requests.
  kj::Own<IoContext> newIoContext();

  // Like newIoContext(), but the IoContext is never bound to the fixture's actor, e.g. to model a
  // stateless request in the same isolate as an actor.
  kj::Own<IoContext> newStatelessIoContext();

  // Create a new IncomingRequest bound to a fresh IoContext. The returned IncomingRequest is the
  // sole owner of that IoContext (via kj refcounting): destroying the IR destroys the IoContext.
  // If you need the IoContext to outlive the IR (e.g. to model multiple sequential or overlapping
  // IRs against one actor), call newIoContext() first and use the two-arg overload below. Use
  // enterContext() to run code within this context.
  kj::Own<IoContext::IncomingRequest> newIncomingRequest();

  // Create a new IncomingRequest bound to an existing IoContext. Use this to model multiple
  // IncomingRequests against the same actor (and hence the same IoContext). The IoContext must
  // outlive the returned IncomingRequest.
  kj::Own<IoContext::IncomingRequest> newIncomingRequest(IoContext& context);

  // Like newIncomingRequest(IoContext&), but leaves delivery to the caller. This models code paths
  // that report trace onset immediately before delivered().
  kj::Own<IoContext::IncomingRequest> newUndeliveredIncomingRequest(
      IoContext& context, kj::Maybe<kj::Rc<BaseTracer>> workerTracer = kj::none);

  // Enter an IoContext. Callback receives Environment& and must return void (NOT a
  // Promise — the Worker::Lock is only valid for the synchronous duration of the
  // callback). The context is NOT destroyed afterwards — the caller still owns the
  // IncomingRequest.
  template <typename Callback>
  void enterContext(IoContext::IncomingRequest& request, Callback&& callback) {
    request.getContext()
        .run([&](Worker::Lock& lock, IoContext& context) {
      auto& js = jsg::Lock::from(lock.getIsolate());
      Environment env = {{.isolate = lock.getIsolate()}, context, lock, js};
      callback(env);
    }).wait(getWaitScope());
  }

  // Acquire a Worker::Lock without an IoContext. Useful for operations that need
  // the V8 isolate lock but not a request context (e.g., hibernateWebSockets).
  template <typename Callback>
  void enterWorkerLock(Callback&& callback) {
    auto asyncLock = worker->takeAsyncLockWithoutRequest(nullptr).wait(getWaitScope());
    worker->runInLockScope(asyncLock, [&](Worker::Lock& lock) { callback(lock); });
  }

  // Takes this fixture's isolate lock without an IoContext, and returns it held. A thread takes
  // one isolate lock at a time, so holding it holds up runs in another fixture's isolate on the
  // same thread (and event loop), e.g. to test what happens while they wait for the lock.
  Worker::AsyncLock takeAsyncLock() {
    return worker->takeAsyncLockWithoutRequest(nullptr).wait(getWaitScope());
  }

  // Acquire a Worker::Lock synchronously without an IoContext.
  template <typename Callback>
  void enterWorkerLockSynchronously(Callback&& callback) {
    worker->runInLockScope(
        Worker::Lock::TakeSynchronously(kj::none), [&](Worker::Lock& lock) { callback(lock); });
  }

  kj::WaitScope& getWaitScope() {
    KJ_IF_SOME(ws, waitScope) {
      return ws;
    } else {
      return KJ_REQUIRE_NONNULL(io).waitScope;
    }
  }

  // Drive the event loop for a duration. Useful when test progress depends on a real timer
  // firing. For tests that just need pending work to run, prefer pollEventLoop() — it's
  // deterministic and faster.
  //
  // Requires SetupParams::useRealTimers = true; will fail at runtime otherwise because the
  // provider's timer is only set up when real timers are enabled.
  void pumpEventLoop(kj::Duration duration) {
    KJ_REQUIRE_NONNULL(io).provider->getTimer().afterDelay(duration).wait(getWaitScope());
  }

  // Run any work pending on the event loop until idle (no blocking). Returns the number of
  // events processed. Use this to deterministically drive background tasks (e.g. HM's
  // readLoop) to a stable point.
  uint pollEventLoop() {
    return getWaitScope().poll();
  }

  // Drain an IncomingRequest (waiting on its waitUntil tasks) and then destroy it. Tests should
  // use this rather than letting the IncomingRequest's Own go out of scope, otherwise the
  // IncomingRequest destructor logs a warning about un-drained waitUntil tasks. Production code
  // paths always drain.
  //
  // For actor IncomingRequests, drain() returns when all waitUntil tasks are empty, the actor is
  // shut down, or a new IncomingRequest takes over. In tests the second is unlikely so we mostly
  // rely on the first.
  void drainAndDestroy(kj::Own<IoContext::IncomingRequest> request) {
    request->drain(waitUntilTasks, kj::mv(request));
    waitUntilTasks.onEmpty().wait(getWaitScope());
  }

  // Accessors for tests that want to construct objects (e.g. HibernationManagerImpl) outside
  // any IoContext, to keep their construction paths free of ambient state. Production usually
  // constructs such objects lazily inside an IoContext just because the trigger (a JS handler)
  // happens to run there, but the constructors themselves don't need one.
  Worker::Actor& getActor() {
    return *KJ_ASSERT_NONNULL(actor);
  }

  // Simulate the isolate being condemned for excessively exceeding its heap limit, so that
  // IsolateLimitEnforcer::hasExcessivelyExceededHeapLimit() returns `value`.
  void setHeapLimitExcessivelyExceeded(bool value) {
    heapLimitFlag->excessivelyExceeded.store(value, std::memory_order_relaxed);
  }
  // Simulate a limit such as CPU time being exceeded: from now on, the limit enforcer of every
  // IoContext reports `outcome` and fails requireLimitsNotExceeded(). Terminating execution, as
  // the real enforcer does, is up to the test.
  void setLimitsExceeded(EventOutcome outcome) {
    limitsExceeded = outcome;
  }
  // Like setLimitsExceeded(), but the limit enforcer records `outcome` only when the next scope of
  // its enterJs() ends, as an enforcer that measures CPU time over that scope does.
  void setLimitsExceededOnLeavingJs(EventOutcome outcome) {
    limitsExceededOnLeavingJs = outcome;
  }
  TimerChannel& getTimerChannel() {
    return *timerChannel;
  }

  // Destroy the current Worker::Actor and construct a fresh one with the same id and Loopback.
  // Useful for simulating actor eviction: after this call, getActor() returns a different Actor
  // with a fresh InputGate / OutputGate, so a new IoContext can be constructed against it. The
  // previous IoContext (and any IncomingRequests still tied to it) MUST be torn down via
  // drainAndDestroy before calling this; otherwise the old IoContext's non-owning Actor reference
  // becomes dangling.
  //
  // Production has the actor's owning namespace pull the HibernationManager off the dying actor
  // and pass it to the new actor's constructor (see Server's actor namespace handling). Tests
  // here typically hold the HM directly and don't need to plumb it through the actor — the HM
  // outlives the actor by virtue of the test holding it.
  void resetActor();

  // Same, but the replacement actor answers to `id`, so a test can stand up a different Durable
  // Object rather than a new generation of the same one.
  void resetActor(Worker::Actor::Id id);

  // Acquires the worker isolate lock and runs full V8 GC under DISALLOW_KJ_IO_DESTRUCTORS_SCOPE
  // to verify no raw KJ I/O objects remain stranded on the V8 heap.
  void expectNoKjIoOnV8Heap() {
    enterWorkerLockSynchronously(
        [](Worker::Lock& lock) { workerd::expectNoKjIoOnV8Heap(lock.getIsolate()); });
  }

  // Same as above, also resetting `termination`'s V8 handles under the isolate lock before GC.
  void expectNoKjIoOnV8Heap(TerminationTrigger& termination) {
    enterWorkerLockSynchronously([&](Worker::Lock& lock) {
      termination.reset();
      workerd::expectNoKjIoOnV8Heap(lock.getIsolate());
    });
  }

 private:
  kj::Maybe<kj::WaitScope&> waitScope;
  capnp::MallocMessageBuilder configArena;
  workerd::server::config::Worker::Reader config;
  kj::Maybe<kj::AsyncIoContext> io;
  capnp::MallocMessageBuilder workerBundleArena;
  kj::Own<kj::Timer> timer;
  kj::Own<TimerChannel> timerChannel;
  kj::Own<kj::EntropySource> entropySource;
  kj::Maybe<kj::Own<Worker::Actor>> actor;
  // Saved so resetActor() can construct a new actor with the same Loopback (mirroring production,
  // where the namespace's Loopback outlives any single actor instance). Held via addRef so we
  // can hand fresh refs to actors as we reconstruct them.
  kj::Maybe<kj::Own<Worker::Actor::Loopback>> savedActorLoopback;
  // Saved for the same reason as savedActorLoopback: resetActor() hands a fresh ref to each actor
  // it constructs.
  kj::Maybe<kj::Rc<Worker::Actor::HibernationManager>> savedHibernationManager;
  kj::Maybe<uint64_t> savedHolderToken;
  kj::Maybe<kj::String> savedActorClassName;
  bool blockActorStoragePuts = false;
  capnp::ByteStreamFactory byteStreamFactory;
  kj::HttpHeaderTable::Builder headerTableBuilder;
  ThreadContext::HeaderIdBundle threadContextHeaderBundle;
  capnp::HttpOverCapnpFactory httpOverCapnpFactory;
  ThreadContext threadContext;
  kj::Own<Worker::ValidationErrorReporter> errorReporter;
  kj::Own<api::MemoryCacheProvider> memoryCacheProvider;
  v8::IsolateGroup isolateGroup;
  kj::Own<Worker::Api> api;
  // Drives the isolate's MockIsolateLimitEnforcer::hasExcessivelyExceededHeapLimit(). Shared
  // (refcounted) with the enforcer.
  kj::Own<HeapLimitFlag> heapLimitFlag;
  kj::Own<Worker::Isolate> workerIsolate;
  kj::Own<Worker::Script> workerScript;
  kj::Own<Worker> worker;
  kj::Own<kj::TaskSet::ErrorHandler> errorHandler;
  kj::TaskSet waitUntilTasks;
  kj::Own<kj::HttpHeaderTable> headerTable;
  kj::Maybe<kj::Function<kj::Rc<IoChannelFactory>(TimerChannel&)>> ioChannelFactory;
  kj::Maybe<kj::Function<kj::Own<RequestObserver>()>> requestObserverFactory;
  kj::Maybe<kj::Function<kj::Own<Worker::Actor::WaitUntilTaskTracker>()>>
      waitUntilTaskTrackerFactory;
  kj::Maybe<uint&> checkedSubrequestCount;
  kj::Maybe<uint&> topUpCount;
  kj::Maybe<ActorCallReplayMemoryReserver> actorCallReplayMemoryReserver;
  kj::Maybe<KvRequestCheck> kvRequestCheck;
  size_t bufferingLimit;
  kj::Maybe<EventOutcome> limitsExceeded;
  kj::Maybe<EventOutcome> limitsExceededOnLeavingJs;

  // Construct a fresh Worker::Actor with the given id, using the saved Loopback.
  kj::Own<Worker::Actor> makeActor(Worker::Actor::Id id);

  kj::Own<IoContext> newIoContextFor(kj::Maybe<Worker::Actor&> maybeActor);

 public:
  // Default IoChannelFactory used by tests. Exposed so tests can subclass it
  // and override individual methods (e.g. startSubrequest for socket connect tests).
  struct DummyIoChannelFactory: public IoChannelFactory {
    virtual ~DummyIoChannelFactory() = default;
    DummyIoChannelFactory(TimerChannel& timer): timer(timer) {}

    void abortIsolate(kj::StringPtr reason) override {
      KJ_FAIL_ASSERT("no abortIsolate");
    }

    kj::Own<WorkerInterface> startSubrequest(uint channel, SubrequestMetadata metadata) override {
      KJ_FAIL_ASSERT("no subrequests");
    }
    kj::Rc<SubrequestChannel> getSubrequestChannelResolved(uint channel,
        kj::Maybe<Frankenvalue> props,
        kj::Maybe<VersionRequest> versionRequest,
        Persistent persistent) override {
      KJ_FAIL_ASSERT("no subrequests");
    }
    kj::Rc<ActorClassChannel> getActorClassResolved(
        uint channel, kj::Maybe<Frankenvalue> props, Persistent persistent) override {
      KJ_FAIL_ASSERT("no actor classes");
    }
    capnp::Capability::Client getCapability(uint channel) override {
      KJ_FAIL_ASSERT("no capabilities");
    }
    // Out-of-line because it references file-local MockCacheClient in test-fixture.c++.
    kj::Own<CacheClient> getCache() override;
    TimerChannel& getTimer() override {
      return timer;
    }
    kj::Promise<void> writeLogfwdr(
        uint channel, kj::FunctionParam<void(capnp::AnyPointer::Builder)> buildMessage) override {
      KJ_FAIL_ASSERT("no log channels");
    }
    kj::Rc<ActorChannel> getGlobalActor(uint channel,
        const ActorIdFactory::ActorId& id,
        kj::Maybe<kj::String> locationHint,
        ActorGetMode mode,
        bool enableReplicaRouting,
        ActorRoutingMode routingMode,
        SpanParent parentSpan,
        kj::Maybe<ActorVersion> version,
        Persistent persistent) override {
      KJ_FAIL_REQUIRE("no actor channels");
    }
    kj::Rc<ActorChannel> getColoLocalActor(
        uint channel, kj::StringPtr id, SpanParent parentSpan) override {
      KJ_FAIL_REQUIRE("no actor channels");
    }

    TimerChannel& timer;
  };
};

// A span that RecordedSpans recorded.
struct RecordedSpan {
  kj::String name;
  // The index of its parent in RecordedSpans::spans, or none for a request's span.
  kj::Maybe<size_t> parent;
  // Its tags as "key=type:value", in key order and separated by spaces, once it has ended.
  kj::String tags;
  bool ended = false;
};

// Records the spans of the requests a TestFixture runs, when its requestObserverFactory() is
// passed as TestFixture::SetupParams::requestObserverFactory. Each request's span is named
// "request".
class RecordedSpans final: public kj::Refcounted {
 public:
  // In the order they opened.
  kj::Vector<RecordedSpan> spans;

  // The indices in `spans` of those that ended, in the order they ended.
  kj::Vector<size_t> endOrder;

  // The first span named `name`.
  kj::Maybe<RecordedSpan&> find(kj::StringPtr name);

  // The name of the parent of `span`, or "none" for a request's span.
  kj::StringPtr parentName(const RecordedSpan& span) const;

  // Gives each request a span that records into this.
  kj::Function<kj::Own<RequestObserver>()> requestObserverFactory();
};

}  // namespace workerd
