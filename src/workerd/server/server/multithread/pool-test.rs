// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

use super::*;

#[test]
fn worker_pool_least_loaded_skips_closed_slots() {
    let pool = WorkerPool::new(3);
    let (conn0, _rx0) = mpsc::channel(4);
    let (conn1, rx1) = mpsc::channel(4);
    let (conn2, mut rx2) = mpsc::channel(4);
    drop(rx1);
    let (cmd0, _crx0) = mpsc::channel(4);
    let (cmd1, _crx1) = mpsc::channel(4);
    let (cmd2, _crx2) = mpsc::channel(4);
    let (port0, _prx0) = mpsc::channel(4);
    let (port1, _prx1) = mpsc::channel(4);
    let (port2, _prx2) = mpsc::channel(4);

    let active0 = Arc::new(AtomicUsize::new(5));
    let active1 = Arc::new(AtomicUsize::new(0));
    let active2 = Arc::new(AtomicUsize::new(2));
    let _ = pool.workers.set(vec![
        WorkerSlot {
            conn_tx: conn0,
            cmd_tx: cmd0,
            port_tx: port0,
            active: Arc::clone(&active0),
        },
        WorkerSlot {
            conn_tx: conn1,
            cmd_tx: cmd1,
            port_tx: port1,
            active: Arc::clone(&active1),
        },
        WorkerSlot {
            conn_tx: conn2,
            cmd_tx: cmd2,
            port_tx: port2,
            active: Arc::clone(&active2),
        },
    ]);

    let (_client, server) = LoopbackStream::pair();
    let accepted = StdAccepted::from_accepted(crate::listen::Accepted::Loopback(server))
        .expect("detach loopback");
    pool.dispatch_connection(0, accepted)
        .expect("dispatch to least-loaded live worker");
    assert_eq!(active0.load(Ordering::Acquire), 5);
    assert_eq!(active1.load(Ordering::Acquire), 0);
    assert_eq!(active2.load(Ordering::Acquire), 3);
    let delivered = rx2.try_recv().expect("received on slot 2");
    drop(delivered);
    assert_eq!(active2.load(Ordering::Acquire), 2);
}

#[test]
fn worker_pool_dispatch_spills_over_when_least_loaded_queue_is_full() {
    let pool = WorkerPool::new(2);
    let (conn0, _rx0) = mpsc::channel(1);
    let (conn1, mut rx1) = mpsc::channel(4);
    let (cmd0, _crx0) = mpsc::channel(4);
    let (cmd1, _crx1) = mpsc::channel(4);
    let (port0, _prx0) = mpsc::channel(4);
    let (port1, _prx1) = mpsc::channel(4);

    let active0 = Arc::new(AtomicUsize::new(1));
    let active1 = Arc::new(AtomicUsize::new(5));
    let (_c0, s0) = LoopbackStream::pair();
    let prefill =
        StdAccepted::from_accepted(crate::listen::Accepted::Loopback(s0)).expect("detach loopback");
    conn0
        .try_send(PendingConnection {
            socket_index: 0,
            accepted: prefill,
            active: ActiveGuard::acquire(&active0),
        })
        .expect("fill slot 0 queue");
    assert_eq!(active0.load(Ordering::Acquire), 2);

    let _ = pool.workers.set(vec![
        WorkerSlot {
            conn_tx: conn0,
            cmd_tx: cmd0,
            port_tx: port0,
            active: Arc::clone(&active0),
        },
        WorkerSlot {
            conn_tx: conn1,
            cmd_tx: cmd1,
            port_tx: port1,
            active: Arc::clone(&active1),
        },
    ]);

    let (_c1, s1) = LoopbackStream::pair();
    let accepted =
        StdAccepted::from_accepted(crate::listen::Accepted::Loopback(s1)).expect("detach loopback");
    pool.dispatch_connection(0, accepted)
        .expect("spill over to slot 1 when slot 0 queue is full");
    assert_eq!(active0.load(Ordering::Acquire), 2);
    assert_eq!(active1.load(Ordering::Acquire), 6);
    let delivered = rx1.try_recv().expect("received on slot 1");
    drop(delivered);
    assert_eq!(active1.load(Ordering::Acquire), 5);
}

