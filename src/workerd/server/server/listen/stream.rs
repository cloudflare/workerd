// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

//! Dedicated acceptor thread for shared stream sockets under `workerd serve --multithreaded`.
//!
//! [`Acceptor`] binds non-loopback stream sockets on a dedicated thread with its own
//! `kj_rs_tokio::Runtime`, detaches each accepted connection ([`StdAccepted`]), and hands it to a
//! worker. Workers take connections from their [`StreamShare`] and attach them to their own
//! runtime.
//!
//! Each socket has a backlog of [`DEFAULT_BACKLOG`] connections per worker. The accept task
//! waits for room before accepting, leaving excess connections in the kernel's listen queue.
//! Among workers with room, it picks the one with the fewest connections across all sockets
//! ([`Spread`]), breaking ties in turn. A connection counts from handoff until its transport
//! drops the [`Slot`].
//!
//! Draining workers close their shares: graceful drain takes and serves already-queued
//! connections ([`StreamShare::close_and_drain`]), while abort drops them
//! ([`StreamShare::close`]). The queue mutex makes closing atomic with handoff, so a connection
//! that misses a closing queue can go to another worker. Transient `Overloaded` errors such as
//! `EMFILE` and `ENFILE` back off briefly. Other accept errors reach the coordinator and every
//! worker, even those with a full backlog.

use std::cell::RefCell;
use std::collections::VecDeque;
use std::future::Future;
use std::net::SocketAddr;
use std::rc::Rc;
use std::sync::Arc;
use std::sync::Condvar;
use std::sync::Mutex;
use std::sync::MutexGuard;
use std::sync::PoisonError;
use std::sync::atomic::AtomicUsize;
use std::sync::atomic::Ordering;
use std::time::Duration;
use std::time::Instant;

use cxx::KjExceptionType;
use futures::FutureExt;
use futures::StreamExt;
use futures::future::Either;
use futures::future::LocalBoxFuture;
use futures::stream::FuturesUnordered;
use kj_rs_io::Socket;
use tokio::sync::Notify;
use tokio::sync::mpsc;
use tokio::sync::oneshot;
use tokio::sync::watch;

use super::Accepted;
use super::spread::Slot;
use super::spread::Spread;
use crate::Result;

/// The coordinator releases all listeners together once every worker is ready.
#[derive(Clone, Copy, Debug, PartialEq, Eq, PartialOrd, Ord)]
pub enum AcceptorPhase {
    Starting,
    Serving,
    Draining,
}

/// How many connections the acceptor holds for each loop that the loop has not taken yet.
pub const DEFAULT_BACKLOG: usize = 64;

/// How many connections in a row an accept task hands out without waiting, for one to accept or
/// for a loop to have room, before it yields so one busy listener cannot starve other listeners on
/// the acceptor thread.
const YIELD_AFTER_ACCEPTS: usize = 16;

/// Maximum bind requests queued for the acceptor thread.
const BIND_COMMAND_CAPACITY: usize = 16;

/// Backoff after a transient `accept()` overload (such as `EMFILE` / `ENFILE`) before retrying.
const ACCEPT_OVERLOAD_BACKOFF: Duration = Duration::from_millis(50);

/// Maximum time [`Acceptor::drop`] waits to join the acceptor thread on implicit teardown.
const ACCEPTOR_DROP_TIMEOUT: Duration = Duration::from_secs(5);

/// An accepted connection detached from the acceptor's tokio reactor so it can move to a loop
/// thread's `kj_rs_tokio::Runtime`.
pub enum StdAccepted {
    Tcp(std::net::TcpStream, Option<SocketAddr>),
    #[cfg(unix)]
    Unix(std::os::unix::net::UnixStream),
}

