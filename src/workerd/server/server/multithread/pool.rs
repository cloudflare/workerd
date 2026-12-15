// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

//! Fixed-size worker + Durable Object thread pool, persistent inter-thread `WorkerdDebugPort`
//! sessions, and coordinator accept loop.

use std::cell::Cell;
use std::cell::RefCell;
use std::collections::HashMap;
use std::pin::Pin;
use std::rc::Rc;
use std::rc::Weak;
use std::sync::Arc;
use std::sync::Mutex;
use std::sync::OnceLock;
use std::sync::atomic::AtomicBool;
use std::sync::atomic::AtomicUsize;
use std::sync::atomic::Ordering;
use std::thread::JoinHandle;
use std::time::Duration;
use std::time::SystemTime;

use cxx::KjException;
use cxx::KjExceptionType;
use futures::FutureExt;
use futures::StreamExt;
use futures::future::LocalBoxFuture;
use futures::stream::FuturesUnordered;
use kj::http::ConnectResponse;
use kj::http::ConnectSettings;
use kj::http::HeadersRef;
use kj::http::Method;
use kj::http::ServiceResponse;
use kj::io::AsyncInputStream;
use kj::io::AsyncIoStream;
use kj_hyper::client::Dialed;
use kj_hyper::server::Shutdown;
use kj_rs::KjOwn;
use tokio::sync::Semaphore;
use tokio::sync::mpsc;
use tokio::sync::oneshot;
use tokio::sync::watch;
use worker::AlarmResult;
use worker::CustomEvent;
use worker::CustomEventResult;
use worker::CxxWorkerInterface;
use worker::Interface;
use worker::ScheduledResult;
use workerd_capnp::config;
use workerd_capnp::socket;

use super::ActorIdentity;
use super::ActorKey;
use super::AlarmHub;
use super::HttpSpec;
use super::MultithreadRole;
use super::SocketSpec;
use super::TcpSpec;
use super::ThreadConfig;
use super::run_thread_server;
use super::spawn_with_logger;
use super::transfer::StdAccepted;
use super::worker_for_actor;
use crate::Result;
use crate::actor::ActorNamespace;
use crate::bridge::ffi;
use crate::channels::ActorIdHandle;
use crate::channels::Channel;
use crate::channels::PendingToken;
use crate::channels::Persistent;
use crate::channels::RequestMetadata;
use crate::channels::TokenUsage;
use crate::channels::WorkerInterface;
use crate::channels::attach;
use crate::cluster::Count;
use crate::cluster::Deadlines;
use crate::config::Factory;
use crate::config::Server;
use crate::config::capnp_error;
use crate::listen;
use crate::listen::HttpSocket;
use crate::listen::ListenContext;
use crate::listen::StreamListener;
use crate::listen::TcpTls;
use crate::listen::loopback::LoopbackStream;
use crate::services::not_transferable;
use crate::services::rewriter::HttpRewriter;
use crate::tasks::TaskHandle;

/// Capacity of each worker thread's accepted-connection channel.
const CONN_CHANNEL_CAPACITY: usize = 256;

/// Capacity of each worker thread's command channel (alarms, evictions, handoff).
const CMD_CHANNEL_CAPACITY: usize = 256;

/// Capacity of each worker thread's inter-thread `WorkerdDebugPort` loopback-port channel.
const PORT_CHANNEL_CAPACITY: usize = 256;

/// Backoff after a transient `accept()` or dispatch queue overload before retrying.
const ACCEPT_OVERLOAD_BACKOFF: Duration = Duration::from_millis(50);

/// Grace period for in-flight commands and Docker container cleanup on a worker thread at shutdown.
const WORKER_SHUTDOWN_GRACE: Duration = Duration::from_secs(5);

/// Minimum window reserved for healthy worker threads to wake from `ShutdownSignal::Shutdown` and
/// complete V8/KJ/SQLite teardown before a deadline-bounded join leaves wedged threads behind.
const WORKER_JOIN_GRACE: Duration = Duration::from_millis(250);

/// Maximum time `abort_and_join` waits for worker threads to finish fast teardown before leaving a
/// wedged thread behind.
const WORKER_ABORT_JOIN_GRACE: Duration = Duration::from_secs(1);

/// How [`WorkerPool::drain_connections`] handles in-flight HTTP(S)/TCP connections.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum ShutdownMode {
    /// Wait for in-flight connections to finish draining.
    Graceful,
    /// Wait for in-flight connections until the deadline (cluster `connections` deadline), then
    /// drop remaining connections so the process exits within `stopTimeoutMs`.
    GracefulUntil(tokio::time::Instant),
    /// Cancel in-flight connections immediately so a fatal listener error cannot hang process exit
    /// on a long-lived raw TCP connection.
    Abort,
}

#[derive(Clone, Copy)]
enum ShutdownSignal {
    Running,
    Shutdown(Option<tokio::time::Instant>),
}

impl ShutdownSignal {
    fn deadline(self) -> Option<tokio::time::Instant> {
        match self {
            Self::Running => None,
            Self::Shutdown(deadline) => deadline,
        }
    }
}

struct LoopSessionInner {
    client: KjOwn<ffi::RpcClient>,
    down: Cell<bool>,
}

struct LoopSession {
    inner: Rc<LoopSessionInner>,
    /// Cancels the disconnect watcher on the next KJ loop turn when cleared at shutdown.
    _watch: TaskHandle,
}

impl LoopSession {
    fn open(factory: &Factory, stream: LoopbackStream) -> Self {
        let client = ffi::new_rpc_client(factory.raw(), Dialed::from(stream).into_kj());
        let inner = Rc::new(LoopSessionInner {
            client,
            down: Cell::new(false),
        });
        let watched = Rc::clone(&inner);
        let watch = factory.spawn(async move {
            let _ = ffi::rpc_client_on_disconnect(&watched.client).await;
            watched.down.set(true);
        });
        Self {
            inner,
            _watch: watch,
        }
    }
}

/// Per-thread table of persistent outbound `WorkerdDebugPort` loopback sessions to each peer
/// worker thread (keyed by `(worker_id, origin)`) and to the coordinator (for `cache` services).
#[derive(Default)]
pub struct LoopSessions {
    workers: RefCell<HashMap<(usize, ffi::LoopOrigin), LoopSession>>,
    coordinator: RefCell<Option<LoopSession>>,
}

impl LoopSessions {
    #[must_use]
    pub fn new() -> Self {
        Self::default()
    }

    fn worker(
        &self,
        factory: &Factory,
        pool: &WorkerPool,
        worker_id: usize,
        origin: ffi::LoopOrigin,
    ) -> Result<Rc<LoopSessionInner>> {
        let key = (worker_id, origin);
        {
            let mut workers = self.workers.borrow_mut();
            if let Some(session) = workers.get(&key) {
                if !session.inner.down.get() {
                    return Ok(Rc::clone(&session.inner));
                }
                workers.remove(&key);
            }
        }
        let (client_stream, server_stream) = LoopbackStream::pair();
        pool.open_loop_port(worker_id, origin, server_stream)?;
        let session = LoopSession::open(factory, client_stream);
        let inner = Rc::clone(&session.inner);
        self.workers.borrow_mut().insert(key, session);
        Ok(inner)
    }

