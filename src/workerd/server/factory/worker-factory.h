// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#pragma once

// The worker factory: the part of workerd's server that needs the isolate, kept in C++ and driven
// by the Rust server through the cxx bridge in server/bridge.rs. It compiles workers, starts
// requests on them, constructs actors and their storage, speaks the capnp RPC protocols, encodes
// channel tokens and runs the inspector. Policy that is workerd's alone (the optional memory
// limit enforcers, the clock-corrected TimerChannel, the default observers) lives here too:
// the production runtime supplies its own.
//
// Every function the bridge declares is a free function in this namespace taking the object as its
// first argument, and is documented on its declaration there. One that can throw is declared
// fallible in the bridge, where a C++ exception becomes a `Result` error on the Rust side; the rest
// do not throw.

#include <workerd/api/pyodide/pyodide.h>
#include <workerd/io/async-trace.h>
#include <workerd/io/io-channels.h>
#include <workerd/io/request-tracker.h>
#include <workerd/io/worker.h>
#include <workerd/jsg/exception.h>
#include <workerd/jsg/module-identifier.h>
#include <workerd/rust/kj/ffi.h>
#include <workerd/rust/worker/ffi.rs.h>
#include <workerd/server/channel-token.h>
#include <workerd/util/sqlite.h>
#include <workerd/util/strong-bool.h>

#include <capnp/compat/byte-stream.h>
#include <kj/async-io.h>
#include <kj/compat/http.h>
#include <kj/filesystem.h>
#include <kj/refcount.h>

namespace workerd::api {
class MemoryCacheProvider;
}

namespace workerd::jsg {
class V8System;
}

// The bridge names kj's handler as kj-hyper's bridge does (kj-hyper/kj-hyper.h).
namespace workerd::rust::kj_hyper {
using kj::WebSocketErrorHandler;
}

namespace workerd::server {

// Rust types of the bridge, defined in server/channels.rs and server/tasks.rs.
struct ServerHandle;
struct ChannelFactory;
struct WorkerHandle;
struct SubrequestChannel;
struct SpawnedTask;
struct ActorClassChannel;
struct ChannelTable;
struct ActorNamespaceHandle;
struct ActorHooks;
struct Committer;
struct ResultTask;
struct PeerSession;
struct KeepAlive;
struct WorkerInterfaceList;
struct WorkerStub;
class RustOtlpSpanExporter;
struct UdpFlow;
struct UdpEgress;
enum class LoopOrigin : uint8_t;

// The hibernation manager of an evicted actor, handed to its replacement.
using HibernationManager = Worker::Actor::HibernationManager;
// The isolate lock, as an eviction takes it to hibernate the actor's WebSockets.
using ActorLock = Worker::AsyncLock;
// A `Worker::Actor::Id`: a 32-byte durable id, or an ephemeral name.
using ActorIdHandle = Worker::Actor::Id;
// The source of a dynamic worker, as `IoChannelFactory::loadIsolate()` receives it: the function
// that fetches it. `factory_new_worker()` fetches the source and compiles the worker from it; its
// global outbound and the capabilities in its `env` go into the server's channel table for the
// worker (`ChannelTable`).
using DynamicSource = kj::Function<kj::Promise<DynamicWorkerSource>()>;
// One request's metadata.
using RequestMetadata = IoChannelFactory::SubrequestMetadata;
// What a channel token is for: RPC, or Durable Object storage.
using TokenUsage = IoChannelFactory::ChannelTokenUsage;
// A channel token as the ChannelTokenHandler encodes it: ready bytes, or a promise of them.
using PendingToken = kj::OneOf<kj::Array<kj::byte>, kj::Promise<kj::Array<kj::byte>>>;
// A facet's start info, as `Worker::Actor::FacetManager::getFacet()` receives it: the function
// that resolves the facet's class and id.
using FacetStart = kj::Function<kj::Promise<Worker::Actor::FacetManager::StartInfo>()>;
// An actor's `onBroken()` promise. It holds no reference to the actor: it rejects when the actor
// is destroyed.
using ActorBroken = kj::Promise<void>;

class CompiledWorker;
class BundledProcessState;
class ActorHandle;
class ActorStorage;
class EgressChannel;
class SubrequestChannelHandle;
class ActorClassChannelHandle;
class RpcClient;
struct WorkerSpec;
struct WorkerInfo;
struct MultithreadObstacle;
struct ContainerRef;
struct FacetStartInfo;
struct HttpAnswer;
struct WorkerStartupTiming;
struct ActorStorageSpec;
struct HeaderEdit;
struct UdpDatagram;

// How the config message is read: configs can legitimately be very large and are not malicious.
constexpr capnp::ReaderOptions CONFIG_READER_OPTIONS = {.traversalLimitInWords = kj::maxValue};
inline kj::ArrayPtr<const capnp::word> asWords(kj::ArrayPtr<const uint64_t> words) {
  static_assert(sizeof(capnp::word) == sizeof(uint64_t));
  static_assert(alignof(capnp::word) == alignof(uint64_t));
  return kj::arrayPtr(reinterpret_cast<const capnp::word*>(words.begin()), words.size());
}

// An immutable, atomically reference-counted encoded `Config` message (segment table followed by
// segments, in 8-byte words). Shared across `WorkerFactory` instances (for example, the
// coordinator and worker threads under `--multithreaded`) so the serialized config is stored once
// per process rather than cloned per thread.
//
// Each `WorkerFactory` owns its own `capnp::FlatArrayMessageReader` over `asWords()`, which is
// safe for concurrent read-only access from multiple threads.
class EncodedConfig final: public kj::AtomicRefcounted {
 public:
  explicit EncodedConfig(::rust::Vec<uint64_t> words);
  ~EncodedConfig() noexcept;

