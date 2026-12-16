// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

use std::cell::Cell;
use std::time::Duration;
use std::time::SystemTime;

use cxx::KjExceptionType;
use futures::FutureExt;
use futures::future::LocalBoxFuture;
use sqlite_rs::Vfs;

use super::*;
use crate::actor_alarms::ensure_alarm;
use crate::actor_alarms::schedule_alarm;
use crate::alarm_scheduler::ActorKey as AlarmActorKey;
use crate::alarm_scheduler::AlarmEnv;
use crate::alarm_scheduler::AlarmScheduler;
use crate::alarm_scheduler::AlarmStorage;
use crate::alarm_scheduler::StoredAlarm;
use crate::alarm_store::AlarmStore;

fn ts(secs: u64) -> SystemTime {
    SystemTime::UNIX_EPOCH + Duration::from_secs(secs)
}

fn runtime() -> tokio::runtime::Runtime {
    tokio::runtime::Builder::new_current_thread()
        .enable_all()
        .build()
        .unwrap()
}

fn schedule_fut(
    hub: &AlarmHub,
    unique_key: &str,
    actor: &str,
    name: Option<&[u8]>,
    time: Option<SystemTime>,
) -> LocalBoxFuture<'static, Result<()>> {
    let task = hub
        .schedule(
            unique_key.to_owned(),
            actor.to_owned(),
            name.map(<[u8]>::to_vec),
            time,
        )
        .expect("coordinator is open");
    assert!(!task.is_ready());
    task.0.expect("forwarded schedule returns an async future")
}

fn ensure_fut(
    hub: &AlarmHub,
    unique_key: &str,
    actor: &str,
    name: Option<&[u8]>,
    time: SystemTime,
) -> LocalBoxFuture<'static, Result<()>> {
    let task = hub
        .ensure(
            unique_key.to_owned(),
            actor.to_owned(),
            name.map(<[u8]>::to_vec),
            time,
        )
        .expect("coordinator is open");
    assert!(!task.is_ready());
    task.0.expect("forwarded ensure returns an async future")
}

#[test]
fn outbox_queue_coalesces_same_actor_and_notifies_all_waiters() {
    let mut queue = OutboxQueue::default();

    // Multiple updates for the same `(unique_key, actor)` coalesce to one entry; latest time wins.
    let (tx1, mut rx1) = oneshot::channel();
    let (tx2, mut rx2) = oneshot::channel();
    let (tx3, mut rx3) = oneshot::channel();
    queue.push("ns1".to_owned(), "a".to_owned(), None, Some(ts(10)), tx1);
    queue.push("ns1".to_owned(), "a".to_owned(), None, Some(ts(20)), tx2);
    // Same actor ID in a different namespace must not coalesce with `ns1`.
    queue.push("ns2".to_owned(), "a".to_owned(), None, Some(ts(30)), tx3);
    assert_eq!(queue.len(), 2);

    let first = queue.pop_front().expect("first entry");
    assert_eq!(first.unique_key, "ns1");
    assert_eq!(first.actor, "a");
    assert_eq!(first.op, ScheduleOp::Set(ts(20)));
    assert_eq!(first.reply.len(), 2);
    first.reply(Ok(()));
    assert!(rx1.try_recv().unwrap().is_ok());
    assert!(rx2.try_recv().unwrap().is_ok());

    let second = queue.pop_front().expect("second entry");
    assert_eq!(second.unique_key, "ns2");
    assert_eq!(second.actor, "a");
    assert_eq!(second.op, ScheduleOp::Set(ts(30)));
    assert_eq!(second.reply.len(), 1);
    second.reply(Err(kj::failed!("disk full")));
    assert!(rx3.try_recv().unwrap().is_err());
    assert!(queue.is_empty());
}

#[test]
fn outbox_queue_coalesce_name_semantics() {
    struct Expected<'a> {
        actor: &'a str,
        name: Option<&'a [u8]>,
        op: ScheduleOp,
    }

    let mut queue = OutboxQueue::default();
    let mut live_rxs = Vec::new();
    let mut push = |actor: &str, name: Option<&[u8]>, time: Option<SystemTime>| {
        let (tx, rx) = oneshot::channel();
        live_rxs.push(rx);
        queue.push(
            "ns".to_owned(),
            actor.to_owned(),
            name.map(<[u8]>::to_vec),
            time,
            tx,
        );
    };

    // `Some("foo")` followed by `None` preserves `Some("foo")`.
    push("preserve", Some(b"foo"), Some(ts(10)));
    push("preserve", None, Some(ts(20)));

    // `Some("a")` followed by `Some("b")` overwrites to `Some("b")`.
    push("overwrite", Some(b"a"), Some(ts(10)));
    push("overwrite", Some(b"b"), Some(ts(20)));

    // `None` followed by `Some("a")` sets `Some("a")`.
    push("fill", None, Some(ts(10)));
    push("fill", Some(b"a"), Some(ts(20)));

    // Empty name (`idFromName("")`) is distinct from `None` and preserved across nameless updates.
    push("empty-name", Some(b""), Some(ts(10)));
    push("empty-name", None, Some(ts(20)));

    // Cancel (`time: None`) clears any queued name, even if the cancel itself carries a name.
    push("cancel", Some(b"old"), Some(ts(10)));
    push("cancel", Some(b"old"), None);

    // Cancel followed by a nameless set stays `None`.
    push("cancel-then-nameless", Some(b"old"), Some(ts(10)));
    push("cancel-then-nameless", None, None);
    push("cancel-then-nameless", None, Some(ts(30)));

    // Initial cancel carrying a name drops the name immediately; a later named set restores it.
    push("initial-cancel", Some(b"ignored"), None);
    push("cancel-then-named", Some(b"old"), None);
    push("cancel-then-named", Some(b"new"), Some(ts(40)));

    let expected = [
        Expected {
            actor: "preserve",
            name: Some(b"foo"),
            op: ScheduleOp::Set(ts(20)),
        },
        Expected {
            actor: "overwrite",
            name: Some(b"b"),
            op: ScheduleOp::Set(ts(20)),
        },
        Expected {
            actor: "fill",
            name: Some(b"a"),
            op: ScheduleOp::Set(ts(20)),
        },
        Expected {
            actor: "empty-name",
            name: Some(b""),
            op: ScheduleOp::Set(ts(20)),
        },
        Expected {
            actor: "cancel",
            name: None,
            op: ScheduleOp::Delete,
        },
        Expected {
            actor: "cancel-then-nameless",
            name: None,
            op: ScheduleOp::Set(ts(30)),
        },
        Expected {
            actor: "initial-cancel",
            name: None,
            op: ScheduleOp::Delete,
        },
        Expected {
            actor: "cancel-then-named",
            name: Some(b"new"),
            op: ScheduleOp::Set(ts(40)),
        },
    ];
    for exp in expected {
        let item = queue.pop_front().expect("queued item");
        assert_eq!(
            (item.actor.as_str(), item.name.as_deref(), item.op),
            (exp.actor, exp.name, exp.op)
        );
        item.reply(Ok(()));
    }
    assert!(queue.is_empty());
    for mut rx in live_rxs {
        assert!(rx.try_recv().unwrap().is_ok());
    }
}

