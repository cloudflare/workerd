// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

//! Coordinator alarm and clustered-service hub for `--multithreaded` mode.

use std::collections::HashMap;
use std::collections::VecDeque;
use std::rc::Rc;
use std::rc::Weak;
use std::sync::Arc;
use std::sync::Mutex;
use std::sync::PoisonError;
use std::time::Duration;
use std::time::Instant;
use std::time::SystemTime;

use futures::FutureExt;
use tokio::sync::Notify;
use tokio::sync::mpsc;
use tokio::sync::oneshot;
use tokio::sync::watch;

use super::serve_loop_port;
use crate::Result;
use crate::bridge::ffi;
use crate::cluster::ResultTask;
use crate::config::Server;
use crate::listen::loopback::LoopbackStream;

/// Capacity of each bounded channel carrying cluster alarm-index and coordinator-service updates
/// to the coordinator.
const ALARM_CHANNEL_CAPACITY: usize = 1024;

/// Maximum number of distinct `(unique_key, actor)` entries buffered in the coalescing alarm
/// outbox at once. Updates to already-queued actors coalesce in place without consuming additional
/// capacity; new actors beyond this cap fail with `Overloaded` before committing locally or
/// finishing actor open.
const ALARM_OUTBOX_CAPACITY: usize = 65_536;

/// Minimum interval between warnings for failed alarm writes whose waiters have all closed.
const ORPHANED_WARN_INTERVAL: Duration = Duration::from_secs(5);

/// Maximum number of consecutive events `pump_alarms` dispatches before yielding so a sustained
/// backlog does not starve other coordinator tasks (e.g. accept loops, cluster heartbeats).
const PUMP_YIELD_BATCH: usize = 32;

struct OrphanWarnLimiter {
    last_logged: Option<Instant>,
    suppressed: usize,
}

impl OrphanWarnLimiter {
    const fn new() -> Self {
        Self {
            last_logged: None,
            suppressed: 0,
        }
    }

    fn record(&mut self, now: Instant) -> Option<usize> {
        if self
            .last_logged
            .is_some_and(|last| now.saturating_duration_since(last) < ORPHANED_WARN_INTERVAL)
        {
            self.suppressed += 1;
            return None;
        }
        self.last_logged = Some(now);
        Some(std::mem::take(&mut self.suppressed))
    }
}

static ORPHANED_WARN_LIMITER: Mutex<OrphanWarnLimiter> = Mutex::new(OrphanWarnLimiter::new());

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
enum ScheduleOp {
    Delete,
    Set(SystemTime),
    Ensure(SystemTime),
}

/// Coalesced `setAlarm()` / `deleteAlarm()` / open-reconcile update forwarded from a Durable
/// Object thread to the coordinator for persistence in `metadata.sqlite`.
pub struct AlarmSchedule {
    unique_key: String,
    actor: String,
    name: Option<Vec<u8>>,
    op: ScheduleOp,
    /// True when at least one delete was coalesced into this entry, so a subsequent set or ensure
    /// removes any pre-existing row and in-memory scheduler entry before storing the new alarm.
    cleared: bool,
    /// Answered once the coordinator has persisted the update (multiple entries when coalesced).
    reply: Vec<oneshot::Sender<Result<()>>>,
}

impl AlarmSchedule {
    fn apply(
        &self,
        mut apply_schedule: impl FnMut(&str, Option<&[u8]>, Option<SystemTime>) -> Result<()>,
        mut apply_ensure: impl FnMut(&str, Option<&[u8]>, SystemTime) -> Result<()>,
    ) -> Result<()> {
        if self.cleared && !matches!(self.op, ScheduleOp::Delete) {
            apply_schedule(&self.actor, None, None)?;
        }
        match self.op {
            ScheduleOp::Delete => apply_schedule(&self.actor, None, None),
            ScheduleOp::Set(time) => apply_schedule(&self.actor, self.name.as_deref(), Some(time)),
            ScheduleOp::Ensure(time) => apply_ensure(&self.actor, self.name.as_deref(), time),
        }
    }