  kj::ArrayPtr<const capnp::word> asWords() const;
  ::rust::Slice<const uint8_t> asBytes() const;

 private:
  const ::rust::Vec<uint64_t> words;
};

kj::Arc<EncodedConfig> encoded_config_new(::rust::Vec<uint64_t> config);

// =======================================================================================

// Everything the workers of one run share.
class WorkerFactory final: private ChannelTokenHandler::Resolver {
 public:
  struct Options {
    bool experimental = false;
    bool multithreaded = false;
    // Builtin module identifier, for example "host:native-exception".
    // Setting this opts in every worker created by this factory, including dynamic workers.
    // Their JavaScript can construct native exceptions, including runtime-owned details.
    kj::Maybe<jsg::ModuleIdentifier> nativeExceptionModule;
    // When set, every worker uses this compatibility date and none may specify its own.
    kj::Maybe<kj::String> testCompatibilityDateOverride;
    // When set, the compatibility date of workers that don't specify one, which is otherwise an
    // error. Workers that specify one use it.
    kj::Maybe<kj::String> defaultCompatibilityDate;
    // Whether requests get tail workers. `workerd bench` turns them off unless given `--trace`:
    // benchmarked code often makes a subrequest on every call (e.g. `env.SELF.fetch()`), and tail
    // workers would add their cost to each. The server still looks a config worker's tails up, so
    // that their config errors are reported, but does not link them.
    bool tailWorkers = true;
    // Whether Durable Object storage on disk is synced (see SqliteDatabase::VfsOptions::sync).
    // `workerd test` turns this off, since a test's storage need not survive a crash of the
    // machine.
    bool syncStorage = true;
    Worker::LoggingOptions loggingOptions;
    api::pyodide::PythonConfig pythonConfig;
    // The directory Pyodide bundles are cached in (--pyodide-bundle-disk-cache-dir), an absolute
    // path.
    kj::Maybe<kj::String> pyodideBundleDiskCacheDir;
    // When set, async activity in every worker is traced to this file (--async-trace), which must
    // outlive the factory.
    kj::Maybe<const AsyncTraceWriter&> asyncTraceWriter;
    // Records up to this many frames of each async resource's creation stack
    // (--async-trace-stacks), for every async trace output.
    uint32_t asyncTraceStackDepth = 0;
    // Traces JavaScript promises too (--async-trace-promises), for every async trace output.
    bool asyncTracePromises = false;
    // The header table of the program that runs the server in-process and calls into it, which
    // must outlive the factory. The `host_*` shims rekey headers between it and the factory's own
    // table.
    kj::Maybe<const kj::HttpHeaderTable&> hostHeaderTable;
    // Every worker uses the new module registry, whatever its flags say (a Python worker still
    // never does): for a host that relies on the registry's internal modules, such as
    // `workerd repl`, which renders results with `node-internal:internal_inspect`.
    bool forceNewModuleRegistry = false;
    // Whether a worker may start from a startup snapshot, under the STARTUP_SNAPSHOT autogate.
    bool startupSnapshots = true;
    // Whether compiling a Python worker first loads the Pyodide bundle its flags select. Off for
    // `workerd repl`'s own worker, which runs no Python.
    bool pythonPreload = true;
    // Key for `ChannelTokenHandler` when `Config.cluster` is unset, shared across factories built
    // on the same `ProcessState` so channel tokens cross threads.
    kj::Maybe<kj::StringPtr> channelTokenKey;
    // Process-wide `MemoryCacheProvider`, shared across factories built on the same `ProcessState`
    // so named `memoryCache` bindings share entries across threads. When unset, the factory owns a
    // private provider.
    kj::Maybe<api::MemoryCacheProvider&> memoryCacheProvider;
    // Process-wide `BundledProcessState`, shared across factories built on the same `ProcessState`
    // so bundled server Workers share a process UUID and shared test clock across threads.
    // When unset, the factory owns a private state.
    kj::Maybe<const BundledProcessState&> bundledProcessState;
  };