#[test]
fn outbox_queue_preserves_fifo_fairness_across_distinct_actors() {
    let mut queue = OutboxQueue::default();
    let mut rxs = Vec::new();
    let count = ALARM_CHANNEL_CAPACITY + 64;

    for i in 0..count {
        let (tx, rx) = oneshot::channel();
        queue.push(
            "ns".to_owned(),
            format!("actor-{i}"),
            None,
            Some(ts(u64::try_from(i).unwrap() + 1)),
            tx,
        );
        rxs.push(rx);
    }

    // Coalescing updates onto early actors keeps their original FIFO position.
    let (tx_update, mut rx_update) = oneshot::channel();
    queue.push(
        "ns".to_owned(),
        "actor-0".to_owned(),
        Some(b"zero".to_vec()),
        Some(ts(99_999)),
        tx_update,
    );
    assert_eq!(queue.len(), count);

    let first = queue.pop_front().expect("actor-0 first");
    assert_eq!(first.actor, "actor-0");
    assert_eq!(first.name.as_deref(), Some(&b"zero"[..]));
    assert_eq!(first.op, ScheduleOp::Set(ts(99_999)));
    assert_eq!(first.reply.len(), 2);
    first.reply(Ok(()));
    assert!(rxs[0].try_recv().unwrap().is_ok());
    assert!(rx_update.try_recv().unwrap().is_ok());

    for (i, mut rx) in rxs.into_iter().enumerate().skip(1) {
        let item = queue.pop_front().expect("next actor in FIFO order");
        assert_eq!(item.actor, format!("actor-{i}"));
        assert_eq!(item.op, ScheduleOp::Set(ts(u64::try_from(i).unwrap() + 1)));
        item.reply(Ok(()));
        assert!(rx.try_recv().unwrap().is_ok());
    }
    assert!(queue.is_empty());
}

#[test]
fn outbox_queue_prunes_closed_waiters() {
    let mut queue = OutboxQueue::default();

    // Closed waiters are pruned on subsequent coalesced pushes so dropped callers do not accumulate
    // inside `pending` before `pop_front` runs.
    for i in 0..16u64 {
        let (tx, rx) = oneshot::channel();
        drop(rx);
        queue.push(
            "ns".to_owned(),
            "churn".to_owned(),
            (i == 0).then(|| b"kept".to_vec()),
            Some(ts(i + 1)),
            tx,
        );
    }
    let (live_tx, mut live_rx) = oneshot::channel();
    queue.push(
        "ns".to_owned(),
        "churn".to_owned(),
        None,
        Some(ts(100)),
        live_tx,
    );
    assert_eq!(
        queue.pending[&("ns".to_owned(), "churn".to_owned())]
            .reply
            .len(),
        1
    );

    // Waiters dropped after the last push are also pruned on `pop_front`, while the update itself
    // still drains to the coordinator so committed alarm changes are not lost.
    let (orphan_tx, orphan_rx) = oneshot::channel();
    queue.push(
        "ns".to_owned(),
        "orphan".to_owned(),
        Some(b"o".to_vec()),
        Some(ts(200)),
        orphan_tx,
    );
    drop(orphan_rx);

    let churn = queue.pop_front().expect("churn entry");
    assert_eq!(churn.actor, "churn");
    assert_eq!(churn.name.as_deref(), Some(&b"kept"[..]));
    assert_eq!(churn.op, ScheduleOp::Set(ts(100)));
    assert_eq!(churn.reply.len(), 1);
    churn.reply(Ok(()));
    assert!(live_rx.try_recv().unwrap().is_ok());

    let orphan = queue.pop_front().expect("orphan entry still drains");
    assert_eq!(orphan.actor, "orphan");
    assert_eq!(orphan.name.as_deref(), Some(&b"o"[..]));
    assert_eq!(orphan.op, ScheduleOp::Set(ts(200)));
    assert!(orphan.reply.is_empty());
    orphan.reply(Ok(()));
    assert!(queue.is_empty());
}