    fn reply(mut self, result: Result<()>) {
        let mut delivered = false;
        let last = self.reply.pop();
        for tx in self.reply {
            delivered |= tx.send(result.clone()).is_ok();
        }
        let err = match last {
            Some(tx) => match tx.send(result) {
                Ok(()) => {
                    delivered = true;
                    None
                }
                Err(res) => res.err(),
            },
            None => result.err(),
        };
        if !delivered && let Some(err) = err {
            let suppressed = ORPHANED_WARN_LIMITER
                .lock()
                .unwrap_or_else(PoisonError::into_inner)
                .record(Instant::now());
            if let Some(suppressed) = suppressed {
                tracing::warn!(
                    unique_key = %self.unique_key,
                    actor = %self.actor,
                    error = ?err,
                    suppressed,
                    "multithreaded alarm schedule failed after all waiters closed",
                );
            }
        }
    }
}

/// Coalescing FIFO queue of alarm updates waiting for the coordinator to persist them in
/// `metadata.sqlite`.
///
/// Pending updates coalesce by `(unique_key, actor)` up to `capacity` distinct actors, preserving
/// all committed updates in steady state and graceful drain (pending entries fail with
/// `Disconnected` if the coordinator stops, and new distinct keys beyond `capacity` fail with
/// `Overloaded`). Coalescing matches `AlarmStore`'s `COALESCE` name semantics: deletes record a
/// deletion boundary and clear any queued name, nameless sets preserve any previously queued name,
/// and named sets overwrite it. Closed waiters are pruned so dropped callers do not accumulate
/// stale senders.
struct OutboxQueue {
    order: VecDeque<(String, String)>,
    pending: HashMap<(String, String), AlarmSchedule>,
    capacity: usize,
}

impl Default for OutboxQueue {
    fn default() -> Self {
        Self::with_capacity(ALARM_OUTBOX_CAPACITY)
    }
}

impl OutboxQueue {
    fn with_capacity(capacity: usize) -> Self {
        Self {
            order: VecDeque::new(),
            pending: HashMap::new(),
            capacity,
        }
    }

    #[cfg(test)]
    fn is_empty(&self) -> bool {
        self.order.is_empty()
    }

    #[cfg(test)]
    fn len(&self) -> usize {
        self.order.len()
    }

    #[cfg(test)]
    fn push(
        &mut self,
        unique_key: String,
        actor: String,
        name: Option<Vec<u8>>,
        time: Option<SystemTime>,
        reply: oneshot::Sender<Result<()>>,
    ) {
        let op = time.map_or(ScheduleOp::Delete, ScheduleOp::Set);
        self.push_update(unique_key, actor, name, op, reply)
            .expect("test outbox within capacity");
    }

    fn push_update(
        &mut self,
        unique_key: String,
        actor: String,
        name: Option<Vec<u8>>,
        op: ScheduleOp,
        reply: oneshot::Sender<Result<()>>,
    ) -> Result<()> {
        let key = (unique_key, actor);
        if let Some(entry) = self.pending.get_mut(&key) {
            // Match `AlarmStore`: a delete clears the stored name and marks a deletion boundary,
            // while a nameless set/ensure preserves any previously queued name.
            match op {
                ScheduleOp::Delete => {
                    entry.name = None;
                    entry.op = ScheduleOp::Delete;
                    entry.cleared = true;
                }
                ScheduleOp::Set(time) => {
                    if name.is_some() {
                        entry.name = name;
                    }
                    entry.op = ScheduleOp::Set(time);
                }
                ScheduleOp::Ensure(time) => {
                    if name.is_some() {
                        entry.name = name;
                    }
                    entry.op = match entry.op {
                        // A queued delete whose SQLite write did not persist (the actor reopened
                        // with `time`): keep `cleared` so any stale row/name is removed before
                        // ensuring `time`.
                        ScheduleOp::Delete => ScheduleOp::Ensure(time),
                        // Consecutive ensures keep the earliest time, matching sequential
                        // `AlarmScheduler::ensure_alarm` calls.
                        ScheduleOp::Ensure(prev) => ScheduleOp::Ensure(prev.min(time)),
                        // Preserve an explicit set, but move earlier if the reopened SQLite state
                        // carries an earlier alarm (e.g. after a rolled-back write).
                        ScheduleOp::Set(prev) => ScheduleOp::Set(prev.min(time)),
                    };
                }
            }
            entry.reply.retain(|tx| !tx.is_closed());
            entry.reply.push(reply);
        } else {
            if self.pending.len() >= self.capacity {
                return Err(kj::overloaded!("the coordinator alarm outbox is full"));
            }
            let (name, cleared) = match op {
                ScheduleOp::Delete => (None, true),
                ScheduleOp::Set(_) | ScheduleOp::Ensure(_) => (name, false),
            };
            let schedule = AlarmSchedule {
                unique_key: key.0.clone(),
                actor: key.1.clone(),
                name,
                op,
                cleared,
                reply: vec![reply],
            };
            self.order.push_back(key.clone());
            self.pending.insert(key, schedule);
        }
        Ok(())
    }

