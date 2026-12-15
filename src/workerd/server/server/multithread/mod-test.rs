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

    assert_eq!(worker_for_actor("svc", "Cls", "actor-0", 0), 0);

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

#[test]
fn worker_for_actor_distributes_uniformly_across_workers() {
    const PER_WORKER: usize = 256;
    const MIN_BUCKET: usize = PER_WORKER / 2;
    const MAX_BUCKET: usize = PER_WORKER * 3 / 2;

    let assert_uniform = |label: &str, worker_count: usize, make_key: &dyn Fn(usize) -> String| {
        let mut counts = vec![0usize; worker_count];
        for i in 0..(worker_count * PER_WORKER) {
            let key = make_key(i);
            let worker = worker_for_actor("svc", "Cls", &key, worker_count);
            counts[worker] += 1;
        }
        for (worker, &count) in counts.iter().enumerate() {
            assert!(
                (MIN_BUCKET..=MAX_BUCKET).contains(&count),
                "{label} (worker_count={worker_count}): worker {worker} got {count} keys \
                 (expected {MIN_BUCKET}..={MAX_BUCKET}); counts={counts:?}",
            );
        }
    };

    for worker_count in [2, 4, 6, 8, 12, 16, 32, 64] {
        // Sequential keys.
        assert_uniform("sequential", worker_count, &|i| format!("actor-{i}"));

        // Even-parity sequential keys: plain FNV-1a leaves half of all even-count buckets empty
        // because FNV-1a's low bit depends only on the XOR parity of input bytes.
        assert_uniform("even-parity", worker_count, &|i| format!("actor-{i}-{i}"));

        // Keys differing only in bit 5 (ASCII case): without finalizer avalanche, a change in
        // input bit 5 only affects FNV-1a bits 5 and above, leaving low-bit buckets empty.
        assert_uniform("high-bit-only", worker_count, &|i| {
            let mut key = String::with_capacity(14);
            for bit in 0u8..14 {
                let base = if (i >> bit) & 1 == 1 { b'a' } else { b'A' };
                key.push(char::from(base + bit));
            }
            key
        });
    }
}
