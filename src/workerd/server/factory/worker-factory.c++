// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#include "worker-factory-impl.h"
#include "worker-factory-otlp.h"

#include <workerd/api/analytics-engine.capnp.h>
#include <workerd/api/trace.h>
#include <workerd/io/access-info.h>
#include <workerd/io/bundle-fs.h>
#include <workerd/io/compatibility-date.h>
#include <workerd/io/features.h>
#include <workerd/io/io-context.h>
#include <workerd/io/limit-enforcer.h>
#include <workerd/io/on-hibernate-event.h>
#include <workerd/io/otlp-span-submitter.h>
#include <workerd/io/trace-stream.h>
#include <workerd/io/tracer.h>
#include <workerd/io/tracked-wasm-instance.h>
#include <workerd/io/worker-entrypoint.h>
#include <workerd/io/worker-fs.h>
#include <workerd/jsg/snapshot.h>
#include <workerd/server/actor-id-impl.h>
#include <workerd/server/compiled-bindings.capnp.h>
#include <workerd/server/fallback-client/fallback-client.h>
#include <workerd/server/workerd-api.h>
#include <workerd/util/autogate.h>
#include <workerd/util/http-util.h>
#include <workerd/util/strings.h>
#include <workerd/util/use-perfetto-categories.h>

#include <capnp/compat/json.h>
#include <kj/encoding.h>

using namespace kj_rs;

namespace workerd::server {

// Builds the header table once the headers the config's HttpOptions name (injected,
// forwarded-proto and cf blob headers: external servers' first, then sockets') are in it. kj
// writes a table's headers ahead of the others, in the table's order and spelling, so these reach
// the wire as the config spells them. The names point into the config message.
static kj::Own<kj::HttpHeaderTable> buildHeaderTable(
    kj::HttpHeaderTable::Builder& builder, config::Config::Reader config) {
  auto add = [&](config::HttpOptions::Reader options) {
    for (auto header: options.getInjectRequestHeaders()) builder.add(header.getName());
    for (auto header: options.getInjectResponseHeaders()) builder.add(header.getName());
    if (options.hasForwardedProtoHeader()) builder.add(options.getForwardedProtoHeader());
    if (options.hasCfBlobHeader()) builder.add(options.getCfBlobHeader());
  };
  for (auto service: config.getServices()) {
    if (!service.isExternal()) continue;
    auto external = service.getExternal();
    if (external.isHttp()) add(external.getHttp());
    if (external.isHttps()) add(external.getHttps().getOptions());
  }
  for (auto socket: config.getSockets()) {
    if (socket.isHttp()) add(socket.getHttp());
    if (socket.isHttps()) add(socket.getHttps().getOptions());
  }
  return builder.build();
}

// =======================================================================================
// EncodedConfig

EncodedConfig::EncodedConfig(::rust::Vec<uint64_t> words): words(kj::mv(words)) {}
EncodedConfig::~EncodedConfig() noexcept = default;

kj::ArrayPtr<const capnp::word> EncodedConfig::asWords() const {
  return workerd::server::asWords(words.as<Kj>());
}

::rust::Slice<const uint8_t> EncodedConfig::asBytes() const {
  return words.as<Kj>().asBytes().as<Rust>();
}

kj::Arc<EncodedConfig> encoded_config_new(::rust::Vec<uint64_t> config) {
  return kj::arc<EncodedConfig>(kj::mv(config));
}

// =======================================================================================
// WorkerFactory

WorkerFactory::Impl::Impl(WorkerFactory& factory,
    jsg::V8System& v8System,
    kj::Timer& timer,
    const kj::MonotonicClock& monotonicClock,
    kj::Network& network,
    kj::EntropySource& entropySource,
    kj::Filesystem& fs,
    kj::Own<Options> options,
    kj::Arc<const EncodedConfig> config)
    : v8System(v8System),
      timer(timer),
      monotonicClock(monotonicClock),
      network(network),
      entropySource(entropySource),
      fs(fs),
      options(kj::mv(options)),
      configMessage(kj::mv(config)),
      configReader(configMessage->asWords(), CONFIG_READER_OPTIONS),
      config(configReader.getRoot<config::Config>()),
      httpOverCapnpFactory(
          byteStreamFactory, headerTableBuilder, capnp::HttpOverCapnpFactory::LEVEL_2),
      threadContext(
          timer, entropySource, headerTableBuilder, httpOverCapnpFactory, byteStreamFactory),
      headerTable(buildHeaderTable(headerTableBuilder, this->config)),
      ownedMemoryCacheProvider(this->options->memoryCacheProvider == kj::none
              ? kj::Maybe(kj::heap<api::MemoryCacheProvider>())
              : kj::none),
      ownedBundledProcessState(this->options->bundledProcessState == kj::none
              ? kj::Maybe(kj::heap<BundledProcessState>())
              : kj::none),
      channelTokenHandler(factory,
          this->config.hasCluster() ? kj::Maybe<kj::StringPtr>(this->config.getCluster().getKey())
                                    : this->options->channelTokenKey),
      tasks(*this) {
  // The config's logging settings go on top of the caller's.
  auto& logging = this->options->loggingOptions;
  auto& root = this->config;
  if (root.hasLogging()) {
    auto conf = root.getLogging();
    logging.structuredLogging = StructuredLogging(conf.getStructuredLogging());
    if (conf.hasStdoutPrefix()) {
      logging.stdoutPrefix = kj::ConstString(kj::str(conf.getStdoutPrefix()));
    }
    if (conf.hasStderrPrefix()) {
      logging.stderrPrefix = kj::ConstString(kj::str(conf.getStderrPrefix()));
    }
  } else {
    logging.structuredLogging = StructuredLogging(root.getStructuredLogging());
  }
}

const ServerHandle& WorkerFactory::Impl::getServer() const {
  return *KJ_REQUIRE_NONNULL(server, "the server has not registered with the worker factory");
}

void WorkerFactory::Impl::taskFailed(kj::Exception&& exception) {
  KJ_LOG(ERROR, exception);
}

WorkerFactory::WorkerFactory(jsg::V8System& v8System,
    kj::Timer& timer,
    const kj::MonotonicClock& monotonicClock,
    kj::Network& network,
    kj::EntropySource& entropySource,
    kj::Filesystem& fs,
    kj::Own<Options> options,
    kj::Arc<const EncodedConfig> config)
    : impl(kj::heap<Impl>(*this,
          v8System,
          timer,
          monotonicClock,
          network,
          entropySource,
          fs,
          kj::mv(options),
          kj::mv(config))) {}

WorkerFactory::~WorkerFactory() noexcept(false) {
  // The compiler borrows the factory's immutable config, options and process resources.
  joinLazyCompiler(*this);
}

void factory_spawn(const WorkerFactory& factory, ::rust::Box<SpawnedTask> task) {
  auto& impl = factory.getImpl();
  ++impl.spawnCount;
  // The task starts on the next turn of the event loop, not inside the spawn: a stub's destructor
  // spawns the unlink of its worker precisely because that cannot run where the stub is dropped.
  impl.tasks.add(kj::evalLater(
      [task = kj::mv(task)]() mutable -> kj::Promise<void> { return task_run(kj::mv(task)); }));
}
void factory_clear_tasks(const WorkerFactory& factory) {
  factory.getImpl().tasks.clear();
}
kj::Promise<void> factory_settle_tasks(const WorkerFactory& factory) {
  auto& impl = factory.getImpl();
  // Dropping the server spawns tasks that do deferred work (the unlink of a dynamic worker whose
  // stub went with the server, `Factory::unlink_later`), which may spawn more; every turn's
  // spawns run before the tasks are dropped.
  uint64_t seen;
  do {
    seen = impl.spawnCount;
    co_await kj::evalLater([]() {});
  } while (impl.spawnCount != seen);
  impl.tasks.clear();
}
uint64_t factory_timer_now(const WorkerFactory& factory) {
  return (factory.getImpl().timer.now() - kj::origin<kj::TimePoint>()) / kj::NANOSECONDS;
}
kj::Promise<void> factory_sleep(const WorkerFactory& factory, uint64_t nanos) {
  return factory.getImpl().timer.afterDelay(nanos * kj::NANOSECONDS);
}

WorkerFactory::Impl& WorkerFactory::getImpl() const {
  return *impl;
}

kj::Rc<IoChannelFactory::SubrequestChannel> WorkerFactory::resolveEntrypoint(
    kj::StringPtr serviceName,
    kj::Maybe<kj::StringPtr> entrypoint,
    Frankenvalue props,
    Persistent persistent) {
  return subrequest_channel_into_kj(impl->getServer().resolve_entrypoint(
      toRust(serviceName), toRust(entrypoint), toOwn(kj::mv(props)), persistent.toBool()));
}

kj::Rc<IoChannelFactory::ActorClassChannel> WorkerFactory::resolveActorClass(
    kj::StringPtr serviceName,
    kj::Maybe<kj::StringPtr> entrypoint,
    Frankenvalue props,
    Persistent persistent) {
  return actor_class_channel_into_kj(impl->getServer().resolve_actor_class(
      toRust(serviceName), toRust(entrypoint), toOwn(kj::mv(props)), persistent.toBool()));
}

kj::Rc<IoChannelFactory::ActorChannel> WorkerFactory::resolveActor(kj::StringPtr namespaceKey,
    kj::ArrayPtr<const byte> id,
    kj::Maybe<kj::StringPtr> name,
    Persistent persistent) {
  auto idObj = kj::heap<ActorIdHandle>(
      normalizeActorId(ActorIdFactoryImpl(namespaceKey).idFromRaw(id, name.clone())));
  return subrequest_channel_into_kj(
      impl->getServer().resolve_actor(toRust(namespaceKey), kj::mv(idObj), persistent.toBool()));
}

::rust::Slice<const uint8_t> factory_config(const WorkerFactory& factory) {
  return factory.getImpl().configMessage->asBytes();
}
const kj::HttpHeaderTable& factory_header_table(const WorkerFactory& factory) {
  return *factory.getImpl().headerTable;
}

namespace {
// The encoders take props by mutable reference for the sake of channels they refcount; the
// props are otherwise unchanged.
Frankenvalue& propsRef(kj::Maybe<const Frankenvalue&> props) {
  static Frankenvalue EMPTY_PROPS;
  KJ_IF_SOME(p, props) return const_cast<Frankenvalue&>(p);
  return EMPTY_PROPS;
}
}  // namespace

kj::Own<PendingToken> factory_encode_subrequest_token(const WorkerFactory& factory,
    ::rust::Str serviceName,
    kj::Maybe<::rust::Str> entrypoint,
    kj::Maybe<const Frankenvalue&> props,
    bool persistent,
    TokenUsage usage) {
  auto service = kj::str(serviceName);
  auto ep = toKj(entrypoint);
  return kj::heap<PendingToken>(factory.getImpl().channelTokenHandler.encodeSubrequestChannelToken(
      usage, service, ep, propsRef(props), Persistent(persistent)));
}

kj::Own<PendingToken> factory_encode_actor_class_token(const WorkerFactory& factory,
    ::rust::Str serviceName,
    ::rust::Str className,
    kj::Maybe<const Frankenvalue&> props,
    bool persistent,
    TokenUsage usage) {
  auto service = kj::str(serviceName);
  auto cls = kj::str(className);
  return kj::heap<PendingToken>(factory.getImpl().channelTokenHandler.encodeActorClassChannelToken(
      usage, service, cls.asPtr(), propsRef(props), Persistent(persistent)));
}

kj::Own<PendingToken> factory_encode_actor_token(const WorkerFactory& factory,
    ::rust::Str uniqueKey,
    const ActorIdHandle& id,
    bool persistent,
    TokenUsage usage) {
  auto& abstractId = *KJ_REQUIRE_NONNULL(
      id.tryGet<kj::Own<ActorIdFactory::ActorId>>(), "only durable actors have channel tokens");
  auto& idImpl =
      KJ_ASSERT_NONNULL(kj::tryDowncast<const ActorIdFactoryImpl::ActorIdImpl>(abstractId));
  return kj::heap<PendingToken>(factory.getImpl().channelTokenHandler.encodeActorChannelToken(
      usage, kj::str(uniqueKey), idImpl.getRaw(), idImpl.getName(), Persistent(persistent)));
}

void factory_set_server(const WorkerFactory& factory, ::rust::Box<ServerHandle> server) {
  factory.getImpl().server = kj::mv(server);
}

bool factory_experimental(const WorkerFactory& factory) {
  return factory.getImpl().options->experimental;
}

bool factory_tail_workers(const WorkerFactory& factory) {
  return factory.getImpl().options->tailWorkers;
}

::rust::String factory_bundled_process_id(const WorkerFactory& factory) {
  return toRustString(factory.getImpl().getBundledProcessState().getProcessId());
}

uint64_t factory_committed_blob_cache_bytes(const WorkerFactory& factory) {
  return factory.getImpl().getBundledProcessState().getCommittedBlobCacheBytes();
}

void factory_reconcile_blob_cache_bytes(
    const WorkerFactory& factory, uint64_t committedBeforeScan, uint64_t diskBytes) {
  factory.getImpl().getBundledProcessState().reconcileBlobCacheBytes(
      committedBeforeScan, diskBytes);
}

Worker::Actor::Id normalizeActorId(Worker::Actor::Id id) {
  KJ_IF_SOME(doId, id.tryGet<kj::Own<ActorIdFactory::ActorId>>()) {
    KJ_IF_SOME(name, doId->getName()) {
      if (name.size() > 1024) {
        KJ_ASSERT_NONNULL(kj::tryDowncast<ActorIdFactoryImpl::ActorIdImpl>(*doId)).clearName();
      }
    }
  }
  return kj::mv(id);
}

// =======================================================================================
// Single-tenant policy (the limits are in single-tenant-policy.h): observers, and tracing that
// feeds tail workers directly.

namespace {

// Enables async tracing for an isolate (--async-trace, --async-trace-stacks,
// --async-trace-promises) and writes each of its contexts to the --async-trace file, if there is
// one.
class AsyncTraceIsolateObserver final: public IsolateObserver {
 public:
  AsyncTraceIsolateObserver(
      kj::Maybe<const AsyncTraceWriter&> writer, uint32_t stackDepth, bool promises)
      : writer(writer),
        stackDepth(stackDepth),
        promises(promises) {}

  kj::Maybe<AsyncTraceConfig> getAsyncTraceConfig() const override {
    return AsyncTraceConfig{.stackDepth = stackDepth, .promises = promises};
  }

