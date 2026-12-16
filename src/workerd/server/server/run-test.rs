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
fn deregister_deadline_extends_past_connections_with_flush_reserve() {
    let start = tokio::time::Instant::now();
    // Default budget: connections at 7200 ms, stop at 8000 ms (800 ms slack).
    let default = deadlines_from(start, 0, 7_200, 8_000);
    // On time: keeps connections when it is still further out than DEREGISTER_MIN_WAIT.
    let early = start + Duration::from_millis(6_000);
    assert_eq!(deregister_deadline(early, default), default.connections);
    // Late drain with enough slack before stop - PEER_SESSION_FLUSH: gets DEREGISTER_MIN_WAIT.
    let late = start + Duration::from_millis(7_200);
    assert_eq!(
        deregister_deadline(late, default),
        late + DEREGISTER_MIN_WAIT
    );
    // Very late drain: capped at stop - PEER_SESSION_FLUSH so peer flush keeps its reserve.
    let very_late = start + Duration::from_millis(7_500);
    assert_eq!(
        deregister_deadline(very_late, default),
        default.stop - PEER_SESSION_FLUSH
    );

    // shortStop budget: connections at 3600 ms, stop at 4000 ms (400 ms slack).
    let short = deadlines_from(start, 0, 3_600, 4_000);
    let at_connections = start + Duration::from_millis(3_600);
    assert_eq!(
        deregister_deadline(at_connections, short),
        short.stop - PEER_SESSION_FLUSH
    );

    // Tight slack (< PEER_SESSION_FLUSH): never shortens the pre-connections deadline.
    let tight = deadlines_from(start, 0, 1_800, 2_000);
    let before = start + Duration::from_millis(1_500);
    assert_eq!(deregister_deadline(before, tight), tight.connections);
    let at_tight = start + Duration::from_millis(1_800);
    assert_eq!(deregister_deadline(at_tight, tight), tight.connections);
}

#[test]
fn peer_session_flush_deadline_caps_at_stop() {
    let start = tokio::time::Instant::now();
    let short = deadlines_from(start, 0, 3_600, 4_000);
    let at_connections = start + Duration::from_millis(3_600);
    assert_eq!(
        peer_session_flush_deadline(at_connections, short),
        at_connections + PEER_SESSION_FLUSH
    );
    let near_stop = start + Duration::from_millis(3_900);
    assert_eq!(peer_session_flush_deadline(near_stop, short), short.stop);
    let past_stop = start + Duration::from_millis(4_100);
    assert_eq!(peer_session_flush_deadline(past_stop, short), short.stop);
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