  // `config` is the shared encoded config message; the factory retains a reference for the run and
  // reads it with an unlimited traversal limit, as the server does. `options` is owned rather than
  // moved because `PythonConfig` cannot be moved.
  // `monotonicClock` must read consistently with `timer` whenever the timer is advanced.
  WorkerFactory(jsg::V8System& v8System,
      kj::Timer& timer,
      const kj::MonotonicClock& monotonicClock,
      kj::Network& network,
      kj::EntropySource& entropySource,
      kj::Filesystem& fs,
      kj::Own<Options> options,
      kj::Arc<const EncodedConfig> config);
  ~WorkerFactory() noexcept(false);
  KJ_DISALLOW_COPY_AND_MOVE(WorkerFactory);

  class Impl;
  Impl& getImpl() const;

 private:
  // Bridge functions receive every handle as `const&`, so the state behind one is `mutable`.
  mutable kj::Own<Impl> impl;

  kj::Rc<IoChannelFactory::SubrequestChannel> resolveEntrypoint(kj::StringPtr serviceName,
      kj::Maybe<kj::StringPtr> entrypoint,
      Frankenvalue props,
      Persistent persistent) override;
  kj::Rc<IoChannelFactory::ActorClassChannel> resolveActorClass(kj::StringPtr serviceName,
      kj::Maybe<kj::StringPtr> entrypoint,
      Frankenvalue props,
      Persistent persistent) override;
  kj::Rc<IoChannelFactory::ActorChannel> resolveActor(kj::StringPtr namespaceKey,
      kj::ArrayPtr<const byte> id,
      kj::Maybe<kj::StringPtr> name,
      Persistent persistent) override;
};

WD_STRONG_BOOL(AllowExperimental);

// Compile the config Workers' compatibility flags without V8 so serve can decide whether
// to start a worker pool before it builds the first factory.
::rust::Vec<MultithreadObstacle> configRefusalsForMultithreaded(
    kj::ArrayPtr<const capnp::word> message, AllowExperimental experimental);

::rust::Slice<const uint8_t> factory_config(const WorkerFactory& factory);
const kj::HttpHeaderTable& factory_header_table(const WorkerFactory& factory);
bool factory_experimental(const WorkerFactory& factory);
bool factory_tail_workers(const WorkerFactory& factory);
::rust::String factory_bundled_process_id(const WorkerFactory& factory);
uint64_t factory_committed_blob_cache_bytes(const WorkerFactory& factory);
void factory_reconcile_blob_cache_bytes(
    const WorkerFactory& factory, uint64_t committedBeforeScan, uint64_t diskBytes);
void factory_set_server(const WorkerFactory& factory, ::rust::Box<ServerHandle> server);
void factory_spawn(const WorkerFactory& factory, ::rust::Box<SpawnedTask> task);
void factory_clear_tasks(const WorkerFactory& factory);
kj::Promise<void> factory_settle_tasks(const WorkerFactory& factory);
uint64_t factory_timer_now(const WorkerFactory& factory);
kj::Promise<void> factory_sleep(const WorkerFactory& factory, uint64_t nanos);

kj::Promise<kj::Own<CompiledWorker>> factory_new_worker(const WorkerFactory& factory,
    const WorkerSpec& spec,
    kj::Maybe<uint32_t> configService,
    kj::Maybe<kj::Own<DynamicSource>> dynamicSource,
    ChannelTable& channels);
kj::Promise<kj::Own<CompiledWorker>> factory_compile_lazy_worker(const WorkerFactory& factory,
    const WorkerSpec& spec,
    uint32_t configService,
    ::rust::Slice<const uint64_t> ctxExports);
void factory_stop_compiler(const WorkerFactory& factory);
void factory_enable_compiler_test(const WorkerFactory& factory, size_t workerId);
kj::Promise<WorkerStartupTiming> factory_start_throwaway_worker(
    const WorkerFactory& factory, const WorkerSpec& spec, uint32_t configService);

// =======================================================================================

// A compiled worker: its isolate, script and `Worker`, and what compiling them revealed.
class CompiledWorker final {
 public:
  class Impl;
  explicit CompiledWorker(kj::Own<Impl> impl);
  ~CompiledWorker() noexcept(false);
  KJ_DISALLOW_COPY_AND_MOVE(CompiledWorker);

