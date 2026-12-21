// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

//! Fixed-size worker + Durable Object thread pool, persistent inter-thread `WorkerdDebugPort`
//! sessions, and supervision of worker threads and shared listeners.

use std::cell::Cell;
use std::cell::RefCell;
use std::collections::HashMap;
use std::pin::Pin;
use std::rc::Rc;
use std::rc::Weak;
use std::sync::Arc;
use std::sync::Condvar;
use std::sync::Mutex;
use std::sync::MutexGuard;
use std::sync::OnceLock;
use std::sync::PoisonError;
use std::sync::atomic::AtomicBool;
use std::sync::atomic::Ordering;
use std::thread::JoinHandle;
use std::time::Duration;
use std::time::Instant;
use std::time::SystemTime;

use cxx::KjException;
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
use tokio::sync::Notify;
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
use super::serve_loop_port;
use super::spawn_with_logger;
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
use crate::listen::Accepted;
use crate::listen::HttpSocket;
use crate::listen::ListenContext;
use crate::listen::TcpTls;
use crate::listen::loopback::LoopbackStream;
use crate::listen::stream::StreamShare;
use crate::services::not_transferable;
use crate::services::rewriter::HttpRewriter;
use crate::tasks::TaskHandle;

/// Capacity of each worker thread's command channel (alarms, evictions, handoff).
const CMD_CHANNEL_CAPACITY: usize = 256;

/// Capacity of each worker thread's inter-thread `WorkerdDebugPort` loopback-port channel.
const PORT_CHANNEL_CAPACITY: usize = 256;

/// Grace period for in-flight commands and Docker container cleanup on a worker thread at shutdown
/// when no cluster stop deadline is set (strictly less than [`WORKER_STOP_TIMEOUT`]).
pub(super) const WORKER_SHUTDOWN_GRACE: Duration = Duration::from_secs(5);

/// Headroom reserved before a cluster `stop` deadline so worker threads finish local command drain
/// and container cleanup and join before `stop` arrives.
pub(super) const WORKER_JOIN_GRACE: Duration = Duration::from_millis(250);

/// How long worker threads get to end once told to stop (or after a cluster `stop` deadline) before
/// the process exits without them: a worker running a long synchronous turn of JavaScript cannot
/// stop sooner.
const WORKER_STOP_TIMEOUT: Duration = Duration::from_secs(10);

/// How [`WorkerPool::drain_connections`] and [`WorkerPool::stop_async`] handle in-flight
/// connections and worker teardown.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum ShutdownMode {
    /// Wait for in-flight connections to finish draining, and allow buffered commands and container
    /// cleanup up to `stop_deadline` (or [`WORKER_SHUTDOWN_GRACE`] when unset).
    Graceful,
    /// Wait for in-flight connections until the deadline (cluster `connections` deadline), then
    /// drop remaining connections so the process exits within `stopTimeoutMs`, while still allowing
    /// graceful command and container cleanup up to `stop_deadline`.
    GracefulUntil(tokio::time::Instant),
    /// Cancel in-flight connections immediately and skip graceful command and container wait
    /// periods so a fatal listener error cannot hang process exit.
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

/// How many worker threads still run, for [`WorkerPool`] to wait on without polling.
#[derive(Default)]
struct Running {
    count: Mutex<usize>,
    ended: Condvar,
    /// `ended`, for an async waiter on the coordinator.
    ended_async: Notify,
}

impl Running {
    fn started(&self) {
        *self.lock() += 1;
    }

    /// Records that one worker thread has finished and wakes any synchronous or async waiters.
    fn ended(&self) {
        *self.lock() -= 1;
        self.ended.notify_all();
        self.ended_async.notify_waiters();
    }

    fn is_idle(&self) -> bool {
        *self.lock() == 0
    }

