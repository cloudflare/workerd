// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#pragma once

// The private state behind worker-factory.h, shared by the factory's source files.

#include "single-tenant-policy.h"
#include "worker-factory.h"

#include <workerd/api/memory-cache.h>
#include <workerd/io/io-thread-context.h>
#include <workerd/io/otlp-span-submitter.h>
#include <workerd/server/bundled-process.h>
#include <workerd/server/facet-tree-index.h>
#include <workerd/server/server/bridge.rs.h>
#include <workerd/server/workerd.capnp.h>
#include <workerd/util/strong-bool.h>

#include <capnp/rpc-twoparty.h>
#include <capnp/serialize.h>

namespace workerd::server {

using kj_rs::Rust;

// A kj string as Rust text. A kj string need not be UTF-8 (a JS string with a lone surrogate, a
// peer's bytes): `toRust` throws for one that is not, as suits a name or a key; `toRustString`
// replaces what is not with U+FFFD, as suits free text (an exception's description), and does
// not throw.
inline ::rust::Str toRust(kj::StringPtr str) {
  return ::rust::Str(str.begin(), str.size());
}
inline ::rust::String toRustString(kj::StringPtr str) {
  return ::rust::String::lossy(str.begin(), str.size());
}
inline kj::Maybe<::rust::Str> toRust(kj::Maybe<kj::StringPtr> str) {
  return str.map([](kj::StringPtr s) { return toRust(s); });
}
inline kj::Maybe<kj::String> toKj(const kj::Maybe<::rust::Str>& str) {
  return str.map([](const ::rust::Str& s) { return kj::str(s); });
}
inline kj::Maybe<kj::String> toKj(const kj::Maybe<::rust::String>& str) {
  return str.map([](const ::rust::String& s) { return kj::str(s); });
}
inline kj::Own<Frankenvalue> toOwn(Frankenvalue value) {
  return kj::heap<Frankenvalue>(kj::mv(value));
}
inline kj::Maybe<kj::Own<Frankenvalue>> toOwn(kj::Maybe<Frankenvalue> value) {
  return value.map([](Frankenvalue& v) { return toOwn(kj::mv(v)); });
}

// =======================================================================================

class InspectorService;

// The registration point for isolates with the inspector service, which lives on its own thread.
// The inspector service attaches itself when it starts and detaches when it stops.
class InspectorServiceIsolateRegistrar final {
 public:
  InspectorServiceIsolateRegistrar() = default;
  ~InspectorServiceIsolateRegistrar() noexcept(true);
  KJ_DISALLOW_COPY_AND_MOVE(InspectorServiceIsolateRegistrar);

  void registerIsolate(kj::StringPtr name, Worker::Isolate& isolate);

  // Ends the inspector's sessions and stops it listening (`InspectorService::stop()`); resolves
  // once the sessions are gone. Called on the isolate thread.
  kj::Promise<void> stop();

 private:
  void attach(InspectorService& service);
  void detach();

  kj::MutexGuarded<kj::Maybe<InspectorService&>> inspectorService;
  friend class InspectorService;
};

// Whether the inspector stops on `workerd serve`'s drain signal (`drain_signal()`).
WD_STRONG_BOOL(StopOnDrainSignal);

// Starts the inspector on `address` on its own thread and returns the port it listens on.
uint startInspector(kj::String address,
    InspectorServiceIsolateRegistrar& registrar,
    StopOnDrainSignal stopOnDrainSignal);

// =======================================================================================

class LazyCompiler;
KJ_DECLARE_NON_POLYMORPHIC(LazyCompiler);

class WorkerFactory::Impl final: private kj::TaskSet::ErrorHandler {
 public:
  Impl(WorkerFactory& factory,
      jsg::V8System& v8System,
      kj::Timer& timer,
      const kj::MonotonicClock& monotonicClock,
      kj::Network& network,
      kj::EntropySource& entropySource,
      kj::Filesystem& fs,
      kj::Own<Options> options,
      kj::Arc<const EncodedConfig> config);

  jsg::V8System& v8System;
  kj::Timer& timer;
  const kj::MonotonicClock& monotonicClock;
  kj::Network& network;
  kj::EntropySource& entropySource;
  kj::Filesystem& fs;
  kj::Own<Options> options;

  // The reader borrows the message, so the message is declared first.
  kj::Arc<const EncodedConfig> configMessage;
  capnp::FlatArrayMessageReader configReader;
  config::Config::Reader config;

  capnp::ByteStreamFactory byteStreamFactory;
  kj::HttpHeaderTable::Builder headerTableBuilder;
  capnp::HttpOverCapnpFactory httpOverCapnpFactory;
  ThreadContext threadContext;
  kj::Own<kj::HttpHeaderTable> headerTable;

  kj::Maybe<kj::Own<api::MemoryCacheProvider>> ownedMemoryCacheProvider;
  kj::Maybe<kj::Own<BundledProcessState>> ownedBundledProcessState;
  ChannelTokenHandler channelTokenHandler;
  kj::Maybe<::rust::Box<ServerHandle>> server;
  kj::Maybe<kj::Own<InspectorServiceIsolateRegistrar>> inspectorRegistrar;