  Impl& getImpl() const;

 private:
  mutable kj::Own<Impl> impl;
};

bool factory_assets_navigation_prefers_asset_serving(
    const WorkerFactory& factory, uint32_t configService);
// Returns the compatibility flag refusal for services[configService], or an empty string.
::rust::String factory_refused_in_multithreaded(
    const WorkerFactory& factory, uint32_t configService);
// Identity key for this factory's effective `PyodideBundleManager` (shared across threads when
// `share_process_state` is set, distinct per factory otherwise).
size_t factory_pyodide_bundle_manager_id(const WorkerFactory& factory);
// Whether `version` is already registered in this factory's effective `PyodideBundleManager`.
bool factory_has_pyodide_bundle(const WorkerFactory& factory, ::rust::Str version);
// Registers `bytes` under `version` in this factory's effective `PyodideBundleManager` if absent.
void factory_register_pyodide_bundle(
    const WorkerFactory& factory, ::rust::Str version, ::rust::Slice<const uint8_t> bytes);
WorkerInfo worker_info(const CompiledWorker& worker);
void worker_set_ctx_exports(const CompiledWorker& worker, ::rust::Slice<const uint64_t> globals);
bool worker_is_condemned(const CompiledWorker& worker);
bool worker_is_idle(const CompiledWorker& worker);
void worker_watch_termination(const CompiledWorker& worker, ::rust::Box<WorkerHandle> handle);
void worker_unlink(const CompiledWorker& worker);
kj::Own<WorkerInterface> worker_start_request(const CompiledWorker& worker,
    kj::Maybe<::rust::Str> entrypoint,
    kj::Maybe<kj::Own<Frankenvalue>> props,
    kj::Maybe<const ActorHandle&> actor,
    ::rust::Box<ChannelFactory> channels,
    kj::Own<RequestMetadata> metadata,
    ::rust::Box<WorkerInterfaceList> tails,
    kj::Maybe<kj::Rc<RustOtlpSpanExporter>> otlp);
kj::Own<IoContext_IncomingRequest> worker_new_incoming_request(
    const CompiledWorker& worker, ::rust::Box<ChannelFactory> channels);
kj::Promise<void> worker_run_actor_on_hibernate(const CompiledWorker& worker,
    const ActorHandle& actor,
    ::rust::Str className,
    ::rust::Box<ChannelFactory> channels,
    ::rust::Box<WorkerInterfaceList> tails,
    kj::Own<RequestMetadata> metadata,
    kj::Maybe<kj::Rc<RustOtlpSpanExporter>> otlp);
kj::Own<WorkerInterface> worker_interface_attach(
    kj::Own<WorkerInterface> inner, ::rust::Box<KeepAlive> keep);
kj::Promise<::rust::Vec<uint64_t>> worker_bench(
    kj::Own<WorkerInterface> worker, ::rust::Slice<const uint64_t> params);
// `containerClient` is an `rpc::Container` capability; the bridge cannot pass the typed client.
kj::Own<ActorHandle> worker_new_actor(const CompiledWorker& worker,
    ::rust::Str className,
    kj::Maybe<kj::Own<Frankenvalue>> props,
    kj::Own<ActorIdHandle> id,
    const ActorStorage& storage,
    const ActorStorageSpec& spec,
    ::rust::Box<ActorHooks> hooks,
    kj::Maybe<kj::Rc<HibernationManager>> hibernationManager,
    kj::Maybe<const ContainerRef&> container,
    kj::Maybe<kj::Rc<capnp::ClientHook>> containerClient);

// =======================================================================================

// A live actor. Owns the `Worker::Actor`, the hooks it borrows (its facet manager and its request
// tracker's hooks, one object, which the actor also holds as its loopback) and its request
// tracker; requests on it are started through the worker. Every actor reference `addRef()` hands
// out counts as an active request until it is dropped, and the tracker's hooks tell the server
// when the actor goes from idle to active and back. The handle's own reference is not counted, so
// `Worker::Actor::isShared()` is "a request holds the actor".
class ActorHandle final {
 public:
  ActorHandle(kj::Own<CompiledWorker::Impl> worker,
      kj::Own<Worker::Actor::FacetManager> hooks,
      kj::Own<RequestTracker> tracker,
      kj::Own<Worker::Actor> actor);
  // Silences the tracker's hooks: references handed out earlier may outlive the handle.
  ~ActorHandle() noexcept(false);
  KJ_DISALLOW_COPY_AND_MOVE(ActorHandle);
  Worker::Actor& getActor() const;
  kj::Own<Worker::Actor> addRef() const;