impl StdAccepted {
    /// Detaches an accepted tokio socket from the current runtime.
    pub fn from_socket(socket: Socket, peer: Option<SocketAddr>) -> Result<Self> {
        match socket {
            Socket::Tcp(stream) => {
                let std = stream
                    .into_std()
                    .map_err(|e| kj::failed!("detaching accepted TCP socket: {e}"))?;
                Ok(Self::Tcp(std, peer))
            }
            #[cfg(unix)]
            Socket::Unix(stream) => {
                let std = stream
                    .into_std()
                    .map_err(|e| kj::failed!("detaching accepted Unix socket: {e}"))?;
                Ok(Self::Unix(std))
            }
        }
    }

    /// Reattaches the detached socket to the current thread's tokio runtime.
    pub fn into_socket(self) -> Result<(Socket, Option<SocketAddr>)> {
        match self {
            Self::Tcp(stream, peer) => {
                stream
                    .set_nonblocking(true)
                    .map_err(|e| kj::failed!("setting TCP socket nonblocking: {e}"))?;
                let tokio = tokio::net::TcpStream::from_std(stream)
                    .map_err(|e| kj::failed!("attaching TCP socket to worker loop: {e}"))?;
                Ok((Socket::Tcp(tokio), peer))
            }
            #[cfg(unix)]
            Self::Unix(stream) => {
                stream
                    .set_nonblocking(true)
                    .map_err(|e| kj::failed!("setting Unix socket nonblocking: {e}"))?;
                let tokio = tokio::net::UnixStream::from_std(stream)
                    .map_err(|e| kj::failed!("attaching Unix socket to worker loop: {e}"))?;
                Ok((Socket::Unix(tokio), None))
            }
        }
    }
}

/// How the acceptor thread binds a non-loopback stream socket on its own `kj_rs_tokio::Runtime`.
pub enum BindSpec {
    Address { address: String, default_port: u16 },
    Inherited(socket2::Socket),
}

/// A connection the acceptor handed to a loop, with its count against that loop.
struct HandedStream {
    stream: StdAccepted,
    slot: Slot,
}

/// The failure that every loop's share reports, once there is one ([`StreamShare::accept`]).
type Fatal = Option<crate::Error>;

fn lock<T>(mutex: &Mutex<T>) -> MutexGuard<'_, T> {
    mutex.lock().unwrap_or_else(PoisonError::into_inner)
}

/// What the accept task and every loop's backlog share.
struct Shared {
    /// How many loops have not closed their share.
    open: AtomicUsize,
    /// Notified, to every waiter, once `open` reaches 0.
    all_closed: Notify,
    /// Notified once a backlog has room again, or a loop closed its share, for the task waiting
    /// for room.
    space: Notify,
}

/// One loop's backlog: the connections handed to it that it has not taken.
struct Inbox {
    /// Never held across an `.await`.
    queue: Mutex<Queue>,
    /// How many connections `queue` holds at most.
    backlog: usize,
    /// Notified once a connection is queued, for the loop waiting for one.
    ready: Notify,
    shared: Arc<Shared>,
}

#[derive(Default)]
struct Queue {
    items: VecDeque<HandedStream>,
    /// Whether the loop closed its share: nothing is queued from then on.
    closed: bool,
}

impl Inbox {
    /// Queues `handed`, unless the backlog is closed or full, which gives it back.
    fn try_push(&self, handed: HandedStream) -> std::result::Result<(), HandedStream> {
        let mut queue = lock(&self.queue);
        if queue.closed || queue.items.len() >= self.backlog {
            return Err(handed);
        }
        queue.items.push_back(handed);
        drop(queue);
        self.ready.notify_one();
        Ok(())
    }

    /// Whether the backlog is open, with room for another connection.
    fn has_room(&self) -> bool {
        let queue = lock(&self.queue);
        !queue.closed && queue.items.len() < self.backlog
    }

    /// The connection queued first, if any, which makes room for another.
    fn pop(&self) -> Option<HandedStream> {
        let handed = lock(&self.queue).items.pop_front()?;
        self.shared.space.notify_one();
        Some(handed)
    }