    fn pop_front(&mut self) -> Option<AlarmSchedule> {
        while let Some(key) = self.order.pop_front() {
            if let Some(mut entry) = self.pending.remove(&key) {
                entry.reply.retain(|tx| !tx.is_closed());
                return Some(entry);
            }
        }
        None
    }
}

#[derive(Default)]
struct ScheduleQueueState {
    queue: OutboxQueue,
    /// Set when [`ScheduleReceiver`] is dropped (the coordinator stopped receiving).
    receiver_closed: bool,
    /// Set when the last [`AlarmHub`] is dropped (no more senders exist).
    senders_closed: bool,
}

#[derive(Default)]
struct ScheduleQueue {
    inner: Mutex<ScheduleQueueState>,
    notify: Notify,
}

impl ScheduleQueue {
    #[cfg(test)]
    fn is_closed(&self) -> bool {
        self.inner
            .lock()
            .unwrap_or_else(PoisonError::into_inner)
            .receiver_closed
    }
}

struct ScheduleReceiver {
    queue: Arc<ScheduleQueue>,
}

impl ScheduleReceiver {
    async fn recv(&self) -> Option<AlarmSchedule> {
        loop {
            let mut notified = std::pin::pin!(self.queue.notify.notified());
            // Register before locking so a concurrent push or close cannot miss this waiter.
            notified.as_mut().enable();
            {
                let mut state = self
                    .queue
                    .inner
                    .lock()
                    .unwrap_or_else(PoisonError::into_inner);
                if let Some(schedule) = state.queue.pop_front() {
                    return Some(schedule);
                }
                if state.senders_closed {
                    return None;
                }
            }
            notified.await;
        }
    }

    fn try_recv(&self) -> Option<AlarmSchedule> {
        let mut state = self
            .queue
            .inner
            .lock()
            .unwrap_or_else(PoisonError::into_inner);
        state.queue.pop_front()
    }
}

impl Drop for ScheduleReceiver {
    fn drop(&mut self) {
        let pending = {
            let mut state = self
                .queue
                .inner
                .lock()
                .unwrap_or_else(PoisonError::into_inner);
            state.receiver_closed = true;
            std::mem::take(&mut state.queue)
        };
        drop(pending);
    }
}

/// Async cluster alarm index update forwarded to the coordinator.
pub enum AlarmIndexUpdate {
    Arm {
        unique_key: String,
        actor: String,
        name: Option<Vec<u8>>,
        at_ms: Option<u64>,
        reply: oneshot::Sender<Result<()>>,
    },
    Opened {
        unique_key: String,
        actor: String,
        name: Option<Vec<u8>>,
        at_ms: u64,
        reply: oneshot::Sender<Result<()>>,
    },
    Elsewhere {
        unique_key: String,
        actor: String,
        leader: String,
        now_ms: u64,
        reply: oneshot::Sender<Result<bool>>,
    },
}

/// Coordinator-side receivers paired with an [`AlarmHub`].
pub struct AlarmReceivers {
    schedule: ScheduleReceiver,
    index: mpsc::Receiver<AlarmIndexUpdate>,
    ports: mpsc::Receiver<LoopbackStream>,
}

