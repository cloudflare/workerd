// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

use std::time::Duration;
use std::time::SystemTime;

use super::*;

#[test]
fn alarm_hub_forwards_updates_and_propagates_errors() {
    let (hub, mut rx) = AlarmHub::new();
    let time = SystemTime::UNIX_EPOCH + Duration::from_secs(12345);

    let hub_ok = Arc::clone(&hub);
    let ok_thread = std::thread::spawn(move || {
        hub_ok.schedule(
            "ns".to_owned(),
            "abc".to_owned(),
            Some(b"named".to_vec()),
            Some(time),
        )
    });
    let AlarmSchedule {
        unique_key,
        actor,
        name,
        time: received_time,
        reply,
    } = rx
        .schedule
        .blocking_recv()
        .unwrap_or_else(|| unreachable!("expected schedule update"));
    assert_eq!(unique_key, "ns");
    assert_eq!(actor, "abc");
    assert_eq!(name, Some(b"named".to_vec()));
    assert_eq!(received_time, Some(time));
    let _ = reply.send(Ok(()));
    assert!(ok_thread.join().unwrap_or_else(|_| unreachable!()).is_ok());

    let hub_err = Arc::clone(&hub);
    let err_thread =
        std::thread::spawn(move || hub_err.schedule("ns".to_owned(), "abc".to_owned(), None, None));
    let AlarmSchedule { reply, .. } = rx
        .schedule
        .blocking_recv()
        .unwrap_or_else(|| unreachable!("expected schedule update"));
    let _ = reply.send(Err(kj::failed!("disk full")));
    assert!(
        err_thread
            .join()
            .unwrap_or_else(|_| unreachable!())
            .is_err()
    );

    // Filling the async queue (e.g. loop port streams) must not block synchronous alarm schedules.
    for _ in 0..ALARM_CHANNEL_CAPACITY {
        let (_c, s) = LoopbackStream::pair();
        assert!(hub.open_loop_port(s).is_ok());
    }
    let hub_under_load = Arc::clone(&hub);
    let sched_thread = std::thread::spawn(move || {
        hub_under_load.schedule("ns".to_owned(), "abc".to_owned(), None, Some(time))
    });
    let AlarmSchedule { reply, .. } = rx
        .schedule
        .blocking_recv()
        .unwrap_or_else(|| unreachable!("expected schedule update while async queue is full"));
    let _ = reply.send(Ok(()));
    assert!(
        sched_thread
            .join()
            .unwrap_or_else(|_| unreachable!())
            .is_ok()
    );

    drop(rx);
    let err = hub.schedule("ns".to_owned(), "abc".to_owned(), None, None);
    assert!(err.is_err());
}