    /// Closes the backlog once; either drops queued connections before notifying waiters or
    /// returns them to the caller to drain.
    fn close_inner(&self, drop_queued: bool) -> VecDeque<HandedStream> {
        let queued = {
            let mut queue = lock(&self.queue);
            if queue.closed {
                return VecDeque::new();
            }
            queue.closed = true;
            std::mem::take(&mut queue.items)
        };
        let returned = if drop_queued {
            // Outside the lock: each connection closes, and stops counting against its loop.
            drop(queued);
            VecDeque::new()
        } else {
            queued
        };
        if self.shared.open.fetch_sub(1, Ordering::AcqRel) == 1 {
            self.shared.all_closed.notify_waiters();
        }
        self.shared.space.notify_one();
        returned
    }

    /// Closes the backlog, dropping what it holds; once only.
    fn close(&self) {
        let _ = self.close_inner(true);
    }

    /// Closes the backlog and returns any queued connections; once only.
    fn close_and_take(&self) -> VecDeque<HandedStream> {
        self.close_inner(false)
    }
}

/// A bound listener's worker backlogs and the coordinator's subscription to accept failures.
pub struct SharedStream {
    port: u16,
    pub shares: Vec<StreamShare>,
    pub fatal: watch::Receiver<Fatal>,
}

impl SharedStream {
    /// The port assigned at bind time, or zero for a Unix socket.
    #[must_use]
    pub fn port(&self) -> u16 {
        self.port
    }
}

/// One loop's share of a stream socket under `--multithreaded` ([`Acceptor::bind`]): the
/// connections handed to it.
///
/// Closing it, or dropping it, closes the loop's backlog, whose connections are then dropped, and
/// the acceptor hands that loop no more.
pub struct StreamShare {
    inbox: Arc<Inbox>,
    port: u16,
    fatal: watch::Receiver<Fatal>,
}

// Each share goes to the worker that serves it.
const _: () = {
    const fn send_sync<T: Send + Sync>() {}
    send_sync::<StreamShare>();
};

impl StreamShare {
    /// The socket's port, as [`kj_rs_io::TokioListener::port`] reports it.
    #[must_use]
    pub fn port(&self) -> u16 {
        self.port
    }

    /// The next connection handed to this loop, reattached to the current thread's tokio runtime.
    /// Dropping the future takes none.
    ///
    /// # Errors
    ///
    /// The socket's failure to accept, or a failure of the acceptor task itself, which every
    /// loop's share reports at once, ahead of what its backlog holds.
    pub async fn accept(&self) -> Result<Accepted> {
        let mut fatal = self.fatal.clone();
        loop {
            // Charge Tokio's coop budget before popping so a sustained burst cannot starve other
            // tasks on the worker loop, while keeping the future cancel-safe.
            tokio::task::consume_budget().await;
            // Registered before the backlog is looked at, so that a connection queued after the
            // look wakes the wait.
            let mut ready = std::pin::pin!(self.inbox.ready.notified());
            ready.as_mut().enable();
            if let Some(error) = &*fatal.borrow() {
                return Err(error.clone());
            }
            if let Some(handed) = self.inbox.pop() {
                if let Some(accepted) = attach(handed) {
                    return Ok(accepted);
                }
                continue;
            }
            let failed = std::pin::pin!(fatal.wait_for(Option::is_some));
            // The failure is read before the next `.await`: its guard is not `Send`.
            let ended = match futures::future::select(failed, ready).await {
                Either::Left((Ok(failure), _)) => {
                    if let Some(error) = &*failure {
                        return Err(error.clone());
                    }
                    false
                }
                Either::Left((Err(_), _)) => true,
                Either::Right(_) => false,
            };
            if ended {
                // The acceptor task ended without a failure, as the run drains or every loop
                // closed its share: nothing more is queued, and the listener's own drain ends it.
                while let Some(handed) = self.inbox.pop() {
                    if let Some(accepted) = attach(handed) {
                        return Ok(accepted);
                    }
                }
                return std::future::pending().await;
            }
        }
    }

    /// Takes no more connections, dropping those handed to this loop that it has not taken, which
    /// closes them, and preventing further handoffs.
    pub fn close(&self) {
        self.inbox.close();
    }

