// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

//! Simple multithreaded serving mode (`workerd serve --multithreaded`).
//!
//! The coordinator serves UDP and `loopback:` sockets, owns each disk-backed durable namespace's
//! `metadata.sqlite` and `AlarmScheduler`, and owns `cache` services. A dedicated acceptor
//! hands HTTP(S) and TCP connections to the least-loaded worker in the [`WorkerPool`].
//!
//! Each of the `N` worker threads runs its own `kj_rs_tokio::Runtime`, `LoopIo`, `WorkerFactory`
//! and `Server` over the process's shared `ProcessState`, serving both incoming HTTP(S)/TCP
//! connections and the Durable Object instances deterministically hashed to its worker index.
//! Cross-thread Durable Object calls reuse one persistent multiplexed `WorkerdDebugPort` loopback
//! session per target worker thread, pipelining per-stub `WorkerdBootstrap` capabilities with no
//! per-call pipe setup; same-thread calls bypass the pipe and use the local channel directly.
//!
//! For disk-backed durable namespaces, worker threads forward `setAlarm()` / `deleteAlarm()`
//! updates to the coordinator through [`AlarmHub`], and fired alarms are dispatched back to the
//! owning worker thread over its command channel (`inMemory` namespaces schedule alarms directly on
//! the owning thread's timer channel). In cluster mode, the coordinator owns the single cluster node identity, lease thread,
//! cluster peer port, peer listing loop, alarm index, and clustered `cache` services; each worker
//! thread opens a worker-local `ClusterNode` sharing that lease and peer table, registers its
//! event loop with the lease watchdog, and runs leadership, WAL capture, and drain handoff locally.

mod alarm;
mod obstacles;
mod pool;

use std::collections::HashMap;
use std::collections::HashSet;
use std::rc::Rc;
use std::rc::Weak;
use std::sync::Arc;
use std::thread::JoinHandle;
use std::time::Duration;

use futures::future::Either;
use kj_hyper::client::Dialed;
use kj_rs::KjArc;
use kj_rs::KjOwn;
use tokio::sync::watch;
use workerd_capnp::config;

pub use self::alarm::AlarmDrain;
pub use self::alarm::AlarmHub;
pub use self::alarm::AlarmReceivers;
pub use self::alarm::pump_alarms;
pub(crate) use self::obstacles::find_node_obstacle;
pub(crate) use self::obstacles::refuse_obstacles;
pub use self::pool::LoopSessions;
pub use self::pool::ShutdownMode;
pub use self::pool::WorkerPool;
pub use self::pool::supervise_acceptor;
use crate::Result;
use crate::actor::ActorNamespace;
use crate::bindings::Designator;
use crate::bridge::ffi;
use crate::channels::ActorIdHandle;
use crate::channels::Channel;
use crate::cluster::SharedClusterNode;
use crate::config::ClusterInit;
use crate::config::Deployments;
use crate::config::Factory;
use crate::config::Overrides;
use crate::config::Reporter;
use crate::config::Server;
use crate::config::WorkerConfigs;
use crate::config::capnp_error;
use crate::isolate_cache::IsolateLimits;
use crate::listen;
use crate::listen::TcpTls;
use crate::listen::loopback::LoopbackStream;
use crate::listen::stream::Acceptor;
use crate::listen::stream::AcceptorPhase;
use crate::process::ServeOrTestOptions;
use crate::process::serve_factory_options;
use crate::tasks::TaskHandle;
use crate::worker::WorkerMetadata;

pub(crate) fn auto_choice_message(
    workers: usize,
    cpus: usize,
    memory_limit_bytes: Option<u64>,
) -> String {
    let cpu_cap = cpus.clamp(1, MAX_THREAD_CAP);
    let sizing = if workers < cpu_cap
        && let Some(bytes) = memory_limit_bytes
    {
        let mib = bytes / (1024 * 1024);
        format!("capped from {cpus} CPUs by {mib} MiB cgroup memory limit")
    } else if workers < cpus {
        format!("capped from {cpus} CPUs this process may use")
    } else {
        "one per CPU this process may use".to_owned()
    };
    format!("Serving multithreaded on {workers} worker threads ({sizing}).")
}