 private:
  // Keeps `CompiledWorker::Impl` (and its `timerChannel`) alive for the actor and ensures
  // `worker_is_idle()` sees live actors via `impl.isShared()`. Declared before `actor` so it
  // outlives the actor.
  mutable kj::Own<CompiledWorker::Impl> worker;
  kj::Own<Worker::Actor::FacetManager> hooks;
  kj::Own<RequestTracker> tracker;
  mutable kj::Own<Worker::Actor> actor;
};

kj::Own<ActorBroken> actor_on_broken(const ActorHandle& actor);
kj::Promise<void> actor_broken(kj::Own<ActorBroken> broken);
void actor_abort(const ActorHandle& actor, kj::Exception reason);
void actor_stop(const ActorHandle& actor);
void actor_shut_down_storage(const ActorHandle& actor, kj::Exception reason);
bool actor_has_on_hibernate_handler(const ActorHandle& actor);
bool actor_is_shared(const ActorHandle& actor);
kj::Promise<kj::Own<ActorLock>> actor_lock(const ActorHandle& actor);
bool actor_shutdown(
    const ActorHandle& actor, ::rust::Str reason, kj::Maybe<kj::Own<ActorLock>> lock);
void actor_reset_storage(const ActorHandle& actor);
kj::Maybe<kj::Rc<HibernationManager>> actor_hibernation_manager(const ActorHandle& actor);
kj::Promise<FacetStartInfo> facet_start_resolve(kj::Own<FacetStart> start);

kj::Own<ActorIdHandle> actor_id_clone(const ActorIdHandle& id);
::rust::String actor_id_key(const ActorIdHandle& id);
bool actor_id_has_name(const ActorIdHandle& id);
::rust::Slice<const uint8_t> actor_id_name(const ActorIdHandle& id);
kj::Own<ActorIdHandle> actor_id_from_name(::rust::Str name);
kj::Own<ActorIdHandle> actor_id_from_hex(::rust::Str hex);
kj::Own<ActorIdHandle> actor_id_from_durable_name(
    ::rust::Str uniqueKey, ::rust::Slice<const uint8_t> name);
kj::Own<ActorIdHandle> actor_id_from_durable_string(::rust::Str uniqueKey, ::rust::Str hex);
kj::Own<ActorIdHandle> actor_id_for_alarm(
    ::rust::Str uniqueKey, ::rust::Str actor, kj::Maybe<::rust::Slice<const uint8_t>> name);

inline uint64_t alarm_retry_start_seconds() {
  return WorkerInterface::ALARM_RETRY_START_SECONDS;
}
inline uint32_t alarm_retry_max_tries() {
  return WorkerInterface::ALARM_RETRY_MAX_TRIES;
}

// The storage of one Durable Object namespace: its directory (or none, for in-memory storage)
// and the SQLite VFS over it.
class ActorStorage final {
 public:
  class Impl;
  explicit ActorStorage(kj::Own<Impl> impl);
  ~ActorStorage() noexcept(false);
  KJ_DISALLOW_COPY_AND_MOVE(ActorStorage);

  Impl& getImpl() const;