    /// Takes no more connections and returns any already-accepted connections still queued in this
    /// loop's backlog, reattached to the current thread's tokio runtime for graceful drain.
    pub fn close_and_drain(&self) -> Vec<Accepted> {
        self.inbox
            .close_and_take()
            .into_iter()
            .filter_map(attach)
            .collect()
    }
}

/// Reattaches a detached connection to the current loop's tokio runtime. A failure on one
/// connection is logged and drops only that connection (and its slot).
fn attach(HandedStream { stream, slot }: HandedStream) -> Option<Accepted> {
    match stream.into_socket() {
        Ok((socket, peer)) => Some(Accepted::Socket(socket, peer, Some(slot))),
        Err(error) => {
            super::log_connection_error("attaching accepted connection to worker loop", &error);
            None
        }
    }
}

impl Drop for StreamShare {
    fn drop(&mut self) {
        self.inbox.close();
    }
}

/// A bind request sent from the coordinator to the dedicated `"workerd-accept"` thread.
struct BindCommand {
    spec: BindSpec,
    reply: oneshot::Sender<Result<SharedStream>>,
}

/// Synchronization state for waiting on the `"workerd-accept"` thread to exit.
#[derive(Default)]
struct AcceptorState {
    ended: Mutex<bool>,
    condvar: Condvar,
    notify: Notify,
}

impl AcceptorState {
    fn mark_ended(&self) {
        *lock(&self.ended) = true;
        self.condvar.notify_all();
        self.notify.notify_waiters();
    }

    async fn wait_ended_by_async(&self, deadline: Instant) -> bool {
        loop {
            let mut notified = std::pin::pin!(self.notify.notified());
            notified.as_mut().enable();
            if *lock(&self.ended) {
                return true;
            }
            let deadline = tokio::time::Instant::from_std(deadline);
            if tokio::time::timeout_at(deadline, notified).await.is_err() {
                return *lock(&self.ended);
            }
        }
    }

    fn wait_ended_by(&self, deadline: Instant) -> bool {
        let timeout = deadline.saturating_duration_since(Instant::now());
        let waited = self
            .condvar
            .wait_timeout_while(lock(&self.ended), timeout, |ended| !*ended);
        let (ended, _) = waited.unwrap_or_else(PoisonError::into_inner);
        *ended
    }
}

/// Marks [`AcceptorState`] ended when the `"workerd-accept"` thread exits.
struct AcceptorDone(Arc<AcceptorState>);

impl Drop for AcceptorDone {
    fn drop(&mut self) {
        self.0.mark_ended();
    }
}

/// Dedicated lightweight OS thread (`"workerd-accept"`) for shared stream sockets.
///
/// Owns a bare `kj_rs_tokio::Runtime` (no `LoopIo`, `WorkerFactory`, or V8), binds non-loopback
/// stream sockets on that runtime, and accepts connections into per-loop [`StreamShare`] backlogs.
pub struct Acceptor {
    commands: Option<mpsc::Sender<BindCommand>>,
    stop: watch::Sender<bool>,
    state: Arc<AcceptorState>,
    handle: Option<std::thread::JoinHandle<()>>,
    /// Set once an explicit stop timed out, so `Drop` does not wait a second time for a wedged
    /// thread while still joining if an in-flight `stop_async` future is cancelled mid-await.
    stop_timed_out: bool,
}

impl Acceptor {
    /// Spawns the `"workerd-accept"` OS thread following `phase`.
    pub fn start(phase: watch::Receiver<AcceptorPhase>, loops: usize) -> Result<Self> {
        let spread = Spread::new(loops);
        let (commands, rx) = mpsc::channel(BIND_COMMAND_CAPACITY);
        let (stop, stop_rx) = watch::channel(false);
        let state = Arc::new(AcceptorState::default());
        let thread_state = Arc::clone(&state);
        let within = crate::log::within_thread();
        let handle = std::thread::Builder::new()
            .name("workerd-accept".to_owned())
            .spawn(move || {
                let _done = AcceptorDone(thread_state);
                within(Box::new(move || {
                    run_acceptor_thread(rx, phase, stop_rx, loops, spread);
                }));
            })
            .map_err(|e| kj::failed!("spawning acceptor thread: {e}"))?;
        Ok(Self {
            commands: Some(commands),
            stop,
            state,
            handle: Some(handle),
            stop_timed_out: false,
        })
    }