    fn coordinator(&self, factory: &Factory, alarm_hub: &AlarmHub) -> Result<Rc<LoopSessionInner>> {
        {
            let mut slot = self.coordinator.borrow_mut();
            if let Some(session) = slot.as_ref() {
                if !session.inner.down.get() {
                    return Ok(Rc::clone(&session.inner));
                }
                *slot = None;
            }
        }
        let (client_stream, server_stream) = LoopbackStream::pair();
        alarm_hub.open_loop_port(server_stream)?;
        let session = LoopSession::open(factory, client_stream);
        let inner = Rc::clone(&session.inner);
        *self.coordinator.borrow_mut() = Some(session);
        Ok(inner)
    }

    /// Drops all cached outbound loop sessions and cancels their disconnect watchers so loopback
    /// streams close cleanly before thread teardown.
    pub fn clear(&self) {
        self.workers.borrow_mut().clear();
        *self.coordinator.borrow_mut() = None;
    }
}

/// RAII guard tracking one accepted HTTP(S)/TCP connection assigned to a worker thread.
struct ActiveGuard(Arc<AtomicUsize>);

impl ActiveGuard {
    fn acquire(counter: &Arc<AtomicUsize>) -> Self {
        counter.fetch_add(1, Ordering::AcqRel);
        Self(Arc::clone(counter))
    }
}

impl Drop for ActiveGuard {
    fn drop(&mut self) {
        self.0.fetch_sub(1, Ordering::AcqRel);
    }
}

/// Ensures every spawned worker thread signals connection-drain completion exactly once, even if
/// it exits early during startup.
struct DrainedGuard(Option<watch::Sender<usize>>);

impl DrainedGuard {
    fn signal(&mut self) {
        if let Some(tx) = self.0.take() {
            tx.send_modify(|count| *count += 1);
        }
    }
}

impl Drop for DrainedGuard {
    fn drop(&mut self) {
        self.signal();
    }
}

struct PendingConnection {
    socket_index: usize,
    accepted: StdAccepted,
    active: ActiveGuard,
}

enum WorkerCommand {
    RunAlarm {
        key: ActorKey,
        identity: ActorIdentity,
        scheduled_time: SystemTime,
        retry_count: u32,
        reply: oneshot::Sender<Result<AlarmResult>>,
    },
    AbandonAlarm {
        key: ActorKey,
        identity: ActorIdentity,
        scheduled_time: SystemTime,
        reply: oneshot::Sender<Result<Option<SystemTime>>>,
    },
    Evict {
        key: ActorKey,
        identity: ActorIdentity,
        hibernate: bool,
        reply: oneshot::Sender<Result<()>>,
    },
    HandOff {
        deadlines: Deadlines,
        slots: Arc<Semaphore>,
        reply: oneshot::Sender<bool>,
    },
}

struct WorkerSlot {
    conn_tx: mpsc::Sender<PendingConnection>,
    cmd_tx: mpsc::Sender<WorkerCommand>,
    port_tx: mpsc::Sender<(ffi::LoopOrigin, LoopbackStream)>,
    active: Arc<AtomicUsize>,
}

/// Fixed-size pool of `N` worker threads, each running replicated Workers and owning the Durable
/// Object instances hashed to its worker index.
pub struct WorkerPool {
    worker_count: usize,
    workers: OnceLock<Vec<WorkerSlot>>,
    handles: Mutex<Vec<JoinHandle<()>>>,
    shutting_down: AtomicBool,
    drain_tx: watch::Sender<Option<ShutdownMode>>,
    drained_tx: watch::Sender<usize>,
    shutdown_tx: watch::Sender<ShutdownSignal>,
    /// Populated if any worker thread exits or panics while `shutting_down` is false, so the
    /// coordinator fails the server immediately instead of continuing with dead Durable Object
    /// shards.
    worker_failed_tx: watch::Sender<Option<String>>,
    /// Serializes shutdown joins so concurrent or repeated calls wait for all worker joins to
    /// complete.
    shutdown_lock: Mutex<()>,
}

impl WorkerPool {
    #[must_use]
    pub fn new(worker_count: usize) -> Arc<Self> {
        let (drain_tx, _) = watch::channel(None);
        let (drained_tx, _) = watch::channel(0);
        let (shutdown_tx, _) = watch::channel(ShutdownSignal::Running);
        let (worker_failed_tx, _) = watch::channel(None);
        Arc::new(Self {
            worker_count: worker_count.max(1),
            workers: OnceLock::new(),
            handles: Mutex::new(Vec::new()),
            shutting_down: AtomicBool::new(false),
            drain_tx,
            drained_tx,
            shutdown_tx,
            worker_failed_tx,
            shutdown_lock: Mutex::new(()),
        })
    }

    #[must_use]
    pub fn worker_count(&self) -> usize {
        self.worker_count
    }

    #[must_use]
    pub fn is_shutting_down(&self) -> bool {
        self.shutting_down.load(Ordering::Acquire)
    }

    fn record_worker_failure(&self, reason: String) {
        if self.is_shutting_down() {
            return;
        }
        self.worker_failed_tx.send_if_modified(|slot| {
            if slot.is_none() {
                *slot = Some(reason);
                true
            } else {
                false
            }
        });
    }

    /// Supervises all worker threads for the lifetime of the server, resolving `Ok(())` once
    /// `draining` flips to `true` or failing immediately if any worker thread exits unexpectedly.
    pub async fn supervise_workers(
        self: Arc<Self>,
        mut draining: watch::Receiver<bool>,
    ) -> Result<()> {
        let mut failed = self.worker_failed_tx.subscribe();
        let mut drained = std::pin::pin!(
            async move {
                let _ = draining.wait_for(|d| *d).await;
            }
            .fuse()
        );
        let mut failure = std::pin::pin!(
            async {
                let _ = failed.wait_for(Option::is_some).await;
                failed.borrow().clone()
            }
            .fuse()
        );
        futures::select_biased! {
            () = drained => Ok(()),
            reason = failure => {
                if self.is_shutting_down() {
                    Ok(())
                } else {
                    Err(kj::failed!(
                        "{}",
                        reason.unwrap_or_else(|| "a worker thread exited unexpectedly".to_owned())
                    ))
                }
            }
        }
    }

    #[must_use]
    pub fn worker_for(&self, service: &str, class_name: &str, key: &str) -> usize {
        worker_for_actor(service, class_name, key, self.worker_count)
    }