#[test]
fn outbox_queue_differential_matches_sequential_store() {
    type Op<'a> = (Option<&'a [u8]>, Option<SystemTime>);

    let sequences: &[&[Op<'_>]] = &[
        &[(Some(b"a"), Some(ts(10))), (None, Some(ts(20)))],
        &[(Some(b"a"), Some(ts(10))), (Some(b"b"), Some(ts(20)))],
        &[(None, Some(ts(10))), (Some(b"a"), Some(ts(20)))],
        &[(Some(b""), Some(ts(10))), (None, Some(ts(20)))],
        &[(None, Some(ts(20)))],
        &[(Some(b"a"), Some(ts(10))), (None, None)],
        &[(None, None), (None, Some(ts(30)))],
        &[
            (Some(b"a"), Some(ts(10))),
            (None, None),
            (None, Some(ts(30))),
        ],
        &[
            (None, None),
            (Some(b"new"), Some(ts(30))),
            (None, Some(ts(40))),
        ],
        &[(None, None), (None, None)],
        &[
            (Some(b"a"), Some(ts(10))),
            (None, None),
            (Some(b"b"), Some(ts(20))),
            (None, None),
            (None, Some(ts(30))),
        ],
    ];

    for seeded in [false, true] {
        for seq in sequences {
            let seq_vfs = Vfs::in_memory().unwrap();
            let seq_store = AlarmStore::open(&seq_vfs, "metadata.sqlite").unwrap();
            let coal_vfs = Vfs::in_memory().unwrap();
            let coal_store = AlarmStore::open(&coal_vfs, "metadata.sqlite").unwrap();
            if seeded {
                schedule_alarm(None, &seq_store, "actor", Some(b"seeded"), Some(ts(1))).unwrap();
                schedule_alarm(None, &coal_store, "actor", Some(b"seeded"), Some(ts(1))).unwrap();
            }

            let mut queue = OutboxQueue::default();
            for &(name, time) in *seq {
                schedule_alarm(None, &seq_store, "actor", name, time).unwrap();
                let (tx, _rx) = oneshot::channel();
                queue.push(
                    "ns".to_owned(),
                    "actor".to_owned(),
                    name.map(<[u8]>::to_vec),
                    time,
                    tx,
                );
            }
            let item = queue.pop_front().expect("coalesced item");
            assert!(queue.is_empty());
            item.apply(
                |actor, name, time| schedule_alarm(None, &coal_store, actor, name, time),
                |actor, name, time| ensure_alarm(None, &coal_store, actor, name, time),
            )
            .unwrap();
            assert_eq!(coal_store.load().unwrap(), seq_store.load().unwrap());
        }
    }
}

/// Minimal `AlarmEnv` that parks alarm tasks on `fire` and sends the `AlarmActorKey` delivered
/// when an alarm fires on `fired_tx`.
struct RecordingEnv {
    now: Rc<Cell<SystemTime>>,
    fire: Rc<Notify>,
    fired_tx: mpsc::UnboundedSender<AlarmActorKey>,
}

impl AlarmEnv for RecordingEnv {
    fn now(&self) -> SystemTime {
        self.now.get()
    }

    fn timer_now(&self) -> Duration {
        Duration::ZERO
    }

    fn sleep(&self, _delay: Duration) -> LocalBoxFuture<'static, ()> {
        let fire = Rc::clone(&self.fire);
        Box::pin(async move {
            fire.notified().await;
        })
    }

    fn spawn(&self, task: LocalBoxFuture<'static, ()>) {
        drop(tokio::task::spawn_local(task));
    }

    fn actor(&self, actor: &AlarmActorKey) -> Result<Box<dyn worker::Interface>> {
        let _ = self.fired_tx.send(actor.clone());
        Err(kj::failed!("recorded"))
    }
}

#[test]
fn outbox_queue_deletion_boundary_clears_live_alarm_scheduler_key() {
    runtime().block_on(async {
        let local = tokio::task::LocalSet::new();
        local
            .run_until(async {
                let vfs = Vfs::in_memory().unwrap();
                let store = Rc::new(AlarmStore::open(&vfs, "metadata.sqlite").unwrap());
                let now = Rc::new(Cell::new(ts(1)));
                let fire = Rc::new(Notify::new());
                let (fired_tx, mut fired_rx) = mpsc::unbounded_channel();
                let env = Rc::new(RecordingEnv {
                    now: Rc::clone(&now),
                    fire: Rc::clone(&fire),
                    fired_tx,
                });
                let scheduler = AlarmScheduler::new(env, Box::new(Rc::clone(&store))).unwrap();

                // Seed a live scheduled alarm with an actor name.
                schedule_alarm(
                    Some(&scheduler),
                    &store,
                    "actor",
                    Some(b"old-name"),
                    Some(ts(10)),
                )
                .unwrap();
                assert_eq!(scheduler.get_alarm("actor"), Some(ts(10)));

                // Coalesce a delete followed by a nameless set and apply to the live scheduler.
                let mut queue = OutboxQueue::default();
                let (tx1, _rx1) = oneshot::channel();
                let (tx2, _rx2) = oneshot::channel();
                queue.push("ns".to_owned(), "actor".to_owned(), None, None, tx1);
                queue.push("ns".to_owned(), "actor".to_owned(), None, Some(ts(30)), tx2);
                let item = queue.pop_front().expect("delete then nameless set");
                assert!(item.cleared);
                item.apply(
                    |actor, name, time| schedule_alarm(Some(&scheduler), &store, actor, name, time),
                    |actor, name, time| ensure_alarm(Some(&scheduler), &store, actor, name, time),
                )
                .unwrap();

                assert_eq!(scheduler.get_alarm("actor"), Some(ts(30)));
                assert_eq!(
                    store.load().unwrap(),
                    [StoredAlarm {
                        actor: AlarmActorKey {
                            id: "actor".to_owned(),
                            name: None,
                        },
                        scheduled_time: ts(30),
                    }]
                );

                // Advance the clock to due time and release a retained permit on `fire`, then wait
                // explicitly on `fired_rx` to verify the live scheduler's in-memory `ActorKey`
                // also cleared `"old-name"`.
                now.set(ts(30));
                fire.notify_one();
                let fired = tokio::time::timeout(Duration::from_secs(1), fired_rx.recv())
                    .await
                    .expect("alarm should fire promptly")
                    .expect("actor key should be recorded");
                assert_eq!(
                    fired,
                    AlarmActorKey {
                        id: "actor".to_owned(),
                        name: None,
                    }
                );
            })
            .await;
    });
}