impl AlarmReceivers {
    /// Returns a coordinator-side handle that can synchronously flush buffered schedule updates
    /// during shutdown or drop (early error or task cancellation) after worker threads have
    /// exited.
    #[must_use]
    pub fn drain_handle(&self) -> AlarmDrain {
        AlarmDrain {
            schedule: Arc::clone(&self.schedule.queue),
        }
    }
}

/// Coordinator-side handle for synchronously flushing any remaining buffered alarm schedules
/// into [`Server`] during shutdown, `--watch` reload, or drop (early error or task cancellation).
#[derive(Clone)]
pub struct AlarmDrain {
    schedule: Arc<ScheduleQueue>,
}

impl AlarmDrain {
    /// Closes the schedule outbox so no further updates are accepted, then synchronously persists
    /// every buffered schedule currently in the outbox into `server`'s namespaces and replies to
    /// any remaining waiters. Logs a summary warning on `stderr` if any drained update fails to
    /// persist, since during shutdown or `--watch` reload worker waiters may not run before the
    /// process exits or `exec`s.
    pub fn drain(&self, server: &Weak<Server>) {
        let mut failed = 0usize;
        let mut first_error = None;
        self.drain_with(|schedule| {
            if let Err(err) = dispatch_alarm_schedule(server, schedule) {
                if first_error.is_none() {
                    first_error = Some(err);
                }
                failed += 1;
            }
        });
        if let Some(first) = first_error {
            use std::io::Write as _;
            let _ = writeln!(
                std::io::stderr(),
                "workerd: {failed} buffered alarm update(s) failed to persist during drain \
                 (first error: {first})"
            );
        }
    }

    fn drain_with(&self, mut on_schedule: impl FnMut(AlarmSchedule)) {
        let mut pending = {
            let mut state = self
                .schedule
                .inner
                .lock()
                .unwrap_or_else(PoisonError::into_inner);
            state.receiver_closed = true;
            std::mem::take(&mut state.queue)
        };
        while let Some(schedule) = pending.pop_front() {
            on_schedule(schedule);
        }
    }
}

/// Forwards alarm schedule updates, cluster alarm index writes, and coordinator-hosted service
/// loopback sessions from worker and Durable Object threads to the coordinator thread.
pub struct AlarmHub {
    schedule: Arc<ScheduleQueue>,
    index: mpsc::Sender<AlarmIndexUpdate>,
    ports: mpsc::Sender<LoopbackStream>,
}

impl Drop for AlarmHub {
    fn drop(&mut self) {
        {
            let mut state = self
                .schedule
                .inner
                .lock()
                .unwrap_or_else(PoisonError::into_inner);
            state.senders_closed = true;
        }
        self.schedule.notify.notify_one();
    }
}

impl AlarmHub {
    #[must_use]
    pub fn new() -> (Arc<Self>, AlarmReceivers) {
        let schedule = Arc::new(ScheduleQueue::default());
        let (index_tx, index_rx) = mpsc::channel(ALARM_CHANNEL_CAPACITY);
        let (ports_tx, ports_rx) = mpsc::channel(ALARM_CHANNEL_CAPACITY);
        (
            Arc::new(Self {
                schedule: Arc::clone(&schedule),
                index: index_tx,
                ports: ports_tx,
            }),
            AlarmReceivers {
                schedule: ScheduleReceiver { queue: schedule },
                index: index_rx,
                ports: ports_rx,
            },
        )
    }

    async fn send_index(&self, update: AlarmIndexUpdate) -> Result<()> {
        self.index
            .send(update)
            .await
            .map_err(|_| kj::disconnected!("the alarm coordinator has stopped"))
    }

    /// Enqueues an alarm update for the coordinator's `metadata.sqlite` in FIFO call order
    /// (coalescing repeated updates for the same `(unique_key, actor)`) and returns a future that
    /// resolves once the coordinator has persisted it, without blocking the calling worker thread.
    ///
    /// Fails synchronously with `Disconnected` if the coordinator has already stopped receiving
    /// alarm updates so `ActorSqlite` can roll back the transaction before committing.
    pub fn schedule(
        &self,
        unique_key: String,
        actor: String,
        name: Option<Vec<u8>>,
        time: Option<SystemTime>,
    ) -> Result<ResultTask> {
        let op = time.map_or(ScheduleOp::Delete, ScheduleOp::Set);
        self.enqueue(unique_key, actor, name, op)
    }