 private:
  mutable kj::Own<Impl> impl;
};

kj::Own<ActorStorage> factory_new_actor_storage(const WorkerFactory& factory,
    ::rust::Str path,
    ::rust::Str uniqueKey,
    ::rust::Box<ActorNamespaceHandle> actors);
// The storage's SQLite VFS, holding a reference to the storage.
kj::Own<SqliteDatabase::Vfs> actor_storage_vfs(const ActorStorage& storage);
// Facets have numbers only in a directory (SQLite storage). In-memory storage is an ActorCache per
// actor, in which they have none, and nothing to delete or clone.
void actor_storage_delete_facet(const ActorStorage& storage,
    ::rust::Str rootKey,
    kj::Maybe<uint32_t> parentFacetId,
    ::rust::Str name);
void actor_storage_clone_facet(const ActorStorage& storage,
    ::rust::Str rootKey,
    kj::Maybe<uint32_t> parentFacetId,
    ::rust::Str src,
    ::rust::Str dst);
kj::Maybe<uint32_t> actor_storage_facet_id(const ActorStorage& storage,
    ::rust::Str rootKey,
    kj::Maybe<uint32_t> parentFacetId,
    ::rust::Str name);
void actor_storage_clear(const ActorStorage& storage, ::rust::Str rootKey);
void actor_storage_clear_at(::rust::Str directory, ::rust::Str rootKey);

// A channel a Worker gave a container's egress (`interceptOutboundHttp()` and friends), decoded
// from its token.
class EgressChannel {
 public:
  explicit EgressChannel(kj::Rc<IoChannelFactory::SubrequestChannel> channel)
      : channel(kj::mv(channel)) {}

  // Rust shares the handle; starting a request does not change what it names.
  mutable kj::Rc<IoChannelFactory::SubrequestChannel> channel;
};

kj::Own<EgressChannel> factory_decode_egress_token(
    const WorkerFactory& factory, ::rust::Slice<const uint8_t> token);
kj::Own<WorkerInterface> egress_channel_start_request(const EgressChannel& channel);
kj::Promise<void> egress_channel_connect(const WorkerFactory& factory,
    const EgressChannel& channel,
    ::rust::Str host,
    kj::Own<kj::AsyncIoStream> tunnel);

// A Worker's `ByteStream` that Rust writes: a container process's output or a tunnel's
// downstream.
using ByteStreamOutput = capnp::ExplicitEndOutputStream;
kj::Rc<capnp::ClientHook> factory_byte_stream(
    const WorkerFactory& factory, kj::Own<kj::AsyncIoStream> writer);
kj::Own<ByteStreamOutput> factory_byte_stream_output(
    const WorkerFactory& factory, kj::Rc<capnp::ClientHook> stream);
kj::Promise<void> byte_stream_output_write(
    ByteStreamOutput& output, ::rust::Slice<const uint8_t> data);
kj::Promise<void> byte_stream_output_end(kj::Own<ByteStreamOutput> output);
void byte_stream_output_abort(ByteStreamOutput& output, kj::Exception reason);

void stamp_current_actor_cause(RequestMetadata& metadata);

// =======================================================================================

kj::Own<RequestMetadata> new_request_metadata(
    kj::Maybe<::rust::Str> cfBlobJson, kj::Maybe<::rust::Str> clientAddress);
kj::Maybe<::rust::String> request_metadata_cf_blob_json(const RequestMetadata& metadata);
void request_metadata_set_from_persistent_stub(RequestMetadata& metadata, bool persistent);
kj::Maybe<::rust::String> request_metadata_forwarded_by(const RequestMetadata& metadata);
void request_metadata_set_forwarded_by(RequestMetadata& metadata, ::rust::Str node);
bool request_metadata_from_handoff(const RequestMetadata& metadata);
::rust::Vec<::rust::String> request_metadata_caused_by(const RequestMetadata& metadata);
uint64_t request_metadata_actor_retry_within_ns(const RequestMetadata& metadata);
void request_metadata_set_cause(
    RequestMetadata& metadata, bool fromHandoff, ::rust::Vec<::rust::String> causedBy);
void request_metadata_set_actor_self_token(const WorkerFactory& factory,
    RequestMetadata& metadata,
    ::rust::Str uniqueKey,
    const ActorIdHandle& id,
    bool persistent);

void exception_throw(const kj::Exception& exception);
::rust::String exception_text(kj::Exception error);

kj::Own<Frankenvalue> frankenvalue_from_json(::rust::Str json);
kj::Own<Frankenvalue> frankenvalue_clone(const Frankenvalue& value);
bool frankenvalue_is_empty(const Frankenvalue& value);
kj::Own<Frankenvalue> frankenvalue_new();
void frankenvalue_set_service_stub(
    Frankenvalue& value, ::rust::Str name, ::rust::Box<SubrequestChannel> channel);

// =======================================================================================

// The server's channel objects as KJ channels, which the runtime holds as `kj::Rc` of the KJ
// interface.
class SubrequestChannelHandle final: public IoChannelFactory::SubrequestChannel {
 public:
  explicit SubrequestChannelHandle(::rust::Box<server::SubrequestChannel> channel);