    /// Resolves once every worker thread ended, or at `deadline`, without blocking the thread.
    async fn all_ended_by_async(&self, deadline: Instant) {
        loop {
            let mut notified = std::pin::pin!(self.ended_async.notified());
            // Waits from here on, so that a worker that ends after the count was read wakes it.
            notified.as_mut().enable();
            if *self.lock() == 0 {
                return;
            }
            let deadline = tokio::time::Instant::from_std(deadline);
            if tokio::time::timeout_at(deadline, notified).await.is_err() {
                return;
            }
        }
    }

    /// Whether every worker thread ended by `deadline`.
    fn all_ended_by(&self, deadline: Instant) -> bool {
        self.all_ended_by_on_wait(deadline, || {})
    }

    fn all_ended_by_on_wait(&self, deadline: Instant, mut on_wait: impl FnMut()) -> bool {
        let timeout = deadline.saturating_duration_since(Instant::now());
        let waited = self
            .ended
            .wait_timeout_while(self.lock(), timeout, |count| {
                let waiting = *count > 0;
                if waiting {
                    on_wait();
                }
                waiting
            });
        let (count, _) = waited.unwrap_or_else(PoisonError::into_inner);
        let ended = *count == 0;
        drop(count);
        ended
    }

    fn lock(&self) -> MutexGuard<'_, usize> {
        self.count.lock().unwrap_or_else(PoisonError::into_inner)
    }
}

/// Sticky stop deadline for the coordinator waiting on worker threads.
#[derive(Default)]
struct StopDeadline(Mutex<Option<Instant>>);

impl StopDeadline {
    /// Returns the stored stop deadline, or computes and stores one from `now`, optional cluster
    /// `until` (`d.stop`), and `timeout`: grants `timeout` beyond `until.max(now)` (or `now` when
    /// `until` is `None`) so worker container cleanup up to `until` never hits a premature
    /// `cli_exit(1)`.
    fn get_or_init(
        &self,
        now: Instant,
        until: Option<tokio::time::Instant>,
        timeout: Duration,
    ) -> Instant {
        let mut slot = self.0.lock().unwrap_or_else(PoisonError::into_inner);
        *slot.get_or_insert_with(|| {
            until.map_or_else(|| now + timeout, |d| d.into_std().max(now) + timeout)
        })
    }
}

/// How a worker thread ended, reported once on early failure or thread exit.
struct WorkerExit {
    worker_id: usize,
    result: Result<()>,
}

/// Shared slot holding the worker exit receiver when [`WorkerPool::supervise_workers`] is not
/// polling it.
type Exits = Arc<Mutex<Option<mpsc::Receiver<WorkerExit>>>>;

/// Holds the worker exit receiver while [`WorkerPool::supervise_workers`] polls it and returns it
/// to `exits` on drop, whether supervision completes, fails, or is cancelled.
struct RestoreExits {
    events: Option<mpsc::Receiver<WorkerExit>>,
    exits: Exits,
}

impl RestoreExits {
    async fn recv(&mut self) -> Option<WorkerExit> {
        match self.events.as_mut() {
            Some(events) => events.recv().await,
            None => None,
        }
    }
}

impl Drop for RestoreExits {
    fn drop(&mut self) {
        if let Some(events) = self.events.take() {
            *self.exits.lock().unwrap_or_else(PoisonError::into_inner) = Some(events);
        }
    }
}

/// Reports how a worker thread ended and decrements [`Running`] when its OS thread finishes,
/// however it gets there (normally or unwinding).
struct ExitReport {
    worker_id: usize,
    events: mpsc::Sender<WorkerExit>,
    running: Arc<Running>,
    reported: bool,
    result: Option<Result<()>>,
}

impl ExitReport {
    fn new(worker_id: usize, events: mpsc::Sender<WorkerExit>, running: Arc<Running>) -> Self {
        running.started();
        Self {
            worker_id,
            events,
            running,
            reported: false,
            result: None,
        }
    }

    /// Reports a failure immediately so the coordinator sees it without waiting for drop, and
    /// prevents [`Drop`] from sending a second `WorkerExit`.
    fn failed(&mut self, error: &crate::Error) {
        if !self.reported {
            self.reported = true;
            let _ = self.events.try_send(WorkerExit {
                worker_id: self.worker_id,
                result: Err(error.clone()),
            });
        }
    }
}