  void addAsyncTraceSinks(AsyncTraceSinks& sinks,
      kj::StringPtr worker,
      kj::Maybe<kj::StringPtr> actorId) const override {
    KJ_IF_SOME(w, writer) {
      sinks.addNdjson(w);
    }
  }

 private:
  kj::Maybe<const AsyncTraceWriter&> writer;
  uint32_t stackDepth;
  bool promises;
};

// The observer of each isolate: an AsyncTraceIsolateObserver if any async trace option is set,
// otherwise the default one, which changes nothing.
kj::Own<IsolateObserver> newIsolateObserver(const WorkerFactory::Options& options) {
  if (options.asyncTraceWriter != kj::none || options.asyncTraceStackDepth > 0 ||
      options.asyncTracePromises) {
    return kj::atomicRefcounted<AsyncTraceIsolateObserver>(
        options.asyncTraceWriter, options.asyncTraceStackDepth, options.asyncTracePromises);
  }
  return kj::atomicRefcounted<IsolateObserver>();
}

// Wraps an isolate's observer during lazy startup so shutdown can interrupt JS executing under an
// isolate lock outside `enterStartupJs()` (such as Proxy traps during export inspection).
// `Worker::Isolate::Impl::Lock` invokes `locked()` immediately after taking the V8 lock and
// `reportGc()` immediately before releasing it, so dropping the guard scope in `reportGc()`
// ensures any pending V8 termination is cancelled before the lock is released. Async trace hooks
// (`getAsyncTraceConfig` / `addAsyncTraceSinks`) are forwarded to `inner`; once startup ends
// (`!guard->holds()`), `tryCreateLockTiming()` returns `kj::none` with no per-lock allocation.
class GuardedIsolateObserver final: public IsolateObserver {
 public:
  GuardedIsolateObserver(kj::Arc<StartupGuard> guard, kj::Own<IsolateObserver> inner)
      : guard(kj::mv(guard)),
        inner(kj::mv(inner)) {}

  kj::Maybe<AsyncTraceConfig> getAsyncTraceConfig() const override {
    return inner->getAsyncTraceConfig();
  }
  void addAsyncTraceSinks(AsyncTraceSinks& sinks,
      kj::StringPtr worker,
      kj::Maybe<kj::StringPtr> actorId) const override {
    inner->addAsyncTraceSinks(sinks, worker, actorId);
  }

  // Called once the isolate is created, before anything locks it but its creation.
  void createdIsolate(v8::Isolate* isolate) {
    this->isolate = isolate;
  }

  kj::Maybe<kj::Own<LockTiming>> tryCreateLockTiming(
      kj::OneOf<SpanParent, kj::Maybe<RequestObserver&>>) const override {
    if (isolate == nullptr || !guard->holds()) return kj::none;
    return kj::heap<GuardedLock>(*guard, isolate);
  }

 private:
  class GuardedLock final: public LockTiming {
   public:
    GuardedLock(const StartupGuard& guard, v8::Isolate* isolate): guard(guard), isolate(isolate) {}

    void locked() override {
      lock = guard.locked(isolate);
    }
    void reportGc(kj::Duration, uint) override {
      lock = kj::none;
    }

   private:
    const StartupGuard& guard;
    v8::Isolate* isolate;
    kj::Maybe<kj::Own<void>> lock;
  };

  kj::Arc<StartupGuard> guard;
  kj::Own<IsolateObserver> inner;
  v8::Isolate* isolate = nullptr;
};

// Records a request's outcome on its tracer, wrapping the WorkerInterface to observe failures.
class RequestObserverWithTracer final: public RequestObserver, public WorkerInterface {
 public:
  explicit RequestObserverWithTracer(kj::Maybe<kj::Rc<WorkerTracer>> tracer)
      : tracer(kj::mv(tracer)) {}

  ~RequestObserverWithTracer() noexcept(false) {
    KJ_IF_SOME(t, tracer) {
      KJ_IF_SOME(ioContext, IoContext::tryCurrent()) {
        t->recordTimestamp(ioContext.now());
      }
      t->setOutcome(outcome, 0 * kj::MILLISECONDS, 0 * kj::MILLISECONDS);
    }
  }

  WorkerInterface& wrapWorkerInterface(WorkerInterface& worker) override {
    if (tracer != kj::none) {
      inner = worker;
      return *this;
    }
    return worker;
  }

  void reportFailure(
      const kj::Exception& exception, FailureSource source = FailureSource::OTHER) override {
    if (outcome == EventOutcome::OK) {
      outcome = RequestObserver::outcomeFromException(exception, source);
    }
  }

  void reportCanceled() override {
    if (outcome == EventOutcome::OK) {
      outcome = EventOutcome::CANCELED;
    }
  }

  kj::Promise<void> request(kj::HttpMethod method,
      kj::StringPtr url,
      const kj::HttpHeaders& headers,
      kj::AsyncInputStream& requestBody,
      kj::HttpService::Response& response) override {
    // A request whose caller drops it before it completes, as when the client disconnects, is
    // reported as canceled. Only requests are: workerd drops the promises of some other events
    // after their handlers finished, such as an alarm's, whose runner is destroyed once the
    // handler has finished, and a connection's, once its client has closed it.
    auto invocation = KJ_CO_MAGIC kj::CURRENT_INVOCATION;
    KJ_DEFER(if (invocation.isCanceling()) reportCanceled());
    co_return co_await observe(
        KJ_ASSERT_NONNULL(inner).request(method, url, headers, requestBody, response));
  }
  kj::Promise<void> connect(kj::StringPtr host,
      const kj::HttpHeaders& headers,
      kj::AsyncIoStream& connection,
      ConnectResponse& response,
      kj::HttpConnectSettings settings) override {
    co_return co_await observe(
        KJ_ASSERT_NONNULL(inner).connect(host, headers, connection, response, settings));
  }
  kj::Promise<void> prewarm(kj::StringPtr url) override {
    co_return co_await observe(KJ_ASSERT_NONNULL(inner).prewarm(url));
  }
  kj::Promise<ScheduledResult> runScheduled(kj::Date scheduledTime, kj::StringPtr cron) override {
    auto result = co_await observe(KJ_ASSERT_NONNULL(inner).runScheduled(scheduledTime, cron));
    if (outcome == EventOutcome::OK) outcome = result.outcome;
    co_return result;
  }
  kj::Promise<AlarmResult> runAlarm(kj::Date scheduledTime, uint32_t retryCount) override {
    auto result = co_await observe(KJ_ASSERT_NONNULL(inner).runAlarm(scheduledTime, retryCount));
    if (outcome == EventOutcome::OK) outcome = result.outcome;
    co_return result;
  }
  kj::Promise<bool> test() override {
    co_return co_await observe(KJ_ASSERT_NONNULL(inner).test());
  }
  kj::Promise<void> bench(
      bench::BenchParams::Reader params, bench::BenchReport::Group::Builder report) override {
    co_return co_await observe(KJ_ASSERT_NONNULL(inner).bench(params, report));
  }
  kj::Promise<CustomEvent::Result> customEvent(kj::Own<CustomEvent> event) override {
    auto result = co_await observe(KJ_ASSERT_NONNULL(inner).customEvent(kj::mv(event)));
    if (outcome == EventOutcome::OK) outcome = result.outcome;
    co_return result;
  }
  kj::Promise<kj::Maybe<kj::Date>> abandonAlarm(kj::Date scheduledTime) override {
    co_return co_await KJ_ASSERT_NONNULL(inner).abandonAlarm(scheduledTime);
  }

 private:
  kj::Maybe<kj::Rc<WorkerTracer>> tracer;
  kj::Maybe<WorkerInterface&> inner;
  EventOutcome outcome = EventOutcome::OK;

  // Reports the promise's failure, if any, before propagating it.
  template <typename T>
  kj::Promise<T> observe(kj::Promise<T> promise) {
    try {
      co_return co_await promise;
    } catch (...) {
      auto exception = kj::getCaughtExceptionAsKj();
      reportFailure(exception);
      kj::throwException(kj::mv(exception));
    }
  }
};

class SequentialSpanSubmitter final: public SpanSubmitter {
 public:
  SequentialSpanSubmitter(kj::Own<BaseTracer::WeakRef> weakTracer, kj::EntropySource& entropySource)
      : weakTracer(kj::mv(weakTracer)),
        entropySource(entropySource) {}
  KJ_DISALLOW_COPY_AND_MOVE(SequentialSpanSubmitter);

  void submitSpanClose(
      tracing::SpanId spanId, kj::Date startTime, kj::Date endTime, Span::TagMap&& tags) override {
    weakTracer->runIfAlive([&](BaseTracer& tracer) {
      tracing::SpanEndData spanEnd(spanId, endTime, kj::mv(tags));
      if (isPredictableModeForTest()) {
        startTime = spanEnd.endTime = kj::UNIX_EPOCH;
      }
      tracer.addSpanClose(kj::mv(spanEnd), startTime);
    });
  }

  void submitSpanUpdate(tracing::SpanId spanId, tracing::SpanUpdate&& update) override {
    weakTracer->runIfAlive(
        [&](BaseTracer& tracer) { tracer.addSpanUpdate(spanId, kj::mv(update)); });
  }

  void submitSpanLinks(tracing::SpanId spanId, tracing::SpanLinks links) override {
    weakTracer->runIfAlive([&](BaseTracer& tracer) { tracer.addSpanLinks(spanId, kj::mv(links)); });
  }

  void submitSpanException(tracing::SpanId spanId,
      kj::Date timestamp,
      kj::Maybe<tracing::Exception::Code> code,
      kj::String name,
      kj::String message,
      kj::Maybe<kj::String> stack) override {
    weakTracer->runIfAlive([&](BaseTracer& tracer) {
      if (isPredictableModeForTest()) {
        timestamp = kj::UNIX_EPOCH;
      }
      tracer.addSpanException(
          spanId, timestamp, kj::mv(code), kj::mv(name), kj::mv(message), kj::mv(stack));
    });
  }

  bool submitSpanOpen(tracing::SpanId spanId,
      tracing::SpanId parentSpanId,
      kj::ConstString operationName,
      kj::Date startTime) override {
    bool submitted = false;
    weakTracer->runIfAlive([&](BaseTracer& tracer) {
      if (isPredictableModeForTest()) {
        startTime = kj::UNIX_EPOCH;
      }
      tracer.addSpanOpen(spanId, parentSpanId, kj::mv(operationName), startTime);
      submitted = true;
    });
    return submitted;
  }

  tracing::SpanId makeSpanId() override {
    if (isPredictableModeForTest()) {
      return tracing::SpanId(nextSpanId++);
    }
    return tracing::SpanId::fromEntropy(entropySource);
  }

 private:
  uint64_t nextSpanId = 1;
  kj::Own<BaseTracer::WeakRef> weakTracer;
  kj::EntropySource& entropySource;
};

}  // namespace

// =======================================================================================
// The server's channels as KJ channels

SubrequestChannelHandle::SubrequestChannelHandle(::rust::Box<server::SubrequestChannel> channel)
    : channel(kj::mv(channel)) {
  // A C++ channel goes back to the runtime as itself (`subrequest_channel_into_kj()`),
  // never in a handle.
  KJ_DASSERT(this->channel->cxx_channel() == kj::none);
}

kj::Maybe<::rust::Box<server::SubrequestChannel>> SubrequestChannelHandle::tryUnwrap(
    IoChannelFactory::SubrequestChannel& channel) {
  KJ_IF_SOME(handle, kj::tryDowncast<SubrequestChannelHandle>(channel)) {
    return handle.channel->subrequest_channel_clone();
  }
  return kj::none;
}

kj::Own<WorkerInterface> SubrequestChannelHandle::startRequest(
    IoChannelFactory::SubrequestMetadata metadata) {
  return channel->start_request(kj::heap<RequestMetadata>(kj::mv(metadata)));
}
kj::Promise<void> SubrequestChannelHandle::evictForTest(IoChannelFactory::EvictWebSocketMode mode) {
  return channel->evict_for_test(mode == IoChannelFactory::EvictWebSocketMode::HIBERNATE);
}
void SubrequestChannelHandle::requireAllowsTransfer() {
  channel->require_allows_transfer();
}
kj::OneOf<kj::Array<byte>, kj::Promise<kj::Array<byte>>> SubrequestChannelHandle::getTokenMaybeSync(
    IoChannelFactory::ChannelTokenUsage usage) {
  return kj::mv(*channel->token(usage));
}

ActorClassChannelHandle::ActorClassChannelHandle(::rust::Box<server::ActorClassChannel> channel)
    : channel(kj::mv(channel)) {
  // A C++ channel goes back to the runtime as itself (`actor_class_channel_into_kj()`),
  // never in a handle.
  KJ_DASSERT(this->channel->cxx_channel() == kj::none);
}

kj::Maybe<::rust::Box<server::ActorClassChannel>> ActorClassChannelHandle::tryUnwrap(
    IoChannelFactory::ActorClassChannel& channel) {
  KJ_IF_SOME(handle, kj::tryDowncast<ActorClassChannelHandle>(channel)) {
    return handle.channel->actor_class_channel_clone();
  }
  return kj::none;
}

void ActorClassChannelHandle::requireAllowsTransfer() {
  channel->require_allows_transfer();
}
kj::OneOf<kj::Array<byte>, kj::Promise<kj::Array<byte>>> ActorClassChannelHandle::getTokenMaybeSync(
    IoChannelFactory::ChannelTokenUsage usage) {
  return kj::mv(*channel->token(usage));
}

kj::Rc<IoChannelFactory::SubrequestChannel> subrequest_channel_into_kj(
    ::rust::Box<SubrequestChannel> channel) {
  auto cxx = channel->cxx_channel();
  KJ_IF_SOME(c, cxx) return kj::mv(c);
  return kj::rc<SubrequestChannelHandle>(kj::mv(channel));
}
kj::Rc<IoChannelFactory::ActorClassChannel> actor_class_channel_into_kj(
    ::rust::Box<ActorClassChannel> channel) {
  auto cxx = channel->cxx_channel();
  KJ_IF_SOME(c, cxx) return kj::mv(c);
  return kj::rc<ActorClassChannelHandle>(kj::mv(channel));
}

// =======================================================================================
// Requests

namespace {

// A dynamic worker's stub as the runtime's `WorkerStubChannel`.
class WorkerStubChannelHandle final: public WorkerStubChannel {
 public:
  explicit WorkerStubChannelHandle(::rust::Box<WorkerStub> stub): stub(kj::mv(stub)) {}

