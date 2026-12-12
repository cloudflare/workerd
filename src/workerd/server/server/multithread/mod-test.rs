// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

use super::*;

#[test]
fn multithread_role_predicates() {
    let worker_count = 8;
    let pool = WorkerPool::new(worker_count);
    let (alarm_hub, _rx) = AlarmHub::new();
    let sessions = Rc::new(LoopSessions::new());

    let coordinator = MultithreadRole::Coordinator {
        pool: Arc::clone(&pool),
        sessions: Rc::clone(&sessions),
    };
    assert!(coordinator.owns_alarm_store());
    assert!(coordinator.alarm_hub().is_none());
    assert!(!coordinator.is_local_actor("svc", "Cls", "id1"));

    let id1_worker = worker_for_actor("svc", "Cls", "id1", worker_count);
    let other_id = (0..100)
        .map(|i| format!("other-{i}"))
        .find(|candidate| worker_for_actor("svc", "Cls", candidate, worker_count) != id1_worker)
        .expect("should find a key on a different worker");

    let worker = MultithreadRole::Worker {
        worker_id: id1_worker,
        worker_count,
        pool,
        alarm_hub,
        sessions,
    };
    assert!(!worker.owns_alarm_store());
    assert!(worker.alarm_hub().is_some());
    assert!(worker.is_local_actor("svc", "Cls", "id1"));
    assert!(!worker.is_local_actor("svc", "Cls", &other_id));
}

#[test]
fn worker_for_actor_is_deterministic_and_bounded() {
    let cap = default_thread_cap();
    assert!((MIN_THREAD_CAP..=MAX_THREAD_CAP).contains(&cap));

    for worker_count in [1, 2, 8, 64] {
        let mut seen = std::collections::HashSet::new();
        for i in 0..128 {
            let key = format!("actor-{i}");
            let worker = worker_for_actor("svc", "Cls", &key, worker_count);
            assert!(worker < worker_count);
            assert_eq!(worker, worker_for_actor("svc", "Cls", &key, worker_count));
            seen.insert(worker);
        }
        if worker_count > 1 {
            assert!(seen.len() >= 2);
        }
    }

    // Distinct namespaces with the same key hash independently across the shared worker pool.
    let mut across_ns = std::collections::HashSet::new();
    for i in 0..32 {
        across_ns.insert(worker_for_actor(
            &format!("svc-{i}"),
            "Singleton",
            "same-key",
            8,
        ));
    }
    assert!(across_ns.len() >= 2);
}