    /// Binds `spec` on the acceptor thread's `kj_rs_tokio::Runtime` and starts accepting its
    /// connections once the coordinator signals [`AcceptorPhase::Serving`].
    pub async fn bind(&self, spec: BindSpec) -> Result<SharedStream> {
        let Some(commands) = &self.commands else {
            return Err(kj::failed!(
                "the acceptor thread is no longer accepting bind requests"
            ));
        };
        let (reply, response) = oneshot::channel();
        commands
            .send(BindCommand { spec, reply })
            .await
            .map_err(|_| kj::failed!("the acceptor thread ended before binding the socket"))?;
        response
            .await
            .map_err(|_| kj::failed!("the acceptor thread ended while binding the socket"))?
    }

    /// Closes the bind command channel so the acceptor thread can exit as soon as every accept
    /// task finishes (on drain or once all shares close).
    pub fn finish_binding(&mut self) {
        self.commands = None;
    }

    fn request_stop(&mut self) {
        self.commands = None;
        self.stop.send_replace(true);
    }

    fn finish_stop(&mut self, ended: bool) -> bool {
        if ended {
            if let Some(handle) = self.handle.take() {
                let _ = handle.join();
            }
        } else {
            self.stop_timed_out = true;
        }
        ended
    }

    /// Signals the acceptor thread to stop and waits for it until `deadline` without blocking the
    /// current thread, joining the OS thread once ended. Returns whether the thread exited.
    pub async fn stop_async(&mut self, deadline: Instant) -> bool {
        self.request_stop();
        let ended = self.state.wait_ended_by_async(deadline).await;
        self.finish_stop(ended)
    }

    /// Signals the acceptor thread to stop and waits synchronously until `deadline`, joining the
    /// OS thread once ended. Returns whether the thread exited.
    pub fn stop_sync(&mut self, deadline: Instant) -> bool {
        self.request_stop();
        let ended = self.state.wait_ended_by(deadline);
        self.finish_stop(ended)
    }
}

impl Drop for Acceptor {
    fn drop(&mut self) {
        if self.handle.is_some() && !self.stop_timed_out {
            let _ = self.stop_sync(Instant::now() + ACCEPTOR_DROP_TIMEOUT);
        }
    }
}

/// Publishes `error` on every channel in `fatals` that has not already recorded a failure.
fn publish_fatal(fatals: &[Arc<watch::Sender<Fatal>>], error: &crate::Error) {
    for fatal in fatals {
        fatal.send_if_modified(|slot| {
            if slot.is_none() {
                *slot = Some(error.clone());
                true
            } else {
                false
            }
        });
    }
}