  kj::Rc<IoChannelFactory::SubrequestChannel> getEntrypointResolved(
      kj::Maybe<kj::String> name, Frankenvalue props, kj::Maybe<ResourceLimits> limits) override {
    return subrequest_channel_into_kj(stub->entrypoint(toRust(name), toOwn(kj::mv(props))));
  }
  kj::Rc<IoChannelFactory::ActorClassChannel> getActorClassResolved(
      kj::Maybe<kj::String> name, Frankenvalue props, kj::Maybe<ResourceLimits> limits) override {
    return actor_class_channel_into_kj(stub->actor_class(toRust(name), toOwn(kj::mv(props))));
  }

 private:
  ::rust::Box<WorkerStub> stub;

  static kj::Maybe<::rust::Str> toRust(kj::Maybe<kj::String>& name) {
    return name.map([](kj::String& n) { return server::toRust(n); });
  }
};

class CacheHttpClientImpl final: public kj::HttpClient {
 public:
  CacheHttpClientImpl(IoChannelFactory::SubrequestChannel& parent,
      kj::HttpHeaderId cacheNamespaceHeader,
      kj::Maybe<kj::String> cacheName,
      CacheClient::SubrequestMetadata metadata)
      : client(asHttpClient(parent.startRequest({
          .cfBlobJson = kj::mv(metadata.cfBlobJson),
          .parentSpan = kj::mv(metadata.parentSpan),
          .userSpanParent = kj::mv(metadata.userSpanParent),
        }))),
        cacheName(kj::mv(cacheName)),
        cacheNamespaceHeader(cacheNamespaceHeader) {}

  Request request(kj::HttpMethod method,
      kj::StringPtr url,
      const kj::HttpHeaders& headers,
      kj::Maybe<uint64_t> expectedBodySize = kj::none) override {
    auto headersCopy = headers.cloneShallow();
    KJ_IF_SOME(name, cacheName) {
      headersCopy.setPtr(cacheNamespaceHeader, name);
    }
    return client->request(method, url, headersCopy, expectedBodySize);
  }

 private:
  kj::Own<kj::HttpClient> client;
  kj::Maybe<kj::String> cacheName;
  kj::HttpHeaderId cacheNamespaceHeader;
};

class CacheClientImpl final: public CacheClient {
 public:
  CacheClientImpl(kj::Rc<IoChannelFactory::SubrequestChannel> cacheService,
      kj::HttpHeaderId cacheNamespaceHeader)
      : cacheService(kj::mv(cacheService)),
        cacheNamespaceHeader(cacheNamespaceHeader) {}

  kj::Own<kj::HttpClient> getDefault(CacheClient::SubrequestMetadata metadata) override {
    return kj::heap<CacheHttpClientImpl>(
        *cacheService, cacheNamespaceHeader, kj::none, kj::mv(metadata));
  }
  kj::Own<kj::HttpClient> getNamespace(
      kj::StringPtr cacheName, CacheClient::SubrequestMetadata metadata) override {
    return kj::heap<CacheHttpClientImpl>(
        *cacheService, cacheNamespaceHeader, kj::encodeUriComponent(cacheName), kj::mv(metadata));
  }

 private:
  kj::Rc<IoChannelFactory::SubrequestChannel> cacheService;
  kj::HttpHeaderId cacheNamespaceHeader;
};

// Access info from the JSON blob of the worker's `accessBlobHeader`:
// `{"app_aud": "...", "jwt_claims": {...}}`.
class BlobAccessInfo final: public AccessInfo {
 public:
  BlobAccessInfo(kj::String audience,
      kj::Maybe<kj::String> jwtClaimsJson,
      kj::Maybe<kj::uint> identityServiceChannel)
      : audience(kj::mv(audience)),
        jwtClaimsJson(kj::mv(jwtClaimsJson)),
        identityServiceChannel(identityServiceChannel) {}

  kj::StringPtr getAudience() override {
    return audience;
  }
  kj::Maybe<kj::uint> getIdentityServiceChannel() override {
    return identityServiceChannel;
  }
  // The props of the identity binding: the audience and the claims.
  kj::String getPropsJson() {
    capnp::JsonCodec codec;
    auto escapedAud = codec.encode(capnp::Text::Reader(audience));
    KJ_IF_SOME(claims, jwtClaimsJson) {
      return kj::str("{\"aud\":", escapedAud, ",\"jwtClaims\":", claims, "}");
    }
    return kj::str("{\"aud\":", escapedAud, "}");
  }

 private:
  kj::String audience;
  kj::Maybe<kj::String> jwtClaimsJson;
  kj::Maybe<kj::uint> identityServiceChannel;
};

kj::Own<AccessInfo> parseAccessBlob(
    kj::StringPtr json, kj::Maybe<kj::uint> identityServiceChannel) {
  capnp::JsonCodec jsonCodec;
  capnp::MallocMessageBuilder arena;
  auto root = arena.initRoot<capnp::JsonValue>();
  jsonCodec.decodeRaw(json, root);
  KJ_REQUIRE(root.isObject(), "accessBlobHeader value must be a JSON object");

  kj::Maybe<kj::String> appAud;
  kj::Maybe<kj::String> jwtClaimsJson;
  for (auto field: root.getObject()) {
    auto name = field.getName();
    if (name == "app_aud") {
      KJ_REQUIRE(field.getValue().isString(), "access blob `app_aud` must be a string");
      appAud = kj::str(field.getValue().getString());
    } else if (name == "jwt_claims") {
      KJ_REQUIRE(field.getValue().isObject(), "access blob `jwt_claims` must be a JSON object");
      jwtClaimsJson = jsonCodec.encodeRaw(field.getValue());
    }
  }
  auto audience =
      KJ_REQUIRE_NONNULL(kj::mv(appAud), "accessBlobHeader JSON must contain an `app_aud` field");
  return kj::refcounted<BlobAccessInfo>(
      kj::mv(audience), kj::mv(jwtClaimsJson), identityServiceChannel);
}

// The `IoChannelFactory` of one request: the worker's Rust channel table, plus what stays in
// C++ (channel tokens, the debug port).
class RustIoChannelFactory final: public IoChannelFactory {
 public:
  // `accessInfo` is that of the request these channels belong to, which the access binding is
  // given as its identity.
  RustIoChannelFactory(kj::Own<CompiledWorker::Impl> worker,
      ::rust::Box<ChannelFactory> channels,
      kj::Maybe<kj::Own<AccessInfo>> accessInfo = kj::none)
      : worker(kj::mv(worker)),
        channels(kj::mv(channels)),
        accessInfo(kj::mv(accessInfo)) {}

  ~RustIoChannelFactory() noexcept(false) {
    // A request's drain task runs in the worker's own task set and may hold the worker's last
    // references (the server dropped the worker meanwhile; `channels` may hold the Rust side's,
    // and drops it before this member), so destroying the worker here would destroy the task set
    // from inside one of its tasks. The factory's tasks drop this reference on a later turn.
    worker->factory.getImpl().tasks.add(kj::evalLater([worker = kj::mv(worker)]() {}));
  }

  kj::Own<WorkerInterface> startSubrequest(uint channel, SubrequestMetadata metadata) override {
    // The access binding gets this factory's request's identity as props, as the production
    // embedder does through channel tokens. Not the IoContext's current request's: in an actor,
    // that may be another one.
    kj::Maybe<kj::Own<Frankenvalue>> props;
    KJ_IF_SOME(accessChannel, channels->access_binding_channel()) {
      if (channel == accessChannel) {
        KJ_IF_SOME(info, accessInfo) {
          props = toOwn(Frankenvalue::fromJson(kj::downcast<BlobAccessInfo>(*info).getPropsJson()));
        }
      }
    }
    auto target = channels->subrequest_channel(channel, kj::mv(props), false);
    auto cxx = target->cxx_channel();
    KJ_IF_SOME(c, cxx) return c->startRequest(kj::mv(metadata));
    return target->start_request(kj::heap<RequestMetadata>(kj::mv(metadata)));
  }

  capnp::Capability::Client getCapability(uint channel) override {
    KJ_FAIL_REQUIRE("no capability channels");
  }

  kj::Own<CacheClient> getCache() override {
    return kj::heap<CacheClientImpl>(subrequest_channel_into_kj(channels->cache_channel()),
        worker->factory.getImpl().threadContext.getHeaderIds().cfCacheNamespace);
  }

  TimerChannel& getTimer() override {
    return worker->timerChannel;
  }

  kj::Promise<void> writeLogfwdr(
      uint channel, kj::FunctionParam<void(capnp::AnyPointer::Builder)> buildMessage) override {
    auto& context = IoContext::current();
    auto headers = kj::HttpHeaders(context.getHeaderTable());
    auto client = context.getHttpClient(channel, true, kj::none, "writeLogfwdr"_kjc);
    auto urlStr = kj::str("https://fake-host");

    capnp::MallocMessageBuilder requestMessage;
    auto requestBuilder = requestMessage.initRoot<capnp::AnyPointer>();
    buildMessage(requestBuilder);
    capnp::JsonCodec json;
    auto requestJson = json.encode(requestBuilder.getAs<api::AnalyticsEngineEvent>());

    co_await context.waitForOutputLocks();

    auto innerReq = client->request(kj::HttpMethod::POST, urlStr, headers, requestJson.size());
    auto request = attachToRequest(kj::mv(innerReq), kj::Rc<kj::HttpClient>(kj::mv(client)));
    co_await request.body->write(requestJson.asBytes())
        .attach(kj::mv(requestJson), kj::mv(request.body));
    auto response = co_await request.response;
    KJ_REQUIRE(response.statusCode >= 200 && response.statusCode < 300,
        "writeLogfwdr request returned an error");
    co_await response.body->readAllBytes().attach(kj::mv(response.body));
  }

  kj::Rc<SubrequestChannel> getSubrequestChannelResolved(uint channel,
      kj::Maybe<Frankenvalue> props,
      kj::Maybe<VersionRequest> versionRequest,
      Persistent persistent) override {
    return subrequest_channel_into_kj(
        channels->subrequest_channel(channel, toOwn(kj::mv(props)), persistent.toBool()));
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
    JSG_REQUIRE(mode == ActorGetMode::GET_OR_CREATE, Error,
        "workerd only supports GET_OR_CREATE mode for getting actor stubs");
    JSG_REQUIRE(!enableReplicaRouting, Error, "workerd does not support replica routing.");
    switch (routingMode) {
      case ActorRoutingMode::PRIMARY_ONLY:
      case ActorRoutingMode::DEFAULT:
        // workerd has only primaries.
        break;
    }
    return subrequest_channel_into_kj(channels->global_actor(
        channel, kj::heap<ActorIdHandle>(normalizeActorId(id.clone())), persistent.toBool()));
  }

  kj::Rc<ActorChannel> getColoLocalActor(
      uint channel, kj::StringPtr id, SpanParent parentSpan) override {
    return subrequest_channel_into_kj(channels->colo_local_actor(channel, toRust(id)));
  }

  kj::Rc<ActorClassChannel> getActorClassResolved(
      uint channel, kj::Maybe<Frankenvalue> props, Persistent persistent) override {
    return actor_class_channel_into_kj(
        channels->actor_class(channel, toOwn(kj::mv(props)), persistent.toBool()));
  }

  kj::Rc<RpcChannel> getRpcChannel(uint channel) override {
    return channels->rpc_channel(channel);
  }

  void abortAllActors(kj::Maybe<kj::Exception&> reason) override {
    channels->abort_all_actors(reason);
  }
  void deleteAllActors(kj::Maybe<kj::Exception&> reason) override {
    channels->delete_all_actors(reason);
  }
  kj::Promise<void> evictAllActorsForTest(EvictWebSocketMode mode) override {
    return channels->evict_all_actors_for_test(mode == EvictWebSocketMode::HIBERNATE)
        .attach(kj::addRef(*this));
  }
  void abortIsolate(kj::StringPtr reason) noexcept override {
    channels->abort_isolate(toRustString(reason));
  }

  kj::Own<WorkerStubChannel> loadIsolate(uint loaderChannel,
      kj::Maybe<kj::String> name,
      kj::Function<kj::Promise<DynamicWorkerSource>()> fetchSource) override {
    auto nameStr = name.map([](kj::String& n) { return toRust(n); });
    return kj::refcounted<WorkerStubChannelHandle>(channels->load_isolate(
        loaderChannel, nameStr, kj::heap<DynamicSource>(kj::mv(fetchSource))));
  }

  kj::Network& getWorkerdDebugPortNetwork() override {
    requireDebugPort();
    return worker->factory.getImpl().network;
  }
  rpc::WorkerdDebugPort::Client getWorkerdDebugPort() override {
    requireDebugPort();
    auto& factory = worker->factory.getImpl();
    return kj::heap<WorkerdDebugPortImpl>(
        factory.getServer().server_clone(), factory.httpOverCapnpFactory);
  }

  kj::Rc<SubrequestChannel> subrequestChannelFromToken(
      ChannelTokenUsage usage, kj::ArrayPtr<const byte> token) override {
    return tokens().decodeSubrequestChannelToken(usage, token);
  }
  kj::Rc<ActorClassChannel> actorClassFromToken(
      ChannelTokenUsage usage, kj::ArrayPtr<const byte> token) override {
    return tokens().decodeActorClassChannelToken(usage, token);
  }
  kj::Rc<RpcChannel> rpcChannelFromToken(
      ChannelTokenUsage usage, kj::ArrayPtr<const byte> token) override {
    return tokens().decodeRpcChannelToken(usage, token);
  }
  kj::Rc<SubrequestChannel> makeRestoredSubrequestChannelResolved(
      kj::Rc<SelfTokenFactory> selfTokenFactory,
      Frankenvalue restoreParams,
      kj::Rc<SubrequestChannel> inner,
      Persistent persistent) override {
    return tokens().makeRestoredSubrequestChannel(
        kj::mv(selfTokenFactory), kj::mv(restoreParams), kj::mv(inner), persistent);
  }
  kj::Rc<RpcChannel> makeRestoredRpcChannelResolved(kj::Rc<SelfTokenFactory> selfTokenFactory,
      Frankenvalue restoreParams,
      Persistent persistent) override {
    return tokens().makeRestoredRpcChannel(
        kj::mv(selfTokenFactory), kj::mv(restoreParams), persistent);
  }