/// Process-level inputs `entry::serve` passes to `run::run` when `--multithreaded` is enabled.
pub struct MultithreadHost {
    pub process: KjArc<ffi::ProcessState>,
    pub config: KjArc<ffi::EncodedConfig>,
    pub serve_options: ServeOrTestOptions,
    pub worker_count: usize,
}

/// Upper bound on the default fixed worker thread count so per-thread event loops and V8 isolates
/// stay bounded on very high core counts (the hidden `--loops` flag may override up to 256 for
/// testing and benchmarking).
pub(crate) const MAX_THREAD_CAP: usize = 64;

/// Cgroup memory budget allocated per default worker thread (256 MiB).
///
/// Sizing worker threads against both CPU quota and cgroup memory limit prevents containers with
/// tight `limits.memory` and no `limits.cpu` from spawning host-core-count V8 worker loops and
/// OOM-killing on first traffic, while leaving large pods (>= 16 GiB) governed solely by CPU quota.
pub(crate) const MEMORY_PER_WORKER_BYTES: u64 = 256 * 1024 * 1024;

/// Upper bound on V8's default background platform thread pool (`NewDefaultPlatform`).
pub(crate) const MAX_V8_BACKGROUND_THREADS: u32 = 16;

/// Resolves the default worker thread count from detected CPU parallelism and an optional Linux
/// cgroup memory limit, bounded to `1..=MAX_THREAD_CAP`.
///
/// Returns `1` on single-CPU quotas or tight memory limits (< 512 MiB) so small containers run
/// single-threaded instead of thrashing CFS quotas or exhausting memory.
#[must_use]
pub(crate) fn thread_cap_for(cpus: usize, memory_limit_bytes: Option<u64>) -> usize {
    let cpu_cap = cpus.clamp(1, MAX_THREAD_CAP);
    let mem_cap = memory_limit_bytes.map_or(MAX_THREAD_CAP, |bytes| {
        usize::try_from(bytes / MEMORY_PER_WORKER_BYTES)
            .unwrap_or(MAX_THREAD_CAP)
            .clamp(1, MAX_THREAD_CAP)
    });
    cpu_cap.min(mem_cap)
}

/// Default fixed worker thread count, sized to cgroup CPU quota and memory limit within
/// `1..=MAX_THREAD_CAP`.
#[must_use]
pub fn default_thread_cap() -> usize {
    let parallelism = std::thread::available_parallelism().map_or(4, std::num::NonZeroUsize::get);
    thread_cap_for(parallelism, crate::cgroup_memory_limit_bytes())
}

/// Resolves V8's background thread pool size (`defaultPlatform`) from effective parallelism,
/// matching V8's `(cpus - 1).clamp(1, 16)` heuristic against cgroup limits rather than host CPUs.
#[must_use]
pub fn v8_background_threads_for(effective_cpus: usize) -> u32 {
    u32::try_from(effective_cpus.saturating_sub(1))
        .unwrap_or(MAX_V8_BACKGROUND_THREADS)
        .clamp(1, MAX_V8_BACKGROUND_THREADS)
}

/// Default V8 background thread pool size for this process, sized to cgroup CPU and memory limits.
#[must_use]
pub fn default_v8_background_threads() -> u32 {
    v8_background_threads_for(default_thread_cap())
}

/// Identifies one Durable Object instance across threads.
#[derive(Clone, Debug, PartialEq, Eq, Hash)]
pub struct ActorKey {
    pub service: String,
    pub class_name: String,
    /// Hex id for a durable namespace, or actor name for an ephemeral one.
    pub key: String,
}

/// Deterministically maps `(service, class_name, key)` to a worker index in `0..worker_count`.
///
/// Uses 64-bit FNV-1a followed by a `SplitMix64` finalizer for uniform low-bit distribution.
#[must_use]
pub fn worker_for_actor(service: &str, class_name: &str, key: &str, worker_count: usize) -> usize {
    let count = u64::try_from(worker_count.max(1)).unwrap_or(u64::MAX);
    let mut hash: u64 = 0xcbf2_9ce4_8422_2325;
    for part in [service.as_bytes(), class_name.as_bytes(), key.as_bytes()] {
        for byte in part {
            hash ^= u64::from(*byte);
            hash = hash.wrapping_mul(0x0100_0000_01b3);
        }
        hash ^= 0xff;
        hash = hash.wrapping_mul(0x0100_0000_01b3);
    }
    hash = (hash ^ (hash >> 30)).wrapping_mul(0xbf58_476d_1ce4_e5b9);
    hash = (hash ^ (hash >> 27)).wrapping_mul(0x94d0_49bb_1331_11eb);
    hash ^= hash >> 31;
    usize::try_from(hash % count).unwrap_or(0)
}

