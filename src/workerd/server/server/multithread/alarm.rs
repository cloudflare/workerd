// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

//! Coordinator alarm and clustered-service hub for `--multithreaded` mode.

use std::rc::Rc;
use std::rc::Weak;
use std::sync::Arc;
use std::sync::mpsc as std_mpsc;
use std::time::SystemTime;

use futures::FutureExt;
use tokio::sync::mpsc;
use tokio::sync::oneshot;
use tokio::sync::watch;

use super::serve_loop_port;
use crate::Result;
use crate::bridge::ffi;
use crate::config::Server;
use crate::listen::loopback::LoopbackStream;

/// Capacity of each bounded channel carrying alarm and coordinator-service updates to the
/// coordinator.
const ALARM_CHANNEL_CAPACITY: usize = 1024;

/// Synchronous `setAlarm()` / `deleteAlarm()` update forwarded from a Durable Object thread to the
/// coordinator over its own dedicated channel so bursts of async cluster index or cache requests
/// cannot cause alarm commits to fail with `Overloaded`.
pub struct AlarmSchedule {
    unique_key: String,
    actor: String,
    name: Option<Vec<u8>>,
    time: Option<SystemTime>,
    reply: std_mpsc::SyncSender<Result<()>>,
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
    schedule: mpsc::Receiver<AlarmSchedule>,
    index: mpsc::Receiver<AlarmIndexUpdate>,
    ports: mpsc::Receiver<LoopbackStream>,
}

/// Forwards alarm schedule updates, cluster alarm index writes, and coordinator-hosted service
/// loopback sessions from worker and Durable Object threads to the coordinator thread.
pub struct AlarmHub {
    schedule: mpsc::Sender<AlarmSchedule>,
    index: mpsc::Sender<AlarmIndexUpdate>,
    ports: mpsc::Sender<LoopbackStream>,
}

impl AlarmHub {
    #[must_use]
    pub fn new() -> (Arc<Self>, AlarmReceivers) {
        let (schedule_tx, schedule_rx) = mpsc::channel(ALARM_CHANNEL_CAPACITY);
        let (index_tx, index_rx) = mpsc::channel(ALARM_CHANNEL_CAPACITY);
        let (ports_tx, ports_rx) = mpsc::channel(ALARM_CHANNEL_CAPACITY);
        (
            Arc::new(Self {
                schedule: schedule_tx,
                index: index_tx,
                ports: ports_tx,
            }),
            AlarmReceivers {
                schedule: schedule_rx,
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

    /// Sends an alarm update to the coordinator and blocks the calling DO thread until the
    /// coordinator has persisted it in `metadata.sqlite`.
    ///
    /// Safe to call from inside a DO thread's Tokio runtime because graceful coordinator shutdown
    /// awaits worker exit via [`tokio::sync::Notify`] while keeping [`pump_alarms`] running, and
    /// abort or drop paths close the coordinator's alarm receiver before blocking on worker
    /// shutdown so any blocked caller returns `Disconnected`; `std::sync::mpsc` does not conflict
    /// with Tokio's runtime context.
    pub fn schedule(
        &self,
        unique_key: String,
        actor: String,
        name: Option<Vec<u8>>,
        time: Option<SystemTime>,
    ) -> Result<()> {
        let (reply, rx) = std_mpsc::sync_channel(1);
        match self.schedule.try_send(AlarmSchedule {
            unique_key,
            actor,
            name,
            time,
            reply,
        }) {
            Ok(()) => {}
            Err(mpsc::error::TrySendError::Full(_)) => {
                return Err(kj::overloaded!("the alarm schedule queue is full"));
            }
            Err(mpsc::error::TrySendError::Closed(_)) => {
                return Err(kj::disconnected!("the alarm coordinator has stopped"));
            }
        }
        rx.recv()
            .map_err(|_| kj::disconnected!("the alarm coordinator stopped before storing alarm"))?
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
/// Uses fair `select!` across the schedule, cluster-index, and loop-port channels so sustained
/// synchronous alarm writes cannot starve async index updates or service streams, while biasing
/// `stop_serving` ahead of new work.
pub async fn pump_alarms(
    server: Weak<Server>,
    mut receivers: AlarmReceivers,
    mut stop_serving: watch::Receiver<bool>,
) {
    if *stop_serving.borrow() {
        return;
    }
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
            AlarmEvent::Schedule(Some(schedule)) => dispatch_alarm_schedule(&server, &schedule),
            AlarmEvent::Index(Some(update)) => dispatch_alarm_update(&server, update),
            AlarmEvent::Port(Some(stream)) => {
                dispatch_loop_port(&server, stream, stop_serving.clone());
            }
            AlarmEvent::Schedule(None) | AlarmEvent::Index(None) | AlarmEvent::Port(None) => {
                if *stop_serving.borrow() {
                    break;
                }
                // All three senders live on the same `Arc<AlarmHub>`, so one closing means all are
                // closing; drain any buffered items before returning.
                while let Ok(schedule) = receivers.schedule.try_recv() {
                    dispatch_alarm_schedule(&server, &schedule);
                }
                while let Ok(update) = receivers.index.try_recv() {
                    dispatch_alarm_update(&server, update);
                }
                while let Ok(stream) = receivers.ports.try_recv() {
                    dispatch_loop_port(&server, stream, stop_serving.clone());
                }
                break;
            }
        }
    }
}

fn dispatch_alarm_schedule(server: &Weak<Server>, schedule: &AlarmSchedule) {
    let Some(server) = server.upgrade() else {
        let _ = schedule
            .reply
            .send(Err(kj::disconnected!("the alarm coordinator has stopped")));
        return;
    };
    let result = if let Some(namespace) = server.namespace_by_unique_key(&schedule.unique_key) {
        namespace.apply_forwarded_alarm(&schedule.actor, schedule.name.as_deref(), schedule.time)
    } else {
        Err(kj::failed!(
            "alarm update for unknown Durable Object namespace {:?}",
            schedule.unique_key
        ))
    };
    let _ = schedule.reply.send(result);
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