 private:
  kj::Own<CompiledWorker::Impl> worker;
  ::rust::Box<ChannelFactory> channels;
  kj::Maybe<kj::Own<AccessInfo>> accessInfo;

  ChannelTokenHandler& tokens() {
    return worker->factory.getImpl().channelTokenHandler;
  }
  void requireDebugPort() {
    KJ_REQUIRE(
        channels->has_debug_port(), "workerdDebugPort binding is not enabled for this worker");
  }
};

// The self-token of a static worker's entrypoint, for `ctx.restore()`.
class StaticServiceSelfTokenFactory final: public ChannelTokenHandler::ServerSelfTokenFactory {
 public:
  StaticServiceSelfTokenFactory(ChannelTokenHandler& tokens,
      kj::String serviceName,
      kj::Maybe<kj::String> entrypoint,
      Persistent persistent,
      Frankenvalue props)
      : tokens(tokens),
        serviceName(kj::mv(serviceName)),
        entrypoint(kj::mv(entrypoint)),
        persistent(persistent),
        props(kj::mv(props)) {}

  kj::OneOf<kj::Array<byte>, kj::Promise<kj::Array<byte>>> getSelfToken(
      IoChannelFactory::ChannelTokenUsage usage) override {
    return tokens.encodeSubrequestChannelToken(usage, serviceName, entrypoint, props, persistent);
  }

 private:
  ChannelTokenHandler& tokens;
  kj::String serviceName;
  kj::Maybe<kj::String> entrypoint;
  Persistent persistent;
  Frankenvalue props;
};

// Defers creating the entrypoint until the first event, so that an HTTP request's access blob
// header can be parsed into the access info the entrypoint is constructed with. Only `request()`
// carries headers; every other event constructs the entrypoint without access info.
class AccessHeaderExtractor final: public WorkerInterface {
 public:
  AccessHeaderExtractor(kj::String headerName,
      kj::Maybe<kj::uint> identityServiceChannel,
      kj::Function<kj::Own<WorkerInterface>(kj::Maybe<kj::Own<AccessInfo>>)> factory)
      : headerName(kj::mv(headerName)),
        identityServiceChannel(identityServiceChannel),
        factory(kj::mv(factory)) {}

  kj::Promise<void> request(kj::HttpMethod method,
      kj::StringPtr url,
      const kj::HttpHeaders& headers,
      kj::AsyncInputStream& requestBody,
      kj::HttpService::Response& response) override {
    kj::Maybe<kj::Own<AccessInfo>> accessInfo;
    headers.forEach([&](kj::StringPtr name, kj::StringPtr value) {
      if (strcaseeq(name, headerName)) accessInfo = parseAccessBlob(value, identityServiceChannel);
    });
    KJ_ASSERT(inner == kj::none, "request() called more than once");
    auto& worker = *inner.emplace(factory(kj::mv(accessInfo)));
    co_await worker.request(method, url, headers, requestBody, response);
  }
  kj::Promise<void> connect(kj::StringPtr host,
      const kj::HttpHeaders& headers,
      kj::AsyncIoStream& connection,
      ConnectResponse& response,
      kj::HttpConnectSettings settings) override {
    co_await getInner().connect(host, headers, connection, response, kj::mv(settings));
  }
  kj::Promise<void> prewarm(kj::StringPtr url) override {
    co_await getInner().prewarm(url);
  }
  kj::Promise<ScheduledResult> runScheduled(kj::Date scheduledTime, kj::StringPtr cron) override {
    co_return co_await getInner().runScheduled(scheduledTime, cron);
  }
  kj::Promise<AlarmResult> runAlarm(kj::Date scheduledTime, uint32_t retryCount) override {
    co_return co_await getInner().runAlarm(scheduledTime, retryCount);
  }
  kj::Promise<kj::Maybe<kj::Date>> abandonAlarm(kj::Date scheduledTime) override {
    co_return co_await getInner().abandonAlarm(scheduledTime);
  }
  kj::Promise<bool> test() override {
    co_return co_await getInner().test();
  }
  kj::Promise<void> bench(
      bench::BenchParams::Reader params, bench::BenchReport::Group::Builder report) override {
    co_await getInner().bench(params, report);
  }
  kj::Promise<CustomEvent::Result> customEvent(kj::Own<CustomEvent> event) override {
    co_return co_await getInner().customEvent(kj::mv(event));
  }

 private:
  kj::String headerName;
  kj::Maybe<kj::uint> identityServiceChannel;
  kj::Function<kj::Own<WorkerInterface>(kj::Maybe<kj::Own<AccessInfo>>)> factory;
  kj::Maybe<kj::Own<WorkerInterface>> inner;

  WorkerInterface& getInner() {
    KJ_IF_SOME(w, inner) return *w;
    return *inner.emplace(factory(kj::none));
  }
};

// The tracer of one event on `worker`, or none if the event has neither tails nor an OTLP
// exporter. A dynamic worker's tails are its source's; the server passes it none in `tails`.
kj::Maybe<kj::Rc<WorkerTracer>> makeWorkerTracer(CompiledWorker::Impl& worker,
    kj::Maybe<kj::StringPtr> entrypointName,
    kj::Maybe<Worker::Actor&> actor,
    ::rust::Box<WorkerInterfaceList> tails,
    kj::Maybe<kj::Rc<RustOtlpSpanExporter>> otlp) {
  kj::Vector<kj::Own<WorkerInterface>> bufferedTailWorkers;
  kj::Vector<kj::Own<WorkerInterface>> streamingTailWorkers;
  for (size_t i = 0; i < tails->len(); i++) {
    (tails->is_streaming(i) ? streamingTailWorkers : bufferedTailWorkers).add(tails->take(i));
  }
  KJ_IF_SOME(dynamic, worker.dynamicSource) {
    for (auto& tail: dynamic.tails) bufferedTailWorkers.add(tail->startRequest({}));
    for (auto& tail: dynamic.streamingTails) streamingTailWorkers.add(tail->startRequest({}));
  }
  if (bufferedTailWorkers.empty() && streamingTailWorkers.empty() && otlp == kj::none) {
    return kj::none;
  }

  auto executionModel =
      actor == kj::none ? ExecutionModel::STATELESS : ExecutionModel::DURABLE_OBJECT;
  kj::Maybe<kj::String> durableObjectId;
  KJ_IF_SOME(a, actor) {
    KJ_SWITCH_ONEOF(a.getId()) {
      KJ_CASE_ONEOF(id, kj::Own<ActorIdFactory::ActorId>) {
        durableObjectId = id->toString();
      }
      KJ_CASE_ONEOF(id, kj::String) {
        durableObjectId = kj::str(id);
      }
    }
  }
  auto tailStreamWriter = tracing::initializeTailStreamWriter(
      streamingTailWorkers.releaseAsArray(), worker.waitUntilTasks);
  auto trace = kj::refcounted<Trace>(kj::none, kj::none, kj::none, kj::none, kj::none, nullptr,
      entrypointName.clone(), executionModel,
      durableObjectId.map([](kj::String& id) { return kj::str(id); }));
  kj::Rc<WorkerTracer> tracer = kj::rc<WorkerTracer>(
      kj::none, kj::mv(trace), PipelineLogLevel::FULL, kj::none, kj::mv(tailStreamWriter));

  // The buffered tail workers get the trace once it completes. The observer and the IoContext
  // each hold the tracer, so it lives until every event is recorded.
  if (!bufferedTailWorkers.empty()) {
    worker.waitUntilTasks.add(tracer->onComplete().then(
        kj::coCapture([tailWorkers = bufferedTailWorkers.releaseAsArray()](
                          kj::Own<Trace> trace) mutable -> kj::Promise<void> {
      for (auto& tailWorker: tailWorkers) {
        auto event = kj::heap<api::TraceCustomEvent>(
            api::TraceCustomEvent::TYPE, kj::arr(kj::addRef(*trace)));
        co_await tailWorker->customEvent(kj::mv(event));
      }
    })));
  }
  auto& threadContext = worker.factory.getImpl().threadContext;
  tracer->setUserSpanSubmitter(kj::refcounted<SequentialSpanSubmitter>(
      tracer->getWeakRef(), threadContext.getEntropySource()));

  // The invocation's span, under which its user spans are exported, takes the invocation's ids.
  KJ_IF_SOME(exporter, otlp) {
    OtlpServiceInfo service{
      .serviceName = worker.isDynamic ? "workerd"_kj : worker.name.asPtr(),
      .entrypoint = entrypointName,
      .durableObjectId = durableObjectId,
      .instanceId = exporter->getInstanceId(),
    };
    tracer->setStartInvocationSpanFunc(
        [&entropySource = threadContext.getEntropySource(), exporter = kj::mv(exporter),
            serviceName = kj::str(service.serviceName), resource = makeOtlpResource(service),
            identityTags = makeOtlpIdentityTags(service)](
            tracing::InvocationSpanContext& invocation,
            const tracing::EventInfo&) mutable -> StartedInvocationSpan {
      bool exportsLogs = exporter->exportsLogs();
      double ratio = exporter->getSampleRatio();
      // Standalone export samples traces without an upstream decision, by trace ID. Set the
      // invocation's context so user spans and subrequests inherit the same flags.
      bool sampled =
          ratio >= 1 || invocation.getTraceId().getLow() < static_cast<uint64_t>(ratio * 0x1p64);
      invocation.setDefaultTraceFlags(tracing::TraceFlags(sampled ? 0x01 : 0x00));
      sampled =
          invocation.getTraceFlags().map([](auto f) { return f.isSampled(); }).orDefault(true);
      if (!sampled && !exportsLogs) return SpanBuilder(nullptr);
      auto parent = invocation.getParent().map(
          [](const tracing::InvocationSpanContext& p) { return p.getSpanId(); });
      auto context =
          tracing::SpanContext(invocation.getTraceId(), parent, invocation.getTraceFlags());
      OtlpSpanSubmitter::Options options{
        .serviceName = serviceName,
        .resource = resource,
        .defaultTags = identityTags,
        .exportLogs = ExportLogs(exportsLogs),
        .exportSpans = ExportSpans(sampled),
      };
      if (exportsLogs) {
        return startExportedInvocationSpan(
            entropySource, exporter.addRef(), context, options, invocation.getSpanId());
      }
      return startExportedUserSpan(entropySource, exporter.addRef(), context, options,
          "invocation"_kjc, invocation.getSpanId());
    });
  }
  return kj::mv(tracer);
}

kj::Own<SingleTenantLimitEnforcer> makeLimitEnforcer(CompiledWorker::Impl& worker) {
  return kj::heap<SingleTenantLimitEnforcer>(
      worker.getWorker().getIsolate(), worker.termination.clone());
}

kj::Own<WorkerInterface> createEntrypoint(CompiledWorker::Impl& worker,
    IoChannelFactory::SubrequestMetadata metadata,
    kj::Maybe<kj::StringPtr> entrypointName,
    Frankenvalue props,
    kj::Maybe<kj::Own<Worker::Actor>> actor,
    ::rust::Box<ChannelFactory> channels,
    ::rust::Box<WorkerInterfaceList> tails,
    kj::Maybe<kj::Rc<RustOtlpSpanExporter>> otlp,
    kj::Maybe<kj::Own<AccessInfo>> accessInfo) {
  auto& threadContext = worker.factory.getImpl().threadContext;

  // The test event is not traced. An actor can still be named "test".
  kj::Maybe<kj::Rc<WorkerTracer>> workerTracer;
  if (actor != kj::none || entrypointName.orDefault("") != "test"_kj) {
    workerTracer = makeWorkerTracer(worker, entrypointName, actor, kj::mv(tails), kj::mv(otlp));
  }

  kj::Own<RequestObserver> observer =
      kj::refcounted<RequestObserverWithTracer>(workerTracer.clone());

  kj::Maybe<tracing::InvocationSpanContext> triggerContext;
  KJ_IF_SOME(ctx, metadata.userSpanParent.toSpanContext()) {
    KJ_IF_SOME(spanId, ctx.getSpanId()) {
      triggerContext = tracing::InvocationSpanContext(
          ctx.getTraceId(), tracing::TraceId::nullId, spanId, ctx.getTraceFlags());
    }
  }

  auto ioChannelFactory = kj::rc<RustIoChannelFactory>(kj::addRef(worker), kj::mv(channels),
      accessInfo.map([](kj::Own<AccessInfo>& info) { return kj::addRef(*info); }));
  auto limitEnforcer = makeLimitEnforcer(worker);
  return newWorkerEntrypoint(threadContext, kj::atomicAddRef(worker.getWorker()),
      entrypointName.clone(), kj::mv(props), kj::mv(actor), kj::mv(limitEnforcer), {},
      kj::mv(ioChannelFactory), kj::mv(observer), worker.waitUntilTasks, true, kj::mv(workerTracer),
      kj::mv(metadata.cfBlobJson), kj::none, kj::mv(triggerContext), IsDynamicDispatch::NO,
      kj::mv(accessInfo), kj::mv(metadata.restoredSelfTokenFactory), metadata.fromPersistentStub,
      kj::mv(metadata.clientAddress));
}

}  // namespace

kj::Own<WorkerInterface> worker_start_request(const CompiledWorker& worker,
    kj::Maybe<::rust::Str> entrypoint,
    kj::Maybe<kj::Own<Frankenvalue>> props,
    kj::Maybe<const ActorHandle&> actor,
    ::rust::Box<ChannelFactory> channels,
    kj::Own<RequestMetadata> metadata,
    ::rust::Box<WorkerInterfaceList> tails,
    kj::Maybe<kj::Rc<RustOtlpSpanExporter>> otlp) {
  TRACE_EVENT("workerd", "worker_start_request()");
  auto& impl = worker.getImpl();
  auto entrypointName = toKj(entrypoint);
  Frankenvalue propsValue;
  KJ_IF_SOME(p, props) propsValue = kj::mv(*p);
  auto meta = kj::mv(*metadata);
  // A static worker's entrypoint mints its own self-token: a caller-supplied one could read and
  // manipulate the parameters of the entrypoint's own `[restore]()` method. An actor's requests
  // get theirs from the server instead (the token names the actor, not the class), and nothing
  // could reload a dynamic worker from a token.
  if (!impl.isDynamic && actor == kj::none) {
    meta.restoredSelfTokenFactory = kj::rc<StaticServiceSelfTokenFactory>(
        impl.factory.getImpl().channelTokenHandler, kj::str(impl.name), entrypointName.clone(),
        Persistent(impl.info.persistent_self_tokens), propsValue.clone());
  }
  auto actorRef = actor.map([](const ActorHandle& a) { return a.addRef(); });

  KJ_IF_SOME(headerName, impl.accessBlobHeader) {
    auto identityChannel = channels->access_binding_channel();
    return kj::heap<AccessHeaderExtractor>(kj::str(headerName), identityChannel,
        [&impl, meta = kj::mv(meta), entrypointName = kj::mv(entrypointName),
            props = kj::mv(propsValue), actor = kj::mv(actorRef), channels = kj::mv(channels),
            tails = kj::mv(tails),
            otlp = kj::mv(otlp)](kj::Maybe<kj::Own<AccessInfo>> accessInfo) mutable {
      return createEntrypoint(impl, kj::mv(meta), entrypointName, kj::mv(props), kj::mv(actor),
          kj::mv(channels), kj::mv(tails), kj::mv(otlp), kj::mv(accessInfo));
    }).attach(kj::addRef(impl));
  }
  return createEntrypoint(impl, kj::mv(meta), entrypointName, kj::mv(propsValue), kj::mv(actorRef),
      kj::mv(channels), kj::mv(tails), kj::mv(otlp), kj::none);
}

kj::Own<IoContext_IncomingRequest> worker_new_incoming_request(
    const CompiledWorker& worker, ::rust::Box<ChannelFactory> channels) {
  TRACE_EVENT("workerd", "worker_new_incoming_request()");
  auto& impl = worker.getImpl();
  auto ioChannelFactory = kj::rc<RustIoChannelFactory>(kj::addRef(impl), kj::mv(channels));
  auto context = kj::refcounted<IoContext>(impl.factory.getImpl().threadContext,
      kj::atomicAddRef(impl.getWorker()), kj::none, makeLimitEnforcer(impl));
  return kj::heap<IoContext_IncomingRequest>(kj::mv(context), kj::mv(ioChannelFactory),
      kj::refcounted<RequestObserver>(), kj::none, kj::none);
}

kj::Promise<void> worker_run_actor_on_hibernate(const CompiledWorker& worker,
    const ActorHandle& actor,
    ::rust::Str className,
    ::rust::Box<ChannelFactory> channels,
    ::rust::Box<WorkerInterfaceList> tails,
    kj::Own<RequestMetadata> metadata,
    kj::Maybe<kj::Rc<RustOtlpSpanExporter>> otlp) {
  auto& actorRef = actor.getActor();
  if (!actorRef.hasOnHibernateHandler()) {
    kj::throwFatalException(
        KJ_EXCEPTION(DISCONNECTED, "actor was shut down before its onHibernate handler could run"));
  }
  auto entrypointName = kj::str(className);
  {
    // kj::addRef() rather than ActorHandle::addRef(), whose request tracking would cancel the
    // retirement that runs the hook. Dropping it reports the event's outcome, which mustn't wait
    // for the flush.
    auto entrypoint = createEntrypoint(worker.getImpl(), kj::mv(*metadata), entrypointName.asPtr(),
        {}, kj::addRef(actorRef), kj::mv(channels), kj::mv(tails), kj::mv(otlp), kj::none);
    co_await entrypoint->customEvent(
        kj::heap<OnHibernateCustomEvent>(Worker::Actor::HibernationReason::INACTIVE));
  }
  co_await actorRef.flushAfterOnHibernate();
}

kj::Promise<::rust::Vec<uint64_t>> worker_bench(
    kj::Own<WorkerInterface> worker, ::rust::Slice<const uint64_t> params) {
  capnp::FlatArrayMessageReader paramsMessage(asWords(params.as<Kj>()));
  capnp::MallocMessageBuilder groupMessage;
  co_await worker->bench(paramsMessage.getRoot<bench::BenchParams>(),
      groupMessage.initRoot<bench::BenchReport::Group>());
  auto words = capnp::messageToFlatArray(groupMessage);
  co_return kj::arrayPtr(reinterpret_cast<const uint64_t*>(words.begin()), words.size())
      .as<RustCopy>();
}

// =======================================================================================
// Compiling a worker

namespace {

// Sets the globals of an encoded `Globals` message on `target`.
void compileGlobals(jsg::Lock& lock,
    const Worker::Api& api,
    kj::ArrayPtr<const uint64_t> words,
    v8::Local<v8::Object> target) {
  capnp::FlatArrayMessageReader reader(asWords(words), CONFIG_READER_OPTIONS);
  WorkerdApi::from(api).compileGlobals(lock, reader.getRoot<Globals>().getGlobals(), target);
}

}  // namespace

// =======================================================================================
// Value shims

kj::Own<WorkerInterface> worker_interface_attach(
    kj::Own<WorkerInterface> inner, ::rust::Box<KeepAlive> keep) {
  return inner.attach(kj::mv(keep));
}

kj::Own<RequestMetadata> new_request_metadata(
    kj::Maybe<::rust::Str> cfBlobJson, kj::Maybe<::rust::Str> clientAddress) {
  return kj::heap<RequestMetadata>(IoChannelFactory::SubrequestMetadata{
    .cfBlobJson = toKj(cfBlobJson), .clientAddress = toKj(clientAddress)});
}
kj::Maybe<::rust::String> request_metadata_cf_blob_json(const RequestMetadata& metadata) {
  return metadata.cfBlobJson.map([](const kj::String& s) { return toRustString(s); });
}

void request_metadata_set_from_persistent_stub(RequestMetadata& metadata, bool persistent) {
  if (persistent) metadata.fromPersistentStub = Persistent::YES;
}

kj::Maybe<::rust::String> request_metadata_forwarded_by(const RequestMetadata& metadata) {
  return metadata.forwardedBy.map([](const kj::String& s) { return toRustString(s); });
}

void request_metadata_set_forwarded_by(RequestMetadata& metadata, ::rust::Str node) {
  metadata.forwardedBy = kj::str(node);
}

bool request_metadata_from_handoff(const RequestMetadata& metadata) {
  return metadata.fromHandoff.toBool();
}

::rust::Vec<::rust::String> request_metadata_caused_by(const RequestMetadata& metadata) {
  ::rust::Vec<::rust::String> result;
  result.reserve(metadata.causedBy.size());
  for (auto& object: metadata.causedBy) result.push_back(toRustString(object));
  return result;
}

uint64_t request_metadata_actor_retry_within_ns(const RequestMetadata& metadata) {
  KJ_IF_SOME(by, metadata.actorRetryBy) {
    auto within = by - kj::systemPreciseMonotonicClock().now();
    if (within > 0 * kj::NANOSECONDS) return within / kj::NANOSECONDS;
  }
  return 0;
}

void request_metadata_set_cause(
    RequestMetadata& metadata, bool fromHandoff, ::rust::Vec<::rust::String> causedBy) {
  metadata.fromHandoff = FromHandoff(fromHandoff);
  metadata.causedBy = KJ_MAP(object, causedBy) { return kj::str(object); };
}

namespace {

// The self-token of a root actor, for `ctx.restore()`: only the namespace and id, so that
// holding it does not keep the actor from being evicted.
class ActorSelfTokenFactory final: public ChannelTokenHandler::ServerSelfTokenFactory {
 public:
  ActorSelfTokenFactory(ChannelTokenHandler& tokens,
      kj::String uniqueKey,
      kj::Own<ActorIdFactory::ActorId> id,
      Persistent persistent)
      : tokens(tokens),
        uniqueKey(kj::mv(uniqueKey)),
        id(kj::mv(id)),
        persistent(persistent) {}