/// Entry point of the `"workerd-accept"` OS thread.
fn run_acceptor_thread(
    mut commands: mpsc::Receiver<BindCommand>,
    phase: watch::Receiver<AcceptorPhase>,
    mut stop: watch::Receiver<bool>,
    loops: usize,
    spread: Arc<Spread>,
) {
    let mut runtime = match kj_rs_tokio::Runtime::new() {
        Ok(runtime) => runtime,
        Err(error) => {
            tracing::error!("acceptor runtime failed to start: {}", error.description());
            while let Ok(command) = commands.try_recv() {
                let _ = command.reply.send(Err(error.clone()));
            }
            return;
        }
    };
    let fatals: Rc<RefCell<Vec<Arc<watch::Sender<Fatal>>>>> = Rc::new(RefCell::new(Vec::new()));
    let loop_fatals = Rc::clone(&fatals);
    let result = runtime.block_on(async move {
        // Stopping cancels the whole loop, including any address lookup in progress.
        let stopped = std::pin::pin!(stop.wait_for(|stopped| *stopped));
        let serving = std::pin::pin!(async {
            let mut tasks: FuturesUnordered<LocalBoxFuture<'static, ()>> = FuturesUnordered::new();
            loop {
                let mut command = std::pin::pin!(commands.recv().fuse());
                futures::select_biased! {
                    () = tasks.select_next_some() => {}
                    cmd = command => {
                        let Some(BindCommand { spec, reply }) = cmd else {
                            break;
                        };
                        let bound = bind_on_acceptor(
                            spec,
                            loops,
                            &spread,
                            &phase,
                            &tasks,
                            &loop_fatals,
                        )
                        .await;
                        let _ = reply.send(bound);
                    }
                }
            }
            // Once binding finishes, only live listeners keep this thread running.
            while tasks.next().await.is_some() {}
        });
        futures::future::select(stopped, serving).await;
    });
    if let Err(error) = result {
        tracing::error!("acceptor thread failed: {}", error.description());
        publish_fatal(&fatals.borrow(), &error);
    }
}

/// Binds one socket and schedules its accept loop on the acceptor's runtime.
async fn bind_on_acceptor(
    spec: BindSpec,
    loops: usize,
    spread: &Arc<Spread>,
    phase: &watch::Receiver<AcceptorPhase>,
    tasks: &FuturesUnordered<LocalBoxFuture<'static, ()>>,
    fatals: &RefCell<Vec<Arc<watch::Sender<Fatal>>>>,
) -> Result<SharedStream> {
    let listener = match spec {
        BindSpec::Address {
            address,
            default_port,
        } => kj_rs_io::TokioAddress::parse_str(&address, default_port)
            .await?
            .listen()?,
        BindSpec::Inherited(socket) => super::wrap_inherited(socket)?,
    };
    let port = listener.port()?;
    let (accepting, shares) =
        Accepting::new_with_spread(loops, DEFAULT_BACKLOG, port, Arc::clone(spread));
    let fatal = accepting.fatal.subscribe();
    fatals.borrow_mut().push(Arc::clone(&accepting.fatal));
    let phase = phase.clone();
    tasks.push(Box::pin(async move {
        accepting.run(phase, || accept_std(&listener)).await;
    }));
    Ok(SharedStream {
        port,
        shares,
        fatal,
    })
}

/// Accepts one connection from `listener` and detaches it from the acceptor's tokio runtime.
/// If detaching a single accepted socket fails, logs it and continues accepting.
async fn accept_std(listener: &kj_rs_io::TokioListener) -> Result<StdAccepted> {
    loop {
        let (socket, peer) = listener.accept().await?;
        match StdAccepted::from_socket(socket, peer) {
            Ok(stream) => return Ok(stream),
            Err(error) => super::log_connection_error("detaching accepted connection", &error),
        }
    }
}

/// Whether a loop has room for another connection ([`Accepting::wait_for_room`]).
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
enum Room {
    /// An open loop has room in its backlog.
    Available,
    /// Every loop closed its share.
    AllClosed,
    /// The run drains or stops, or is gone.
    Draining,
}

/// What a test runs between a pick and its hand-off ([`Accepting`]).
#[cfg(test)]
type OnPick = Box<dyn FnOnce(usize) + Send>;

/// The task that accepts a shared socket's connections.
struct Accepting {
    /// Where each loop takes the connections handed to it.
    inboxes: Vec<Arc<Inbox>>,
    shared: Arc<Shared>,
    spread: Arc<Spread>,
    /// Where a failure becomes every loop's.
    fatal: Arc<watch::Sender<Fatal>>,
    /// Run with the loop a connection was handed to, between its pick and its hand-off.
    #[cfg(test)]
    on_pick: Mutex<Option<OnPick>>,
}

impl Drop for Accepting {
    fn drop(&mut self) {
        // Covers Rust unwinding when `Accepting` is driven outside the C++ logger frame.
        if std::thread::panicking() {
            publish_fatal(
                std::slice::from_ref(&self.fatal),
                &kj::failed!("the task that accepts a shared socket failed"),
            );
        }
    }
}