#[test]
fn worker_pool_hand_off_all_returns_false_on_worker_failure() {
    let rt = tokio::runtime::Builder::new_current_thread()
        .enable_time()
        .build()
        .expect("tokio runtime");
    let pool = WorkerPool::new(2);
    let (conn0, _rx0) = mpsc::channel(1);
    let (conn1, _rx1) = mpsc::channel(1);
    let (cmd0, mut crx0) = mpsc::channel(1);
    let (cmd1, mut crx1) = mpsc::channel(1);
    let (port0, _prx0) = mpsc::channel(1);
    let (port1, _prx1) = mpsc::channel(1);
    let h0 = std::thread::spawn(move || {
        if let Some(WorkerCommand::HandOff { reply, .. }) = crx0.blocking_recv() {
            let _ = reply.send(true);
        }
    });
    let h1 = std::thread::spawn(move || {
        // Drop the `HandOff` command without replying (simulating a panicked/exited worker).
        let _ = crx1.blocking_recv();
    });
    let _ = pool.workers.set(vec![
        WorkerSlot {
            conn_tx: conn0,
            cmd_tx: cmd0,
            port_tx: port0,
            active: Arc::new(AtomicUsize::new(0)),
        },
        WorkerSlot {
            conn_tx: conn1,
            cmd_tx: cmd1,
            port_tx: port1,
            active: Arc::new(AtomicUsize::new(0)),
        },
    ]);
    *pool
        .handles
        .lock()
        .unwrap_or_else(std::sync::PoisonError::into_inner) = vec![h0, h1];

    let now = tokio::time::Instant::now();
    let deadlines = Deadlines {
        in_flight: now + Duration::from_secs(1),
        handoff: now + Duration::from_secs(2),
        release: now + Duration::from_secs(3),
        leave: now + Duration::from_secs(3),
        grace: now + Duration::from_secs(4),
        connections: now + Duration::from_secs(5),
        stop: now + Duration::from_secs(6),
    };
    let slots = Arc::new(Semaphore::new(crate::cluster::HANDOFFS_AT_ONCE));
    assert!(!rt.block_on(pool.hand_off_all(deadlines, &slots)));
    pool.shutdown_until(None);
}

#[test]
fn worker_pool_hand_off_all_shares_slots_across_workers() {
    let rt = tokio::runtime::Builder::new_current_thread()
        .enable_time()
        .build()
        .expect("tokio runtime");
    let local = tokio::task::LocalSet::new();
    local.block_on(&rt, async {
        let pool = WorkerPool::new(3);
        let mut worker_slots = Vec::new();
        let mut cmd_rxs = Vec::new();
        for _ in 0..3 {
            let (conn_tx, _conn_rx) = mpsc::channel(1);
            let (cmd_tx, cmd_rx) = mpsc::channel(1);
            let (port_tx, _port_rx) = mpsc::channel(1);
            worker_slots.push(WorkerSlot {
                conn_tx,
                cmd_tx,
                port_tx,
                active: Arc::new(AtomicUsize::new(0)),
            });
            cmd_rxs.push(cmd_rx);
        }
        let _ = pool.workers.set(worker_slots);

        let expected = Arc::new(Semaphore::new(2));
        let in_flight = Arc::new(AtomicUsize::new(0));
        let peak = Arc::new(AtomicUsize::new(0));
        let total = Arc::new(AtomicUsize::new(0));
        let (entered_tx, mut entered_rx) = watch::channel(0usize);
        let (release_tx, _) = watch::channel(false);

        let workers: Vec<_> = cmd_rxs
            .into_iter()
            .map(|mut crx| {
                let expected = Arc::clone(&expected);
                let in_flight = Arc::clone(&in_flight);
                let peak = Arc::clone(&peak);
                let total = Arc::clone(&total);
                let entered_tx = entered_tx.clone();
                let mut release_rx = release_tx.subscribe();
                tokio::task::spawn_local(async move {
                    let Some(WorkerCommand::HandOff { slots, reply, .. }) = crx.recv().await else {
                        panic!("expected HandOff command");
                    };
                    assert!(Arc::ptr_eq(&slots, &expected));
                    let permit = slots.acquire().await.expect("acquire shared handoff slot");
                    let cur = in_flight.fetch_add(1, Ordering::AcqRel) + 1;
                    peak.fetch_max(cur, Ordering::AcqRel);
                    let seen = total.fetch_add(1, Ordering::AcqRel) + 1;
                    let _ = entered_tx.send(seen);
                    let _ = release_rx.wait_for(|&released| released).await;
                    in_flight.fetch_sub(1, Ordering::AcqRel);
                    drop(permit);
                    let _ = reply.send(true);
                })
            })
            .collect();

        let now = tokio::time::Instant::now();
        let deadlines = Deadlines {
            in_flight: now + Duration::from_secs(1),
            handoff: now + Duration::from_secs(2),
            release: now + Duration::from_secs(5),
            leave: now + Duration::from_secs(5),
            grace: now + Duration::from_secs(6),
            connections: now + Duration::from_secs(7),
            stop: now + Duration::from_secs(8),
        };
        let handoff = {
            let pool = Arc::clone(&pool);
            let slots = Arc::clone(&expected);
            tokio::task::spawn_local(async move { pool.hand_off_all(deadlines, &slots).await })
        };

        tokio::time::timeout(Duration::from_secs(5), entered_rx.wait_for(|&n| n >= 2))
            .await
            .expect("timed out waiting for two workers to acquire slots")
            .expect("two workers acquire slots");
        for _ in 0..32 {
            tokio::task::yield_now().await;
        }
        assert_eq!(in_flight.load(Ordering::Acquire), 2);
        assert_eq!(peak.load(Ordering::Acquire), 2);
        assert_eq!(total.load(Ordering::Acquire), 2);
        assert_eq!(expected.available_permits(), 0);

        release_tx.send_replace(true);
        assert!(handoff.await.expect("hand_off_all task"));
        for worker in workers {
            worker.await.expect("worker task");
        }
        assert_eq!(total.load(Ordering::Acquire), 3);
        assert_eq!(peak.load(Ordering::Acquire), 2);
        assert_eq!(in_flight.load(Ordering::Acquire), 0);
        assert_eq!(expected.available_permits(), 2);
    });
}