    /// Spawns all `N` fixed worker threads once the coordinator has validated the config and bound
    /// its sockets, and waits for every worker to initialize its factory, server, and sockets
    /// before returning. If any worker fails to initialize, aborts and joins the pool and returns
    /// that error.
    pub async fn start(self: &Arc<Self>, config: &Arc<ThreadConfig>) -> Result<()> {
        let mut slots = Vec::with_capacity(self.worker_count);
        let mut handles = Vec::with_capacity(self.worker_count);
        let mut ready_rxs = Vec::with_capacity(self.worker_count);
        for worker_id in 0..self.worker_count {
            let (conn_tx, conn_rx) = mpsc::channel(CONN_CHANNEL_CAPACITY);
            let (cmd_tx, cmd_rx) = mpsc::channel(CMD_CHANNEL_CAPACITY);
            let (port_tx, port_rx) = mpsc::channel(PORT_CHANNEL_CAPACITY);
            let (ready_tx, ready_rx) = oneshot::channel();
            let active = Arc::new(AtomicUsize::new(0));
            let args = WorkerThreadArgs {
                config: Arc::clone(config),
                worker_id,
                worker_count: self.worker_count,
                channels: WorkerChannels {
                    conns: conn_rx,
                    cmds: cmd_rx,
                    ports: port_rx,
                    drain: self.drain_tx.subscribe(),
                    shutdown: self.shutdown_tx.subscribe(),
                },
                drained: DrainedGuard(Some(self.drained_tx.clone())),
            };
            let handle = match spawn_with_logger(format!("workerd-worker-{worker_id}"), move || {
                run_worker_thread(args, ready_tx);
            }) {
                Ok(handle) => handle,
                Err(error) => {
                    *self
                        .handles
                        .lock()
                        .unwrap_or_else(std::sync::PoisonError::into_inner) = handles;
                    let pool = Arc::clone(self);
                    let _ = tokio::task::spawn_blocking(move || pool.abort_and_join()).await;
                    return Err(error);
                }
            };
            slots.push(WorkerSlot {
                conn_tx,
                cmd_tx,
                port_tx,
                active,
            });
            handles.push(handle);
            ready_rxs.push((worker_id, ready_rx));
        }
        let _ = self.workers.set(slots);
        *self
            .handles
            .lock()
            .unwrap_or_else(std::sync::PoisonError::into_inner) = handles;
        let mut first_error = None;
        for (worker_id, ready_rx) in ready_rxs {
            let result = match ready_rx.await {
                Ok(result) => result,
                Err(_) => Err(kj::failed!(
                    "worker thread {worker_id} exited before finishing initialization"
                )),
            };
            if let Err(error) = result
                && first_error.is_none()
            {
                first_error = Some(error);
            }
        }
        if let Some(error) = first_error {
            let pool = Arc::clone(self);
            let _ = tokio::task::spawn_blocking(move || pool.abort_and_join()).await;
            return Err(error);
        }
        Ok(())
    }

    fn dispatch_connection(&self, socket_index: usize, mut accepted: StdAccepted) -> Result<()> {
        if self.shutting_down.load(Ordering::Acquire) {
            return Ok(());
        }
        let Some(workers) = self.workers.get() else {
            return Err(kj::failed!("multithreaded worker pool is not started"));
        };
        let mut candidates: Vec<(usize, usize)> = workers
            .iter()
            .enumerate()
            .filter(|(_, slot)| !slot.conn_tx.is_closed())
            .map(|(idx, slot)| (slot.active.load(Ordering::Acquire), idx))
            .collect();
        if candidates.is_empty() {
            return Err(kj::disconnected!("all worker threads have exited"));
        }
        candidates.sort_unstable_by_key(|&(load, _)| load);

        let mut any_full = false;
        for (_, idx) in candidates {
            let slot = &workers[idx];
            let active = ActiveGuard::acquire(&slot.active);
            match slot.conn_tx.try_send(PendingConnection {
                socket_index,
                accepted,
                active,
            }) {
                Ok(()) => return Ok(()),
                Err(mpsc::error::TrySendError::Full(pending)) => {
                    accepted = pending.accepted;
                    any_full = true;
                }
                Err(mpsc::error::TrySendError::Closed(pending)) => {
                    accepted = pending.accepted;
                }
            }
        }
        if any_full {
            Err(kj::overloaded!(
                "all worker connection dispatch queues are full"
            ))
        } else {
            Err(kj::disconnected!("all worker threads have exited"))
        }
    }

    fn open_loop_port(
        &self,
        worker_id: usize,
        origin: ffi::LoopOrigin,
        stream: LoopbackStream,
    ) -> Result<()> {
        if self.is_shutting_down() {
            return Err(kj::disconnected!("Server shutting down."));
        }
        let Some(slot) = self
            .workers
            .get()
            .and_then(|workers| workers.get(worker_id))
        else {
            return Err(kj::failed!("multithreaded worker pool is not started"));
        };
        match slot.port_tx.try_send((origin, stream)) {
            Ok(()) => Ok(()),
            Err(mpsc::error::TrySendError::Full(_)) => {
                Err(kj::overloaded!("worker loop-port queue is full."))
            }
            Err(mpsc::error::TrySendError::Closed(_)) => {
                Err(kj::disconnected!("worker thread has exited."))
            }
        }
    }

    async fn send_command(&self, worker_id: usize, cmd: WorkerCommand) -> Result<()> {
        if self.is_shutting_down() {
            return Err(kj::disconnected!("Server shutting down."));
        }
        let Some(tx) = self
            .workers
            .get()
            .and_then(|workers| workers.get(worker_id))
            .map(|slot| slot.cmd_tx.clone())
        else {
            return Err(kj::failed!("multithreaded worker pool is not started"));
        };
        tx.send(cmd)
            .await
            .map_err(|_| kj::disconnected!("worker thread has exited."))
    }

    /// Returns a channel that routes requests for `(namespace, id)` to its owning worker thread
    /// over a persistent multiplexed `WorkerdDebugPort` session.
    pub fn actor_channel(
        self: &Arc<Self>,
        namespace: &ActorNamespace,
        id: KjOwn<ActorIdHandle>,
        persistent: Persistent,
        origin: ffi::LoopOrigin,
        peer_session: Option<Rc<Count>>,
        sessions: &Rc<LoopSessions>,
    ) -> Rc<dyn Channel> {
        let key = ffi::actor_id_key(&id);
        let worker_id = self.worker_for(namespace.service(), namespace.class_name(), &key);
        let channel = ThreadRoutedActorChannel {
            namespace: namespace.weak(),
            pool: Arc::clone(self),
            sessions: Rc::clone(sessions),
            worker_id,
            key: ActorKey {
                service: namespace.service().to_owned(),
                class_name: namespace.class_name().to_owned(),
                key,
            },
            id,
            persistent,
            origin,
            peer_session,
            stub: RefCell::new(None),
        };
        // Eagerly pipeline `getActor` on the persistent session when the pool is running so
        // distinct stubs created before an abort bind to the same container in FIFO order,
        // matching single-threaded `ActorNamespace::channel_for`.
        if let Ok(stub) = channel.open_stub(namespace) {
            *channel.stub.borrow_mut() = Some(stub);
        }
        Rc::new(channel)
    }

    /// Returns a `worker::Interface` that runs or abandons an alarm on the actor's owning worker
    /// thread.
    pub fn alarm_interface(
        self: &Arc<Self>,
        namespace: &ActorNamespace,
        id: &ActorIdHandle,
    ) -> Box<dyn Interface> {
        let key = ActorKey {
            service: namespace.service().to_owned(),
            class_name: namespace.class_name().to_owned(),
            key: ffi::actor_id_key(id),
        };
        let worker_id = self.worker_for(&key.service, &key.class_name, &key.key);
        let identity = ActorIdentity::from_namespace(namespace, id);
        Box::new(ThreadRoutedAlarmInterface {
            pool: Arc::clone(self),
            worker_id,
            key,
            identity,
        })
    }