    /// Enqueues an open-time alarm reconciliation for the coordinator's `metadata.sqlite`,
    /// ensuring an alarm is scheduled at `time` or earlier without clobbering a waiting, running,
    /// or retrying alarm that already covers `time`.
    ///
    /// Fails synchronously with `Disconnected` if the coordinator has already stopped receiving
    /// alarm updates.
    pub fn ensure(
        &self,
        unique_key: String,
        actor: String,
        name: Option<Vec<u8>>,
        time: SystemTime,
    ) -> Result<ResultTask> {
        self.enqueue(unique_key, actor, name, ScheduleOp::Ensure(time))
    }

    fn enqueue(
        &self,
        unique_key: String,
        actor: String,
        name: Option<Vec<u8>>,
        op: ScheduleOp,
    ) -> Result<ResultTask> {
        let (reply, rx) = oneshot::channel();
        {
            let mut state = self
                .schedule
                .inner
                .lock()
                .unwrap_or_else(PoisonError::into_inner);
            if state.receiver_closed {
                return Err(kj::disconnected!("the alarm coordinator has stopped"));
            }
            state
                .queue
                .push_update(unique_key, actor, name, op, reply)?;
        }
        self.schedule.notify.notify_one();
        Ok(ResultTask::new(async move {
            rx.await.map_err(|_| {
                kj::disconnected!("the alarm coordinator stopped before storing alarm")
            })?
        }))
    }

    /// Indexes a Durable Object's alarm (or clears it when `at_ms` is `None`) in the coordinator's
    /// cluster alarm index.
    pub async fn arm_alarm(
        &self,
        unique_key: String,
        actor: String,
        name: Option<Vec<u8>>,
        at_ms: Option<u64>,
    ) -> Result<()> {
        let (reply, rx) = oneshot::channel();
        self.send_index(AlarmIndexUpdate::Arm {
            unique_key,
            actor,
            name,
            at_ms,
            reply,
        })
        .await?;
        rx.await
            .map_err(|_| kj::disconnected!("the alarm coordinator stopped before indexing alarm"))?
    }

    /// Records an alarm observed when opening a Durable Object in the coordinator's cluster alarm
    /// index.
    pub async fn opened_alarm(
        &self,
        unique_key: String,
        actor: String,
        name: Option<Vec<u8>>,
        at_ms: u64,
    ) -> Result<()> {
        let (reply, rx) = oneshot::channel();
        self.send_index(AlarmIndexUpdate::Opened {
            unique_key,
            actor,
            name,
            at_ms,
            reply,
        })
        .await?;
        rx.await
            .map_err(|_| kj::disconnected!("the alarm coordinator stopped before indexing alarm"))?
    }

    /// Checks whether an alarm for an object led by `leader` should be retried later, through the
    /// coordinator's cluster alarm index.
    pub async fn alarm_elsewhere(
        &self,
        unique_key: String,
        actor: String,
        leader: String,
        now_ms: u64,
    ) -> Result<bool> {
        let (reply, rx) = oneshot::channel();
        self.send_index(AlarmIndexUpdate::Elsewhere {
            unique_key,
            actor,
            leader,
            now_ms,
            reply,
        })
        .await?;
        rx.await
            .map_err(|_| kj::disconnected!("the alarm coordinator stopped before checking alarm"))?
    }

    /// Connects a persistent `WorkerdDebugPort` loop session from a worker thread to the
    /// coordinator (for coordinator-hosted services such as `cache` and local-disk `bucket`
    /// services).
    pub fn open_loop_port(&self, stream: LoopbackStream) -> Result<()> {
        match self.ports.try_send(stream) {
            Ok(()) => Ok(()),
            Err(mpsc::error::TrySendError::Full(_)) => {
                Err(kj::overloaded!("the coordinator loop-port queue is full"))
            }
            Err(mpsc::error::TrySendError::Closed(_)) => {
                Err(kj::disconnected!("the alarm coordinator has stopped"))
            }
        }
    }
}