/// Enough information to reconstruct the actor's `ActorIdHandle` on its owning worker thread,
/// preserving `ctx.id.name` when created via `idFromName()`.
#[derive(Clone, Debug, PartialEq, Eq)]
pub enum ActorIdentity {
    Durable {
        unique_key: String,
        id_hex: String,
        name: Option<Vec<u8>>,
    },
    Ephemeral {
        name: String,
    },
}

impl ActorIdentity {
    pub(crate) fn from_namespace(namespace: &ActorNamespace, id: &ActorIdHandle) -> Self {
        let key = ffi::actor_id_key(id);
        match namespace.unique_key() {
            Some(unique_key) => {
                let name = ffi::actor_id_has_name(id).then(|| ffi::actor_id_name(id).to_vec());
                Self::Durable {
                    unique_key: unique_key.to_owned(),
                    id_hex: key,
                    name,
                }
            }
            None => Self::Ephemeral { name: key },
        }
    }

    pub(crate) fn to_handle(&self) -> Result<KjOwn<ActorIdHandle>> {
        match self {
            Self::Durable {
                unique_key,
                id_hex,
                name,
            } => Ok(ffi::actor_id_for_alarm(
                unique_key,
                id_hex,
                name.as_deref().into(),
            )?),
            Self::Ephemeral { name } => Ok(ffi::actor_id_from_name(name)),
        }
    }
}

/// Which role a thread's `Server` plays in multithreaded mode.
#[derive(Clone)]
pub enum MultithreadRole {
    /// The coordinator owns `metadata.sqlite`, `AlarmScheduler`, and `cache` services. It routes
    /// actor calls and fired alarms to each actor's owning worker thread.
    Coordinator {
        pool: Arc<WorkerPool>,
        sessions: Rc<LoopSessions>,
    },
    /// Fixed worker thread `worker_id` of `worker_count`: serves HTTP(S)/TCP connections, owns all
    /// Durable Objects hashing to `worker_id`, forwards alarm updates and `cache` services to the
    /// coordinator through `alarm_hub`, and routes calls to actors on other workers through `pool`.
    Worker {
        worker_id: usize,
        worker_count: usize,
        pool: Arc<WorkerPool>,
        alarm_hub: Arc<AlarmHub>,
        sessions: Rc<LoopSessions>,
    },
}

impl MultithreadRole {
    #[must_use]
    pub fn pool(&self) -> &Arc<WorkerPool> {
        match self {
            Self::Coordinator { pool, .. } | Self::Worker { pool, .. } => pool,
        }
    }

    #[must_use]
    pub fn sessions(&self) -> &Rc<LoopSessions> {
        match self {
            Self::Coordinator { sessions, .. } | Self::Worker { sessions, .. } => sessions,
        }
    }

    /// Whether this thread owns the given actor locally and should dispatch without an RPC hop.
    #[must_use]
    pub fn is_local_actor(&self, service: &str, class_name: &str, key: &str) -> bool {
        matches!(
            self,
            Self::Worker {
                worker_id,
                worker_count,
                ..
            } if *worker_id == worker_for_actor(service, class_name, key, *worker_count)
        )
    }

    /// Whether this server is the coordinator thread.
    #[must_use]
    pub(crate) fn is_coordinator(&self) -> bool {
        matches!(self, Self::Coordinator { .. })
    }

    /// Whether `ActorNamespace::link` should open `metadata.sqlite` and run `AlarmScheduler`.
    /// Only the coordinator does so, avoiding concurrent `metadata.sqlite` access and duplicate
    /// alarm firing.
    #[must_use]
    pub fn owns_alarm_store(&self) -> bool {
        self.is_coordinator()
    }