impl Drop for ExitReport {
    fn drop(&mut self) {
        if !self.reported {
            self.reported = true;
            let result = self.result.take().unwrap_or_else(|| {
                Err(kj::failed!("the worker thread was dropped before it ended"))
            });
            // The channel is sized for one exit event per worker thread (`worker_count.max(1)`), so
            // `try_send` never fails due to backpressure.
            let _ = self.events.try_send(WorkerExit {
                worker_id: self.worker_id,
                result,
            });
        }
        // Decrement `running` after reporting the exit so a coordinator waking on `running == 0`
        // always observes the worker's `WorkerExit` in `exits`.
        self.running.ended();
    }
}

/// The error of worker `worker_id` that ended with `result`; `what` says what it did if that was
/// not an error.
fn worker_exit_error(worker_id: usize, result: Result<()>, what: &str) -> crate::Error {
    match result {
        Ok(()) => kj::failed!("worker thread {worker_id} {what}"),
        Err(error) => {
            let description = format!("worker thread {worker_id}: {}", error.description());
            let located = crate::Error::new(error.exception_type(), description);
            match (error.file(), error.line()) {
                (Some(file), Some(line)) => located.with_location(file.to_owned(), line),
                _ => located,
            }
        }
    }
}

/// The first failure among the worker exit events buffered in `events` once supervision has
/// finished or been cancelled.
fn failure_after_drain(events: &mut mpsc::Receiver<WorkerExit>) -> Result<()> {
    while let Ok(WorkerExit { worker_id, result }) = events.try_recv() {
        if result.is_err() {
            return Err(worker_exit_error(worker_id, result, "failed"));
        }
    }
    Ok(())
}

/// Action invoked when a worker thread fails to stop before the sticky stop deadline.
type WedgedHandler = Box<dyn Fn(Option<&str>, Duration) + Send + Sync>;

fn exit_on_wedged_workers(failure: Option<&str>, timeout: Duration) {
    if let Some(failure) = failure {
        crate::log::fatal_nonblocking(failure);
    }
    crate::log::fatal_nonblocking(&format!(
        "a worker thread did not stop within {} s of being told to; exiting",
        timeout.as_secs()
    ));
    // Worker threads are still running: bypass atexit handlers and static destructors.
    ffi::cli_exit(1);
}

struct WorkerSlot {
    cmd_tx: mpsc::Sender<WorkerCommand>,
    port_tx: mpsc::Sender<(ffi::LoopOrigin, LoopbackStream)>,
}

/// Fixed-size pool of `N` worker threads, each running replicated Workers and owning the Durable
/// Object instances hashed to its worker index.
pub struct WorkerPool {
    worker_count: usize,
    workers: OnceLock<Vec<WorkerSlot>>,
    running: Arc<Running>,
    handles: Mutex<Vec<JoinHandle<()>>>,
    shutting_down: AtomicBool,
    drain_tx: watch::Sender<Option<ShutdownMode>>,
    drained_tx: watch::Sender<usize>,
    shutdown_tx: watch::Sender<ShutdownSignal>,
    /// Shared slot holding the worker exit receiver when `supervise_workers` is not polling it, so
    /// late worker failures during drain or teardown are still observed after supervision ends or
    /// is cancelled.
    exits: Exits,
    /// Why the run failed, if it did (`note_failure`), logged before `cli_exit(1)` if any worker
    /// thread fails to stop by the deadline.
    failure: Mutex<Option<String>>,
    /// Sticky deadline by which worker threads must finish once told to stop.
    stop_deadline: StopDeadline,
    /// Timeout added to `max(now, d.stop)` when initializing `stop_deadline`.
    stop_timeout: Duration,
    /// Invoked if worker threads fail to exit by `stop_deadline` (`ffi::cli_exit(1)` in
    /// production; overridable in tests).
    on_wedged: WedgedHandler,
    /// Serializes shutdown joins so concurrent or repeated calls wait for all worker joins to
    /// complete.
    shutdown_lock: Mutex<()>,
}