  // The Rust handle of a channel the server made, as a dynamic worker's `env` hands it back to
  // the server; unwrapping it yields the same Rust object, not a wrapper of a wrapper.
  static kj::Maybe<::rust::Box<server::SubrequestChannel>> tryUnwrap(
      IoChannelFactory::SubrequestChannel& channel);

  kj::Own<WorkerInterface> startRequest(IoChannelFactory::SubrequestMetadata metadata) override;
  kj::Promise<void> evictForTest(IoChannelFactory::EvictWebSocketMode mode) override;
  void requireAllowsTransfer() override;
  kj::OneOf<kj::Array<byte>, kj::Promise<kj::Array<byte>>> getTokenMaybeSync(
      IoChannelFactory::ChannelTokenUsage usage) override;

 private:
  ::rust::Box<server::SubrequestChannel> channel;
};

class ActorClassChannelHandle final: public IoChannelFactory::ActorClassChannel {
 public:
  explicit ActorClassChannelHandle(::rust::Box<server::ActorClassChannel> channel);

  // The Rust handle of a class the server made. A facet's class comes back from the runtime in
  // the facet's start info; unwrapping it yields the same Rust object, not a wrapper of a wrapper.
  static kj::Maybe<::rust::Box<server::ActorClassChannel>> tryUnwrap(
      IoChannelFactory::ActorClassChannel& channel);

  void requireAllowsTransfer() override;
  kj::OneOf<kj::Array<byte>, kj::Promise<kj::Array<byte>>> getTokenMaybeSync(
      IoChannelFactory::ChannelTokenUsage usage) override;

 private:
  ::rust::Box<server::ActorClassChannel> channel;
};

// A channel of the server's as the runtime holds it: the C++ channel itself when the server stores
// a C++ one, or else a handle that wraps the server's own.
kj::Rc<IoChannelFactory::SubrequestChannel> subrequest_channel_into_kj(
    ::rust::Box<SubrequestChannel> channel);
kj::Rc<IoChannelFactory::ActorClassChannel> actor_class_channel_into_kj(
    ::rust::Box<ActorClassChannel> channel);

// =======================================================================================

kj::Promise<void> factory_accept_bootstrap(const WorkerFactory& factory,
    kj::Own<kj::AsyncIoStream> stream,
    ::rust::Box<SubrequestChannel> target);
kj::Promise<void> factory_accept_debug_port(
    const WorkerFactory& factory, kj::Own<kj::AsyncIoStream> stream);
kj::Promise<void> factory_accept_cluster_peer(const WorkerFactory& factory,
    kj::Own<kj::AsyncIoStream> stream,
    ::rust::Box<PeerSession> session,
    ::rust::Box<ResultTask> closing);
kj::Promise<void> factory_accept_loop_port(
    const WorkerFactory& factory, kj::Own<kj::AsyncIoStream> stream, LoopOrigin origin);

// The client side of a capnp-over-HTTP-CONNECT connection.
class RpcClient final {
 public:
  class Impl;
  explicit RpcClient(kj::Own<Impl> impl);
  ~RpcClient() noexcept(false);
  KJ_DISALLOW_COPY_AND_MOVE(RpcClient);

  Impl& getImpl() const;