#[test]
fn alarm_hub_schedule_is_non_blocking_and_holds_until_committed() {
    runtime().block_on(async {
        let (hub, rx) = AlarmHub::new();

        // Filling the loop-port queue must not block or fail alarm schedules.
        for _ in 0..ALARM_CHANNEL_CAPACITY {
            let (_c, s) = LoopbackStream::pair();
            assert!(hub.open_loop_port(s).is_ok());
        }

        // `schedule()` enqueues synchronously in call order regardless of poll order: submit
        // setAlarm then deleteAlarm for the same actor while the coordinator is paused, then poll
        // deleteAlarm before setAlarm.
        let mut set_task = schedule_fut(&hub, "ns", "abc", Some(b"named"), Some(ts(100)));
        let mut del_task = schedule_fut(&hub, "ns", "abc", Some(b"named"), None);
        let mut other_task = schedule_fut(&hub, "ns", "other", Some(b"other"), Some(ts(200)));

        // Neither future resolves while the coordinator has not committed, while a concurrent task
        // on the same single-threaded runtime completes freely.
        assert!(futures::poll!(&mut del_task).is_pending());
        assert!(futures::poll!(&mut set_task).is_pending());
        assert!(futures::poll!(&mut other_task).is_pending());
        let concurrent = tokio::task::spawn(async { 42usize });
        assert_eq!(concurrent.await.unwrap(), 42);
        assert!(futures::poll!(&mut del_task).is_pending());

        // Coordinator commits the first coalesced entry: both callers for `"abc"` resolve together.
        let first = rx.schedule.recv().await.expect("first schedule");
        assert_eq!(first.unique_key, "ns");
        assert_eq!(first.actor, "abc");
        assert_eq!(first.name, None);
        assert_eq!(first.op, ScheduleOp::Delete);
        assert_eq!(first.reply.len(), 2);
        first.reply(Ok(()));

        del_task.await.unwrap();
        set_task.await.unwrap();
        // `"other"` is still pending until the coordinator commits it.
        assert!(futures::poll!(&mut other_task).is_pending());

        // Coordinator fails `"other"` and the error propagates.
        let second = rx.schedule.recv().await.expect("second schedule");
        assert_eq!(second.actor, "other");
        assert_eq!(second.name.as_deref(), Some(&b"other"[..]));
        assert_eq!(second.op, ScheduleOp::Set(ts(200)));
        second.reply(Err(kj::failed!("disk full")));

        let err = other_task.await.unwrap_err();
        assert!(err.description().contains("disk full"));
    });
}

#[test]
fn alarm_hub_inflight_pop_isolates_subsequent_push_for_same_actor() {
    runtime().block_on(async {
        let (hub, rx) = AlarmHub::new();

        let task1 = schedule_fut(&hub, "ns", "actor", Some(b"a"), Some(ts(10)));
        let entry1 = rx.schedule.recv().await.expect("first entry popped");
        assert_eq!(entry1.op, ScheduleOp::Set(ts(10)));

        // Push a second update for the same actor while entry 1 is in flight on the coordinator.
        let mut task2 = schedule_fut(&hub, "ns", "actor", None, Some(ts(20)));
        entry1.reply(Ok(()));

        task1.await.unwrap();
        assert!(futures::poll!(&mut task2).is_pending());

        let entry2 = rx.schedule.recv().await.expect("second entry popped");
        assert_eq!(entry2.op, ScheduleOp::Set(ts(20)));
        assert_eq!(entry2.name, None);
        assert_eq!(entry2.reply.len(), 1);
        entry2.reply(Ok(()));
        task2.await.unwrap();
    });
}

#[test]
fn schedule_receiver_wakes_on_push_and_hub_drop() {
    runtime().block_on(async {
        let (hub, rx) = AlarmHub::new();

        // Park `recv()` on `Notify` before a producer thread pushes.
        let mut recv = std::pin::pin!(rx.schedule.recv());
        assert!(futures::poll!(&mut recv).is_pending());

        let hub_sender = Arc::clone(&hub);
        let sender_thread = std::thread::spawn(move || {
            let task = hub_sender
                .schedule(
                    "ns".to_owned(),
                    "woken".to_owned(),
                    Some(b"w".to_vec()),
                    Some(ts(50)),
                )
                .expect("coordinator is open");
            runtime().block_on(task.0.expect("pending future"))
        });

        let item = tokio::time::timeout(Duration::from_secs(1), recv)
            .await
            .expect("receiver should wake promptly on push")
            .expect("expected pushed schedule");
        assert_eq!(item.actor, "woken");
        assert_eq!(item.name.as_deref(), Some(&b"w"[..]));
        assert_eq!(item.op, ScheduleOp::Set(ts(50)));
        item.reply(Ok(()));
        sender_thread.join().unwrap().unwrap();

        // Park `recv()` on `Notify` again before dropping the last `Arc<AlarmHub>`.
        let mut recv_close = std::pin::pin!(rx.schedule.recv());
        assert!(futures::poll!(&mut recv_close).is_pending());
        let drop_thread = std::thread::spawn(move || drop(hub));

        let closed = tokio::time::timeout(Duration::from_secs(1), recv_close)
            .await
            .expect("receiver should wake promptly when AlarmHub drops");
        assert!(closed.is_none());
        drop_thread.join().unwrap();
    });
}