impl WorkerPool {
    #[must_use]
    pub fn new(worker_count: usize) -> Arc<Self> {
        Self::build(
            worker_count,
            WORKER_STOP_TIMEOUT,
            Box::new(exit_on_wedged_workers),
        )
    }

    fn build(worker_count: usize, stop_timeout: Duration, on_wedged: WedgedHandler) -> Arc<Self> {
        let (drain_tx, _) = watch::channel(None);
        let (drained_tx, _) = watch::channel(0);
        let (shutdown_tx, _) = watch::channel(ShutdownSignal::Running);
        Arc::new(Self {
            worker_count: worker_count.max(1),
            workers: OnceLock::new(),
            running: Arc::default(),
            handles: Mutex::new(Vec::new()),
            shutting_down: AtomicBool::new(false),
            drain_tx,
            drained_tx,
            shutdown_tx,
            exits: Arc::default(),
            failure: Mutex::new(None),
            stop_deadline: StopDeadline::default(),
            stop_timeout,
            on_wedged,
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

    /// Whether no worker threads are currently running.
    #[must_use]
    pub fn is_idle(&self) -> bool {
        self.running.is_idle()
    }

    /// Records the run's first failure reason so a wedged-worker timeout exit logs it before
    /// calling `cli_exit(1)`.
    pub fn note_failure(&self, reason: &str) {
        self.failure
            .lock()
            .unwrap_or_else(PoisonError::into_inner)
            .get_or_insert_with(|| reason.to_owned());
    }

    fn failure_after_drain(&self) -> Result<()> {
        let mut guard = self.exits.lock().unwrap_or_else(PoisonError::into_inner);
        match guard.as_mut() {
            Some(events) => failure_after_drain(events),
            None => Ok(()),
        }
    }

    /// Supervises all worker threads for the lifetime of the server, resolving `Ok(())` once
    /// `draining` flips to `true` or failing immediately if any worker thread fails or exits
    /// unexpectedly. Restores the exit receiver into `self.exits` on completion, error, or
    /// cancellation so late worker failures during drain or teardown are still observed.
    pub async fn supervise_workers(
        self: Arc<Self>,
        mut draining: watch::Receiver<bool>,
    ) -> Result<()> {
        let mut drained = std::pin::pin!(
            async move {
                let _ = draining.wait_for(|d| *d).await;
            }
            .fuse()
        );
        let events = self
            .exits
            .lock()
            .unwrap_or_else(PoisonError::into_inner)
            .take();
        let Some(events) = events else {
            drained.await;
            return Ok(());
        };
        let mut exits = RestoreExits {
            events: Some(events),
            exits: Arc::clone(&self.exits),
        };
        loop {
            let mut next_exit = std::pin::pin!(exits.recv().fuse());
            futures::select_biased! {
                () = drained => return Ok(()),
                exit = next_exit => {
                    let Some(WorkerExit { worker_id, result }) = exit else {
                        if self.is_shutting_down() {
                            return Ok(());
                        }
                        return Err(kj::failed!("a worker thread ended without reporting how"));
                    };
                    if result.is_err() || !self.is_shutting_down() {
                        return Err(worker_exit_error(
                            worker_id,
                            result,
                            "exited unexpectedly",
                        ));
                    }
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
    /// before returning. If any worker fails to initialize, stops the pool asynchronously and
    /// returns that error.
    pub async fn start(
        self: &Arc<Self>,
        config: &Arc<ThreadConfig>,
        worker_shares: Vec<Vec<(usize, StreamShare)>>,
    ) -> Result<()> {
        if worker_shares.len() != self.worker_count {
            return Err(kj::failed!("expected one set of socket shares per worker"));
        }
        let mut slots = Vec::with_capacity(self.worker_count);
        let mut handles = Vec::with_capacity(self.worker_count);
        let mut ready_rxs = Vec::with_capacity(self.worker_count);
        let (exit_tx, exit_rx) = mpsc::channel(self.worker_count.max(1));
        *self.exits.lock().unwrap_or_else(PoisonError::into_inner) = Some(exit_rx);

        for (worker_id, shares) in worker_shares.into_iter().enumerate() {
            let (cmd_tx, cmd_rx) = mpsc::channel(CMD_CHANNEL_CAPACITY);
            let (port_tx, port_rx) = mpsc::channel(PORT_CHANNEL_CAPACITY);
            let (ready_tx, ready_rx) = oneshot::channel();
            let args = WorkerThreadArgs {
                config: Arc::clone(config),
                worker_id,
                worker_count: self.worker_count,
                shares,
                channels: WorkerChannels {
                    cmds: cmd_rx,
                    ports: port_rx,
                    drain: self.drain_tx.subscribe(),
                    shutdown: self.shutdown_tx.subscribe(),
                },
                drained: DrainedGuard(Some(self.drained_tx.clone())),
            };
            let exit = ExitReport::new(worker_id, exit_tx.clone(), Arc::clone(&self.running));
            let handle = match spawn_with_logger(format!("workerd-worker-{worker_id}"), move || {
                let mut exit = exit;
                run_worker_thread(args, ready_tx, &mut exit);
            }) {
                Ok(handle) => handle,
                Err(error) => {
                    drop(exit_tx);
                    *self.handles.lock().unwrap_or_else(PoisonError::into_inner) = handles;
                    self.note_failure(error.description());
                    let _ = self.stop_async(ShutdownMode::Abort, None).await;
                    return Err(error);
                }
            };
            slots.push(WorkerSlot { cmd_tx, port_tx });
            handles.push(handle);
            ready_rxs.push((worker_id, ready_rx));
        }
        drop(exit_tx);
        let _ = self.workers.set(slots);
        *self.handles.lock().unwrap_or_else(PoisonError::into_inner) = handles;

        let mut ready_futs = FuturesUnordered::new();
        for (worker_id, ready_rx) in ready_rxs {
            ready_futs.push(async move {
                match ready_rx.await {
                    Ok(result) => result,
                    Err(_) => Err(kj::failed!(
                        "worker thread {worker_id} exited before finishing initialization"
                    )),
                }
            });
        }
        while let Some(result) = ready_futs.next().await {
            if let Err(error) = result {
                self.note_failure(error.description());
                let _ = self.stop_async(ShutdownMode::Abort, None).await;
                return Err(error);
            }
        }
        Ok(())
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

    fn begin_stop(
        &self,
        mode: ShutdownMode,
        stop_deadline: Option<tokio::time::Instant>,
    ) -> Instant {
        let (worker_deadline, coordinator_until) = match mode {
            ShutdownMode::Graceful | ShutdownMode::GracefulUntil(_) => (
                stop_deadline.map(|stop| stop.checked_sub(WORKER_JOIN_GRACE).unwrap_or(stop)),
                stop_deadline,
            ),
            ShutdownMode::Abort => {
                self.abort_connections();
                (Some(tokio::time::Instant::now()), None)
            }
        };
        self.shutting_down.store(true, Ordering::Release);
        self.shutdown_tx
            .send_replace(ShutdownSignal::Shutdown(worker_deadline));
        self.stop_deadline
            .get_or_init(Instant::now(), coordinator_until, self.stop_timeout)
    }

    fn join_if_idle(&self) -> bool {
        let _guard = self
            .shutdown_lock
            .lock()
            .unwrap_or_else(PoisonError::into_inner);
        if !self.running.is_idle() {
            return false;
        }
        let handles =
            std::mem::take(&mut *self.handles.lock().unwrap_or_else(PoisonError::into_inner));
        for handle in handles {
            let _ = handle.join();
        }
        true
    }

    fn handle_wedged(&self) {
        let noted = self
            .failure
            .lock()
            .unwrap_or_else(PoisonError::into_inner)
            .take();
        let noted = noted.or_else(|| {
            self.failure_after_drain()
                .err()
                .map(|e| e.description().to_owned())
        });
        (self.on_wedged)(noted.as_deref(), self.stop_timeout);
    }

    /// Tells every worker thread to stop and awaits their exit asynchronously via [`Notify`] up to
    /// the sticky stop deadline (`max(now, stop_deadline) + WORKER_STOP_TIMEOUT` on graceful stop,
    /// or `now + WORKER_STOP_TIMEOUT` on abort).
    ///
    /// Returns the first failure reported by a worker thread after supervision ended, if any. If
    /// any worker thread fails to exit before the deadline, invokes `on_wedged` (`ffi::cli_exit(1)`
    /// in production) so static destructors and V8 teardown never race a live worker thread.
    pub async fn stop_async(
        &self,
        mode: ShutdownMode,
        stop_deadline: Option<tokio::time::Instant>,
    ) -> Result<()> {
        let deadline = self.begin_stop(mode, stop_deadline);
        self.running.all_ended_by_async(deadline).await;
        if self.join_if_idle() {
            self.failure_after_drain()
        } else {
            self.handle_wedged();
            Err(kj::failed!(
                "a worker thread did not stop within {} s of being told to",
                self.stop_timeout.as_secs()
            ))
        }
    }

    /// Synchronously aborts connections, tells every worker thread to stop, and waits via
    /// [`Condvar`] up to the sticky stop deadline.
    ///
    /// Used by `MultithreadRuntime::drop` on early error or `--watch` cancellation. Invokes
    /// `on_wedged` (`ffi::cli_exit(1)` in production) if any worker thread fails to exit in time.
    pub fn stop_sync(&self) {
        let deadline = self.begin_stop(ShutdownMode::Abort, None);
        if self.running.all_ended_by(deadline) && self.join_if_idle() {
            return;
        }
        self.handle_wedged();
    }
}

#[cfg(test)]
impl WorkerPool {
    /// Spawns one synthetic worker thread tracked by [`Running`] and [`ExitReport`] that waits for
    /// `ShutdownSignal::Shutdown` and then runs `on_drain` before exiting cleanly.
    pub(super) fn spawn_test_worker(&self, on_drain: impl FnOnce() + Send + 'static) {
        let (exit_tx, exit_rx) = mpsc::channel(1);
        *self.exits.lock().unwrap_or_else(PoisonError::into_inner) = Some(exit_rx);
        let mut shutdown_rx = self.shutdown_tx.subscribe();
        let exit = ExitReport::new(0, exit_tx, Arc::clone(&self.running));
        let handle = std::thread::spawn(move || {
            let mut exit = exit;
            let rt = tokio::runtime::Builder::new_current_thread()
                .build()
                .expect("tokio runtime");
            rt.block_on(async {
                let _ = shutdown_rx
                    .wait_for(|signal| matches!(signal, ShutdownSignal::Shutdown(_)))
                    .await;
            });
            on_drain();
            exit.result = Some(Ok(()));
        });
        self.handles
            .lock()
            .unwrap_or_else(PoisonError::into_inner)
            .push(handle);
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
    cmds: mpsc::Receiver<WorkerCommand>,
    ports: mpsc::Receiver<(ffi::LoopOrigin, LoopbackStream)>,
    drain: watch::Receiver<Option<ShutdownMode>>,
    shutdown: watch::Receiver<ShutdownSignal>,
}

struct WorkerThreadArgs {
    config: Arc<ThreadConfig>,
    worker_id: usize,
    worker_count: usize,
    shares: Vec<(usize, StreamShare)>,
    channels: WorkerChannels,
    drained: DrainedGuard,
}

fn send_ready(slot: &Mutex<Option<oneshot::Sender<Result<()>>>>, result: Result<()>) {
    let tx = slot.lock().unwrap_or_else(PoisonError::into_inner).take();
    if let Some(tx) = tx {
        let _ = tx.send(result);
    }
}

fn run_worker_thread(
    args: WorkerThreadArgs,
    ready: oneshot::Sender<Result<()>>,
    exit: &mut ExitReport,
) {
    let worker_id = args.worker_id;
    let ready = Arc::new(Mutex::new(Some(ready)));
    let result = run_worker_thread_inner(args, Arc::clone(&ready));
    if let Err(error) = &result {
        send_ready(&ready, Err(error.clone()));
        exit.failed(error);
        tracing::error!("worker thread {worker_id} failed: {}", error.description());
    }
    exit.result = Some(result);
}

type ShareAccept = (usize, Rc<StreamShare>, Result<Accepted>);

struct WorkerState {
    factory: Rc<Factory>,
    server: Rc<Server>,
    context: Rc<ListenContext>,
    sockets: Rc<Vec<LocalSocket>>,
    settings: Rc<kj_hyper::server::ServerSettings>,
    http_shutdown: Rc<Shutdown>,
    shares: Vec<(usize, Rc<StreamShare>)>,
    accept_futs: FuturesUnordered<LocalBoxFuture<'static, ShareAccept>>,
    stop_serving: watch::Sender<bool>,
    in_flight_conns: FuturesUnordered<LocalBoxFuture<'static, ()>>,
    in_flight_cmds: FuturesUnordered<LocalBoxFuture<'static, ()>>,
    loop_ports: FuturesUnordered<LocalBoxFuture<'static, ()>>,
    conns_draining: bool,
    last_drain_mode: Option<ShutdownMode>,
    conn_deadline: Option<Pin<Box<tokio::time::Sleep>>>,
    drained: DrainedGuard,
    test_compiler_id: Option<usize>,
}

impl WorkerState {
    fn arm_accept(&self, socket_index: usize, share: Rc<StreamShare>) {
        self.accept_futs.push(Box::pin(async move {
            let result = share.accept().await;
            (socket_index, share, result)
        }));
    }

    fn spawn_connection(&self, socket_index: usize, accepted: Accepted) {
        let context = Rc::clone(&self.context);
        let sockets = Rc::clone(&self.sockets);
        let settings = Rc::clone(&self.settings);
        let shutdown = Rc::clone(&self.http_shutdown);
        self.in_flight_conns.push(Box::pin(async move {
            serve_connection(
                &context,
                &sockets,
                &settings,
                &shutdown,
                socket_index,
                accepted,
            )
            .await;
        }));
    }

    fn begin_conn_drain(&mut self, mode: ShutdownMode) {
        self.last_drain_mode = Some(mode);
        if !self.conns_draining {
            self.conns_draining = true;
            if let Some(worker_id) = self.test_compiler_id {
                tracing::warn!("lazy drain {worker_id}");
            }
            self.accept_futs.clear();
            if matches!(mode, ShutdownMode::Abort) {
                for (_, share) in &self.shares {
                    share.close();
                }
            } else {
                let mut queued = Vec::new();
                for &(socket_index, ref share) in &self.shares {
                    for accepted in share.close_and_drain() {
                        queued.push((socket_index, accepted));
                    }
                }
                for (socket_index, accepted) in queued {
                    self.spawn_connection(socket_index, accepted);
                }
            }
            self.http_shutdown.shutdown();
        }
        match mode {
            ShutdownMode::Abort => {
                ffi::factory_stop_compiler(self.factory.raw());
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

    fn drop_remaining_connections(&mut self) {
        if !self.conns_draining {
            self.conns_draining = true;
            self.accept_futs.clear();
            for (_, share) in &self.shares {
                share.close();
            }
            self.http_shutdown.shutdown();
        }
        self.in_flight_conns.clear();
        self.conn_deadline = None;
        self.drained.signal();
    }

    fn spawn_loop_port(&self, origin: ffi::LoopOrigin, stream: LoopbackStream) {
        if *self.stop_serving.borrow() {
            return;
        }
        let factory = Rc::clone(&self.factory);
        let stop = self.stop_serving.subscribe();
        self.loop_ports.push(Box::pin(serve_loop_port(
            factory,
            stream,
            origin,
            stop,
            "inter-thread loop RPC session failed",
        )));
    }

    fn stop_serving(&mut self) {
        let _ = self.stop_serving.send_replace(true);
        self.loop_ports.clear();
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
                        Ok(id) => namespace.local_evict_for_test(&id, hibernate).await,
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
    Connection(ShareAccept),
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
            if !state.conns_draining && !state.accept_futs.is_empty() {
                state.accept_futs.select_next_some().await
            } else {
                std::future::pending().await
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
            WorkerEvent::DrainConns(mode) => state.begin_conn_drain(mode),
            WorkerEvent::ConnDeadline => {
                ffi::factory_stop_compiler(state.factory.raw());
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
            WorkerEvent::Connection((index, share, Ok(accepted))) => {
                state.arm_accept(index, share);
                state.spawn_connection(index, accepted);
            }
            // The coordinator observes the same fatal error and aborts the run.
            WorkerEvent::Connection((_, _, Err(_)))
            | WorkerEvent::CmdDone
            | WorkerEvent::PortDone => {}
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
        shares,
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

            let mut state = WorkerState {
                factory: Rc::clone(&factory),
                server: Rc::clone(&server),
                context,
                sockets,
                settings,
                http_shutdown,
                shares: Vec::with_capacity(shares.len()),
                accept_futs: FuturesUnordered::new(),
                stop_serving: watch::channel(false).0,
                in_flight_conns: FuturesUnordered::new(),
                in_flight_cmds: FuturesUnordered::new(),
                loop_ports: FuturesUnordered::new(),
                conns_draining: false,
                last_drain_mode: None,
                conn_deadline: None,
                drained,
                test_compiler_id: config.test_compiler.then_some(worker_id),
            };

            for (index, share) in shares {
                let share = Rc::new(share);
                state.arm_accept(index, Rc::clone(&share));
                state.shares.push((index, share));
            }
            send_ready(&ready, Ok(()));

            let shutdown_deadline = drive_worker_loop(&mut state, &mut channels).await;
            if matches!(*channels.drain.borrow(), Some(ShutdownMode::Abort)) {
                // Abort can bypass the drain event because `next_worker_event` favors `shutdown`.
                ffi::factory_stop_compiler(factory.raw());
            }
            // Shutdown can win the race with the connection drain signal.
            state.drop_remaining_connections();
            let deadline = shutdown_deadline
                .unwrap_or_else(|| tokio::time::Instant::now() + WORKER_SHUTDOWN_GRACE);
            drain_worker_commands(
                &mut state,
                &mut channels.cmds,
                &mut channels.ports,
                deadline,
            )
            .await;
            state.stop_serving();
            ffi::factory_stop_compiler(factory.raw());
            drop(state);
            sessions.clear();
            factory.sleep(Duration::ZERO).await;
            crate::run::stop_containers(&server, Some(deadline)).await;
            server.shutdown_all_actors(Some(&kj::disconnected!("Server shutting down.")));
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
    accepted: Accepted,
) {
    let Some(socket) = sockets.get(socket_index) else {
        tracing::error!("unknown socket index {socket_index}");
        return;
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

/// Reports the first fatal accept error from any shared listener, even when every worker is
/// busy. Draining takes priority over a concurrent failure.
pub async fn supervise_acceptor(
    fatals: Vec<watch::Receiver<Option<crate::Error>>>,
    mut draining: watch::Receiver<bool>,
) -> Result<()> {
    let mut drained = std::pin::pin!(draining.wait_for(|draining| *draining).fuse());
    let mut failures: FuturesUnordered<_> = fatals
        .into_iter()
        .map(|mut fatal| async move {
            let _ = fatal.wait_for(Option::is_some).await;
            fatal.borrow().clone()
        })
        .collect();
    loop {
        futures::select_biased! {
            _ = drained => return Ok(()),
            failure = failures.select_next_some() => {
                if let Some(error) = failure {
                    return Err(error);
                }
            }
        }
    }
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