enum AlarmEvent {
    Stop,
    Schedule(Option<AlarmSchedule>),
    Index(Option<AlarmIndexUpdate>),
    Port(Option<LoopbackStream>),
}

/// Drives forwarded alarm updates and coordinator-hosted service streams on the coordinator until
/// all senders close or `stop_serving` flips to `true`.
///
/// Uses fair `select!` across the coalescing schedule outbox, cluster-index channel, and
/// loop-port channel so sustained alarm writes cannot starve index updates or service streams,
/// while biasing `stop_serving` ahead of new work. Per-actor ordering relies on
/// `dispatch_alarm_schedule` applying each popped update synchronously on the coordinator thread
/// before the next schedule is popped.
pub async fn pump_alarms(
    server: Weak<Server>,
    receivers: AlarmReceivers,
    stop_serving: watch::Receiver<bool>,
) {
    let port_stop = stop_serving.clone();
    pump_alarms_with(
        receivers,
        stop_serving,
        |schedule| {
            let _ = dispatch_alarm_schedule(&server, schedule);
        },
        |update| dispatch_alarm_update(&server, update),
        |stream| dispatch_loop_port(&server, stream, port_stop.clone()),
    )
    .await;
}

async fn pump_alarms_with(
    mut receivers: AlarmReceivers,
    mut stop_serving: watch::Receiver<bool>,
    mut on_schedule: impl FnMut(AlarmSchedule),
    mut on_index: impl FnMut(AlarmIndexUpdate),
    mut on_port: impl FnMut(LoopbackStream),
) {
    if *stop_serving.borrow() {
        return;
    }
    let mut dispatched = 0usize;
    loop {
        let next = {
            let mut stop = std::pin::pin!(
                async {
                    let _ = stop_serving.wait_for(|&stopped| stopped).await;
                }
                .fuse()
            );
            let mut work = std::pin::pin!(
                async {
                    let mut sched = std::pin::pin!(receivers.schedule.recv().fuse());
                    let mut index = std::pin::pin!(receivers.index.recv().fuse());
                    let mut port = std::pin::pin!(receivers.ports.recv().fuse());
                    futures::select! {
                        s = sched => AlarmEvent::Schedule(s),
                        i = index => AlarmEvent::Index(i),
                        p = port => AlarmEvent::Port(p),
                    }
                }
                .fuse()
            );
            futures::select_biased! {
                () = stop => AlarmEvent::Stop,
                event = work => event,
            }
        };
        match next {
            AlarmEvent::Stop => break,
            AlarmEvent::Schedule(Some(schedule)) => on_schedule(schedule),
            AlarmEvent::Index(Some(update)) => on_index(update),
            AlarmEvent::Port(Some(stream)) => on_port(stream),
            AlarmEvent::Schedule(None) | AlarmEvent::Index(None) | AlarmEvent::Port(None) => {
                if *stop_serving.borrow() {
                    break;
                }
                // All three senders live on the same `Arc<AlarmHub>`, so one closing means all are
                // closing; drain any buffered items before returning, yielding every
                // `PUMP_YIELD_BATCH` items so a large backlog does not starve coordinator tasks.
                while let Some(schedule) = receivers.schedule.try_recv() {
                    on_schedule(schedule);
                    dispatched += 1;
                    if dispatched >= PUMP_YIELD_BATCH {
                        dispatched = 0;
                        tokio::task::yield_now().await;
                        if *stop_serving.borrow() {
                            break;
                        }
                    }
                }
                while !*stop_serving.borrow()
                    && let Ok(update) = receivers.index.try_recv()
                {
                    on_index(update);
                    dispatched += 1;
                    if dispatched >= PUMP_YIELD_BATCH {
                        dispatched = 0;
                        tokio::task::yield_now().await;
                    }
                }
                while !*stop_serving.borrow()
                    && let Ok(stream) = receivers.ports.try_recv()
                {
                    on_port(stream);
                    dispatched += 1;
                    if dispatched >= PUMP_YIELD_BATCH {
                        dispatched = 0;
                        tokio::task::yield_now().await;
                    }
                }
                break;
            }
        }
        dispatched += 1;
        if dispatched >= PUMP_YIELD_BATCH {
            dispatched = 0;
            tokio::task::yield_now().await;
        }
    }
}