#[test]
fn alarm_hub_fails_pending_and_sync_errors_when_coordinator_stops() {
    runtime().block_on(async {
        let (hub, rx) = AlarmHub::new();

        // Popped item dropped without replying fails its waiters with Disconnected.
        let popped_task = schedule_fut(&hub, "ns", "popped", None, Some(ts(1)));
        let popped = rx.schedule.recv().await.expect("popped schedule");
        drop(popped);
        assert_eq!(
            popped_task.await.unwrap_err().exception_type(),
            KjExceptionType::Disconnected
        );

        // Pending queued items fail promptly when `AlarmReceivers` is dropped.
        let pending_a = schedule_fut(&hub, "ns", "a", Some(b"a"), Some(ts(10)));
        let pending_a2 = schedule_fut(&hub, "ns", "a", None, Some(ts(20)));
        let pending_b = schedule_fut(&hub, "ns", "b", None, None);
        drop(rx);

        for task in [pending_a, pending_a2, pending_b] {
            let err = tokio::time::timeout(Duration::from_secs(1), task)
                .await
                .expect("pending waiter should fail promptly on coordinator stop")
                .unwrap_err();
            assert_eq!(err.exception_type(), KjExceptionType::Disconnected);
        }

        // Subsequent calls after coordinator stop fail synchronously with `Disconnected` so
        // `ActorSqlite` rolls back the write before committing.
        let err = hub
            .schedule("ns".to_owned(), "after".to_owned(), None, Some(ts(30)))
            .err()
            .expect("schedule after coordinator stop must fail synchronously");
        assert_eq!(err.exception_type(), KjExceptionType::Disconnected);
    });
}

#[test]
fn pump_alarms_drains_buffered_schedules_into_store_on_hub_drop() {
    runtime().block_on(async {
        // Real `AlarmStore` drain: buffered updates are actually persisted and waiters get `Ok(())`.
        let vfs = Vfs::in_memory().unwrap();
        let store = AlarmStore::open(&vfs, "metadata.sqlite").unwrap();

        let (hub, rx) = AlarmHub::new();
        let (_stop_tx, stop_rx) = watch::channel(false);
        let t1 = schedule_fut(&hub, "ns", "a", Some(b"a"), Some(ts(10)));
        let t2 = schedule_fut(&hub, "ns", "a", None, Some(ts(20)));
        let t3 = schedule_fut(&hub, "ns", "b", Some(b"b"), Some(ts(30)));
        drop(hub);

        tokio::time::timeout(
            Duration::from_secs(1),
            pump_alarms_with(
                rx,
                stop_rx,
                |schedule| {
                    let result = schedule.apply(
                        |actor, name, time| schedule_alarm(None, &store, actor, name, time),
                        |actor, name, time| ensure_alarm(None, &store, actor, name, time),
                    );
                    schedule.reply(result);
                },
                |_| {},
                |_| {},
            ),
        )
        .await
        .expect("pump_alarms should drain buffered updates and exit after AlarmHub drops");

        for task in [t1, t2, t3] {
            task.now_or_never()
                .expect("buffered waiter should resolve before pump_alarms exits")
                .unwrap();
        }
        let mut stored = store.load().unwrap();
        stored.sort_by(|a, b| a.actor.id.cmp(&b.actor.id));
        assert_eq!(
            stored,
            [
                StoredAlarm {
                    actor: AlarmActorKey {
                        id: "a".to_owned(),
                        name: Some(b"a".to_vec()),
                    },
                    scheduled_time: ts(20),
                },
                StoredAlarm {
                    actor: AlarmActorKey {
                        id: "b".to_owned(),
                        name: Some(b"b".to_vec()),
                    },
                    scheduled_time: ts(30),
                },
            ]
        );

        // When `Server` is already gone, `pump_alarms` fails buffered waiters with `Disconnected`.
        let (hub, rx) = AlarmHub::new();
        let (_stop_tx, stop_rx) = watch::channel(false);
        let gone = schedule_fut(&hub, "ns", "gone", None, Some(ts(40)));
        drop(hub);
        tokio::time::timeout(
            Duration::from_secs(1),
            pump_alarms(Weak::new(), rx, stop_rx),
        )
        .await
        .expect("pump_alarms should exit when Server is gone and AlarmHub drops");
        assert_eq!(
            gone.now_or_never()
                .expect("waiter should have been answered")
                .unwrap_err()
                .exception_type(),
            KjExceptionType::Disconnected
        );
    });
}