impl Accepting {
    /// The task for `loops` loops with `backlog` connections each, and their shares of a socket
    /// on `port`.
    #[cfg(test)]
    fn new(loops: usize, backlog: usize, port: u16) -> (Self, Vec<StreamShare>) {
        Self::new_with_spread(loops, backlog, port, Spread::new(loops))
    }

    fn new_with_spread(
        loops: usize,
        backlog: usize,
        port: u16,
        spread: Arc<Spread>,
    ) -> (Self, Vec<StreamShare>) {
        debug_assert_eq!(spread.len(), loops);
        let common = Arc::new(Shared {
            open: AtomicUsize::new(loops),
            all_closed: Notify::new(),
            space: Notify::new(),
        });
        let (fatal, failed) = watch::channel(None);
        let inboxes: Vec<_> = (0..loops)
            .map(|_| {
                Arc::new(Inbox {
                    queue: Mutex::default(),
                    backlog: backlog.max(1),
                    ready: Notify::new(),
                    shared: Arc::clone(&common),
                })
            })
            .collect();
        let shares = inboxes
            .iter()
            .map(|inbox| StreamShare {
                inbox: Arc::clone(inbox),
                port,
                fatal: failed.clone(),
            })
            .collect();
        let accepting = Self {
            inboxes,
            shared: common,
            spread,
            fatal: Arc::new(fatal),
            #[cfg(test)]
            on_pick: Mutex::new(None),
        };
        (accepting, shares)
    }

    /// Accepts from the time every worker is ready until drain, failure or the last share closing.
    async fn run<A>(self, phase: watch::Receiver<AcceptorPhase>, accept: impl FnMut() -> A)
    where
        A: Future<Output = Result<StdAccepted>>,
    {
        self.run_with_backoff(phase, accept, || {
            tokio::time::sleep(ACCEPT_OVERLOAD_BACKOFF)
        })
        .await;
    }

    async fn run_with_backoff<A, B>(
        self,
        phase: watch::Receiver<AcceptorPhase>,
        accept: impl FnMut() -> A,
        backoff: impl FnMut() -> B,
    ) where
        A: Future<Output = Result<StdAccepted>>,
        B: Future<Output = ()>,
    {
        // Register before checking the count. Closing the last share cancels even a task
        // still waiting for startup, an outstanding accept or an overload backoff.
        let mut all_closed = std::pin::pin!(self.shared.all_closed.notified());
        all_closed.as_mut().enable();
        if self.shared.open.load(Ordering::Acquire) == 0 {
            return;
        }
        let serving = std::pin::pin!(self.serve(phase, accept, backoff));
        futures::future::select(all_closed, serving).await;
    }