    /// Where an actor's SQLite alarm hooks send `setAlarm()` / `deleteAlarm()` and cluster alarm
    /// index updates.
    #[must_use]
    pub fn alarm_hub(&self) -> Option<&Arc<AlarmHub>> {
        match self {
            Self::Worker { alarm_hub, .. } => Some(alarm_hub),
            Self::Coordinator { .. } => None,
        }
    }

    /// Returns a channel proxying a coordinator-owned service (such as a `cache` service) from a
    /// worker thread to the coordinator; returns `None` on the coordinator itself.
    #[must_use]
    pub fn coordinator_service_channel(
        &self,
        factory: Rc<Factory>,
        service: String,
    ) -> Option<Rc<dyn Channel>> {
        match self {
            Self::Worker {
                alarm_hub,
                sessions,
                ..
            } => Some(self::pool::coordinator_service_channel(
                factory,
                Arc::clone(alarm_hub),
                Rc::clone(sessions),
                service,
            )),
            Self::Coordinator { .. } => None,
        }
    }
}

/// Shared metadata for an HTTP(S) stream socket across local and pooled listeners.
#[derive(Clone)]
pub struct HttpSpec {
    pub designator: Designator,
    /// Index in `Config.sockets` for building the thread-local `HttpRewriter`.
    pub config_index: u32,
    pub physical_protocol: &'static str,
    pub tls: Option<Arc<rustls::ServerConfig>>,
}

/// Shared metadata for a raw TCP stream socket across local and pooled listeners.
#[derive(Clone)]
pub struct TcpSpec {
    pub designator: Designator,
    pub tls: Option<TcpTls>,
    pub authority: String,
}

/// Everything a worker thread needs to handle one bound stream socket of the config.
#[derive(Clone)]
pub enum SocketSpec {
    Http(HttpSpec),
    Tcp(TcpSpec),
}

/// Immutable configuration shared across all fixed worker threads.
pub struct ThreadConfig {
    pub test_compiler: bool,
    pub isolate_limits: IsolateLimits,
    pub host: MultithreadHost,
    pub overrides: Overrides,
    pub deployments: Deployments,
    /// Deployment services marked broken on the coordinator (for example due to coordinator-only
    /// `metadata.sqlite` failures) so worker threads mirror the exact same broken-deployment set.
    pub broken_services: HashSet<String>,
    /// The coordinator's exports and inputs for first use on each loop.
    pub workers: HashMap<String, Arc<WorkerMetadata>>,
    pub sockets: Vec<SocketSpec>,
    pub draining: watch::Receiver<bool>,
    pub pool: Arc<WorkerPool>,
    pub alarm_hub: Arc<AlarmHub>,
    /// Shared cluster state when `Config.cluster` is active; `None` outside cluster mode.
    pub cluster: Option<Arc<SharedClusterNode>>,
}

/// Starts a fresh `WorkerFactory` and `Server` on the current worker thread, sharing the process's
/// `ProcessState`.
async fn build_thread_server(
    config: &ThreadConfig,
    role: MultithreadRole,
    io: kj_rs::KjRc<ffi::LoopIo>,
) -> Result<(Rc<Factory>, Rc<Server>)> {
    if matches!(role, MultithreadRole::Coordinator { .. }) {
        return Err(kj::failed!("coordinator uses Server::start directly"));
    }
    let mut factory_options = serve_factory_options(&config.host.serve_options);
    factory_options.share_process_state = true;
    factory_options.multithreaded = true;
    let raw_factory = ffi::factory_new(
        &config.host.process,
        io,
        config.host.config.clone(),
        &factory_options,
    )?;
    let factory = Rc::new(Factory::new(raw_factory));
    factory.set_isolate_limits(config.isolate_limits);
    if config.test_compiler
        && let MultithreadRole::Worker { worker_id, .. } = &role
    {
        ffi::factory_enable_compiler_test(factory.raw(), *worker_id);
        factory.enable_eviction_test_log(*worker_id);
    }
    // The coordinator already reported all config errors and warnings; worker threads stay quiet,
    // while keeping deployment attribution so broken deployments fail with the same error surface.
    let report = Reporter::new(Box::new(|_| {}), Box::new(|_| {}), true).with_deployments(
        config.deployments.clone(),
        Box::new(|_| {}),
        Box::new(|_| {}),
    );
    let message = factory.config()?;
    refuse_obstacles(
        &factory,
        message.get_root::<config::Reader>().map_err(capnp_error)?,
        &report,
    )?;
    let cluster = config
        .cluster
        .as_ref()
        .map(|shared| ClusterInit::Worker(Arc::clone(shared)));
    let server = Server::start(
        Rc::clone(&factory),
        &config.overrides,
        report,
        WorkerConfigs::Replicate(config),
        cluster,
        Some(role),
        &config.broken_services,
    )
    .await?;
    Ok((factory, server))
}