#[test]
fn outbox_queue_coalesces_ensure_with_set_and_delete() {
    fn push(
        queue: &mut OutboxQueue,
        rxs: &mut Vec<oneshot::Receiver<Result<()>>>,
        actor: &str,
        name: Option<&[u8]>,
        op: ScheduleOp,
    ) {
        let (tx, rx) = oneshot::channel();
        rxs.push(rx);
        queue
            .push_update(
                "ns".to_owned(),
                actor.to_owned(),
                name.map(<[u8]>::to_vec),
                op,
                tx,
            )
            .unwrap();
    }

    let mut queue = OutboxQueue::default();
    let mut rxs = Vec::new();

    // 1. Standalone Ensure keeps `ScheduleOp::Ensure` and `cleared = false`.
    push(
        &mut queue,
        &mut rxs,
        "a",
        Some(b"name-a"),
        ScheduleOp::Ensure(ts(50)),
    );
    let item = queue.pop_front().expect("ensure item");
    assert_eq!(item.op, ScheduleOp::Ensure(ts(50)));
    assert!(!item.cleared);
    assert_eq!(item.name.as_deref(), Some(&b"name-a"[..]));

    // 2. Ensure followed by Set supersedes Ensure into an explicit Set.
    push(
        &mut queue,
        &mut rxs,
        "b",
        Some(b"name-b"),
        ScheduleOp::Ensure(ts(50)),
    );
    push(&mut queue, &mut rxs, "b", None, ScheduleOp::Set(ts(80)));
    let item = queue.pop_front().expect("ensure then set");
    assert_eq!(item.op, ScheduleOp::Set(ts(80)));
    assert!(!item.cleared);
    assert_eq!(item.name.as_deref(), Some(&b"name-b"[..]));

    // 3. Ensure followed by Delete becomes an explicit Delete.
    push(
        &mut queue,
        &mut rxs,
        "c",
        Some(b"name-c"),
        ScheduleOp::Ensure(ts(50)),
    );
    push(&mut queue, &mut rxs, "c", None, ScheduleOp::Delete);
    let item = queue.pop_front().expect("ensure then delete");
    assert_eq!(item.op, ScheduleOp::Delete);
    assert!(item.cleared);
    assert_eq!(item.name, None);

    // 4. Delete followed by Ensure keeps `cleared = true` and `ScheduleOp::Ensure`.
    push(&mut queue, &mut rxs, "d", None, ScheduleOp::Delete);
    push(&mut queue, &mut rxs, "d", None, ScheduleOp::Ensure(ts(40)));
    let item = queue.pop_front().expect("delete then ensure");
    assert_eq!(item.op, ScheduleOp::Ensure(ts(40)));
    assert!(item.cleared);
    assert_eq!(item.name, None);

    // 5. Explicit Set followed by Ensure stays an explicit Set, moving earlier if Ensure is
    // earlier than Set and preserving Set if Ensure is later.
    push(
        &mut queue,
        &mut rxs,
        "e",
        Some(b"name-e"),
        ScheduleOp::Set(ts(60)),
    );
    push(&mut queue, &mut rxs, "e", None, ScheduleOp::Ensure(ts(45)));
    push(&mut queue, &mut rxs, "e", None, ScheduleOp::Ensure(ts(90)));
    let item = queue.pop_front().expect("set then ensure");
    assert_eq!(item.op, ScheduleOp::Set(ts(45)));
    assert_eq!(item.name.as_deref(), Some(&b"name-e"[..]));
}

#[test]
fn outbox_queue_coalesces_consecutive_ensures_to_earliest_time() {
    struct IdleEnv;
    impl AlarmEnv for IdleEnv {
        fn now(&self) -> SystemTime {
            ts(0)
        }
        fn timer_now(&self) -> Duration {
            Duration::ZERO
        }
        fn sleep(&self, _delay: Duration) -> LocalBoxFuture<'static, ()> {
            Box::pin(std::future::pending())
        }
        fn spawn(&self, _task: LocalBoxFuture<'static, ()>) {}
        fn actor(&self, _actor: &AlarmActorKey) -> Result<Box<dyn worker::Interface>> {
            unreachable!("not fired")
        }
    }

    let mut queue = OutboxQueue::default();
    let (tx1, _rx1) = oneshot::channel();
    let (tx2, _rx2) = oneshot::channel();
    let (tx3, _rx3) = oneshot::channel();
    queue
        .push_update(
            "ns".to_owned(),
            "f".to_owned(),
            Some(b"name-f".to_vec()),
            ScheduleOp::Ensure(ts(50)),
            tx1,
        )
        .unwrap();
    queue
        .push_update(
            "ns".to_owned(),
            "f".to_owned(),
            None,
            ScheduleOp::Ensure(ts(90)),
            tx2,
        )
        .unwrap();
    queue
        .push_update(
            "ns".to_owned(),
            "f".to_owned(),
            None,
            ScheduleOp::Ensure(ts(30)),
            tx3,
        )
        .unwrap();
    let coalesced = queue.pop_front().expect("consecutive ensures");
    assert_eq!(coalesced.op, ScheduleOp::Ensure(ts(30)));
    assert_eq!(coalesced.name.as_deref(), Some(&b"name-f"[..]));

    // Differential check against a live AlarmScheduler for Ensure(50) -> Ensure(90).
    let (tx1, _rx1) = oneshot::channel();
    let (tx2, _rx2) = oneshot::channel();
    queue
        .push_update(
            "ns".to_owned(),
            "g".to_owned(),
            Some(b"name-g".to_vec()),
            ScheduleOp::Ensure(ts(50)),
            tx1,
        )
        .unwrap();
    queue
        .push_update(
            "ns".to_owned(),
            "g".to_owned(),
            None,
            ScheduleOp::Ensure(ts(90)),
            tx2,
        )
        .unwrap();
    let coalesced_g = queue.pop_front().expect("ensure(50) then ensure(90)");
    let vfs_seq = Vfs::in_memory().unwrap();
    let store_seq = Rc::new(AlarmStore::open(&vfs_seq, "seq.sqlite").unwrap());
    let vfs_coal = Vfs::in_memory().unwrap();
    let store_coal = Rc::new(AlarmStore::open(&vfs_coal, "coal.sqlite").unwrap());
    let sched_seq = AlarmScheduler::new(Rc::new(IdleEnv), Box::new(Rc::clone(&store_seq))).unwrap();
    let sched_coal =
        AlarmScheduler::new(Rc::new(IdleEnv), Box::new(Rc::clone(&store_coal))).unwrap();
    ensure_alarm(Some(&sched_seq), &store_seq, "g", Some(b"name-g"), ts(50)).unwrap();
    ensure_alarm(Some(&sched_seq), &store_seq, "g", None, ts(90)).unwrap();
    coalesced_g
        .apply(
            |actor, name, time| schedule_alarm(Some(&sched_coal), &store_coal, actor, name, time),
            |actor, name, time| ensure_alarm(Some(&sched_coal), &store_coal, actor, name, time),
        )
        .unwrap();
    assert_eq!(sched_seq.get_alarm("g"), Some(ts(50)));
    assert_eq!(sched_coal.get_alarm("g"), sched_seq.get_alarm("g"));
    assert_eq!(store_coal.load().unwrap(), store_seq.load().unwrap());
}

