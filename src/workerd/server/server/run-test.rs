// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

use super::*;

fn deadlines_from(
    start: tokio::time::Instant,
    leave_ms: u64,
    connections_ms: u64,
    stop_ms: u64,
) -> cluster::Deadlines {
    let at = |ms| start + Duration::from_millis(ms);
    cluster::Deadlines {
        in_flight: start,
        handoff: start,
        release: start,
        leave: at(leave_ms),
        grace: start,
        connections: at(connections_ms),
        stop: at(stop_ms),
    }
}

fn runtime() -> tokio::runtime::Runtime {
    tokio::runtime::Builder::new_current_thread()
        .enable_all()
        .build()
        .unwrap()
}

#[test]
fn deregister_deadline_keeps_connections_or_grants_min_wait() {
    let start = tokio::time::Instant::now();
    // Default budget: connections at 7200 ms, stop at 8000 ms.
    let default = deadlines_from(start, 0, 7_200, 8_000);
    // On time: keeps connections when it is still further out than DEREGISTER_MIN_WAIT.
    let early = start + Duration::from_millis(6_000);
    assert_eq!(deregister_deadline(early, default), default.connections);
    // Approaching, at, or past connections/stop: always grants DEREGISTER_MIN_WAIT.
    for offset_ms in [7_000, 7_200, 7_800, 8_100] {
        let now = start + Duration::from_millis(offset_ms);
        assert_eq!(deregister_deadline(now, default), now + DEREGISTER_MIN_WAIT);
    }

    // Tight budget (stop - connections < DEREGISTER_MIN_WAIT): keeps connections when on time,
    // and still grants DEREGISTER_MIN_WAIT when near or past connections/stop.
    let tight = deadlines_from(start, 0, 3_600, 4_000);
    let early_tight = start + Duration::from_millis(2_000);
    assert_eq!(deregister_deadline(early_tight, tight), tight.connections);
    for offset_ms in [3_400, 3_600, 4_100] {
        let now = start + Duration::from_millis(offset_ms);
        assert_eq!(deregister_deadline(now, tight), now + DEREGISTER_MIN_WAIT);
    }
}

#[test]
fn finish_cluster_connections_skips_flush_when_connections_finish_in_time() {
    use std::cell::Cell;

    let rt = runtime();
    rt.block_on(async {
        let now = tokio::time::Instant::now();
        let deadlines = deadlines_from(now, 0, 5_000, 6_000);
        let flushed = Cell::new(false);
        finish_cluster_connections_with(deadlines, async { Ok(()) }, || async {
            flushed.set(true);
        })
        .await
        .unwrap();
        assert!(!flushed.get());
    });
}

#[test]
fn finish_cluster_connections_grants_full_peer_flush_window_past_stop() {
    use std::cell::Cell;

    let rt = runtime();
    rt.block_on(async {
        let start = tokio::time::Instant::now();
        let past_stop = deadlines_from(start, 0, 0, 1);
        tokio::time::sleep(Duration::from_millis(5)).await;
        assert!(tokio::time::Instant::now() > past_stop.stop);

        // Even past `deadlines.stop`, a peer-session flush that takes async turns still completes
        // within `PEER_SESSION_FLUSH` instead of timing out immediately.
        let flushed = Cell::new(false);
        finish_cluster_connections_with(past_stop, std::future::pending(), || async {
            tokio::time::sleep(Duration::from_millis(50)).await;
            flushed.set(true);
        })
        .await
        .unwrap();
        assert!(flushed.get());

        // A flush that stalls past `PEER_SESSION_FLUSH` is still bounded and returns cleanly.
        let before = tokio::time::Instant::now();
        let called = Cell::new(false);
        tokio::time::timeout(
            PEER_SESSION_FLUSH + Duration::from_secs(5),
            finish_cluster_connections_with(past_stop, std::future::pending(), || {
                called.set(true);
                std::future::pending::<()>()
            }),
        )
        .await
        .expect("peer session flush should time out instead of hanging")
        .unwrap();
        assert!(called.get());
        // Allow small timer-wheel rounding slack while ensuring the full flush window was granted.
        assert!(
            before.elapsed() >= PEER_SESSION_FLUSH.saturating_sub(Duration::from_millis(50)),
            "flush timed out too early: {:?}",
            before.elapsed()
        );
    });
}

#[test]
fn wait_until_leave_due_respects_leave_and_connections() {
    let rt = runtime();
    let now = tokio::time::Instant::now();

    // Leave already due, even if connections has also elapsed.
    let past = deadlines_from(now, 0, 0, 1_000);
    assert!(rt.block_on(wait_until_leave_due(past)));

    // Leave already due while connections is still in the future.
    let due_before_connections = deadlines_from(now, 0, 10_000, 11_000);
    assert!(rt.block_on(wait_until_leave_due(due_before_connections)));

    // Leave after connections (already elapsed): do not deregister early.
    let leave_after_elapsed = deadlines_from(now, 10_000, 0, 1_000);
    assert!(!rt.block_on(wait_until_leave_due(leave_after_elapsed)));

    // Leave after connections (both in the future): returns false without waiting.
    let leave_after_future = deadlines_from(now, 10_000, 5_000, 6_000);
    assert!(!rt.block_on(wait_until_leave_due(leave_after_future)));
}

#[test]
fn pre_reload_runs_registered_hook_once() {
    use std::cell::Cell;

    let count = Rc::new(Cell::new(0usize));
    let hook = PreReload::default();
    // Running before anything is registered is a no-op.
    hook.run();

    let cloned = hook.clone();
    let seen = Rc::clone(&count);
    cloned.set(move || seen.set(seen.get() + 1));

    hook.run();
    hook.run();
    assert_eq!(count.get(), 1);
}