  kj::OneOf<kj::Array<byte>, kj::Promise<kj::Array<byte>>> getSelfToken(
      IoChannelFactory::ChannelTokenUsage usage) override {
    auto& idImpl = KJ_ASSERT_NONNULL(kj::tryDowncast<ActorIdFactoryImpl::ActorIdImpl>(*id));
    return tokens.encodeActorChannelToken(
        usage, uniqueKey, idImpl.getRaw(), idImpl.getName(), persistent);
  }

 private:
  ChannelTokenHandler& tokens;
  kj::String uniqueKey;
  kj::Own<ActorIdFactory::ActorId> id;
  Persistent persistent;
};

}  // namespace

void request_metadata_set_actor_self_token(const WorkerFactory& factory,
    RequestMetadata& metadata,
    ::rust::Str uniqueKey,
    const ActorIdHandle& id,
    bool persistent) {
  // Ephemeral actors are not serializable, so they have no self-token.
  auto& doId = KJ_UNWRAP_OR(id.tryGet<kj::Own<ActorIdFactory::ActorId>>(), return);
  metadata.restoredSelfTokenFactory =
      kj::rc<ActorSelfTokenFactory>(factory.getImpl().channelTokenHandler, kj::str(uniqueKey),
          doId->clone(), Persistent(persistent));
}

void exception_throw(const kj::Exception& exception) {
  kj::throwException(exception.clone());
}

::rust::String exception_text(kj::Exception error) {
  return kj::str(error).as<RustCopyUncheckedUtf8>();
}

kj::Own<Frankenvalue> frankenvalue_from_json(::rust::Str json) {
  return kj::heap<Frankenvalue>(Frankenvalue::fromJson(kj::str(json)));
}
kj::Own<Frankenvalue> frankenvalue_clone(const Frankenvalue& value) {
  return kj::heap<Frankenvalue>(const_cast<Frankenvalue&>(value).clone());
}
bool frankenvalue_is_empty(const Frankenvalue& value) {
  return value.empty();
}
kj::Own<Frankenvalue> frankenvalue_new() {
  return kj::heap<Frankenvalue>();
}
void frankenvalue_set_service_stub(
    Frankenvalue& value, ::rust::Str name, ::rust::Box<SubrequestChannel> channel) {
  value.setProperty(kj::str(name),
      Frankenvalue::fromCapability(static_cast<uint16_t>(rpc::SerializationTag::SERVICE_STUB),
          subrequest_channel_into_kj(kj::mv(channel)).toOwn()));
}

kj::Own<ActorIdHandle> actor_id_clone(const ActorIdHandle& id) {
  return kj::heap<ActorIdHandle>(Worker::Actor::cloneId(const_cast<ActorIdHandle&>(id)));
}
::rust::String actor_id_key(const ActorIdHandle& id) {
  KJ_SWITCH_ONEOF(id) {
    KJ_CASE_ONEOF(obj, kj::Own<ActorIdFactory::ActorId>) {
      return toRustString(obj->toString());
    }
    KJ_CASE_ONEOF(str, kj::String) {
      return toRustString(str);
    }
  }
  KJ_UNREACHABLE;
}
bool actor_id_has_name(const ActorIdHandle& id) {
  KJ_IF_SOME(obj, id.tryGet<kj::Own<ActorIdFactory::ActorId>>()) {
    return obj->getName() != kj::none;
  }
  return false;
}
::rust::Slice<const uint8_t> actor_id_name(const ActorIdHandle& id) {
  KJ_IF_SOME(obj, id.tryGet<kj::Own<ActorIdFactory::ActorId>>()) {
    KJ_IF_SOME(name, obj->getName()) {
      return ::rust::Slice<const uint8_t>(name.asBytes().begin(), name.size());
    }
  }
  return {};
}
kj::Own<ActorIdHandle> actor_id_from_name(::rust::Str name) {
  return kj::heap<ActorIdHandle>(kj::str(name));
}
kj::Own<ActorIdHandle> actor_id_from_hex(::rust::Str hex) {
  auto decoded = kj::decodeHex(kj::str(hex));
  KJ_REQUIRE(decoded.size() == SHA256_DIGEST_LENGTH,
      "Invalid Durable Object ID: expected 64 hex characters (32 bytes)", decoded.size());
  return kj::heap<ActorIdHandle>(kj::Own<ActorIdFactory::ActorId>(
      kj::heap<ActorIdFactoryImpl::ActorIdImpl>(decoded.begin(), kj::none)));
}
kj::Own<ActorIdHandle> actor_id_for_alarm(
    ::rust::Str uniqueKey, ::rust::Str actor, kj::Maybe<::rust::Slice<const uint8_t>> name) {
  // The id carries the persisted name so that `ctx.id.name` is set when the alarm runs. Its
  // bytes are the ones `idFromName()` was given, UTF-8 or not.
  auto nameString = name.map([](::rust::Slice<const uint8_t> bytes) {
    return kj::heapString(reinterpret_cast<const char*>(bytes.data()), bytes.size());
  });
  return kj::heap<ActorIdHandle>(
      ActorIdFactoryImpl(kj::str(uniqueKey)).idFromStringNamed(kj::str(actor), kj::mv(nameString)));
}

kj::Own<ActorIdHandle> actor_id_from_durable_name(
    ::rust::Str uniqueKey, ::rust::Slice<const uint8_t> name) {
  auto nameString = kj::heapString(reinterpret_cast<const char*>(name.data()), name.size());
  return kj::heap<ActorIdHandle>(
      ActorIdFactoryImpl(kj::str(uniqueKey)).idFromName(kj::mv(nameString)));
}
kj::Own<ActorIdHandle> actor_id_from_durable_string(::rust::Str uniqueKey, ::rust::Str hex) {
  return kj::heap<ActorIdHandle>(ActorIdFactoryImpl(kj::str(uniqueKey)).idFromString(kj::str(hex)));
}

// =======================================================================================
// CompiledWorker

CompiledWorker::Impl::Impl(const WorkerFactory& factory, WorkerProgram&& program)
    : WorkerProgram(kj::mv(program)),
      factory(factory),
      timerChannel(factory.getImpl().timer, factory.getImpl().monotonicClock),
      waitUntilTasks(*this) {}

void CompiledWorker::Impl::taskFailed(kj::Exception&& exception) {
  KJ_LOG(ERROR, exception);
}

CompiledWorker::CompiledWorker(kj::Own<Impl> impl): impl(kj::mv(impl)) {}
CompiledWorker::~CompiledWorker() noexcept(false) = default;
CompiledWorker::Impl& CompiledWorker::getImpl() const {
  return *impl;
}

namespace {

// Collects what validation reveals about a worker: its entrypoints and classes, and its errors.
struct ErrorReporter final: public Worker::ValidationErrorReporter {
  kj::Vector<kj::String> errors;
  kj::Vector<kj::String> warnings;
  kj::Vector<EntrypointInfo> entrypoints;
  kj::Vector<::rust::String> actorClasses;
  kj::Vector<::rust::String> workflowClasses;

