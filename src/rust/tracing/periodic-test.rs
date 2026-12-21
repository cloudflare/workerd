// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

use std::cell::Cell;

use super::*;

const INTERVAL: Duration = Duration::from_secs(60);

#[test]
fn logs_at_most_once_per_interval() {
    let log = LogPeriodically::new();
    let start = Duration::from_secs(1000);

    assert!(log.should_log_at(start, INTERVAL));
    assert!(!log.should_log_at(start, INTERVAL));
    assert!(!log.should_log_at(start + INTERVAL / 2, INTERVAL));
    assert!(log.should_log_at(start + INTERVAL, INTERVAL));
    assert!(!log.should_log_at(start + INTERVAL * 3 / 2, INTERVAL));
    assert!(log.should_log_at(start + INTERVAL * 2, INTERVAL));
}

#[test]
fn first_call_logs_at_origin() {
    assert!(LogPeriodically::new().should_log_at(Duration::ZERO, INTERVAL));
}

#[test]
fn instances_are_independent() {
    let first = LogPeriodically::new();
    let second = LogPeriodically::new();

    assert!(first.should_log_at(Duration::ZERO, INTERVAL));
    assert!(second.should_log_at(Duration::ZERO, INTERVAL));
    assert!(!first.should_log_at(INTERVAL / 2, INTERVAL));
    assert!(!second.should_log_at(INTERVAL / 2, INTERVAL));
}

#[test]
fn is_send_and_sync() {
    fn assert_send_sync<T: Send + Sync>() {}
    assert_send_sync::<LogPeriodically>();
}

#[test]
fn macro_keeps_state_per_call_site() {
    let first = Cell::new(0);
    let second = Cell::new(0);
    for _ in 0..3 {
        crate::log_periodically!(first.set(first.get() + 1));
        crate::log_periodically!(INTERVAL, second.set(second.get() + 1));
    }
    assert_eq!(first.get(), 1);
    assert_eq!(second.get(), 1);
}