  // Only the factory thread touches this handle. The compiler joins before teardown.
  kj::Own<LazyCompiler> compiler;
  bool compilerStopped = false;
  kj::Maybe<size_t> compilerTestId;

  // Background work no request owns: container cleanup, trace delivery, and the Rust server's
  // tasks (factory_spawn). Declared last, so that it is destroyed first: a task may hold anything
  // else here.
  kj::TaskSet tasks;
  // How many tasks factory_spawn has added; factory_settle_tasks waits for it to stop growing.
  uint64_t spawnCount = 0;

  api::MemoryCacheProvider& getMemoryCacheProvider() {
    KJ_IF_SOME(shared, options->memoryCacheProvider) {
      return shared;
    }
    return *KJ_ASSERT_NONNULL(ownedMemoryCacheProvider);
  }
  const BundledProcessState& getBundledProcessState() const {
    KJ_IF_SOME(shared, options->bundledProcessState) {
      return shared;
    }
    return *KJ_ASSERT_NONNULL(ownedBundledProcessState);
  }
  const ServerHandle& getServer() const;

 private:
  void taskFailed(kj::Exception&& exception) override;
};

// The result of compilation. For a lazy compile this crosses threads with no dynamic
// source, no outstanding V8 handles outside the Worker, and no event-loop state.
struct WorkerProgram {
  kj::String name;
  // A compiler thread reads the immutable config bytes through its own reader. Modules
  // and extensions can retain views into it for the lifetime of the Worker.
  // Declared before `configReader`, which borrows its words.
  kj::Maybe<kj::Arc<const EncodedConfig>> configMessage;
  kj::Own<capnp::FlatArrayMessageReader> configReader;
  // The compiled compatibility flags of a config worker; a dynamic worker's live in its source.
  kj::Own<capnp::MallocMessageBuilder> flagsArena;
  // A dynamic worker's source: its `env`, its tails and the content its script points into.
  kj::Maybe<DynamicWorkerSource> dynamicSource;
  kj::Maybe<kj::String> accessBlobHeader;
  bool isDynamic = false;

  kj::Maybe<kj::Rc<kj::ForkedPromise<void>>> termination;
  kj::Maybe<kj::Own<const Worker>> worker;
  // Held from compilation until `worker_set_ctx_exports()` fills the object in; none for a worker
  // whose script failed to compile.
  kj::Maybe<jsg::V8Ref<v8::Object>> ctxExportsHandle;

  WorkerInfo info;
  // How long the phases of compiling the worker took, which `workerd bench` reports for the
  // throwaway copies `factory_start_throwaway_worker()` compiles.
  WorkerStartupTiming startupTiming{};

  const Worker& getWorker() const {
    return *KJ_ASSERT_NONNULL(worker);
  }
};

kj::Exception compileStopped();
// Stops and joins the factory's lazy compiler thread before destroying factory state.
void joinLazyCompiler(const WorkerFactory& factory);
// Calls `hook` on the compiler thread each time a lazy compile has entered a startup JS scope, is
// about to leave it, and has left it, so that a test can stop the compiler at that exact point.
// Must be set before the factory's first lazy compile.
void setLazyCompilerBoundaryHookForTest(
    const WorkerFactory& factory, kj::ConstFunction<void()> hook);

kj::Own<WorkerProgram> compileLazyProgram(const WorkerFactory& factory,
    const WorkerSpec& spec,
    uint32_t configService,
    kj::ArrayPtr<const uint64_t> ctxExports,
    kj::Arc<StartupGuard> guard,
    kj::Own<kj::CrossThreadPromiseFulfiller<void>> terminationFulfiller);

kj::Promise<kj::Own<CompiledWorker>> compileConfigWorker(
    const WorkerFactory& factory, const WorkerSpec& spec, uint32_t configService);

// Everything requests on a compiled worker share. Refcounted so that the I/O channel factory of a
// request in flight keeps it alive after the server drops the worker.
class CompiledWorker::Impl final: public kj::Refcounted,
                                  public WorkerProgram,
                                  private kj::TaskSet::ErrorHandler {
 public:
  Impl(const WorkerFactory& factory, WorkerProgram&& program);

  const WorkerFactory& factory;
  WorkerTimerChannel timerChannel;
  kj::Maybe<kj::Rc<OtlpSpanExporter>> otlpExporter;
  bool otlpExportsLogs = false;
  double otlpSampleRatio = 1;
  kj::String otlpInstanceId;
  kj::TaskSet waitUntilTasks;
  // Kept separate from `waitUntilTasks` so a memory-limit termination watcher does not make an
  // idle worker look busy to `worker_is_idle()`. Declared last so it cancels before
  // `waitUntilTasks`, and as a derived member it always destroys before base-class
  // `WorkerProgram::termination`.
  kj::Maybe<kj::Promise<void>> terminationWatcher;

 private:
  void taskFailed(kj::Exception&& exception) override;
};

// The storage of a namespace: its directory (none in memory) and the VFS, through which the
// actors' databases and the scheduler's (`server/alarm_store.rs`) open.
class ActorStorage::Impl final: public kj::Refcounted {
 public:
  Impl(const WorkerFactory& factory,
      kj::Maybe<kj::Own<const kj::Directory>> directory,
      kj::String uniqueKey,
      ::rust::Box<ActorNamespaceHandle> actors);