fn dispatch_alarm_schedule(
    server: &Weak<Server>,
    schedule: AlarmSchedule,
) -> std::result::Result<(), String> {
    let result = if let Some(server) = server.upgrade() {
        if let Some(namespace) = server.namespace_by_unique_key(&schedule.unique_key) {
            schedule.apply(
                |actor, name, time| namespace.apply_forwarded_alarm(actor, name, time),
                |actor, name, time| namespace.ensure_forwarded_alarm(actor, name, time),
            )
        } else {
            Err(kj::failed!(
                "alarm update for unknown Durable Object namespace {:?}",
                schedule.unique_key
            ))
        }
    } else {
        Err(kj::disconnected!("the alarm coordinator has stopped"))
    };
    let error = result.as_ref().err().map(|e| e.description().to_owned());
    schedule.reply(result);
    match error {
        None => Ok(()),
        Some(err) => Err(err),
    }
}

fn dispatch_alarm_update(server: &Weak<Server>, update: AlarmIndexUpdate) {
    let Some(server) = server.upgrade() else {
        fail_alarm_update(
            update,
            kj::disconnected!("the alarm coordinator has stopped"),
        );
        return;
    };
    handle_alarm_update(&server, update);
}

fn dispatch_loop_port(
    server: &Weak<Server>,
    stream: LoopbackStream,
    stop_serving: watch::Receiver<bool>,
) {
    if *stop_serving.borrow() {
        return;
    }
    let Some(server) = server.upgrade() else {
        return;
    };
    let factory = Rc::clone(server.factory());
    server.factory().spawn_detached(serve_loop_port(
        factory,
        stream,
        ffi::LoopOrigin::Local,
        stop_serving,
        "coordinator loop RPC session failed",
    ));
}

fn fail_alarm_update(update: AlarmIndexUpdate, err: crate::Error) {
    match update {
        AlarmIndexUpdate::Arm { reply, .. } | AlarmIndexUpdate::Opened { reply, .. } => {
            let _ = reply.send(Err(err));
        }
        AlarmIndexUpdate::Elsewhere { reply, .. } => {
            let _ = reply.send(Err(err));
        }
    }
}

fn handle_alarm_update(server: &Server, update: AlarmIndexUpdate) {
    match update {
        AlarmIndexUpdate::Arm {
            unique_key,
            actor,
            name,
            at_ms,
            reply,
        } => {
            let Some(cluster) = server.cluster().map(|node| Rc::clone(&node.cluster)) else {
                let _ = reply.send(Ok(()));
                return;
            };
            server.factory().spawn_detached(async move {
                let result = cluster
                    .arm_alarm(&unique_key, &actor, name.as_deref(), at_ms)
                    .await
                    .map_err(|e| kj::failed!("indexing an alarm: {e}"));
                let _ = reply.send(result);
            });
        }
        AlarmIndexUpdate::Opened {
            unique_key,
            actor,
            name,
            at_ms,
            reply,
        } => {
            let Some(cluster) = server.cluster().map(|node| Rc::clone(&node.cluster)) else {
                let _ = reply.send(Ok(()));
                return;
            };
            server.factory().spawn_detached(async move {
                let result = cluster
                    .opened_alarm(&unique_key, &actor, name.as_deref(), at_ms)
                    .await
                    .map_err(|e| kj::failed!("indexing an alarm: {e}"));
                let _ = reply.send(result);
            });
        }
        AlarmIndexUpdate::Elsewhere {
            unique_key,
            actor,
            leader,
            now_ms,
            reply,
        } => {
            let Some(cluster) = server.cluster().map(|node| Rc::clone(&node.cluster)) else {
                let _ = reply.send(Ok(false));
                return;
            };
            server.factory().spawn_detached(async move {
                let result = cluster
                    .alarm_elsewhere(&unique_key, &actor, &leader, now_ms)
                    .await
                    .map_err(|e| kj::failed!("checking an alarm: {e}"));
                let _ = reply.send(result);
            });
        }
    }
}

#[cfg(test)]
#[path = "alarm-test.rs"]
mod tests;