    /// Hands off every running clustered Durable Object across all `N` worker threads in parallel.
    ///
    /// Shares `slots` across every worker thread and returns whether every worker stopped all its
    /// objects before `deadlines.release`.
    pub async fn hand_off_all(&self, deadlines: Deadlines, slots: &Arc<Semaphore>) -> bool {
        let Some(workers) = self.workers.get() else {
            return true;
        };
        let batch: Vec<_> = workers
            .iter()
            .map(|slot| {
                let tx = slot.cmd_tx.clone();
                let slots = Arc::clone(slots);
                async move {
                    let (reply, rx) = oneshot::channel();
                    if tx
                        .send(WorkerCommand::HandOff {
                            deadlines,
                            slots,
                            reply,
                        })
                        .await
                        .is_err()
                    {
                        return false;
                    }
                    rx.await.unwrap_or(false)
                }
            })
            .collect();
        tokio::time::timeout_at(deadlines.release, futures::future::join_all(batch))
            .await
            .is_ok_and(|results| results.into_iter().all(|stopped| stopped))
    }

    /// Stops accepting new HTTP(S)/TCP connections on every worker thread and waits for their
    /// in-flight connections to finish according to `mode`, while keeping Durable Objects and
    /// inter-thread RPC ports alive.
    pub async fn drain_connections(&self, mode: ShutdownMode) {
        let Some(workers) = self.workers.get() else {
            return;
        };
        let total = workers.len();
        self.drain_tx.send_replace(Some(mode));
        let mut rx = self.drained_tx.subscribe();
        let _ = rx.wait_for(|count| *count >= total).await;
    }

    /// Signals every worker thread to drop in-flight connections immediately.
    pub fn abort_connections(&self) {
        self.drain_tx.send_replace(Some(ShutdownMode::Abort));
    }

    /// Signals every worker thread to shut down (bounding remaining command, container cleanup,
    /// and thread joins to `deadline` when provided).
    ///
    /// Reserves [`WORKER_JOIN_GRACE`] ahead of `deadline` for worker thread teardown and applies
    /// [`WORKER_JOIN_GRACE`] as a floor on the join deadline so healthy worker threads still finish
    /// V8/KJ/SQLite teardown even when `deadline` has already elapsed.
    pub fn shutdown_until(&self, deadline: Option<tokio::time::Instant>) {
        let Some(stop) = deadline else {
            self.shutdown_with_deadlines(None, None);
            return;
        };
        let now_tokio = tokio::time::Instant::now();
        let now_std = std::time::Instant::now();
        let worker_deadline = stop.checked_sub(WORKER_JOIN_GRACE).unwrap_or(now_tokio);
        let join_deadline = stop.into_std().max(now_std + WORKER_JOIN_GRACE);
        self.shutdown_with_deadlines(Some(worker_deadline), Some(join_deadline));
    }

    /// Aborts in-flight connections immediately and joins all worker threads without waiting on
    /// graceful command or container grace periods (used by `MultithreadRuntime::drop` on early
    /// error or `--watch` cancellation).
    pub fn abort_and_join(&self) {
        self.abort_connections();
        self.shutdown_with_deadlines(
            Some(tokio::time::Instant::now()),
            Some(std::time::Instant::now() + WORKER_ABORT_JOIN_GRACE),
        );
    }

    fn shutdown_with_deadlines(
        &self,
        worker_deadline: Option<tokio::time::Instant>,
        join_deadline: Option<std::time::Instant>,
    ) {
        self.shutting_down.store(true, Ordering::Release);
        self.shutdown_tx
            .send_replace(ShutdownSignal::Shutdown(worker_deadline));
        let _guard = self
            .shutdown_lock
            .lock()
            .unwrap_or_else(std::sync::PoisonError::into_inner);
        let handles = std::mem::take(
            &mut *self
                .handles
                .lock()
                .unwrap_or_else(std::sync::PoisonError::into_inner),
        );
        for handle in handles {
            match join_deadline {
                Some(until) => {
                    while !handle.is_finished() && std::time::Instant::now() < until {
                        std::thread::sleep(Duration::from_millis(1));
                    }
                    if handle.is_finished() {
                        let _ = handle.join();
                    } else {
                        tracing::warn!("leaving wedged worker thread behind at shutdown deadline");
                    }
                }
                None => {
                    let _ = handle.join();
                }
            }
        }
    }
}

/// Thread-local handle for one bound stream socket on a worker thread.
enum LocalSocket {
    Http(Rc<HttpSocket>),
    Tcp {
        channel: Rc<dyn Channel>,
        tls: Option<TcpTls>,
        authority: Rc<String>,
    },
}

fn build_local_sockets(
    factory: &Factory,
    server: &Server,
    specs: &[SocketSpec],
) -> Result<Vec<LocalSocket>> {
    let message = factory.config()?;
    let config = message.get_root::<config::Reader>().map_err(capnp_error)?;
    let raw_sockets = config.get_sockets().map_err(capnp_error)?;
    let mut local = Vec::with_capacity(specs.len());
    for spec in specs {
        match spec {
            SocketSpec::Http(HttpSpec {
                designator,
                config_index,
                physical_protocol,
                tls,
            }) => {
                let sock = raw_sockets.get(*config_index);
                let options = match sock.which() {
                    Ok(socket::Which::Http(opts)) => opts.map_err(capnp_error)?,
                    Ok(socket::Which::Https(https)) => https.get_options().map_err(capnp_error)?,
                    _ => return Err(kj::failed!("socket spec mismatch for HTTP socket")),
                };
                local.push(LocalSocket::Http(Rc::new(HttpSocket {
                    channel: server.lookup(designator),
                    rewriter: Rc::new(HttpRewriter::new(options)?),
                    physical_protocol,
                    tls: tls.clone(),
                })));
            }
            SocketSpec::Tcp(TcpSpec {
                designator,
                tls,
                authority,
            }) => {
                local.push(LocalSocket::Tcp {
                    channel: server.lookup(designator),
                    tls: tls.clone(),
                    authority: Rc::new(authority.clone()),
                });
            }
        }
    }
    Ok(local)
}

struct WorkerChannels {
    conns: mpsc::Receiver<PendingConnection>,
    cmds: mpsc::Receiver<WorkerCommand>,
    ports: mpsc::Receiver<(ffi::LoopOrigin, LoopbackStream)>,
    drain: watch::Receiver<Option<ShutdownMode>>,
    shutdown: watch::Receiver<ShutdownSignal>,
}

struct WorkerThreadArgs {
    config: Arc<ThreadConfig>,
    worker_id: usize,
    worker_count: usize,
    channels: WorkerChannels,
    drained: DrainedGuard,
}

/// Records an unexpected worker exit (including a panic) on the pool so the coordinator fails the
/// server instead of continuing with a dead Durable Object shard.
struct WorkerExitGuard {
    pool: Arc<WorkerPool>,
    worker_id: usize,
}

impl Drop for WorkerExitGuard {
    fn drop(&mut self) {
        self.pool.record_worker_failure(format!(
            "worker thread {} exited unexpectedly",
            self.worker_id
        ));
    }
}

fn send_ready(slot: &Mutex<Option<oneshot::Sender<Result<()>>>>, result: Result<()>) {
    let tx = slot
        .lock()
        .unwrap_or_else(std::sync::PoisonError::into_inner)
        .take();
    if let Some(tx) = tx {
        let _ = tx.send(result);
    }
}