  // Declared first: the VFS's hooks call into it.
  ::rust::Box<ActorNamespaceHandle> actors;
  kj::Maybe<kj::Own<const kj::Directory>> directory;
  kj::Own<const kj::Directory> vfsDirectory;  // the in-memory directory when there is none
  // What SQLite opens files through: `vfsDirectory`, or in a cluster a wrapper that fences opens
  // on the lease and reports WAL writes, which the cluster ignores for the scheduler's database.
  kj::Own<const kj::Directory> sqliteDirectory;
  SqliteDatabase::Vfs vfs;
  kj::String uniqueKey;

  // Whether this namespace's facet indexes sync: not in a cluster, whose takeovers remove them.
  SyncFacetIndex syncFacetIndex() const;

  // The facet index of the root actor `rootKey`, read from disk for one operation; none when it
  // does not exist (so no facet can have storage).
  kj::Maybe<kj::Own<FacetTreeIndex>> getFacetTreeIndexIfNotEmpty(
      const kj::Directory& dir, kj::StringPtr rootKey);

  static kj::Path getSqlitePath(kj::StringPtr rootKey, uint facetId, kj::StringPtr suffix = ""_kj);

  // Removes the databases of the root actor `rootKey` and of its facets from `dir`, and the facet
  // index once every facet's are gone (`actor_storage_clear`).
  static void clear(const kj::Directory& dir, kj::StringPtr rootKey);
  // Removes the databases of facet `facetId` of the root actor `rootKey` and of its descendants.
  static void deleteFacet(
      const kj::Directory& dir, kj::StringPtr rootKey, FacetTreeIndex& index, uint facetId);
  void deleteDescendantStorage(const kj::Directory& dir, kj::StringPtr rootKey, uint parentId);
  void cloneFacet(const kj::Directory& dir,
      kj::StringPtr rootKey,
      FacetTreeIndex& index,
      uint srcId,
      uint dstId);
};

class RpcClient::Impl final {
 public:
  // A connection and its RPC system, shared by the capabilities obtained over it.
  struct Session: public kj::Refcounted {
    explicit Session(kj::Own<kj::AsyncIoStream> connection)
        : connection(kj::mv(connection)),
          rpcSystem(*this->connection),
          bootstrap(rpcSystem.bootstrap()) {}
    kj::Own<kj::AsyncIoStream> connection;
    capnp::TwoPartyClient rpcSystem;
    // The peer's bootstrap, obtained once. A bootstrap after the connection failed with calls out
    // starts a new RPC connection over the same TwoPartyVatNetwork, which still counts the failed
    // one as busy: capnp's check of that throws from the bootstrap call itself, instead of
    // failing its calls as disconnected.
    capnp::Capability::Client bootstrap;
  };

  Impl(const WorkerFactory& factory, kj::Own<Session> session, rpc::WorkerdBootstrap::Client target)
      : factory(factory),
        session(kj::mv(session)),
        target(kj::mv(target)) {}

  const WorkerFactory& factory;
  kj::Own<Session> session;
  // Where events go: the session's bootstrap, or an actor obtained over it.
  rpc::WorkerdBootstrap::Client target;
};

WD_STRONG_BOOL(TrustCallerTrace);

// The `WorkerdBootstrap` a peer sees over capnp: every event it starts goes to `service`.
class WorkerdBootstrapImpl final: public rpc::WorkerdBootstrap::Server {
 public:
  WorkerdBootstrapImpl(kj::Rc<IoChannelFactory::SubrequestChannel> service,
      capnp::HttpOverCapnpFactory& httpOverCapnpFactory,
      TrustCallerTrace trustCallerTrace);
  kj::Promise<void> startEvent(StartEventContext context) override;

 private:
  kj::Rc<IoChannelFactory::SubrequestChannel> service;
  capnp::HttpOverCapnpFactory& httpOverCapnpFactory;
  TrustCallerTrace trustCallerTrace;
  class EventDispatcherImpl;
};

// The debug port: every service's entrypoints and actors, looked up through the server.
class WorkerdDebugPortImpl final: public rpc::WorkerdDebugPort::Server {
 public:
  WorkerdDebugPortImpl(
      ::rust::Box<ServerHandle> server, capnp::HttpOverCapnpFactory& httpOverCapnpFactory);
  kj::Promise<void> getEntrypoint(GetEntrypointContext context) override;
  kj::Promise<void> getActor(GetActorContext context) override;

 private:
  ::rust::Box<ServerHandle> server;
  capnp::HttpOverCapnpFactory& httpOverCapnpFactory;
};

// Trims the name off a durable id longer than production keeps (1024 bytes).
Worker::Actor::Id normalizeActorId(Worker::Actor::Id id);

}  // namespace workerd::server
