// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

use std::sync::atomic::AtomicUsize;

use cxx::KjExceptionType;

use super::*;

#[test]
fn worker_pool_hand_off_all_returns_false_on_worker_failure() {
    let rt = tokio::runtime::Builder::new_current_thread()
        .enable_time()
        .build()
        .expect("tokio runtime");
    let pool = WorkerPool::new(2);
    let (cmd0, mut crx0) = mpsc::channel(1);
    let (cmd1, mut crx1) = mpsc::channel(1);
    let (port0, _prx0) = mpsc::channel(1);
    let (port1, _prx1) = mpsc::channel(1);
    let running0 = Arc::clone(&pool.running);
    let running1 = Arc::clone(&pool.running);
    pool.running.started();
    pool.running.started();
    let h0 = std::thread::spawn(move || {
        if let Some(WorkerCommand::HandOff { reply, .. }) = crx0.blocking_recv() {
            let _ = reply.send(true);
        }
        running0.ended();
    });
    let h1 = std::thread::spawn(move || {
        // Drop the `HandOff` command without replying (simulating a panicked/exited worker).
        let _ = crx1.blocking_recv();
        running1.ended();
    });
    let _ = pool.workers.set(vec![
        WorkerSlot {
            cmd_tx: cmd0,
            port_tx: port0,
        },
        WorkerSlot {
            cmd_tx: cmd1,
            port_tx: port1,
        },
    ]);
    *pool.handles.lock().unwrap_or_else(PoisonError::into_inner) = vec![h0, h1];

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
    pool.stop_sync();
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
            let (cmd_tx, cmd_rx) = mpsc::channel(1);
            let (port_tx, _port_rx) = mpsc::channel(1);
            worker_slots.push(WorkerSlot { cmd_tx, port_tx });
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
fn supervise_acceptor_reports_a_failure_from_any_socket() {
    let (_drain, draining) = watch::channel(false);
    let (_healthy, first) = watch::channel(None);
    let (failed, second) = watch::channel(None);
    let mut supervisor = std::pin::pin!(supervise_acceptor(vec![first, second], draining));
    assert!(supervisor.as_mut().now_or_never().is_none());
    failed.send_replace(Some(kj::failed!("accept failed")));
    let error = supervisor.now_or_never().unwrap().unwrap_err();
    assert_eq!(error.description(), "accept failed");
}

#[test]
fn supervise_acceptor_exits_cleanly_on_drain() {
    let (drain, draining) = watch::channel(false);
    let (failed, fatal) = watch::channel(None);
    let mut supervisor = std::pin::pin!(supervise_acceptor(vec![fatal], draining));
    assert!(supervisor.as_mut().now_or_never().is_none());
    drain.send_replace(true);
    failed.send_replace(Some(kj::failed!("accept failed during drain")));
    supervisor.now_or_never().unwrap().unwrap();
}

#[test]
fn running_workers_are_waited_for_until_a_deadline() {
    let running = Arc::new(Running::default());
    running.started();
    running.started();
    assert!(!running.all_ended_by(Instant::now()));

    let (entered_tx, entered_rx) = std::sync::mpsc::channel();
    let waiting = Arc::clone(&running);
    let waiter = std::thread::spawn(move || {
        let mut entered_tx = Some(entered_tx);
        let started = Instant::now();
        // `on_wait` runs while holding `running.count`, so the main thread's `ended()` cannot
        // acquire the mutex until `wait_timeout_while` has atomically parked on the condvar.
        let ended = waiting.all_ended_by_on_wait(Instant::now() + Duration::from_secs(60), || {
            if let Some(tx) = entered_tx.take() {
                let _ = tx.send(());
            }
        });
        (ended, started.elapsed())
    });
    entered_rx.recv().expect("waiter entered condvar wait");
    running.ended();
    running.ended();
    let (ended, elapsed) = waiter.join().expect("waiter join");
    assert!(ended);
    assert!(elapsed < Duration::from_secs(2));
}

#[test]
fn running_workers_are_awaited_until_a_deadline() {
    let rt = tokio::runtime::Builder::new_current_thread()
        .enable_time()
        .build()
        .expect("tokio runtime");
    rt.block_on(async {
        let local = tokio::task::LocalSet::new();
        local
            .run_until(async {
                let running = Arc::new(Running::default());
                running.started();
                // A deadline that has passed returns with the worker still running.
                running.all_ended_by_async(Instant::now()).await;
                assert!(!running.all_ended_by(Instant::now()));

                let waiting = Arc::clone(&running);
                let started = Instant::now();
                let waiter = tokio::task::spawn_local(async move {
                    waiting
                        .all_ended_by_async(Instant::now() + Duration::from_secs(60))
                        .await;
                });
                // Yield once so `waiter` polls `all_ended_by_async` and registers on `Notify`
                // before the worker ends.
                tokio::task::yield_now().await;

                let ending = Arc::clone(&running);
                let thread = std::thread::spawn(move || ending.ended());
                waiter.await.expect("waiter task");
                assert!(started.elapsed() < Duration::from_secs(2));
                assert!(running.all_ended_by(Instant::now()));
                thread.join().expect("thread join");
            })
            .await;
    });
}

#[test]
fn begin_stop_abort_caps_deadline_and_graceful_reserves_join_grace() {
    let abort_pool = WorkerPool::build(1, Duration::from_secs(2), Box::new(|_, _| {}));
    let abort_rx = abort_pool.shutdown_tx.subscribe();
    let before = Instant::now();
    let future_stop = tokio::time::Instant::from_std(before + Duration::from_secs(30));
    let abort_deadline = abort_pool.begin_stop(ShutdownMode::Abort, Some(future_stop));
    let after = Instant::now();
    assert!(abort_deadline >= before + Duration::from_secs(2));
    assert!(abort_deadline <= after + Duration::from_secs(2));
    assert!(abort_deadline < future_stop.into_std());
    let abort_worker_deadline = abort_rx
        .borrow()
        .deadline()
        .expect("abort should set immediate worker deadline");
    assert!(abort_worker_deadline.into_std() <= after);

    let graceful_pool = WorkerPool::build(1, Duration::from_secs(2), Box::new(|_, _| {}));
    let graceful_rx = graceful_pool.shutdown_tx.subscribe();
    let graceful_stop = tokio::time::Instant::from_std(Instant::now() + Duration::from_secs(30));
    let graceful_deadline = graceful_pool.begin_stop(ShutdownMode::Graceful, Some(graceful_stop));
    assert_eq!(
        graceful_deadline,
        graceful_stop.into_std() + Duration::from_secs(2)
    );
    assert_eq!(
        graceful_rx.borrow().deadline(),
        Some(graceful_stop - WORKER_JOIN_GRACE)
    );
}

#[test]
fn stop_deadline_is_sticky_and_extends_past_cluster_stop() {
    let now = Instant::now();
    // Without a cluster stop deadline, the coordinator waits `WORKER_STOP_TIMEOUT`.
    let default = StopDeadline::default();
    assert_eq!(
        default.get_or_init(now, None, WORKER_STOP_TIMEOUT),
        now + WORKER_STOP_TIMEOUT
    );

    // With a future cluster stop deadline (`d.stop`), the coordinator waits `WORKER_STOP_TIMEOUT`
    // beyond `d.stop`, and a subsequent `Drop` call (`None`) keeps that extended deadline.
    let extended = StopDeadline::default();
    let cluster_stop = tokio::time::Instant::from_std(now + Duration::from_secs(30));
    let deadline = extended.get_or_init(now, Some(cluster_stop), WORKER_STOP_TIMEOUT);
    assert_eq!(deadline, cluster_stop.into_std() + WORKER_STOP_TIMEOUT);
    assert!(deadline > now + WORKER_STOP_TIMEOUT);
    assert_eq!(
        extended.get_or_init(now + Duration::from_secs(5), None, WORKER_STOP_TIMEOUT),
        deadline
    );

    // A cluster stop deadline already in the past still grants `WORKER_STOP_TIMEOUT` from `now`.
    let past_slot = StopDeadline::default();
    let past =
        tokio::time::Instant::from_std(now.checked_sub(Duration::from_secs(5)).unwrap_or(now));
    assert_eq!(
        past_slot.get_or_init(now, Some(past), WORKER_STOP_TIMEOUT),
        now + WORKER_STOP_TIMEOUT
    );
}

#[test]
fn supervise_workers_fails_when_worker_exits_unexpectedly() {
    let rt = tokio::runtime::Builder::new_current_thread()
        .enable_all()
        .build()
        .expect("tokio runtime");
    rt.block_on(async {
        // Unwound / dropped `ExitReport` without a result fails supervision.
        let pool = WorkerPool::new(2);
        let (exit_tx, exit_rx) = mpsc::channel(2);
        *pool.exits.lock().unwrap_or_else(PoisonError::into_inner) = Some(exit_rx);
        let (_drain_tx, drain_rx) = watch::channel(false);
        drop(ExitReport::new(1, exit_tx, Arc::clone(&pool.running)));
        assert!(pool.is_idle());
        let err = pool
            .supervise_workers(drain_rx)
            .await
            .expect_err("unexpected worker drop should fail supervision");
        assert_eq!(
            err.description(),
            "worker thread 1: the worker thread was dropped before it ended"
        );

        // An error exit preserves exception type and worker id.
        let pool = WorkerPool::new(2);
        let (exit_tx, exit_rx) = mpsc::channel(2);
        *pool.exits.lock().unwrap_or_else(PoisonError::into_inner) = Some(exit_rx);
        let (_drain_tx, drain_rx) = watch::channel(false);
        exit_tx
            .try_send(WorkerExit {
                worker_id: 0,
                result: Err(kj::disconnected!("too many open files")),
            })
            .expect("send error exit");
        let err = pool
            .supervise_workers(drain_rx)
            .await
            .expect_err("worker failure should fail supervision");
        assert_eq!(err.description(), "worker thread 0: too many open files");
        assert_eq!(err.exception_type(), KjExceptionType::Disconnected);

        // Premature `Ok(())` exit while not shutting down fails supervision.
        let pool = WorkerPool::new(2);
        let (exit_tx, exit_rx) = mpsc::channel(2);
        *pool.exits.lock().unwrap_or_else(PoisonError::into_inner) = Some(exit_rx);
        let (_drain_tx, drain_rx) = watch::channel(false);
        exit_tx
            .try_send(WorkerExit {
                worker_id: 1,
                result: Ok(()),
            })
            .expect("send ok exit");
        let err = pool
            .supervise_workers(drain_rx)
            .await
            .expect_err("premature Ok exit should fail supervision");
        assert_eq!(err.description(), "worker thread 1 exited unexpectedly");
    });
}

#[test]
fn supervise_workers_restores_exits_on_drain_and_surfaces_late_failure() {
    let rt = tokio::runtime::Builder::new_current_thread()
        .enable_all()
        .build()
        .expect("tokio runtime");
    rt.block_on(async {
        let pool = WorkerPool::new(2);
        let (exit_tx, exit_rx) = mpsc::channel(2);
        *pool.exits.lock().unwrap_or_else(PoisonError::into_inner) = Some(exit_rx);
        let (drain_tx, drain_rx) = watch::channel(false);

        drain_tx.send_replace(true);
        Arc::clone(&pool)
            .supervise_workers(drain_rx)
            .await
            .expect("draining should end supervision cleanly");

        // Late teardown failure after drain is still observed because `RestoreExits` restored the
        // receiver into `pool.exits`.
        exit_tx
            .try_send(WorkerExit {
                worker_id: 0,
                result: Ok(()),
            })
            .expect("send worker 0 ok");
        exit_tx
            .try_send(WorkerExit {
                worker_id: 1,
                result: Err(kj::failed!("leaked factory")),
            })
            .expect("send worker 1 late failure");

        let err = pool
            .failure_after_drain()
            .expect_err("late worker failure should surface after drain");
        assert_eq!(err.description(), "worker thread 1: leaked factory");
        assert!(pool.failure_after_drain().is_ok());
    });
}

#[test]
fn supervise_workers_restores_exits_on_cancellation_and_surfaces_late_failure() {
    use std::future::Future;
    use std::task::Context;
    use std::task::Poll;
    use std::task::Waker;

    let pool = WorkerPool::new(2);
    let (exit_tx, exit_rx) = mpsc::channel(2);
    *pool.exits.lock().unwrap_or_else(PoisonError::into_inner) = Some(exit_rx);
    let (_drain_tx, drain_rx) = watch::channel(false);

    let mut supervise = Box::pin(Arc::clone(&pool).supervise_workers(drain_rx));
    let status = supervise
        .as_mut()
        .poll(&mut Context::from_waker(Waker::noop()));
    assert!(matches!(status, Poll::Pending));
    // Cancel supervision while pending (e.g. another listener failed or connections deadline hit).
    drop(supervise);

    exit_tx
        .try_send(WorkerExit {
            worker_id: 1,
            result: Err(kj::failed!("teardown panic")),
        })
        .expect("send late failure after cancellation");
    let err = pool
        .failure_after_drain()
        .expect_err("cancelling supervision must preserve late worker failures");
    assert_eq!(err.description(), "worker thread 1: teardown panic");
}

#[test]
fn early_worker_failure_does_not_double_send() {
    for exit_result in [Some(Err(kj::failed!("later"))), None] {
        let running = Arc::new(Running::default());
        let (exit_tx, mut exit_rx) = mpsc::channel(2);
        let mut exit = ExitReport::new(1, exit_tx, Arc::clone(&running));
        exit.result = exit_result;
        assert!(!running.is_idle());
        exit.failed(&kj::failed!("listener failed"));
        exit.failed(&kj::failed!("duplicate"));
        drop(exit);
        assert!(running.is_idle());

        let Ok(WorkerExit {
            worker_id: 1,
            result: Err(error),
        }) = exit_rx.try_recv()
        else {
            panic!("expected single early WorkerExit error");
        };
        assert_eq!(error.description(), "listener failed");
        assert!(matches!(
            exit_rx.try_recv(),
            Err(mpsc::error::TryRecvError::Disconnected)
        ));
    }
}

#[test]
fn stop_async_invokes_wedged_handler_with_noted_failure() {
    let rt = tokio::runtime::Builder::new_current_thread()
        .enable_time()
        .build()
        .expect("tokio runtime");
    rt.block_on(async {
        let observed = Arc::new(Mutex::new(Vec::<(Option<String>, Duration)>::new()));
        let observed_cb = Arc::clone(&observed);
        let pool = WorkerPool::build(
            1,
            Duration::from_millis(30),
            Box::new(move |failure, timeout| {
                observed_cb
                    .lock()
                    .unwrap_or_else(PoisonError::into_inner)
                    .push((failure.map(ToOwned::to_owned), timeout));
            }),
        );
        let (release_tx, release_rx) = std::sync::mpsc::channel::<()>();
        let running = Arc::clone(&pool.running);
        pool.running.started();
        let wedged = std::thread::spawn(move || {
            let _ = release_rx.recv();
            running.ended();
        });
        *pool.handles.lock().unwrap_or_else(PoisonError::into_inner) = vec![wedged];
        pool.note_failure("fatal listener error");
        pool.note_failure("secondary failure");

        let started = Instant::now();
        let err = pool
            .stop_async(ShutdownMode::Graceful, None)
            .await
            .expect_err("wedged worker should fail stop_async");
        assert!(err.description().contains("did not stop"));
        assert!(started.elapsed() < Duration::from_secs(2));

        let calls = observed.lock().unwrap_or_else(PoisonError::into_inner);
        assert_eq!(calls.len(), 1);
        assert_eq!(calls[0].0.as_deref(), Some("fatal listener error"));
        assert_eq!(calls[0].1, Duration::from_millis(30));
        drop(calls);

        let _ = release_tx.send(());
        assert!(
            pool.running
                .all_ended_by(Instant::now() + Duration::from_secs(2))
        );
        assert!(pool.join_if_idle());
    });
}

#[test]
fn stop_sync_invokes_wedged_handler_with_late_worker_error() {
    let observed = Arc::new(Mutex::new(Vec::<Option<String>>::new()));
    let observed_cb = Arc::clone(&observed);
    let pool = WorkerPool::build(
        2,
        Duration::from_millis(30),
        Box::new(move |failure, _| {
            observed_cb
                .lock()
                .unwrap_or_else(PoisonError::into_inner)
                .push(failure.map(ToOwned::to_owned));
        }),
    );
    let (exit_tx, exit_rx) = mpsc::channel(2);
    *pool.exits.lock().unwrap_or_else(PoisonError::into_inner) = Some(exit_rx);
    exit_tx
        .try_send(WorkerExit {
            worker_id: 0,
            result: Err(kj::failed!("worker 0 crashed")),
        })
        .expect("send worker 0 failure");

    let (release_tx, release_rx) = std::sync::mpsc::channel::<()>();
    let running = Arc::clone(&pool.running);
    pool.running.started();
    let wedged = std::thread::spawn(move || {
        let _ = release_rx.recv();
        running.ended();
    });
    *pool.handles.lock().unwrap_or_else(PoisonError::into_inner) = vec![wedged];

    let started = Instant::now();
    pool.stop_sync();
    assert!(started.elapsed() < Duration::from_secs(2));

    let calls = observed.lock().unwrap_or_else(PoisonError::into_inner);
    assert_eq!(
        calls.as_slice(),
        &[Some("worker thread 0: worker 0 crashed".to_owned())]
    );
    drop(calls);

    let _ = release_tx.send(());
    assert!(
        pool.running
            .all_ended_by(Instant::now() + Duration::from_secs(2))
    );
    assert!(pool.join_if_idle());
}

#[test]
fn stop_async_and_stop_sync_clean_shutdown_do_not_invoke_wedged_handler() {
    let rt = tokio::runtime::Builder::new_current_thread()
        .enable_time()
        .build()
        .expect("tokio runtime");
    rt.block_on(async {
        let wedged_called = Arc::new(AtomicBool::new(false));
        let wedged_flag = Arc::clone(&wedged_called);
        let pool = WorkerPool::build(
            1,
            Duration::from_secs(5),
            Box::new(move |_, _| {
                wedged_flag.store(true, Ordering::Release);
            }),
        );
        let (exit_tx, exit_rx) = mpsc::channel(1);
        *pool.exits.lock().unwrap_or_else(PoisonError::into_inner) = Some(exit_rx);
        let mut shutdown_rx = pool.shutdown_tx.subscribe();
        let finished = Arc::new(AtomicBool::new(false));
        let finished_flag = Arc::clone(&finished);
        let exit = ExitReport::new(0, exit_tx, Arc::clone(&pool.running));
        let healthy = std::thread::spawn(move || {
            let mut exit = exit;
            let rt = tokio::runtime::Builder::new_current_thread()
                .build()
                .expect("tokio runtime");
            rt.block_on(async {
                let _ = shutdown_rx
                    .wait_for(|signal| matches!(signal, ShutdownSignal::Shutdown(_)))
                    .await;
            });
            finished_flag.store(true, Ordering::Release);
            exit.result = Some(Ok(()));
        });
        *pool.handles.lock().unwrap_or_else(PoisonError::into_inner) = vec![healthy];

        // Even with a cluster stop deadline already in the past, healthy workers receive
        // `stop_timeout` from `now` and join cleanly without triggering `on_wedged`.
        let expired = tokio::time::Instant::now()
            .checked_sub(Duration::from_secs(1))
            .unwrap_or_else(tokio::time::Instant::now);
        pool.stop_async(ShutdownMode::Graceful, Some(expired))
            .await
            .expect("healthy worker should stop cleanly");
        assert!(finished.load(Ordering::Acquire));
        assert!(!wedged_called.load(Ordering::Acquire));
        assert!(pool.is_idle());
        // Calling `stop_sync` afterwards (as `MultithreadRuntime::drop` would) is a no-op.
        pool.stop_sync();
        assert!(!wedged_called.load(Ordering::Acquire));
    });
}