fn run_worker_thread(args: WorkerThreadArgs, ready: oneshot::Sender<Result<()>>) {
    let worker_id = args.worker_id;
    let pool = Arc::clone(&args.config.pool);
    let _exit_guard = WorkerExitGuard {
        pool: Arc::clone(&pool),
        worker_id,
    };
    let ready = Arc::new(Mutex::new(Some(ready)));
    if let Err(error) = run_worker_thread_inner(args, Arc::clone(&ready)) {
        let message = format!("worker thread {worker_id} failed: {}", error.description());
        tracing::error!("{message}");
        pool.record_worker_failure(message);
        send_ready(&ready, Err(error));
    }
}

struct WorkerState {
    factory: Rc<Factory>,
    server: Rc<Server>,
    context: Rc<ListenContext>,
    sockets: Rc<Vec<LocalSocket>>,
    settings: Rc<kj_hyper::server::ServerSettings>,
    http_shutdown: Rc<Shutdown>,
    in_flight_conns: FuturesUnordered<LocalBoxFuture<'static, ()>>,
    in_flight_cmds: FuturesUnordered<LocalBoxFuture<'static, ()>>,
    loop_ports: FuturesUnordered<LocalBoxFuture<'static, ()>>,
    conns_draining: bool,
    last_drain_mode: Option<ShutdownMode>,
    conn_deadline: Option<Pin<Box<tokio::time::Sleep>>>,
    drained: DrainedGuard,
}

impl WorkerState {
    fn spawn_connection(&self, work: PendingConnection) {
        let context = Rc::clone(&self.context);
        let sockets = Rc::clone(&self.sockets);
        let settings = Rc::clone(&self.settings);
        let shutdown = Rc::clone(&self.http_shutdown);
        self.in_flight_conns.push(Box::pin(async move {
            let PendingConnection {
                socket_index,
                accepted,
                active,
            } = work;
            serve_connection(
                &context,
                &sockets,
                &settings,
                &shutdown,
                socket_index,
                accepted,
            )
            .await;
            drop(active);
        }));
    }

    fn begin_conn_drain(
        &mut self,
        mode: ShutdownMode,
        conn_rx: &mut mpsc::Receiver<PendingConnection>,
    ) {
        self.last_drain_mode = Some(mode);
        if !self.conns_draining {
            self.conns_draining = true;
            conn_rx.close();
            if !matches!(mode, ShutdownMode::Abort) {
                while let Ok(work) = conn_rx.try_recv() {
                    self.spawn_connection(work);
                }
            }
            self.http_shutdown.shutdown();
        }
        match mode {
            ShutdownMode::Abort => {
                self.in_flight_conns.clear();
                self.conn_deadline = None;
                self.drained.signal();
            }
            ShutdownMode::Graceful => {
                if self.in_flight_conns.is_empty() {
                    self.drained.signal();
                }
            }
            ShutdownMode::GracefulUntil(deadline) => {
                if self.in_flight_conns.is_empty() {
                    self.conn_deadline = None;
                    self.drained.signal();
                } else {
                    self.conn_deadline = Some(Box::pin(tokio::time::sleep_until(deadline)));
                }
            }
        }
    }

    fn spawn_loop_port(&self, origin: ffi::LoopOrigin, stream: LoopbackStream) {
        let factory = Rc::clone(&self.factory);
        self.loop_ports.push(Box::pin(async move {
            let kj_stream = Dialed::from(stream).into_kj();
            if let Err(error) =
                ffi::factory_accept_loop_port(factory.raw(), kj_stream, origin).await
            {
                listen::log_connection_error("inter-thread loop RPC session failed", &error.into());
            }
        }));
    }

    fn dispatch_command(&self, cmd: WorkerCommand) {
        match cmd {
            WorkerCommand::RunAlarm {
                key,
                identity,
                scheduled_time,
                retry_count,
                reply,
            } => {
                self.dispatch_alarm(&key, identity, reply, move |mut worker| async move {
                    worker
                        .run_alarm(&scheduled_time, retry_count)
                        .await
                        .map_err(crate::Error::from)
                });
            }
            WorkerCommand::AbandonAlarm {
                key,
                identity,
                scheduled_time,
                reply,
            } => {
                self.dispatch_alarm(&key, identity, reply, move |mut worker| async move {
                    worker
                        .abandon_alarm(&scheduled_time)
                        .await
                        .map_err(crate::Error::from)
                });
            }
            WorkerCommand::Evict {
                key,
                identity,
                hibernate,
                reply,
            } => {
                let Some(namespace) = self.lookup_namespace(&key) else {
                    let _ = reply.send(Err(kj::failed!(
                        "Durable Object namespace {}/{} not found",
                        key.service,
                        key.class_name
                    )));
                    return;
                };
                self.in_flight_cmds.push(Box::pin(async move {
                    let result = match identity.to_handle() {
                        Ok(id) => namespace.local_evict_for_test(id, hibernate).await,
                        Err(error) => Err(error),
                    };
                    let _ = reply.send(result);
                }));
            }
            WorkerCommand::HandOff {
                deadlines,
                slots,
                reply,
            } => {
                let namespaces: Vec<_> = self
                    .server
                    .services()
                    .filter_map(|(_, service)| service.as_worker())
                    .flat_map(|worker| worker.namespaces())
                    .map(|(_, ns)| ns)
                    .filter(|ns| ns.cluster().is_some())
                    .collect();
                self.in_flight_cmds.push(Box::pin(async move {
                    let stopped = crate::actor::hand_off_all(&namespaces, deadlines, &slots).await;
                    let _ = reply.send(stopped);
                }));
            }
        }
    }

    fn lookup_namespace(&self, key: &ActorKey) -> Option<Rc<ActorNamespace>> {
        self.server
            .worker(&key.service)
            .and_then(|worker| worker.namespace(&key.class_name))
    }

    fn dispatch_alarm<T, F, Fut>(
        &self,
        key: &ActorKey,
        identity: ActorIdentity,
        reply: oneshot::Sender<Result<T>>,
        run: F,
    ) where
        T: 'static,
        F: FnOnce(CxxWorkerInterface) -> Fut + 'static,
        Fut: std::future::Future<Output = Result<T>> + 'static,
    {
        let Some(namespace) = self.lookup_namespace(key) else {
            let _ = reply.send(Err(kj::failed!(
                "Durable Object namespace {}/{} not found",
                key.service,
                key.class_name
            )));
            return;
        };
        self.in_flight_cmds.push(Box::pin(async move {
            let result = async {
                let id = identity.to_handle()?;
                let worker = CxxWorkerInterface::new(namespace.actor_for_alarm_local(id)?);
                run(worker).await
            }
            .await;
            let _ = reply.send(result);
        }));
    }
}

enum WorkerEvent {
    Shutdown(Option<tokio::time::Instant>),
    DrainConns(ShutdownMode),
    ConnDeadline,
    ConnDone,
    CmdDone,
    PortDone,
    Connection(Option<PendingConnection>),
    Command(Option<WorkerCommand>),
    LoopPort(Option<(ffi::LoopOrigin, LoopbackStream)>),
}