/// Target process-wide tokio blocking-thread budget distributed across worker threads.
///
/// Each worker thread runs its own `kj_rs_tokio::Runtime`; dividing this budget across workers
/// keeps total blocking threads bounded on typical containers while giving every loop enough
/// concurrency for cluster WAL/file I/O and DNS lookups. Above 16 workers the per-worker floor
/// ([`MIN_WORKER_BLOCKING_THREADS`]) governs, so worst-case worker blocking threads scale as
/// `worker_count * MIN_WORKER_BLOCKING_THREADS`.
const WORKER_BLOCKING_THREADS_BUDGET: usize = 128;
const MIN_WORKER_BLOCKING_THREADS: usize = 8;

#[must_use]
pub(crate) fn worker_max_blocking_threads(worker_count: usize) -> usize {
    (WORKER_BLOCKING_THREADS_BUDGET / worker_count.max(1)).clamp(
        MIN_WORKER_BLOCKING_THREADS,
        kj_rs_tokio::DEFAULT_MAX_BLOCKING_THREADS,
    )
}

/// Boots a worker thread's `kj_rs_tokio::Runtime`, `LoopIo`, `WorkerFactory`, `Server`, and
/// per-thread [`LoopSessions`], runs `body`, and tears them down in the required order
/// (`sessions.clear()` -> `drop(server)` -> `entry::shutdown(factory)` -> `drop(io)` ->
/// `drop(runtime)`).
pub(super) fn run_thread_server<F, Fut>(
    config: Arc<ThreadConfig>,
    make_role: impl FnOnce(Rc<LoopSessions>) -> MultithreadRole + 'static,
    body: F,
) -> Result<()>
where
    F: FnOnce(Rc<Factory>, Rc<Server>, Rc<LoopSessions>, Arc<ThreadConfig>) -> Fut + 'static,
    Fut: std::future::Future<Output = Result<()>> + 'static,
{
    let max_blocking = worker_max_blocking_threads(config.host.worker_count);
    let mut runtime = kj_rs_tokio::Runtime::with_max_blocking_threads(max_blocking)?;
    let io = ffi::loop_io_new(runtime.context())?;
    let result = runtime.block_on(async move {
        let sessions = Rc::new(LoopSessions::new());
        let role = make_role(Rc::clone(&sessions));
        let (factory, server) = build_thread_server(&config, role, io.clone()).await?;
        let body_result = body(
            Rc::clone(&factory),
            Rc::clone(&server),
            Rc::clone(&sessions),
            config,
        )
        .await;
        sessions.clear();
        drop(server);
        let teardown = crate::entry::shutdown(factory).await;
        drop(io);
        body_result.and(teardown)
    })?;
    drop(runtime);
    result
}

/// Spawns a named OS thread running `body` inside the caller's KJ logger.
pub(super) fn spawn_with_logger(
    name: String,
    body: impl FnOnce() + Send + 'static,
) -> Result<JoinHandle<()>> {
    let within = crate::log::within_thread();
    std::thread::Builder::new()
        .name(name)
        .spawn(move || within(Box::new(body)))
        .map_err(|e| kj::failed!("spawning worker thread: {e}"))
}