#[test]
fn outbox_queue_enforces_capacity_while_allowing_coalescing() {
    let mut queue = OutboxQueue::with_capacity(2);
    let (tx1, _rx1) = oneshot::channel();
    let (tx2, _rx2) = oneshot::channel();
    let (tx3, _rx3) = oneshot::channel();
    let (tx4, _rx4) = oneshot::channel();
    let (tx5, _rx5) = oneshot::channel();

    queue
        .push_update(
            "ns".to_owned(),
            "a".to_owned(),
            None,
            ScheduleOp::Set(ts(10)),
            tx1,
        )
        .unwrap();
    queue
        .push_update(
            "ns".to_owned(),
            "b".to_owned(),
            None,
            ScheduleOp::Set(ts(20)),
            tx2,
        )
        .unwrap();

    // A new distinct key at capacity fails with Overloaded.
    let err = queue
        .push_update(
            "ns".to_owned(),
            "c".to_owned(),
            None,
            ScheduleOp::Set(ts(30)),
            tx3,
        )
        .unwrap_err();
    assert_eq!(err.exception_type(), KjExceptionType::Overloaded);
    assert_eq!(queue.len(), 2);

    // Updating an already-queued key coalesces in place even at capacity.
    queue
        .push_update(
            "ns".to_owned(),
            "a".to_owned(),
            None,
            ScheduleOp::Set(ts(15)),
            tx4,
        )
        .unwrap();
    assert_eq!(queue.len(), 2);

    // Popping frees capacity for a new key.
    let popped = queue.pop_front().expect("pop a");
    assert_eq!(popped.actor, "a");
    assert_eq!(popped.op, ScheduleOp::Set(ts(15)));
    queue
        .push_update(
            "ns".to_owned(),
            "c".to_owned(),
            None,
            ScheduleOp::Set(ts(30)),
            tx5,
        )
        .unwrap();
    assert_eq!(queue.len(), 2);
}

#[test]
fn orphaned_warn_limiter_rate_limits_and_reports_suppressed_count() {
    let mut limiter = OrphanWarnLimiter::new();
    let t0 = Instant::now();
    assert_eq!(limiter.record(t0), Some(0));
    assert_eq!(limiter.record(t0 + Duration::from_secs(1)), None);
    assert_eq!(limiter.record(t0 + Duration::from_secs(4)), None);
    assert_eq!(limiter.record(t0 + ORPHANED_WARN_INTERVAL), Some(2));
    assert_eq!(
        limiter.record(t0 + ORPHANED_WARN_INTERVAL + Duration::from_secs(1)),
        None
    );
    assert_eq!(limiter.record(t0 + ORPHANED_WARN_INTERVAL * 2), Some(1));
}

#[test]
fn pump_alarms_yields_cooperatively_during_teardown_drain() {
    runtime().block_on(async {
        let (hub, rx) = AlarmHub::new();
        let total = PUMP_YIELD_BATCH * 2 + 5;
        let mut tasks = Vec::with_capacity(total);
        for i in 0..total {
            tasks.push(schedule_fut(
                &hub,
                "ns",
                &format!("actor-{i}"),
                None,
                Some(ts(u64::try_from(i).unwrap() + 1)),
            ));
        }
        // Drop the hub before polling so the very first select hits `Schedule(None)` or `Index(None)`
        // and enters the teardown drain branch.
        drop(hub);

        let dispatched = Rc::new(Cell::new(0usize));
        let dispatched_pump = Rc::clone(&dispatched);
        let (_stop_tx, stop_rx) = watch::channel(false);
        let mut pump = std::pin::pin!(pump_alarms_with(
            rx,
            stop_rx,
            move |schedule| {
                dispatched_pump.set(dispatched_pump.get() + 1);
                schedule.reply(Ok(()));
            },
            |_| {},
            |_| {},
        ));

        assert!(futures::poll!(&mut pump).is_pending());
        assert_eq!(dispatched.get(), PUMP_YIELD_BATCH);
        assert!(futures::poll!(&mut pump).is_pending());
        assert_eq!(dispatched.get(), PUMP_YIELD_BATCH * 2);

        pump.await;
        assert_eq!(dispatched.get(), total);
        for task in tasks {
            task.await.unwrap();
        }
    });
}

#[test]
fn pump_alarms_yields_cooperatively_during_backlog() {
    runtime().block_on(async {
        let (hub, rx) = AlarmHub::new();
        let total = PUMP_YIELD_BATCH * 2 + 5;
        let mut tasks = Vec::with_capacity(total);
        for i in 0..total {
            tasks.push(schedule_fut(
                &hub,
                "ns",
                &format!("actor-{i}"),
                None,
                Some(ts(u64::try_from(i).unwrap() + 1)),
            ));
        }

        let dispatched = Rc::new(Cell::new(0usize));
        let dispatched_pump = Rc::clone(&dispatched);
        let (_stop_tx, stop_rx) = watch::channel(false);
        let mut pump = std::pin::pin!(pump_alarms_with(
            rx,
            stop_rx,
            move |schedule| {
                dispatched_pump.set(dispatched_pump.get() + 1);
                schedule.reply(Ok(()));
            },
            |_| {},
            |_| {},
        ));

        // Each poll of `pump_alarms` must yield after `PUMP_YIELD_BATCH` alarms rather than
        // draining the entire backlog in one turn.
        assert!(futures::poll!(&mut pump).is_pending());
        assert_eq!(dispatched.get(), PUMP_YIELD_BATCH);

        assert!(futures::poll!(&mut pump).is_pending());
        assert_eq!(dispatched.get(), PUMP_YIELD_BATCH * 2);

        drop(hub);
        pump.await;
        assert_eq!(dispatched.get(), total);
        for task in tasks {
            task.await.unwrap();
        }
    });
}