async fn next_worker_event(state: &mut WorkerState, channels: &mut WorkerChannels) -> WorkerEvent {
    let mut shutdown = std::pin::pin!(
        async {
            let _ = channels
                .shutdown
                .wait_for(|signal| matches!(signal, ShutdownSignal::Shutdown(_)))
                .await;
            channels.shutdown.borrow().deadline()
        }
        .fuse()
    );
    let mut drain = std::pin::pin!(
        async {
            loop {
                let mode = *channels.drain.borrow_and_update();
                if let Some(mode) = mode
                    && Some(mode) != state.last_drain_mode
                {
                    return mode;
                }
                if channels.drain.changed().await.is_err() {
                    std::future::pending::<()>().await;
                }
            }
        }
        .fuse()
    );
    let mut conn_deadline = std::pin::pin!(
        async {
            match state.conn_deadline.as_mut() {
                Some(sleep) => sleep.as_mut().await,
                None => std::future::pending().await,
            }
        }
        .fuse()
    );
    let mut conn_done = std::pin::pin!(
        async {
            if state.in_flight_conns.is_empty() {
                std::future::pending::<()>().await;
            } else {
                state.in_flight_conns.next().await;
            }
        }
        .fuse()
    );
    let mut cmd_done = std::pin::pin!(
        async {
            if state.in_flight_cmds.is_empty() {
                std::future::pending::<()>().await;
            } else {
                state.in_flight_cmds.next().await;
            }
        }
        .fuse()
    );
    let mut port_done = std::pin::pin!(
        async {
            if state.loop_ports.is_empty() {
                std::future::pending::<()>().await;
            } else {
                state.loop_ports.next().await;
            }
        }
        .fuse()
    );
    let mut recv_conn = std::pin::pin!(
        async {
            if state.conns_draining {
                std::future::pending().await
            } else {
                channels.conns.recv().await
            }
        }
        .fuse()
    );
    let mut recv_port = std::pin::pin!(channels.ports.recv().fuse());
    let mut recv_cmd = std::pin::pin!(channels.cmds.recv().fuse());
    futures::select_biased! {
        deadline = shutdown => WorkerEvent::Shutdown(deadline),
        mode = drain => WorkerEvent::DrainConns(mode),
        () = conn_deadline => WorkerEvent::ConnDeadline,
        () = conn_done => WorkerEvent::ConnDone,
        () = cmd_done => WorkerEvent::CmdDone,
        () = port_done => WorkerEvent::PortDone,
        port = recv_port => WorkerEvent::LoopPort(port),
        cmd = recv_cmd => WorkerEvent::Command(cmd),
        conn = recv_conn => WorkerEvent::Connection(conn),
    }
}

async fn drive_worker_loop(
    state: &mut WorkerState,
    channels: &mut WorkerChannels,
) -> Option<tokio::time::Instant> {
    loop {
        match next_worker_event(state, channels).await {
            WorkerEvent::Shutdown(deadline) => return deadline,
            WorkerEvent::DrainConns(mode) => state.begin_conn_drain(mode, &mut channels.conns),
            WorkerEvent::ConnDeadline => {
                state.in_flight_conns.clear();
                state.conn_deadline = None;
                state.drained.signal();
            }
            WorkerEvent::ConnDone => {
                if state.conns_draining && state.in_flight_conns.is_empty() {
                    state.conn_deadline = None;
                    state.drained.signal();
                }
            }
            WorkerEvent::CmdDone | WorkerEvent::PortDone => {}
            WorkerEvent::Connection(Some(work)) => state.spawn_connection(work),
            WorkerEvent::Connection(None) => {
                state.begin_conn_drain(ShutdownMode::Graceful, &mut channels.conns);
            }
            WorkerEvent::LoopPort(Some((origin, stream))) => state.spawn_loop_port(origin, stream),
            WorkerEvent::Command(Some(cmd)) => state.dispatch_command(cmd),
            WorkerEvent::Command(None) | WorkerEvent::LoopPort(None) => {
                return channels.shutdown.borrow().deadline();
            }
        }
    }
}

/// Drains buffered and in-flight worker commands until `deadline` while continuing to drive
/// `loop_ports` so commands that depend on inter-thread RPC sessions can finish without deadlocking.
async fn drain_worker_commands(
    state: &mut WorkerState,
    cmd_rx: &mut mpsc::Receiver<WorkerCommand>,
    port_rx: &mut mpsc::Receiver<(ffi::LoopOrigin, LoopbackStream)>,
    deadline: tokio::time::Instant,
) {
    cmd_rx.close();
    port_rx.close();
    if tokio::time::Instant::now() >= deadline {
        return;
    }
    while let Ok((origin, stream)) = port_rx.try_recv() {
        state.spawn_loop_port(origin, stream);
    }
    while let Ok(cmd) = cmd_rx.try_recv() {
        state.dispatch_command(cmd);
    }
    if state.in_flight_cmds.is_empty() {
        return;
    }
    let _ = tokio::time::timeout_at(deadline, async {
        while !state.in_flight_cmds.is_empty() {
            let mut cmd_done = std::pin::pin!(state.in_flight_cmds.next().fuse());
            let mut port_done = std::pin::pin!(
                async {
                    if state.loop_ports.is_empty() {
                        std::future::pending::<()>().await;
                    } else {
                        state.loop_ports.next().await;
                    }
                }
                .fuse()
            );
            futures::select_biased! {
                _ = cmd_done => {}
                () = port_done => {}
            }
        }
    })
    .await;
}

fn run_worker_thread_inner(
    args: WorkerThreadArgs,
    ready: Arc<Mutex<Option<oneshot::Sender<Result<()>>>>>,
) -> Result<()> {
    let WorkerThreadArgs {
        config,
        worker_id,
        worker_count,
        mut channels,
        drained,
    } = args;
    let pool = Arc::clone(&config.pool);
    let alarm_hub = Arc::clone(&config.alarm_hub);
    run_thread_server(
        config,
        move |sessions| MultithreadRole::Worker {
            worker_id,
            worker_count,
            pool,
            alarm_hub,
            sessions,
        },
        move |factory, server, sessions, config| async move {
            let sockets = Rc::new(build_local_sockets(&factory, &server, &config.sockets)?);
            let settings = Rc::new(listen::http_server_settings());
            let http_shutdown = Rc::new(Shutdown::new());
            let context = Rc::new(ListenContext {
                factory: Rc::clone(&factory),
                draining: config.draining.clone(),
            });
            let loop_watch = start_worker_cluster_loops(&factory, &server, &config, worker_id);

            let mut drain_watch = config.draining.clone();
            let shutdown_on_drain = Rc::clone(&http_shutdown);
            factory.spawn_detached(async move {
                let _ = drain_watch.wait_for(|d| *d).await;
                shutdown_on_drain.shutdown();
            });

            send_ready(&ready, Ok(()));

            let mut state = WorkerState {
                factory: Rc::clone(&factory),
                server: Rc::clone(&server),
                context,
                sockets,
                settings,
                http_shutdown,
                in_flight_conns: FuturesUnordered::new(),
                in_flight_cmds: FuturesUnordered::new(),
                loop_ports: FuturesUnordered::new(),
                conns_draining: false,
                last_drain_mode: None,
                conn_deadline: None,
                drained,
            };

            let shutdown_deadline = drive_worker_loop(&mut state, &mut channels).await;

            state.in_flight_conns.clear();
            state.drained.signal();
            let deadline = shutdown_deadline
                .unwrap_or_else(|| tokio::time::Instant::now() + WORKER_SHUTDOWN_GRACE);
            drain_worker_commands(
                &mut state,
                &mut channels.cmds,
                &mut channels.ports,
                deadline,
            )
            .await;
            drop(state);
            sessions.clear();
            crate::run::stop_containers(&server, Some(deadline)).await;
            server.abort_all_actors(None);
            if config.pool.is_shutting_down()
                && let Some(watch) = loop_watch
            {
                watch.disarm();
            }
            Ok(())
        },
    )
}