  void addError(kj::String error) override {
    errors.add(kj::mv(error));
  }
  void addWarning(kj::String warning) override {
    warnings.add(kj::mv(warning));
  }
  void addEntrypoint(kj::Maybe<kj::StringPtr> exportName, kj::Array<kj::String> methods) override {
    entrypoints.add(EntrypointInfo{
      .name = toRustString(exportName.orDefault(""_kj)),
      .is_default = exportName == kj::none,
      .handlers = toRust(methods),
    });
  }
  void addActorClass(kj::StringPtr exportName) override {
    actorClasses.add(toRustString(exportName));
  }
  void addWorkflowClass(kj::StringPtr exportName, kj::Array<kj::String> methods) override {
    // A workflow class is a stateless entrypoint at runtime.
    entrypoints.add(EntrypointInfo{
      .name = toRustString(exportName), .is_default = false, .handlers = toRust(methods)});
    workflowClasses.add(toRustString(exportName));
  }

  static ::rust::Vec<::rust::String> toRust(kj::ArrayPtr<kj::String> strings) {
    ::rust::Vec<::rust::String> result;
    result.reserve(strings.size());
    for (auto& s: strings) result.push_back(toRustString(s));
    return result;
  }
  static ::rust::Vec<::rust::String> toRust(kj::Vector<kj::String>& strings) {
    return toRust(strings.asPtr());
  }
  template <typename T>
  static ::rust::Vec<T> toRust(kj::Vector<T>& values) {
    ::rust::Vec<T> result;
    result.reserve(values.size());
    for (auto& v: values) result.push_back(kj::mv(v));
    return result;
  }
};

MainModuleIsPython isPythonMainModule(config::Worker::Reader conf) {
  if (!conf.isModules() || conf.getModules().size() == 0) return MainModuleIsPython::NO;
  return conf.getModules()[0].isPythonModule() ? MainModuleIsPython::YES : MainModuleIsPython::NO;
}

MainModuleIsPython isPythonMainModule(config::AssetsService::Reader) {
  return MainModuleIsPython::NO;
}

// Compiles the compatibility flags of a config worker, or of an assets service with no user
// worker, into `arena`, as the worker's errors.
template <typename Conf>
CompatibilityFlags::Reader compileFlags(const WorkerFactory::Options& options,
    Conf conf,
    capnp::MallocMessageBuilder& arena,
    ErrorReporter& errorReporter) {
  auto flags = arena.initRoot<CompatibilityFlags>();
  KJ_IF_SOME(overrideDate, options.testCompatibilityDateOverride) {
    if (conf.hasCompatibilityDate()) {
      errorReporter.addError(
          kj::str("Worker specifies compatibilityDate but --compat-date was provided. "
                  "When using --compat-date, workers must not specify compatibilityDate in the "
                  "config. Use compatibilityFlags to enable/disable specific flags if needed."));
    }
    // FUTURE_FOR_TEST admits any valid date, such as 2999-12-31.
    compileCompatibilityFlags(overrideDate, conf.getCompatibilityFlags(), flags, errorReporter,
        options.experimental, CompatibilityDateValidation::FUTURE_FOR_TEST, nullptr,
        isPythonMainModule(conf));
  } else if (conf.hasCompatibilityDate()) {
    compileCompatibilityFlags(conf.getCompatibilityDate(), conf.getCompatibilityFlags(), flags,
        errorReporter, options.experimental, CompatibilityDateValidation::CODE_VERSION, nullptr,
        isPythonMainModule(conf));
  } else KJ_IF_SOME(defaultDate, options.defaultCompatibilityDate) {
    compileCompatibilityFlags(defaultDate, conf.getCompatibilityFlags(), flags, errorReporter,
        options.experimental, CompatibilityDateValidation::CODE_VERSION, nullptr,
        isPythonMainModule(conf));
  } else {
    errorReporter.addError(kj::str("Worker must specify compatibilityDate."));
  }
  // Set after compiling, so that a `legacy_module_registry` flag is overridden, not contradicted.
  if (options.forceNewModuleRegistry) flags.setNewModuleRegistry(true);
  return flags.asReader();
}

// `channel` as the server stores it: the Rust object of a channel the server made, unwrapped, or
// else the C++ channel itself, which `subrequest_channel_into_kj()` hands back unchanged.
::rust::Box<SubrequestChannel> subrequestChannelFromKj(
    kj::Rc<IoChannelFactory::SubrequestChannel> channel) {
  KJ_IF_SOME(rust, SubrequestChannelHandle::tryUnwrap(*channel)) return kj::mv(rust);
  return subrequest_channel_from_cxx(kj::mv(channel));
}
::rust::Box<ActorClassChannel> actorClassChannelFromKj(
    kj::Rc<IoChannelFactory::ActorClassChannel> channel) {
  KJ_IF_SOME(rust, ActorClassChannelHandle::tryUnwrap(*channel)) return kj::mv(rust);
  return actor_class_channel_from_cxx(kj::mv(channel));
}

// Hands a dynamic worker's channels from its fetched source to the server's table for it: the
// global outbound, if the source gave one, then the capabilities in `env`, each rewritten into
// the channel number the server gave it.
void indexDynamicChannels(DynamicWorkerSource& source, ChannelTable& channels) {
  KJ_IF_SOME(globalOutbound, source.globalOutbound) {
    channels.set_global_outbound(subrequestChannelFromKj(kj::mv(globalOutbound)));
  }
  source.globalOutbound = kj::none;

  source.env.rewriteCaps([&](kj::Own<Frankenvalue::CapTableEntry> entry) {
    KJ_IF_SOME(channel, kj::tryDowncast<IoChannelFactory::SubrequestChannel>(*entry)) {
      uint number = channels.add_subrequest(subrequestChannelFromKj(channel.addRef()));
      return kj::heap<IoChannelCapTableEntry>(IoChannelCapTableEntry::SUBREQUEST, number);
    } else KJ_IF_SOME(channel, kj::tryDowncast<IoChannelFactory::ActorClassChannel>(*entry)) {
      uint number = channels.add_actor_class(actorClassChannelFromKj(channel.addRef()));
      return kj::heap<IoChannelCapTableEntry>(IoChannelCapTableEntry::ACTOR_CLASS, number);
    } else KJ_IF_SOME(channel, kj::tryDowncast<IoChannelFactory::RpcChannel>(*entry)) {
      uint number = channels.add_rpc(channel.addRef());
      return kj::heap<IoChannelCapTableEntry>(IoChannelCapTableEntry::RPC, number);
    } else {
      JSG_FAIL_REQUIRE(DOMDataCloneError,
          "Dynamic 'env' contains one or more objects that are not supported for use in "
          "'env', although they would be supported in 'props'.");
    }
  });
}

// Loads the Pyodide bundle a Python worker's flags select (server/pyodide.rs) and registers it in
// the factory's effective `PyodideBundleManager` (shared across threads when `share_process_state`
// is set).
kj::Promise<void> preloadPython(
    const WorkerFactory& constFactory, CompatibilityFlags::Reader flags) {
  auto& options = *constFactory.getImpl().options;
  if (!options.pythonPreload || !flags.getPythonWorkers()) co_return;
  KJ_IF_SOME(release, getPythonSnapshotRelease(flags)) {
    const auto& manager = options.pythonConfig.bundleManager();
    auto version = getPythonBundleName(release);
    if (manager.getPyodideBundle(version) != kj::none) co_return;
    co_await pyodide_bundle_load(constFactory,
        toRust(kj::Maybe<kj::StringPtr>(options.pyodideBundleDiskCacheDir)), toRust(version),
        toRust(release.getIntegrity()));
  }
}

bool hasWasmModules(const WorkerSource& source) {
  KJ_IF_SOME(modules, source.variant.tryGet<WorkerSource::ModulesSource>()) {
    for (auto& module: modules.modules) {
      if (module.content.is<WorkerSource::WasmModule>()) return true;
    }
  }
  return false;
}

// Whether a Worker's top level can be evaluated in a zygote isolate and baked into a startup
// snapshot. The streams implementation is not a condition: a C++ stream whose pull() or start()
// is still pending when top-level evaluation ends leaves a C++ promise continuation reachable
// from the context, whose opaque callback data has no snapshot transfer, so that Worker fails its
// zygote and starts without a snapshot (see jsg::Promise::thenImpl()); the TypeScript implementation
// keeps such continuations in JavaScript and a pending pull transfers with the context.
//
// Every binding must be of a kind that transfers through the snapshot
// (WorkerdApi::isBindingTransferableThroughSnapshot()): the zygote compiles the real bindings
// into `env`, and the Worker started from the snapshot takes `env` out of it complete. `globals`
// is the Worker's encoded Globals message; a dynamic Worker has none (its `env` arrives as
// capabilities rather than channel numbers) and never qualifies.
bool supportsStartupSnapshot(kj::StringPtr name,
    CompatibilityFlags::Reader featureFlags,
    const WorkerSource& source,
    kj::Maybe<kj::ArrayPtr<const uint64_t>> globals) {
  if (featureFlags.getPythonWorkers() || source.variant.is<WorkerSource::ScriptSource>() ||
      hasWasmModules(source)) {
    return false;
  }
  KJ_IF_SOME(words, globals) {
    capnp::FlatArrayMessageReader reader(asWords(words), CONFIG_READER_OPTIONS);
    for (auto global: reader.getRoot<Globals>().getGlobals()) {
      if (!WorkerdApi::isBindingTransferableThroughSnapshot(global)) {
        KJ_LOG(INFO, "startup snapshot skipped: a binding of this kind cannot be transferred", name,
            global.getName(), static_cast<uint>(global.which()));
        return false;
      }
    }
    return true;
  }
  return false;
}

// An in-process inspector can pause a worker thread.
kj::Maybe<kj::StringPtr> refusedInMultithreaded(CompatibilityFlags::Reader flags) {
  if (flags.getEnableNodeJsInspectorLocalDev()) {
    return "enable_nodejs_inspector_local_dev is not supported with --multithreaded."_kj;
  }
  return kj::none;
}

struct LazyCompileInput {
  kj::Arc<StartupGuard> guard;
  kj::Own<kj::CrossThreadPromiseFulfiller<void>> terminationFulfiller;
};

// Inputs prepared for the synchronous compilation phase (`compileWorkerSync`).
// `program` owns `configMessage`, `configReader`, `flagsArena`, and `dynamicSource`, which the
// views below borrow; declared first so it is destroyed last.
struct PreparedWorker {
  kj::Own<WorkerProgram> program;
  ErrorReporter errorReporter;
  CompatibilityFlags::Reader featureFlags;
  kj::Maybe<WorkerSource> source;
  kj::Maybe<kj::StringPtr> moduleFallback;
  capnp::List<config::Extension>::Reader extensions;
  kj::Function<void(jsg::Lock&, const Worker::Api&, v8::Local<v8::Object>)> compileBindings;
  kj::Maybe<BundledProcessConfig> bundledProcess;
  bool lazyEligible = false;
};

enum class CompileMode { EAGER, LAZY };

bool isLazyEligible(const WorkerFactory::Options& options,
    const WorkerProgram& program,
    kj::Maybe<kj::StringPtr> moduleFallback) {
  // A module fallback can block on a network service, and snapshot creation writes to disk on
  // startup. Neither belongs on a stoppable compiler thread. The snapshot creation check is
  // defense-in-depth alongside `unsupported_multithreaded_flag()`, which refuses those flags under
  // `--multithreaded`.
  if (program.isDynamic || moduleFallback != kj::none || options.pythonConfig.createSnapshot ||
      options.pythonConfig.createBaselineSnapshot) {
    return false;
  }
  return true;
}

PreparedWorker prepareConfigWorker(
    WorkerFactory::Impl& factory, const WorkerSpec& spec, uint32_t index, CompileMode mode) {
  PreparedWorker prepared;
  prepared.program = kj::heap<WorkerProgram>();
  auto& impl = *prepared.program;
  impl.name = kj::str(spec.name);
  impl.isDynamic = false;
  auto& options = *factory.options;

  config::Config::Reader config;
  if (mode == CompileMode::LAZY) {
    auto& message = impl.configMessage.emplace(factory.configMessage.addRef());
    impl.configReader =
        kj::heap<capnp::FlatArrayMessageReader>(message->asWords(), CONFIG_READER_OPTIONS);
    config = impl.configReader->getRoot<config::Config>();
  } else {
    config = factory.config;
  }
  auto conf = config.getServices()[index].getWorker();
  prepared.extensions = config.getExtensions();
  impl.flagsArena = kj::heap<capnp::MallocMessageBuilder>();
  prepared.featureFlags = compileFlags(options, conf, *impl.flagsArena, prepared.errorReporter);
  if (options.multithreaded) {
    KJ_IF_SOME(refused, refusedInMultithreaded(prepared.featureFlags)) {
      // Defense in depth: callers that bypass config validation must not compile a refused Worker.
      KJ_FAIL_REQUIRE(refused);
    }
  }
  // Expose `workerd:bundled` only to Workers that declare a bundled module.
  bool needsBundledProcess = false;
  if (conf.isModules()) {
    for (auto module: conf.getModules()) {
      if (module.isBundled()) {
        needsBundledProcess = true;
        break;
      }
    }
  }
  if (needsBundledProcess) {
    auto& state = factory.getBundledProcessState();
    prepared.bundledProcess = BundledProcessConfig{
      .processId = kj::str(state.getProcessId()),
      .clockSkew = state.getClockSkew(),
      .blobCacheBytes = state.getBlobCacheBytesHandle(),
    };
  }
  prepared.source = WorkerdApi::extractSource(impl.name, conf, prepared.errorReporter);
  // Tests can exercise nondeterministic startup without spinning during validation.
  if (mode == CompileMode::LAZY && factory.compilerTestId != kj::none) {
    KJ_IF_SOME(modules,
        KJ_ASSERT_NONNULL(prepared.source).variant.tryGet<WorkerSource::ModulesSource>()) {
      for (auto& module: modules.modules) {
        if (module.name == "lazy-test.js"_kj || module.name == "lazy-test.py"_kj) {
          modules.mainModule = module.name;
        }
      }
    }
  }
  if (conf.hasModuleFallback()) prepared.moduleFallback = conf.getModuleFallback();
  prepared.compileBindings = [globals = spec.globals.as<KjCopy>()](jsg::Lock& lock,
                                 const Worker::Api& api, v8::Local<v8::Object> target) {
    compileGlobals(lock, api, globals, target);
  };
  // The server passes the header only under `--experimental`.
  KJ_IF_SOME(header, spec.access_blob_header) impl.accessBlobHeader = kj::str(header);
  prepared.lazyEligible = isLazyEligible(options, impl, prepared.moduleFallback);
  return prepared;
}

// Synchronous compilation phase after async source loading and Python preloading complete.
// Kept out of the `compileWorker` coroutine (and marked `KJ_NOINLINE`) so the coroutine resume
// function stays small and avoids optimizer issues on large coroutine bodies.
KJ_NOINLINE kj::Own<WorkerProgram> compileWorkerSync(WorkerFactory::Impl& factory,
    const WorkerSpec& spec,
    PreparedWorker prepared,
    kj::Maybe<InspectorServiceIsolateRegistrar&> registrar,
    kj::Maybe<LazyCompileInput> lazy = kj::none) {
  auto& impl = prepared.program;
  TRACE_EVENT("workerd", "factory_new_worker()", "name", impl->name.cStr());
  auto& errorReporter = prepared.errorReporter;
  auto& options = *factory.options;
  bool experimental = options.experimental;
  auto featureFlags = prepared.featureFlags;
  auto& workerSource = KJ_ASSERT_NONNULL(prepared.source);
  auto moduleFallback = prepared.moduleFallback;
  auto extensions = prepared.extensions;
  auto& compileBindings = prepared.compileBindings;
  auto& bundledProcess = prepared.bundledProcess;
  bool lazyEligible = prepared.lazyEligible;

  kj::Maybe<size_t> heapLimit;
  if (spec.memory_limit_mb > 0) {
    heapLimit = static_cast<size_t>(spec.memory_limit_mb) << 20;
  }

  const auto& pythonConfig = options.pythonConfig;
  auto& timing = impl->startupTiming;
  auto startTime = bench_clock_now();
  // How long it has been since `start`.
  auto since = [](StartupPhaseTiming start) {
    auto now = bench_clock_now();
    return StartupPhaseTiming{
      .wall_ns = now.wall_ns - start.wall_ns, .cpu_ns = now.cpu_ns - start.cpu_ns};
  };

  // The file system roots use their defaults; the config does not expose mount points.
  auto workerFs = newWorkerFileSystem(kj::heap<FsMap>(), getBundleDirectory(workerSource));
  kj::String mainModuleUrl;
  KJ_IF_SOME(modules, workerSource.variant.tryGet<WorkerSource::ModulesSource>()) {
    KJ_IF_SOME(url, workerFs->getBundleRoot().tryResolve(modules.mainModule)) {
      mainModuleUrl = kj::str(url.getHref());
    }
  }

  KJ_REQUIRE(experimental || moduleFallback == kj::none,
      "The module fallback service is an experimental feature. "
      "You must run workerd with `--experimental` to use the module fallback service.");

  // Python workers never use the new module registry, whatever their flags say.
  bool usingNewModuleRegistry = isNewModuleRegistryEnabled(featureFlags);
  kj::Maybe<kj::Arc<jsg::modules::ModuleRegistry>> newModuleRegistry;
  if (usingNewModuleRegistry) {
    // Module URLs follow the virtual file system: a module at "/foo/bar/baz.js" in the bundle
    // is "file:///foo/bar/baz.js".
    const jsg::Url& bundleBase = workerFs->getBundleRoot();
    using api::pyodide::ArtifactBundler;
    KJ_IF_SOME(exception, kj::runCatchingExceptions([&]() {
      newModuleRegistry = WorkerdApi::newWorkerdModuleRegistry(
          workerSource.variant.tryGet<Worker::Script::ModulesSource>(), featureFlags, pythonConfig,
          bundleBase, extensions, moduleFallback.clone(), ArtifactBundler::makeDisabledBundler(),
          jsg::modules::ModuleRegistry::Builder::Options::NONE,
          bundledProcess.map([](const BundledProcessConfig& config) { return config.clone(); }),
          options.nativeExceptionModule);
    })) {
      // A registry that cannot be built from the source is a config error (duplicate module
      // names, Python modules without the flag). Report it and substitute an inert script and a
      // built-ins-only registry so that this error is the one reported; the worker never runs.
      errorReporter.addError(kj::str(exception.getDescription()));
      workerSource = WorkerSource(Worker::Script::ScriptSource{""_kj, impl->name, nullptr});
      newModuleRegistry = WorkerdApi::newWorkerdModuleRegistry(kj::none, featureFlags, pythonConfig,
          bundleBase, capnp::List<config::Extension>::Reader{}, kj::none,
          ArtifactBundler::makeDisabledBundler());
    }
  }

  // The isolate of the Worker, or of the zygote that snapshots its startup.
  auto makeIsolate = [&](kj::StringPtr isolateName, Worker::Isolate::InspectorPolicy policy,
                         kj::Maybe<jsg::SnapshotConfig> snapshotConfig,
                         kj::Own<kj::CrossThreadPromiseFulfiller<void>> fulfiller = {}) {
    auto isolateObserver = newIsolateObserver(options);
    kj::Own<SingleTenantIsolateLimitEnforcer> limitEnforcer;
    kj::Maybe<GuardedIsolateObserver&> guardedObserver;
    KJ_IF_SOME(lazyInput, lazy) {
      limitEnforcer = kj::refcounted<SingleTenantIsolateLimitEnforcer>(
          heapLimit, kj::mv(fulfiller), lazyInput.guard.addRef());
      auto observer = kj::atomicRefcounted<GuardedIsolateObserver>(
          lazyInput.guard.addRef(), kj::mv(isolateObserver));
      guardedObserver = *observer;
      isolateObserver = kj::mv(observer);
    } else {
      limitEnforcer =
          kj::refcounted<SingleTenantIsolateLimitEnforcer>(heapLimit, kj::mv(fulfiller));
    }
    auto& enforcer = *limitEnforcer;
    auto listeners = KJ_MAP(listener, spec.inbound_listeners) {
      return Worker::Api::InboundListener{
        .protocol = kj::str(listener.protocol),
        .address = kj::str(listener.address),
        .port = listener.port,
      };
    };
    auto api = kj::heap<WorkerdApi>(factory.v8System, featureFlags, extensions,
        limitEnforcer->getCreateParams(), jsg::newIsolateGroup(),
        kj::atomicRefcounted<JsgIsolateObserver>(), factory.getMemoryCacheProvider(), pythonConfig,
        kj::mv(listeners), kj::mv(snapshotConfig), kj::none,
        bundledProcess.map([](const BundledProcessConfig& config) { return config.clone(); }),
        options.nativeExceptionModule);
    Worker::LoggingOptions isolateLoggingOptions = options.loggingOptions;
    isolateLoggingOptions.consoleMode =
        workerSource.variant.is<WorkerSource::ScriptSource>() && !usingNewModuleRegistry
        ? Worker::ConsoleMode::INSPECTOR_ONLY
        : options.loggingOptions.consoleMode;
    auto isolate = kj::atomicRefcounted<Worker::Isolate>(kj::mv(api), kj::mv(isolateObserver),
        isolateName, kj::mv(limitEnforcer), policy, kj::mv(isolateLoggingOptions));
    KJ_IF_SOME(observer, guardedObserver) {
      observer.createdIsolate(&KJ_ASSERT_NONNULL(enforcer.getCustomized()));
    }
    return isolate;
  };

  // With the inspector enabled it is always fully trusted.
  auto inspectorPolicy = registrar == kj::none
      ? Worker::Isolate::InspectorPolicy::DISALLOW
      : Worker::Isolate::InspectorPolicy::ALLOW_FULLY_TRUSTED;

  // Behind the STARTUP_SNAPSHOT autogate, a throwaway zygote Worker evaluates the top-level code
  // to produce a V8 startup snapshot of it.
  // Not when an inspector is configured, by the server (--inspector-addr) or
  // by the Worker's flags (node:inspector): the inspector attaches to the
  // Worker's isolate, and top-level code must run there for DevTools to see its console output
  // and stop at its breakpoints.
  bool inspectorConfigured = inspectorPolicy != Worker::Isolate::InspectorPolicy::DISALLOW ||
      featureFlags.getEnableNodeJsInspectorLocalDev();
  kj::Maybe<kj::ArrayPtr<const uint64_t>> envGlobals;
  if (!impl->isDynamic) envGlobals = spec.globals.as<Kj>();
  kj::Maybe<jsg::SnapshotConfig> snapshotConfig;
  // Not with a module fallback service either: the zygote has none, so a top level that tolerates
  // a failed import (`try { await import(x) } catch {}`) would bake the failure in.
  if (options.startupSnapshots && util::Autogate::isEnabled(util::AutogateKey::STARTUP_SNAPSHOT) &&
      !inspectorConfigured && moduleFallback == kj::none &&
      supportsStartupSnapshot(impl->name, featureFlags, workerSource, envGlobals)) {
    // The zygote reports into a reporter of its own: its failures must never surface as the
    // Worker's.
    ErrorReporter zygoteErrors;
    auto zygoteIsolate =
        makeIsolate(kj::str(impl->name, "-snapshot"), Worker::Isolate::InspectorPolicy::DISALLOW,
            jsg::SnapshotConfig(
                jsg::MutableSnapshot{.artifact = kj::atomicRefcounted<jsg::SnapshotArtifact>()}));
    // Anything the zygote throws while compiling, evaluating or serializing only means this
    // Worker starts without a snapshot and evaluates its top level itself, printing what the
    // zygote's run only deferred.
    kj::Maybe<kj::Own<Worker>> zygote;
    KJ_IF_SOME(exception, kj::runCatchingExceptions([&]() {
      auto zygoteScript = zygoteIsolate->newScript(impl->name, workerSource,
          IsolateObserver::StartType::COLD, SpanParent(nullptr),
          newWorkerFileSystem(kj::heap<FsMap>(), getBundleDirectory(workerSource)), zygoteErrors,
          api::pyodide::ArtifactBundler::makeDisabledBundler(),
          // The registry only holds the bundle's definitions; each isolate attaches its own
          // instances (jsg::modules::ModuleRegistry::attachToIsolate()).
          newModuleRegistry.map(
              [](kj::Arc<jsg::modules::ModuleRegistry>& registry) { return registry.addRef(); }));
      // As the Worker's, except that `ctx.exports` is not kept: a v8::Global outliving the
      // zygote isolate breaks snapshot creation.
      zygote =
          kj::atomicRefcounted<Worker>(kj::mv(zygoteScript), kj::atomicRefcounted<WorkerObserver>(),
              [&](jsg::Lock& lock, const Worker::Api& api, v8::Local<v8::Object> target,
                  v8::Local<v8::Object>) { compileBindings(lock, api, target); },
              IsolateObserver::StartType::COLD, SpanParent(nullptr),
              Worker::Lock::TakeSynchronously(kj::none), zygoteErrors);
    })) {
      KJ_LOG(INFO, "startup snapshot skipped: the zygote Worker threw", impl->name,
          exception.getDescription());
    } else if (zygoteErrors.errors.empty()) {
      kj::Own<jsg::SnapshotArtifact> artifact;
      zygoteIsolate->runInLockScope(
          Worker::Lock::TakeSynchronously(kj::none), [&](jsg::Lock& lock) {
        artifact = jsg::IsolateBase::from(lock.v8Isolate).extractSnapshotArtifact();
      });
      snapshotConfig = jsg::SnapshotConfig(jsg::FinalizedSnapshot{.artifact = artifact->addRef()});
      // The zygote's run is the one that counts: what its top level wrote to the console is
      // printed now.
      zygoteIsolate->flushDeferredConsoleOutput();
    } else {
      auto errors = kj::strArray(zygoteErrors.errors, "\n");
      KJ_LOG(
          INFO, "startup snapshot skipped: the zygote Worker failed to start", impl->name, errors);
    }
    KJ_IF_SOME(lazyInput, lazy) {
      if (lazyInput.guard->isStopped()) kj::throwFatalException(compileStopped());
    }
  }

  auto isolateStart = bench_clock_now();
  kj::Own<kj::CrossThreadPromiseFulfiller<void>> fulfiller;
  KJ_IF_SOME(lazyInput, lazy) {
    fulfiller = kj::mv(lazyInput.terminationFulfiller);
  } else if (heapLimit != kj::none) {
    auto pair = kj::newPromiseAndCrossThreadFulfiller<void>();
    impl->termination = kj::rc<kj::ForkedPromise<void>>(pair.promise.fork());
    fulfiller = kj::mv(pair.fulfiller);
  }
  auto isolate =
      makeIsolate(impl->name, inspectorPolicy, kj::mv(snapshotConfig), kj::mv(fulfiller));
  timing.isolate = since(isolateStart);
  KJ_IF_SOME(r, registrar) {
    r.registerIsolate(impl->name, *isolate);
  }

  if (!usingNewModuleRegistry) {
    KJ_IF_SOME(fallback, moduleFallback) {
      auto& apiIsolate = isolate->getApi();
      apiIsolate.setModuleFallbackCallback(
          [client = kj::heap<fallback::FallbackServiceClient>(fallback),
              featureFlags = apiIsolate.getFeatureFlags()](jsg::Lock& js, kj::StringPtr specifier,
              kj::Maybe<kj::String> referrer, jsg::CompilationObserver& observer,
              jsg::ModuleRegistry::ResolveMethod method,
              kj::Maybe<kj::StringPtr> rawSpecifier) mutable
          -> kj::Maybe<kj::OneOf<kj::String, jsg::ModuleRegistry::ModuleInfo>> {
        kj::HashMap<kj::StringPtr, kj::StringPtr> attributes;
        KJ_IF_SOME(moduleOrRedirect,
            client->tryResolve(fallback::Version::V1,
                method == jsg::ModuleRegistry::ResolveMethod::IMPORT
                    ? fallback::ImportType::Import
                    : fallback::ImportType::Require,
                specifier, rawSpecifier.orDefault(nullptr), referrer.orDefault(kj::String()),
                attributes)) {
          KJ_SWITCH_ONEOF(moduleOrRedirect) {
            KJ_CASE_ONEOF(redirect, kj::String) {
              // A 301 from the fallback service: the specifier of the module to load instead.
              return kj::Maybe(kj::mv(redirect));
            }
            KJ_CASE_ONEOF(module, kj::Own<config::Worker::Module::Reader>) {
              KJ_IF_SOME(compiled,
                  WorkerdApi::tryCompileModule(js, *module, observer, featureFlags)) {
                return kj::Maybe(kj::mv(compiled));
              }
              KJ_LOG(ERROR, "Fallback service does not support this module type", module->which());
            }
          }
        }
        return kj::none;
      });
    }
  }

  kj::Maybe<kj::Own<void>> ownContent;
  KJ_IF_SOME(dynamic, impl->dynamicSource) ownContent = kj::mv(dynamic.ownContent);
  auto scriptStart = bench_clock_now();
  auto script = isolate->newScript(impl->name, workerSource, IsolateObserver::StartType::COLD,
      SpanParent(nullptr), workerFs.attach(kj::mv(ownContent)), errorReporter,
      api::pyodide::ArtifactBundler::makeDisabledBundler(), kj::mv(newModuleRegistry));
  timing.script = since(scriptStart);

  // `ctx.exports` is filled in once the validator has found the entrypoints, which needs the
  // Worker constructed first; the handle is held until then.
  auto workerStart = bench_clock_now();
  auto worker = kj::atomicRefcounted<Worker>(kj::mv(script), kj::atomicRefcounted<WorkerObserver>(),
      [&](jsg::Lock& lock, const Worker::Api& api, v8::Local<v8::Object> target,
          v8::Local<v8::Object> ctxExports) {
    impl->ctxExportsHandle = lock.v8Ref(ctxExports);
    // A Worker started from a startup snapshot takes `env` out of the snapshot complete with the
    // bindings the zygote compiled into it.
    if (!jsg::IsolateBase::from(lock.v8Isolate).isStartingFromSnapshot()) {
      compileBindings(lock, api, target);
    }
  },
      IsolateObserver::StartType::COLD, SpanParent(nullptr),
      Worker::Lock::TakeSynchronously(kj::none), errorReporter);
  timing.worker = since(workerStart);

  worker->runInLockScope(Worker::Lock::TakeSynchronously(kj::none),
      [&](Worker::Lock& lock) { lock.validateHandlers(errorReporter); });
  timing.total = since(startTime);

  impl->info = WorkerInfo{
    .entrypoints = ErrorReporter::toRust(errorReporter.entrypoints),
    .actor_classes = ErrorReporter::toRust(errorReporter.actorClasses),
    .workflow_classes = ErrorReporter::toRust(errorReporter.workflowClasses),
    .errors = ErrorReporter::toRust(errorReporter.errors),
    .warnings = ErrorReporter::toRust(errorReporter.warnings),
    .persistent_self_tokens = featureFlags.getAllowIrrevocableStubStorage(),
    .lazy_eligible = lazyEligible && errorReporter.errors.empty(),
    .main_module_url = toRustString(mainModuleUrl),
  };
  impl->worker = kj::mv(worker);
  return kj::mv(impl);
}

// `factory_new_worker()`, which records the timing of each phase in the worker's
// `startupTiming`. The isolate gets an inspector, and is registered with it, only if `registrar` is
// given. A dynamic worker's channels go into `channels`.
kj::Promise<kj::Own<WorkerProgram>> compileWorker(const WorkerFactory& constFactory,
    const WorkerSpec& spec,
    kj::Maybe<uint32_t> configService,
    kj::Maybe<kj::Own<DynamicSource>> dynamicSource,
    kj::Maybe<ChannelTable&> channels,
    kj::Maybe<InspectorServiceIsolateRegistrar&> registrar) {
  auto& factory = constFactory.getImpl();
  auto& options = *factory.options;
  PreparedWorker prepared;
  KJ_IF_SOME(index, configService) {
    prepared = prepareConfigWorker(factory, spec, index, CompileMode::EAGER);
  } else {
    prepared.program = kj::heap<WorkerProgram>();
    auto& impl = *prepared.program;
    impl.name = kj::str(spec.name);
    impl.isDynamic = true;
    auto fetched = co_await (*KJ_ASSERT_NONNULL(dynamicSource))();
    if (options.multithreaded) {
      KJ_IF_SOME(refused, refusedInMultithreaded(fetched.compatibilityFlags)) {
        JSG_FAIL_REQUIRE(Error, refused, " Pass `--multithreaded=off` to serve single-threaded.");
      }
    }
    co_await fetched.ensureAllResolved();
    auto& dynamic = impl.dynamicSource.emplace(kj::mv(fetched));
    if (!options.tailWorkers) {
      dynamic.tails = nullptr;
      dynamic.streamingTails = nullptr;
    }
    prepared.featureFlags = dynamic.compatibilityFlags;
    indexDynamicChannels(dynamic, KJ_ASSERT_NONNULL(channels));
    prepared.source = kj::mv(dynamic.source);
    prepared.compileBindings = [&env = dynamic.env](jsg::Lock& js, const Worker::Api&,
                                   v8::Local<v8::Object> target) {
      env.populateJsObject(js, jsg::JsObject(target));
    };
    // The server passes the header only under `--experimental`.
    KJ_IF_SOME(header, spec.access_blob_header) impl.accessBlobHeader = kj::str(header);
  }
  co_await preloadPython(constFactory, prepared.featureFlags);
  co_return compileWorkerSync(factory, spec, kj::mv(prepared), registrar);
}

}  // namespace

::rust::Vec<MultithreadObstacle> configRefusalsForMultithreaded(
    kj::ArrayPtr<const capnp::word> message, AllowExperimental experimental) {
  WorkerFactory::Options options;
  options.experimental = experimental.toBool();
  capnp::FlatArrayMessageReader reader(message, CONFIG_READER_OPTIONS);
  ::rust::Vec<MultithreadObstacle> refusals;
  for (auto service: reader.getRoot<config::Config>().getServices()) {
    if (!service.isWorker()) continue;
    capnp::MallocMessageBuilder arena;
    // The factory reports any errors in the flags when it compiles the Worker.
    ErrorReporter errorReporter;
    auto flags = compileFlags(options, service.getWorker(), arena, errorReporter);
    KJ_IF_SOME(refused, refusedInMultithreaded(flags)) {
      refusals.push_back(MultithreadObstacle{
        .service = toRustString(service.getName()),
        .reason = toRustString(refused),
      });
    }
  }
  return refusals;
}

kj::Promise<kj::Own<CompiledWorker>> compileConfigWorker(
    const WorkerFactory& factory, const WorkerSpec& spec, uint32_t configService) {
  auto program = co_await compileWorker(factory, spec, configService, kj::none, kj::none, kj::none);
  co_return kj::heap<CompiledWorker>(
      kj::refcounted<CompiledWorker::Impl>(factory, kj::mv(*program)));
}

kj::Promise<kj::Own<CompiledWorker>> factory_new_worker(const WorkerFactory& factory,
    const WorkerSpec& spec,
    kj::Maybe<uint32_t> configService,
    kj::Maybe<kj::Own<DynamicSource>> dynamicSource,
    ChannelTable& channels) {
  auto registrar = factory.getImpl().inspectorRegistrar.map(
      [](kj::Own<InspectorServiceIsolateRegistrar>& r) -> InspectorServiceIsolateRegistrar& {
    return *r;
  });
  auto program = co_await compileWorker(
      factory, spec, configService, kj::mv(dynamicSource), channels, registrar);
  co_return kj::heap<CompiledWorker>(
      kj::refcounted<CompiledWorker::Impl>(factory, kj::mv(*program)));
}

// The copy has no inspector, even when the inspector is enabled. It couldn't be registered: it
// shares the worker's name, which the inspector's registry holds only once. And an inspector that
// nothing can connect to would only add to the time measured.
kj::Promise<WorkerStartupTiming> factory_start_throwaway_worker(
    const WorkerFactory& factory, const WorkerSpec& spec, uint32_t configService) {
  auto compiled =
      co_await compileWorker(factory, spec, configService, kj::none, kj::none, kj::none);
  auto& impl = *compiled;
  // `worker_set_ctx_exports()` would drop the handle under the lock; nothing calls it for a copy.
  impl.getWorker().runInLockScope(Worker::Lock::TakeSynchronously(kj::none),
      [&](Worker::Lock&) { impl.ctxExportsHandle = kj::none; });
  KJ_REQUIRE(
      impl.info.errors.empty(), "the worker failed to start", kj::strArray(impl.info.errors, "\n"));
  co_return impl.startupTiming;
}

bool factory_assets_navigation_prefers_asset_serving(
    const WorkerFactory& constFactory, uint32_t configService) {
  auto& factory = constFactory.getImpl();
  auto services = factory.config.getServices();
  auto assets = services[configService].getAssets();
  capnp::MallocMessageBuilder arena;
  ErrorReporter errorReporter;
  if (assets.hasUserWorker()) {
    // The user worker reports errors in its flags itself.
    auto name = assets.getUserWorker().getName();
    for (auto service: services) {
      if (service.getName() == name && service.isWorker()) {
        return compileFlags(*factory.options, service.getWorker(), arena, errorReporter)
            .getAssetsSecFetchModeNavigateHeaderPrefersAssetServing();
      }
    }
    return false;
  }
  auto flags = compileFlags(*factory.options, assets, arena, errorReporter);
  if (!errorReporter.errors.empty()) {
    kj::throwFatalException(KJ_EXCEPTION(FAILED, kj::strArray(errorReporter.errors, "; ")));
  }
  return flags.getAssetsSecFetchModeNavigateHeaderPrefersAssetServing();
}

::rust::String factory_refused_in_multithreaded(
    const WorkerFactory& constFactory, uint32_t configService) {
  auto& factory = constFactory.getImpl();
  auto service = factory.config.getServices()[configService];
  if (!service.isWorker()) return {};
  capnp::MallocMessageBuilder arena;
  // The compiler reports any unrelated flag errors when it builds the Worker.
  ErrorReporter errorReporter;
  auto flags = compileFlags(*factory.options, service.getWorker(), arena, errorReporter);
  KJ_IF_SOME(refused, refusedInMultithreaded(flags)) {
    return ::rust::String(refused.cStr());
  }
  return {};
}

size_t factory_pyodide_bundle_manager_id(const WorkerFactory& factory) {
  const auto& manager = factory.getImpl().options->pythonConfig.bundleManager();
  return reinterpret_cast<uintptr_t>(&manager);
}

bool factory_has_pyodide_bundle(const WorkerFactory& factory, ::rust::Str version) {
  const auto& manager = factory.getImpl().options->pythonConfig.bundleManager();
  return manager.getPyodideBundle(kj::StringPtr(version.data(), version.size())) != kj::none;
}

void factory_register_pyodide_bundle(
    const WorkerFactory& factory, ::rust::Str version, ::rust::Slice<const uint8_t> bytes) {
  const auto& manager = factory.getImpl().options->pythonConfig.bundleManager();
  manager.setPyodideBundleDataIfAbsent(
      kj::str(kj::StringPtr(version.data(), version.size())), bytes.as<KjCopy>());
}

WorkerInfo worker_info(const CompiledWorker& worker) {
  return worker.getImpl().info;
}

static void setCtxExports(WorkerProgram& impl, kj::ArrayPtr<const uint64_t> globals) {
  impl.getWorker().runInLockScope(
      Worker::Lock::TakeSynchronously(kj::none), [&](Worker::Lock& lock) {
    // Always drop the handle under the isolate lock, even if compiling globals throws.
    KJ_DEFER(impl.ctxExportsHandle = kj::none);
    KJ_IF_SOME(handle, impl.ctxExportsHandle) {
      JSG_WITHIN_CONTEXT_SCOPE(lock, lock.getContext(), [&](jsg::Lock& js) {
        compileGlobals(lock, impl.getWorker().getIsolate().getApi(), globals, handle.getHandle(js));
      });
    }
  });
}

bool worker_is_condemned(const CompiledWorker& worker) {
  return worker.getImpl()
      .getWorker()
      .getIsolate()
      .getLimitEnforcer()
      .hasExcessivelyExceededHeapLimit();
}

bool worker_is_idle(const CompiledWorker& worker) {
  auto& impl = worker.getImpl();
  if (impl.isShared() || !impl.waitUntilTasks.isEmpty()) {
    return false;
  }
  KJ_IF_SOME(w, impl.worker) {
    if (w->isShared() || w->getScript().isShared() || w->getIsolate().isShared()) {
      return false;
    }
  }
  return true;
}

void worker_watch_termination(const CompiledWorker& worker, ::rust::Box<WorkerHandle> handle) {
  auto& impl = worker.getImpl();
  KJ_IF_SOME(promise, impl.termination) {
    impl.terminationWatcher =
        promise->addBranch().then([handle = kj::mv(handle)]() {
      handle->condemn_isolate();
    }).eagerlyEvaluate([](kj::Exception&& e) { KJ_LOG(ERROR, e); });
  }
}

void worker_set_ctx_exports(const CompiledWorker& worker, ::rust::Slice<const uint64_t> globals) {
  setCtxExports(worker.getImpl(), globals.as<Kj>());
}

kj::Own<WorkerProgram> compileLazyProgram(const WorkerFactory& constFactory,
    const WorkerSpec& spec,
    uint32_t configService,
    kj::ArrayPtr<const uint64_t> ctxExports,
    kj::Arc<StartupGuard> guard,
    kj::Own<kj::CrossThreadPromiseFulfiller<void>> terminationFulfiller) {
  auto& factory = constFactory.getImpl();
  auto prepared = prepareConfigWorker(factory, spec, configService, CompileMode::LAZY);
  KJ_REQUIRE(prepared.lazyEligible);
  auto program = compileWorkerSync(factory, spec, kj::mv(prepared), kj::none,
      LazyCompileInput{
        .guard = guard.addRef(), .terminationFulfiller = kj::mv(terminationFulfiller)});
  if (guard->isStopped() || !program->info.errors.empty()) {
    if (program->ctxExportsHandle != kj::none) {
      program->getWorker().runInLockScope(Worker::Lock::TakeSynchronously(kj::none),
          [&](Worker::Lock&) { program->ctxExportsHandle = kj::none; });
    }
    if (guard->isStopped()) kj::throwFatalException(compileStopped());
    KJ_FAIL_REQUIRE("Worker failed to start", kj::strArray(program->info.errors, "\n"));
  }
  setCtxExports(*program, ctxExports);
  return kj::mv(program);
}

void worker_unlink(const CompiledWorker& worker) {
  auto& impl = worker.getImpl();
  impl.terminationWatcher = kj::none;
  impl.waitUntilTasks.clear();
  KJ_IF_SOME(dynamic, impl.dynamicSource) {
    dynamic.tails = nullptr;
    dynamic.streamingTails = nullptr;
  }
}

}  // namespace workerd::server