#[test]
fn alarm_drain_flushes_buffered_schedules_into_store_before_receivers_drop() {
    runtime().block_on(async {
        let vfs = Vfs::in_memory().unwrap();
        let store = AlarmStore::open(&vfs, "metadata.sqlite").unwrap();

        let (hub, rx) = AlarmHub::new();
        let drain = rx.drain_handle();

        // Buffer schedule and ensure updates without polling `pump_alarms` (simulating an early
        // failure or task cancellation dropping the runtime before `pump_alarms` gets a turn).
        let t1 = schedule_fut(&hub, "ns", "a", Some(b"a"), Some(ts(10)));
        let t2 = ensure_fut(&hub, "ns", "b", Some(b"b"), ts(20));
        drop(hub);

        // Synchronous drain flushes every queued update into `AlarmStore` before `rx` drops.
        drain.drain_with(|schedule| {
            let result = schedule.apply(
                |actor, name, time| schedule_alarm(None, &store, actor, name, time),
                |actor, name, time| ensure_alarm(None, &store, actor, name, time),
            );
            schedule.reply(result);
        });
        drop(rx);

        t1.now_or_never()
            .expect("drained schedule waiter should resolve")
            .unwrap();
        t2.now_or_never()
            .expect("drained ensure waiter should resolve")
            .unwrap();

        let mut stored = store.load().unwrap();
        stored.sort_by(|a, b| a.actor.id.cmp(&b.actor.id));
        assert_eq!(
            stored,
            [
                StoredAlarm {
                    actor: AlarmActorKey {
                        id: "a".to_owned(),
                        name: Some(b"a".to_vec()),
                    },
                    scheduled_time: ts(10),
                },
                StoredAlarm {
                    actor: AlarmActorKey {
                        id: "b".to_owned(),
                        name: Some(b"b".to_vec()),
                    },
                    scheduled_time: ts(20),
                },
            ]
        );
    });
}

#[test]
fn pump_alarms_stop_serving_cancels_coordinator_loop_ports_and_closes_channels() {
    use std::collections::HashMap;

    use kj_hyper::client::Dialed;

    use crate::config::Factory;
    use crate::config::Overrides;
    use crate::config::Reporter;
    use crate::config::WorkerConfigs;
    use crate::multithread::tests::ECHO_WORKER;
    use crate::multithread::tests::PROCESS;
    use crate::multithread::tests::config_words;
    use crate::multithread::tests::loop_get_status;
    use crate::multithread::tests::test_factory_options;

    let mut runtime = kj_rs_tokio::Runtime::new().expect("runtime");
    let io = ffi::loop_io_new(runtime.context()).expect("loop io");
    let words = config_words(|root| {
        let mut services = root.init_services(1);
        let mut svc = services.reborrow().get(0);
        svc.set_name("svc");
        let mut worker = svc.init_worker();
        worker.set_compatibility_date("2025-01-01");
        let mut modules = worker.init_modules(1);
        modules.reborrow().get(0).set_name("worker.js");
        modules.reborrow().get(0).set_es_module(ECHO_WORKER);
    });
    let raw = ffi::factory_new(
        &PROCESS,
        io.clone(),
        ffi::encoded_config_new(words),
        &test_factory_options(),
    )
    .expect("factory");
    let factory = Rc::new(Factory::new(raw));
    let result = runtime.block_on(async move {
        let report = Reporter::new(
            Box::new(|err| panic!("config error: {err}")),
            Box::new(drop),
            false,
        );
        let server = Server::start(
            Rc::clone(&factory),
            &Overrides::default(),
            report,
            WorkerConfigs::Eager(HashMap::new()),
            None,
            None,
            &std::collections::HashSet::new(),
        )
        .await
        .expect("server start");

        let (hub, receivers) = AlarmHub::new();
        let (stop_tx, stop_rx) = watch::channel(false);
        let _pump = factory.spawn(pump_alarms(Rc::downgrade(&server), receivers, stop_rx));

        let (client_stream, server_stream) = LoopbackStream::pair();
        hub.open_loop_port(server_stream).expect("open_loop_port");
        let client = ffi::new_rpc_client(factory.raw(), Dialed::from(client_stream).into_kj());
        let entrypoint = ffi::rpc_client_debug_entrypoint(&client, "svc").expect("entrypoint");
        assert_eq!(
            loop_get_status(&factory, &entrypoint, "http://coord-test/").await,
            200
        );

        // Signaling `stop_serving` cancels already-accepted coordinator `LoopPortImpl` sessions
        // and exits `pump_alarms`, closing the alarm and loop-port channels promptly.
        let _ = stop_tx.send_replace(true);
        let _ = tokio::time::timeout(
            Duration::from_secs(2),
            ffi::rpc_client_on_disconnect(&client),
        )
        .await
        .expect("coordinator LoopPortImpl session should disconnect on stop_serving");
        factory.sleep(Duration::ZERO).await;

        assert!(
            hub.schedule.is_closed(),
            "schedule channel should close once pump_alarms stops"
        );
        let err = hub
            .schedule("missing".to_owned(), "actor".to_owned(), None, None)
            .err()
            .expect("schedule should fail once pump_alarms stops");
        assert_eq!(err.exception_type(), cxx::KjExceptionType::Disconnected);

        let (_c, s) = LoopbackStream::pair();
        let err = hub
            .open_loop_port(s)
            .expect_err("open_loop_port should fail once pump_alarms stops");
        assert_eq!(err.exception_type(), cxx::KjExceptionType::Disconnected);

        drop(entrypoint);
        drop(client);
        factory.sleep(Duration::ZERO).await;
        drop(server);
        crate::entry::shutdown(factory).await.expect("shutdown");
        drop(io);
    });
    drop(runtime);
    result.expect("runtime block_on");
}