fn start_worker_cluster_loops(
    factory: &Factory,
    server: &Server,
    config: &ThreadConfig,
    worker_id: usize,
) -> Option<cluster::LoopWatch> {
    let node = server.cluster()?;
    let cluster = Rc::clone(&node.cluster);
    factory.spawn_detached(async move { cluster.tier_loop().await });
    let shared = config.cluster.as_ref()?;
    match kj_rs_tokio::watch_progress(shared.beat) {
        Ok(progress) => shared.shared.watch(Box::new(move || progress.count())),
        Err(e) => {
            tracing::warn!("cluster: the lease thread cannot watch worker thread {worker_id}: {e}");
            None
        }
    }
}

async fn serve_connection(
    context: &Rc<ListenContext>,
    sockets: &[LocalSocket],
    settings: &Rc<kj_hyper::server::ServerSettings>,
    shutdown: &Rc<Shutdown>,
    socket_index: usize,
    accepted: StdAccepted,
) {
    let Some(socket) = sockets.get(socket_index) else {
        tracing::error!("unknown socket index {socket_index}");
        return;
    };
    let accepted = match accepted.into_accepted() {
        Ok(accepted) => accepted,
        Err(error) => {
            listen::log_connection_error("attaching connection to worker thread", &error);
            return;
        }
    };
    match socket {
        LocalSocket::Http(http) => {
            if let Err(error) = listen::serve_http_connection(
                Rc::clone(context),
                Rc::clone(http),
                Rc::clone(settings),
                Rc::clone(shutdown),
                accepted,
            )
            .await
            {
                listen::log_connection_error("HTTP connection failed", &error);
            }
        }
        LocalSocket::Tcp {
            channel,
            tls,
            authority,
        } => {
            if let Err(error) = listen::serve_tcp_connection(
                Rc::clone(context),
                Rc::clone(channel),
                tls.clone(),
                Rc::clone(authority),
                accepted,
            )
            .await
            {
                listen::log_connection_error("TCP connect() handler threw", &error);
            }
        }
    }
}

/// Runs an accept loop on the coordinator thread for one stream socket, handing every accepted
/// connection to `pool` to run on the least-loaded worker thread.
///
/// Transient `Overloaded` errors from `accept()` (such as `EMFILE` / `ENFILE`) back off briefly
/// and retry rather than crashing the server.
pub async fn accept_to_pool(
    listener: StreamListener,
    socket_index: usize,
    pool: Arc<WorkerPool>,
    mut draining: watch::Receiver<bool>,
) -> Result<()> {
    let mut drained = std::pin::pin!(
        async move {
            let _ = draining.wait_for(|d| *d).await;
        }
        .fuse()
    );
    loop {
        let mut accepting = std::pin::pin!(listener.accept().fuse());
        let accepted = match futures::select_biased! {
            () = drained => break,
            accepted = accepting => accepted,
        } {
            Ok(accepted) => accepted,
            Err(error) if error.exception_type() == KjExceptionType::Overloaded => {
                tracing::warn!(
                    "accept() overloaded, backing off briefly: {}",
                    error.description()
                );
                let mut backoff =
                    std::pin::pin!(tokio::time::sleep(ACCEPT_OVERLOAD_BACKOFF).fuse());
                futures::select_biased! {
                    () = drained => break,
                    () = backoff => continue,
                }
            }
            Err(error) => return Err(error),
        };
        match StdAccepted::from_accepted(accepted) {
            Ok(accepted) => {
                if let Err(error) = pool.dispatch_connection(socket_index, accepted) {
                    match error.exception_type() {
                        KjExceptionType::Overloaded => {
                            tracing::warn!(
                                "worker connection queues overloaded, backing off briefly: {}",
                                error.description()
                            );
                            let mut backoff =
                                std::pin::pin!(tokio::time::sleep(ACCEPT_OVERLOAD_BACKOFF).fuse());
                            futures::select_biased! {
                                () = drained => break,
                                () = backoff => {}
                            }
                        }
                        KjExceptionType::Disconnected => {
                            if pool.is_shutting_down() {
                                break;
                            }
                            return Err(error);
                        }
                        _ => {
                            listen::log_connection_error(
                                "dispatching connection to worker thread",
                                &error,
                            );
                        }
                    }
                }
            }
            Err(error) => {
                listen::log_connection_error("detaching accepted connection", &error);
            }
        }
    }
    Ok(())
}

/// A stub's channel to a Durable Object running on another worker thread.
///
/// Reuses the calling thread's persistent `WorkerdDebugPort` session to the target worker thread
/// and holds one pipelined `WorkerdBootstrap` capability per stub, preserving broken-stub
/// isolation after `ctx.abort()`, distinct `ActorId` names, and cluster move tracking without
/// per-stub pipes.
struct ThreadRoutedActorChannel {
    namespace: Weak<ActorNamespace>,
    pool: Arc<WorkerPool>,
    sessions: Rc<LoopSessions>,
    worker_id: usize,
    key: ActorKey,
    id: KjOwn<ActorIdHandle>,
    persistent: Persistent,
    origin: ffi::LoopOrigin,
    peer_session: Option<Rc<Count>>,
    stub: RefCell<Option<Rc<KjOwn<ffi::RpcClient>>>>,
}

impl ThreadRoutedActorChannel {
    fn open_stub(&self, namespace: &ActorNamespace) -> Result<Rc<KjOwn<ffi::RpcClient>>> {
        let session =
            self.sessions
                .worker(namespace.factory(), &self.pool, self.worker_id, self.origin)?;
        let actor_name = namespace
            .unique_key()
            .and_then(|_| ffi::actor_id_has_name(&self.id).then(|| ffi::actor_id_name(&self.id)));
        let client = ffi::rpc_client_debug_actor(
            &session.client,
            &self.key.service,
            &self.key.class_name,
            &self.key.key,
            actor_name.into(),
        )?;
        Ok(Rc::new(client))
    }
}

impl Channel for ThreadRoutedActorChannel {
    fn start_request(
        &self,
        mut metadata: KjOwn<RequestMetadata>,
    ) -> Result<KjOwn<WorkerInterface>> {
        ffi::request_metadata_set_from_persistent_stub(metadata.as_mut(), self.persistent);
        if self.origin == ffi::LoopOrigin::Local {
            ffi::stamp_current_actor_cause(metadata.as_mut());
        }
        let namespace = self
            .namespace
            .upgrade()
            .ok_or_else(|| kj::disconnected!("the Durable Object namespace is gone"))?;
        let counted = match namespace.cluster() {
            Some(node) if self.origin != ffi::LoopOrigin::Local => {
                Some(node.peer_request(self.peer_session.as_ref())?)
            }
            _ => None,
        };
        let stub = {
            let mut slot = self.stub.borrow_mut();
            if let Some(stub) = slot.as_ref() {
                Rc::clone(stub)
            } else {
                let stub = self.open_stub(&namespace)?;
                *slot = Some(Rc::clone(&stub));
                stub
            }
        };
        let interface = ffi::rpc_client_start_loop_request(&stub, metadata);
        Ok(attach(interface, (stub, counted)))
    }