    async fn serve<A, B>(
        &self,
        mut phase: watch::Receiver<AcceptorPhase>,
        mut accept: impl FnMut() -> A,
        mut backoff: impl FnMut() -> B,
    ) where
        A: Future<Output = Result<StdAccepted>>,
        B: Future<Output = ()>,
    {
        // Until the loops serve, connections wait in the kernel, as on one loop before its
        // listeners start.
        let serving = match phase
            .wait_for(|phase| *phase >= AcceptorPhase::Serving)
            .await
        {
            Ok(phase) => *phase == AcceptorPhase::Serving,
            Err(_) => false,
        };
        if !serving {
            return;
        }
        // How many connections in a row were handed out without a wait (`YIELD_AFTER_ACCEPTS`).
        let mut unwaited = 0;
        loop {
            if unwaited >= YIELD_AFTER_ACCEPTS {
                tokio::task::yield_now().await;
                unwaited = 0;
            }
            let mut waited = false;
            // A connection is accepted only once a loop can take it: until then, new connections
            // wait in the kernel's queue.
            if noting_waits(&mut waited, self.wait_for_room(&mut phase)).await != Room::Available {
                return;
            }
            let accepted = {
                let ends =
                    std::pin::pin!(phase.wait_for(|phase| *phase >= AcceptorPhase::Draining));
                let accepting = std::pin::pin!(noting_waits(&mut waited, accept()));
                match futures::future::select(ends, accepting).await {
                    Either::Left(_) => return,
                    Either::Right((accepted, _)) => accepted,
                }
            };
            match accepted {
                Ok(stream) => {
                    let handing = self.hand_out(stream, &mut phase);
                    if !noting_waits(&mut waited, handing).await {
                        return;
                    }
                }
                Err(error) if error.exception_type() == KjExceptionType::Overloaded => {
                    tracing::warn!(
                        "accept() overloaded, backing off briefly: {}",
                        error.description()
                    );
                    let ends =
                        std::pin::pin!(phase.wait_for(|phase| *phase >= AcceptorPhase::Draining));
                    let backoff = std::pin::pin!(backoff());
                    if let Either::Left(_) = futures::future::select(ends, backoff).await {
                        return;
                    }
                    waited = true;
                }
                Err(error) => {
                    // Every loop's at once, whatever its backlog holds.
                    publish_fatal(std::slice::from_ref(&self.fatal), &error);
                    return;
                }
            }
            unwaited = if waited { 0 } else { unwaited + 1 };
        }
    }

    /// Hands `stream` to the open loop with the fewest connections among those with room, waiting
    /// for room if none has it; false if the run drains first, or every loop closed its share,
    /// which drops the connection.
    async fn hand_out(
        &self,
        stream: StdAccepted,
        phase: &mut watch::Receiver<AcceptorPhase>,
    ) -> bool {
        let mut pending = Some(stream);
        while let Some(stream) = pending.take() {
            let Some(slot) = self.spread.pick(|index| {
                self.inboxes
                    .get(index)
                    .is_some_and(|inbox| inbox.has_room())
            }) else {
                if self.wait_for_room(phase).await != Room::Available {
                    return false;
                }
                pending = Some(stream);
                continue;
            };
            let index = slot.index();
            #[cfg(test)]
            {
                let on_pick = lock(&self.on_pick).take();
                if let Some(on_pick) = on_pick {
                    on_pick(index);
                }
            }
            let Some(inbox) = self.inboxes.get(index) else {
                drop(slot);
                return false;
            };
            // Only this task fills the backlogs, so the loop still has room; one that closed its
            // share since the pick gives the connection back, for another loop.
            let handed = HandedStream { stream, slot };
            if let Err(HandedStream { stream, slot }) = inbox.try_push(handed) {
                drop(slot);
                pending = Some(stream);
            }
        }
        true
    }

    /// Waits until an open loop has room in its backlog ([`Room::Available`]), every loop closed
    /// its share, or the run drains.
    async fn wait_for_room(&self, phase: &mut watch::Receiver<AcceptorPhase>) -> Room {
        loop {
            // Registered before the backlogs are looked at, so that room made after the look
            // wakes the wait.
            let mut notified = std::pin::pin!(self.shared.space.notified());
            notified.as_mut().enable();
            if self.shared.open.load(Ordering::Acquire) == 0 {
                return Room::AllClosed;
            }
            if self.inboxes.iter().any(|inbox| inbox.has_room()) {
                return Room::Available;
            }
            let ends = std::pin::pin!(phase.wait_for(|phase| *phase >= AcceptorPhase::Draining));
            if let Either::Left(_) = futures::future::select(ends, notified).await {
                return Room::Draining;
            }
        }
    }
}

/// `future`'s output; `waited` becomes true if it waited (was pending) on the way.
async fn noting_waits<F: Future>(waited: &mut bool, future: F) -> F::Output {
    let mut future = std::pin::pin!(future);
    std::future::poll_fn(|cx| {
        let polled = future.as_mut().poll(cx);
        if polled.is_pending() {
            *waited = true;
        }
        polled
    })
    .await
}

#[cfg(test)]
#[path = "stream-test.rs"]
mod tests;