/// Serves one accepted in-process `WorkerdDebugPort` loopback session until either the peer closes
/// the stream or `stop_serving` flips to `true` (or its sender is dropped).
pub(super) async fn serve_loop_port(
    factory: Rc<Factory>,
    stream: LoopbackStream,
    origin: ffi::LoopOrigin,
    mut stop_serving: watch::Receiver<bool>,
    error_context: &str,
) {
    if *stop_serving.borrow() {
        return;
    }
    let kj_stream = Dialed::from(stream).into_kj();
    let stopped = std::pin::pin!(stop_serving.wait_for(|&stopped| stopped));
    let serve = std::pin::pin!(ffi::factory_accept_loop_port(
        factory.raw(),
        kj_stream,
        origin,
    ));
    if let Either::Right((Err(error), _)) = futures::future::select(stopped, serve).await {
        listen::log_connection_error(error_context, &error.into());
    }
}

/// Owns the acceptor, fixed worker pool, coordinator-side outbound loop sessions, and coordinator
/// alarm and loop-port serving state for a multithreaded `serve` run.
pub struct MultithreadRuntime {
    pub pool: Arc<WorkerPool>,
    pub coordinator_sessions: Rc<LoopSessions>,
    acceptor: Acceptor,
    acceptor_phase: watch::Sender<AcceptorPhase>,
    draining: Rc<watch::Sender<bool>>,
    factory: Weak<Factory>,
    server: Weak<Server>,
    alarm_drain: AlarmDrain,
    stop_serving: watch::Sender<bool>,
    pump_task: Option<TaskHandle>,
    shut_down: bool,
}

impl MultithreadRuntime {
    #[must_use]
    #[expect(
        clippy::too_many_arguments,
        reason = "internal constructor wiring startup-created runtime components"
    )]
    pub fn new(
        pool: Arc<WorkerPool>,
        coordinator_sessions: Rc<LoopSessions>,
        acceptor: Acceptor,
        acceptor_phase: watch::Sender<AcceptorPhase>,
        draining: Rc<watch::Sender<bool>>,
        factory: Weak<Factory>,
        server: Weak<Server>,
        alarm_drain: AlarmDrain,
        stop_serving: watch::Sender<bool>,
        pump_task: TaskHandle,
    ) -> Self {
        Self {
            pool,
            coordinator_sessions,
            acceptor,
            acceptor_phase,
            draining,
            factory,
            server,
            alarm_drain,
            stop_serving,
            pump_task: Some(pump_task),
            shut_down: false,
        }
    }

    /// Releases the shared listeners once every worker has initialized its sockets.
    pub(crate) fn begin_serving(&self) {
        self.acceptor_phase.send_replace(AcceptorPhase::Serving);
    }

    /// Signals coordinator listeners, workers, and the acceptor to stop accepting new connections.
    pub fn begin_draining(&self) {
        self.draining.send_replace(true);
        self.acceptor_phase.send_replace(AcceptorPhase::Draining);
    }

    /// Notes why the run failed, if `result` is an error, so a wedged-worker timeout exit logs the
    /// failure before calling `cli_exit(1)`.
    pub fn noting<T>(&self, result: &Result<T>) {
        if let Err(error) = result {
            self.pool.note_failure(error.description());
        }
    }

    /// Drains (or aborts) accepted HTTP(S)/TCP connections across all worker threads while
    /// keeping Durable Objects and inter-thread RPC ports alive for in-flight requests and
    /// cluster peer sessions.
    pub async fn drain_connections(&self, mode: ShutdownMode) {
        self.pool.drain_connections(mode).await;
    }

    async fn stop_coordinator_serving(&mut self, factory: &Factory) {
        self.coordinator_sessions.clear();
        let _ = self.stop_serving.send_replace(true);
        self.pump_task = None;
        self.alarm_drain.drain(&self.server);
        // Turn the coordinator's KJ loop once so cancelled disconnect watchers, `pump_alarms`, and
        // detached `factory_accept_loop_port` tasks drop their `RpcClient` / `TwoPartyServer`
        // handles and close loopback pipes promptly before worker threads tear down.
        factory.sleep(Duration::ZERO).await;
    }

    /// Stops the acceptor, drains (or aborts) accepted HTTP(S)/TCP connections first, then shuts
    /// down and joins all worker threads asynchronously up to the sticky stop deadline.
    ///
    /// On graceful shutdown, outbound coordinator sessions are cleared before stopping workers,
    /// while `pump_alarms` and coordinator-hosted loop ports stay active until worker teardown
    /// completes so draining worker commands can still persist alarms and call coordinator
    /// services. On abort, buffered alarm updates are flushed and coordinator loop serving and
    /// `pump_alarms` stop before waiting on workers so any worker awaiting an alarm update or
    /// coordinator RPC unblocks immediately.
    ///
    /// Returns the first late failure reported by any worker thread during drain or teardown.
    pub async fn shutdown(
        mut self,
        factory: &Factory,
        mode: ShutdownMode,
        stop_deadline: Option<tokio::time::Instant>,
    ) -> Result<()> {
        self.begin_draining();
        let now = std::time::Instant::now();
        let acceptor_deadline = if matches!(mode, ShutdownMode::Abort) {
            now + Duration::from_secs(1)
        } else {
            stop_deadline.map_or(now + pool::WORKER_SHUTDOWN_GRACE, |stop| {
                stop.into_std().max(now + pool::WORKER_JOIN_GRACE)
            })
        };
        if !self.acceptor.stop_async(acceptor_deadline).await {
            tracing::warn!("acceptor thread did not stop by the shutdown deadline");
        }
        if matches!(mode, ShutdownMode::Abort) {
            // A listener failure can bypass the coordinator's drain signal.
            ffi::factory_stop_compiler(factory.raw());
            self.pool.abort_connections();
            self.stop_coordinator_serving(factory).await;
        } else {
            let drain = self.pool.drain_connections(mode);
            let drain_deadline = match (mode, stop_deadline) {
                (ShutdownMode::GracefulUntil(conn), Some(stop)) => Some(conn.min(stop)),
                (ShutdownMode::GracefulUntil(conn), None) => Some(conn),
                (ShutdownMode::Graceful, stop) => stop,
                (ShutdownMode::Abort, _) => unreachable!(),
            };
            if let Some(deadline) = drain_deadline {
                if tokio::time::timeout_at(deadline, drain).await.is_err() {
                    tracing::warn!(
                        "worker connection drain timed out; aborting remaining connections"
                    );
                    self.pool.abort_connections();
                }
            } else {
                drain.await;
            }
            self.coordinator_sessions.clear();
            factory.sleep(Duration::ZERO).await;
        }
        let result = self.pool.stop_async(mode, stop_deadline).await;
        if !matches!(mode, ShutdownMode::Abort) {
            // Stop coordinator lazy compilation once worker teardown finishes so coordinator
            // teardown cannot hang while keeping coordinator-hosted services available during
            // graceful worker drain.
            ffi::factory_stop_compiler(factory.raw());
            self.stop_coordinator_serving(factory).await;
        }
        self.shut_down = true;
        result
    }
}