#[test]
fn drained_guard_signals_at_most_once_including_on_drop() {
    let (tx, rx) = watch::channel(0usize);
    {
        let mut guard = DrainedGuard(Some(tx.clone()));
        guard.signal();
        guard.signal();
        assert_eq!(*rx.borrow(), 1);
    }
    assert_eq!(*rx.borrow(), 1);

    {
        let _dropped = DrainedGuard(Some(tx));
    }
    assert_eq!(*rx.borrow(), 2);
}

#[test]
fn accept_to_pool_exits_cleanly_when_draining_flips() {
    let rt = tokio::runtime::Builder::new_current_thread()
        .enable_all()
        .build()
        .expect("tokio runtime");
    rt.block_on(async {
        let local = tokio::task::LocalSet::new();
        local
            .run_until(async {
                let loopback = crate::listen::loopback::Loopback::default();
                loopback.enable();
                let listener =
                    StreamListener::Loopback(loopback.listen("test-pool").expect("listen"));
                let pool = WorkerPool::new(2);
                let (drain_tx, drain_rx) = watch::channel(false);
                let task = tokio::task::spawn_local(accept_to_pool(listener, 0, pool, drain_rx));
                drain_tx.send_replace(true);
                let result = tokio::time::timeout(Duration::from_secs(2), task)
                    .await
                    .expect("accept loop should exit promptly")
                    .expect("task should not panic");
                assert!(result.is_ok());
            })
            .await;
    });
}

#[test]
fn supervise_workers_fails_when_worker_exits_unexpectedly() {
    let rt = tokio::runtime::Builder::new_current_thread()
        .enable_all()
        .build()
        .expect("tokio runtime");
    rt.block_on(async {
        let pool = WorkerPool::new(2);
        let (_drain_tx, drain_rx) = watch::channel(false);
        let guard = WorkerExitGuard {
            pool: Arc::clone(&pool),
            worker_id: 1,
        };
        drop(guard);
        let err = pool
            .supervise_workers(drain_rx)
            .await
            .expect_err("unexpected worker exit should fail supervision");
        assert!(
            err.description()
                .contains("worker thread 1 exited unexpectedly")
        );
    });
}

#[test]
fn shutdown_until_respects_join_deadline_on_wedged_worker() {
    let pool = WorkerPool::new(1);
    let (release_tx, release_rx) = std::sync::mpsc::channel::<()>();
    let wedged = std::thread::spawn(move || {
        let _ = release_rx.recv();
    });
    *pool
        .handles
        .lock()
        .unwrap_or_else(std::sync::PoisonError::into_inner) = vec![wedged];
    let started = std::time::Instant::now();
    pool.shutdown_until(Some(
        tokio::time::Instant::now() + Duration::from_millis(20),
    ));
    assert!(started.elapsed() < Duration::from_secs(2));
    let _ = release_tx.send(());
}

#[test]
fn shutdown_until_joins_healthy_worker_even_when_deadline_already_elapsed() {
    let pool = WorkerPool::new(1);
    let mut shutdown_rx = pool.shutdown_tx.subscribe();
    let finished = Arc::new(AtomicBool::new(false));
    let finished_flag = Arc::clone(&finished);
    let healthy = std::thread::spawn(move || {
        let rt = tokio::runtime::Builder::new_current_thread()
            .build()
            .expect("tokio runtime");
        rt.block_on(async {
            let _ = shutdown_rx
                .wait_for(|signal| matches!(signal, ShutdownSignal::Shutdown(_)))
                .await;
        });
        finished_flag.store(true, Ordering::Release);
    });
    *pool
        .handles
        .lock()
        .unwrap_or_else(std::sync::PoisonError::into_inner) = vec![healthy];
    let expired = tokio::time::Instant::now()
        .checked_sub(Duration::from_secs(1))
        .unwrap_or_else(tokio::time::Instant::now);
    pool.shutdown_until(Some(expired));
    assert!(finished.load(Ordering::Acquire));
}

#[test]
fn dispatch_connection_returns_disconnected_when_all_workers_exited() {
    let pool = WorkerPool::new(1);
    let (conn0, rx0) = mpsc::channel(1);
    let (cmd0, _crx0) = mpsc::channel(1);
    let (port0, _prx0) = mpsc::channel(1);
    drop(rx0);
    let _ = pool.workers.set(vec![WorkerSlot {
        conn_tx: conn0,
        cmd_tx: cmd0,
        port_tx: port0,
        active: Arc::new(AtomicUsize::new(0)),
    }]);
    let (_c, s) = LoopbackStream::pair();
    let accepted =
        StdAccepted::from_accepted(crate::listen::Accepted::Loopback(s)).expect("detach loopback");
    let err = pool
        .dispatch_connection(0, accepted)
        .expect_err("all exited workers should return Disconnected");
    assert_eq!(err.exception_type(), KjExceptionType::Disconnected);
}