 private:
  mutable kj::Own<Impl> impl;
};

void actor_close_storage(const ActorHandle& actor);

kj::Own<RpcClient> new_rpc_client(const WorkerFactory& factory, kj::Own<kj::AsyncIoStream> stream);
kj::Own<RpcClient> rpc_client_debug_actor(const RpcClient& session,
    ::rust::Str service,
    ::rust::Str className,
    ::rust::Str actorId,
    kj::Maybe<::rust::Slice<const uint8_t>> actorName);
kj::Own<RpcClient> rpc_client_debug_entrypoint(const RpcClient& session, ::rust::Str service);
kj::Own<RpcClient> rpc_client_debug_system_alarms(const RpcClient& session);
kj::Promise<rust::worker::CustomEventResult> rpc_client_custom_event(const RpcClient& client,
    kj::Own<WorkerInterface::CustomEvent> event,
    kj::Maybe<::rust::Str> cfBlobJson);
kj::Promise<void> rpc_client_on_disconnect(const RpcClient& client);
kj::Own<WorkerInterface> rpc_client_start_request(
    const RpcClient& client, kj::Own<RequestMetadata> metadata);
kj::Own<WorkerInterface> rpc_client_start_loop_request(
    const RpcClient& client, kj::Own<RequestMetadata> metadata);
struct HttpCall {
  kj::Own<kj::HttpClient> client;
  kj::HttpClient::Request request;
};
kj::Own<HttpCall> http_call(kj::Own<WorkerInterface> interface,
    kj::rust::HttpMethod method,
    ::rust::Str url,
    const kj::HttpHeaders& headers,
    uint64_t length);
inline kj::AsyncOutputStream& http_call_body(HttpCall& call) {
  return *call.request.body;
}
kj::Promise<HttpAnswer> http_call_response(kj::Own<HttpCall> call, ::rust::Str header);

inline uint64_t request_not_delivered_detail_id() {
  return jsg::REQUEST_NOT_DELIVERED_TO_ACTOR_DETAIL_ID;
}
inline uint64_t actor_predecessor_rejected_detail_id() {
  return jsg::ACTOR_PREDECESSOR_REJECTED_DETAIL_ID;
}
inline uint64_t request_delivered_detail_id() {
  return jsg::REQUEST_DELIVERED_TO_ACTOR_DETAIL_ID;
}

uint16_t factory_start_inspector(
    const WorkerFactory& factory, ::rust::Str address, bool stop_on_drain_signal);
kj::Promise<void> factory_stop_inspector(const WorkerFactory& factory);

// The listeners' shims (worker-factory-listen.c++).
kj::Own<kj::HttpHeaders> edit_headers(const kj::HttpHeaderTable& table,
    const kj::HttpHeaders& headers,
    ::rust::Slice<const HeaderEdit> edits,
    ::rust::Slice<const HeaderEdit> injected);
kj::Own<kj::HttpService::Response> new_rewriting_response(kj::HttpService::Response& inner,
    const kj::HttpHeaderTable& table,
    ::rust::Slice<const HeaderEdit> edits);
kj::Own<kj::HttpService::Response> new_image_filter_response(kj::HttpService::Response& inner);
kj::Promise<void> image_filter_finish(kj::HttpService::Response& response);
kj::Own<kj::HttpService::ConnectResponse> new_null_connect_response();
kj::Own<kj::HttpHeaders> host_request_headers(
    const WorkerFactory& factory, const kj::HttpHeaders& headers);
kj::Own<kj::HttpService::Response> new_host_response(
    const WorkerFactory& factory, kj::HttpService::Response& inner);
kj::Own<kj::HttpService::ConnectResponse> new_host_connect_response(
    const WorkerFactory& factory, kj::HttpService::ConnectResponse& inner);
kj::Own<kj::WebSocketErrorHandler> new_jsgify_websocket_errors();
bool other_http_methods_enabled();
kj::Own<WorkerInterface::CustomEvent> new_udp_connect_event(
    ::rust::Str address, ::rust::Box<UdpFlow> flow);
bool is_udp_egress(WorkerInterface::CustomEvent& event);
::rust::String udp_egress_host(WorkerInterface::CustomEvent& event);
kj::Promise<rust::worker::CustomEventResult> complete_udp_egress(
    kj::Own<WorkerInterface::CustomEvent> event, ::rust::Box<UdpEgress> socket);

// Channel tokens, through the factory's ChannelTokenHandler.
kj::Own<PendingToken> factory_encode_subrequest_token(const WorkerFactory& factory,
    ::rust::Str serviceName,
    kj::Maybe<::rust::Str> entrypoint,
    kj::Maybe<const Frankenvalue&> props,
    bool persistent,
    TokenUsage usage);
kj::Own<PendingToken> factory_encode_actor_class_token(const WorkerFactory& factory,
    ::rust::Str serviceName,
    ::rust::Str className,
    kj::Maybe<const Frankenvalue&> props,
    bool persistent,
    TokenUsage usage);
kj::Own<PendingToken> factory_encode_actor_token(const WorkerFactory& factory,
    ::rust::Str uniqueKey,
    const ActorIdHandle& id,
    bool persistent,
    TokenUsage usage);

}  // namespace workerd::server