    fn require_allows_transfer(&self) -> Result<()> {
        let namespace = self
            .namespace
            .upgrade()
            .ok_or_else(|| kj::disconnected!("the Durable Object namespace is gone"))?;
        if namespace.unique_key().is_none() {
            return Err(kj::failed!(
                "jsg.DOMException(DataCloneError): Stubs pointing to ephemeral objects are not \
                 serializable."
            ));
        }
        Ok(())
    }

    fn token(&self, usage: TokenUsage) -> Result<KjOwn<PendingToken>> {
        self.require_allows_transfer()?;
        let namespace = self
            .namespace
            .upgrade()
            .ok_or_else(|| kj::disconnected!("the Durable Object namespace is gone"))?;
        namespace.encode_token(&self.id, self.persistent, usage)
    }

    fn evict_for_test(&self, hibernate: bool) -> LocalBoxFuture<'_, Result<()>> {
        let key = self.key.clone();
        let worker_id = self.worker_id;
        Box::pin(async move {
            let namespace = self
                .namespace
                .upgrade()
                .ok_or_else(|| kj::disconnected!("the Durable Object namespace is gone"))?;
            let identity = ActorIdentity::from_namespace(&namespace, &self.id);
            let (reply, rx) = oneshot::channel();
            self.pool
                .send_command(
                    worker_id,
                    WorkerCommand::Evict {
                        key,
                        identity,
                        hibernate,
                        reply,
                    },
                )
                .await?;
            rx.await
                .map_err(|_| kj::disconnected!("worker thread exited during eviction"))?
        })
    }
}

/// `worker::Interface` used by the coordinator's `AlarmScheduler` to run or abandon an alarm on
/// the target Durable Object's owning worker thread.
struct ThreadRoutedAlarmInterface {
    pool: Arc<WorkerPool>,
    worker_id: usize,
    key: ActorKey,
    identity: ActorIdentity,
}

impl ThreadRoutedAlarmInterface {
    fn unimplemented() -> KjException {
        kj::not_implemented!("an alarm's interface only runs the alarm").into()
    }

    async fn dispatch_reply<T>(
        &self,
        make_cmd: impl FnOnce(ActorKey, ActorIdentity, oneshot::Sender<Result<T>>) -> WorkerCommand,
    ) -> worker::Result<T> {
        let (tx, rx) = oneshot::channel();
        self.pool
            .send_command(
                self.worker_id,
                make_cmd(self.key.clone(), self.identity.clone(), tx),
            )
            .await
            .map_err(KjException::from)?;
        let result = rx
            .await
            .map_err(|_| KjException::from(kj::disconnected!("worker thread exited")))?;
        result.map_err(KjException::from)
    }
}

#[async_trait::async_trait(?Send)]
impl kj::http::Service for ThreadRoutedAlarmInterface {
    async fn request<'a>(
        &'a mut self,
        _method: Method,
        _url: &'a [u8],
        _headers: HeadersRef<'a>,
        _request_body: Pin<&'a mut AsyncInputStream>,
        _response: ServiceResponse<'a>,
    ) -> worker::Result<()> {
        Err(Self::unimplemented())
    }

    async fn connect<'a>(
        &'a mut self,
        _host: &'a [u8],
        _headers: HeadersRef<'a>,
        _connection: Pin<&'a mut AsyncIoStream>,
        _response: ConnectResponse<'a>,
        _settings: ConnectSettings<'a>,
    ) -> worker::Result<()> {
        Err(Self::unimplemented())
    }
}

#[async_trait::async_trait(?Send)]
impl Interface for ThreadRoutedAlarmInterface {
    async fn prewarm(&mut self, _url: &str) -> worker::Result<()> {
        Err(Self::unimplemented())
    }

    async fn run_scheduled(
        &mut self,
        _scheduled_time: &SystemTime,
        _cron: &str,
    ) -> worker::Result<ScheduledResult> {
        Err(Self::unimplemented())
    }

    async fn run_alarm(
        &mut self,
        scheduled_time: &SystemTime,
        retry_count: u32,
    ) -> worker::Result<AlarmResult> {
        let scheduled_time = *scheduled_time;
        self.dispatch_reply(|key, identity, reply| WorkerCommand::RunAlarm {
            key,
            identity,
            scheduled_time,
            retry_count,
            reply,
        })
        .await
    }

    async fn abandon_alarm(
        &mut self,
        scheduled_time: &SystemTime,
    ) -> worker::Result<Option<SystemTime>> {
        let scheduled_time = *scheduled_time;
        self.dispatch_reply(|key, identity, reply| WorkerCommand::AbandonAlarm {
            key,
            identity,
            scheduled_time,
            reply,
        })
        .await
    }

    async fn test(&mut self) -> worker::Result<bool> {
        Err(Self::unimplemented())
    }

    async fn custom_event(
        &mut self,
        _event: KjOwn<CustomEvent>,
    ) -> worker::Result<CustomEventResult> {
        Err(Self::unimplemented())
    }
}

struct CachedCoordinatorClient {
    session: Rc<LoopSessionInner>,
    client: Rc<KjOwn<ffi::RpcClient>>,
}

/// Proxies requests for a coordinator-owned service (such as a `cache` service) from a worker
/// thread to the coordinator over the thread's persistent `WorkerdDebugPort` session.
struct CoordinatorServiceChannel {
    factory: Rc<Factory>,
    alarm_hub: Arc<AlarmHub>,
    sessions: Rc<LoopSessions>,
    service: String,
    cached: RefCell<Option<CachedCoordinatorClient>>,
}

impl Channel for CoordinatorServiceChannel {
    fn start_request(&self, metadata: KjOwn<RequestMetadata>) -> Result<KjOwn<WorkerInterface>> {
        let client = {
            let mut slot = self.cached.borrow_mut();
            if let Some(entry) = slot.as_ref()
                && !entry.session.down.get()
            {
                Rc::clone(&entry.client)
            } else {
                let session = self.sessions.coordinator(&self.factory, &self.alarm_hub)?;
                let client = Rc::new(ffi::rpc_client_debug_entrypoint(
                    &session.client,
                    &self.service,
                )?);
                *slot = Some(CachedCoordinatorClient {
                    session,
                    client: Rc::clone(&client),
                });
                client
            }
        };
        let interface = ffi::rpc_client_start_loop_request(&client, metadata);
        Ok(attach(interface, client))
    }

    fn token(&self, _usage: TokenUsage) -> Result<KjOwn<PendingToken>> {
        Err(not_transferable("A coordinator-hosted service"))
    }
}

pub(super) fn coordinator_service_channel(
    factory: Rc<Factory>,
    alarm_hub: Arc<AlarmHub>,
    sessions: Rc<LoopSessions>,
    service: String,
) -> Rc<dyn Channel> {
    Rc::new(CoordinatorServiceChannel {
        factory,
        alarm_hub,
        sessions,
        service,
        cached: RefCell::new(None),
    })
}

#[cfg(test)]
#[path = "pool-test.rs"]
mod tests;