impl Drop for MultithreadRuntime {
    fn drop(&mut self) {
        if !self.shut_down {
            // Fallback for early `?` failures in `start()` or task cancellation (`--watch` reloads
            // flush buffered alarms via the pre-reload hook before `exec` without running `Drop`):
            // stop accepting, close the schedule outbox and flush any buffered updates into
            // `metadata.sqlite`, cancel coordinator loop sessions and `pump_alarms` so any worker
            // awaiting an alarm update or inter-thread RPC unblocks immediately, then wait
            // synchronously via `Condvar` (exiting via `cli_exit(1)` if any worker thread is wedged
            // past the sticky stop deadline).
            self.begin_draining();
            let deadline = std::time::Instant::now() + Duration::from_secs(1);
            if !self.acceptor.stop_sync(deadline) {
                tracing::warn!("acceptor thread did not stop by the abort deadline");
            }
            self.coordinator_sessions.clear();
            let _ = self.stop_serving.send_replace(true);
            self.pump_task = None;
            self.alarm_drain.drain(&self.server);
            if let Some(factory) = self.factory.upgrade() {
                ffi::factory_stop_compiler(factory.raw());
                if !self.pool.is_idle() {
                    ffi::factory_clear_tasks(factory.raw());
                }
            }
            self.pool.stop_sync();
        }
    }
}

#[cfg(test)]
#[path = "mod-test.rs"]
mod tests;
