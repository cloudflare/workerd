// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

use std::cell::Cell;
use std::cell::RefCell;
use std::rc::Rc;

use super::*;

struct MockIsolate {
    idle: Cell<bool>,
    evictions: Cell<usize>,
    on_evict: RefCell<Option<Box<dyn Fn()>>>,
}

impl MockIsolate {
    fn new(idle: bool) -> Rc<Self> {
        Rc::new(Self {
            idle: Cell::new(idle),
            evictions: Cell::new(0),
            on_evict: RefCell::new(None),
        })
    }
}

impl EvictableIsolate for MockIsolate {
    fn try_evict_idle(&self) -> bool {
        if !self.idle.get() {
            return false;
        }
        self.evictions.set(self.evictions.get() + 1);
        if let Some(callback) = self.on_evict.borrow().as_ref() {
            callback();
        }
        true
    }
}

fn cache_with_cap(cap: usize) -> Rc<RefCell<IsolateCache<MockIsolate>>> {
    let cache = Rc::new(RefCell::new(IsolateCache::<MockIsolate>::default()));
    cache.borrow_mut().set_limits(IsolateLimits {
        max_isolates: Some(cap),
        ..IsolateLimits::default()
    });
    cache
}

#[test]
fn isolates_per_loop_scales_with_worker_count_and_enforces_floor() {
    assert_eq!(
        isolates_per_loop_for_memory(2, None),
        PROCESS_ISOLATE_BUDGET / 2
    );
    assert_eq!(
        isolates_per_loop_for_memory(4, None),
        PROCESS_ISOLATE_BUDGET / 4
    );
    assert_eq!(
        isolates_per_loop_for_memory(16, None),
        PROCESS_ISOLATE_BUDGET / 16
    );
    assert_eq!(
        isolates_per_loop_for_memory(64, None),
        PROCESS_ISOLATE_BUDGET / 64
    );
    assert_eq!(
        isolates_per_loop_for_memory(128, None),
        MIN_ISOLATES_PER_LOOP
    );
    assert_eq!(
        isolates_per_loop_for_memory(256, None),
        MIN_ISOLATES_PER_LOOP
    );
    assert_eq!(
        isolates_per_loop_for_memory(0, None),
        PROCESS_ISOLATE_BUDGET
    );
}

#[test]
fn isolate_budget_scales_with_cgroup_memory_limit() {
    const MIB: u64 = 1024 * 1024;
    const GIB: u64 = 1024 * MIB;

    assert_eq!(process_isolate_budget(None), PROCESS_ISOLATE_BUDGET);
    assert_eq!(process_isolate_budget(Some(0)), 1);
    assert_eq!(process_isolate_budget(Some(128 * MIB)), 10);
    assert_eq!(process_isolate_budget(Some(256 * MIB)), 21);
    assert_eq!(process_isolate_budget(Some(512 * MIB)), 42);
    assert_eq!(process_isolate_budget(Some(GIB)), 85);
    assert_eq!(process_isolate_budget(Some(2 * GIB)), 170);
    assert_eq!(
        process_isolate_budget(Some(16 * GIB)),
        PROCESS_ISOLATE_BUDGET
    );
    assert_eq!(
        process_isolate_budget(Some(52 * GIB)),
        PROCESS_ISOLATE_BUDGET
    );
    assert_eq!(
        process_isolate_budget(Some(u64::MAX)),
        PROCESS_ISOLATE_BUDGET
    );

    // Single-loop fallback gets the full scaled process budget (only 1 loop in the process).
    assert_eq!(isolates_per_loop_for_memory(1, Some(128 * MIB)), 10);
    assert_eq!(isolates_per_loop_for_memory(1, Some(256 * MIB)), 21);
    assert_eq!(isolates_per_loop_for_memory(1, Some(512 * MIB)), 42);
    // Multithreaded memory-limited containers divide the scaled budget across all `workers + 1`
    // loops (worker threads plus the coordinator loop) without the unlimited MIN_ISOLATES_PER_LOOP
    // floor, so multi-worker containers stay within memory limits.
    assert_eq!(isolates_per_loop_for_memory(2, Some(512 * MIB)), 42 / 3);
    assert_eq!(isolates_per_loop_for_memory(4, Some(GIB)), 85 / 5);
    assert_eq!(isolates_per_loop_for_memory(8, Some(2 * GIB)), 170 / 9);
    assert_eq!(isolates_per_loop_for_memory(16, Some(128 * MIB)), 1);
    // Large pods (>= 12 GiB) saturate at PROCESS_ISOLATE_BUDGET and stay well inside V8's 4 GiB cage.
    assert_eq!(
        isolates_per_loop_for_memory(7, Some(26 * GIB)),
        PROCESS_ISOLATE_BUDGET / 8
    );
    assert_eq!(
        isolates_per_loop_for_memory(14, Some(52 * GIB)),
        PROCESS_ISOLATE_BUDGET / 15
    );
}

#[test]
fn isolate_cache_evicts_oldest_idle_and_respects_touch() {
    let cache = cache_with_cap(2);

    let a = MockIsolate::new(true);
    let b = MockIsolate::new(true);
    let c = MockIsolate::new(true);
    let d = MockIsolate::new(true);

    {
        let mut guard = cache.borrow_mut();
        guard.register(&a);
        guard.register(&b);
        guard.register(&c);
    }
    assert!(!evict_isolates(&cache, false));
    assert_eq!(a.evictions.get(), 1);
    assert_eq!(b.evictions.get(), 0);
    assert_eq!(c.evictions.get(), 0);
    assert_eq!(cache.borrow().lru.len(), 2);

    // Touch `b` so `c` becomes the oldest; registering `d` should evict `c`, not `b`.
    {
        let mut guard = cache.borrow_mut();
        guard.touch(Rc::as_ptr(&b));
        guard.register(&d);
    }
    assert!(!evict_isolates(&cache, false));
    assert_eq!(b.evictions.get(), 0);
    assert_eq!(c.evictions.get(), 1);
    assert_eq!(d.evictions.get(), 0);
    assert_eq!(cache.borrow().lru.len(), 2);
}

#[test]
fn isolate_cache_skips_busy_and_signals_over_cap_until_idle() {
    let cache = cache_with_cap(2);

    let a = MockIsolate::new(false);
    let b = MockIsolate::new(true);
    let c = MockIsolate::new(false);
    let d = MockIsolate::new(false);

    {
        let mut guard = cache.borrow_mut();
        guard.register(&a);
        guard.register(&b);
        guard.register(&c);
    }
    // `a` is busy so `b` (idle) is evicted instead, bringing live count back to cap.
    assert!(!evict_isolates(&cache, false));
    assert_eq!(a.evictions.get(), 0);
    assert_eq!(b.evictions.get(), 1);
    assert_eq!(c.evictions.get(), 0);
    assert_eq!(cache.borrow().lru.len(), 2);

    // Registering a third busy isolate leaves the loop over cap (deferred sweep needed).
    cache.borrow_mut().register(&d);
    assert!(evict_isolates(&cache, false));
    assert_eq!(cache.borrow().lru.len(), 3);

    // Only one sweep guard can be active while over cap; dropping it allows a later claim.
    let sweep = try_begin_sweep(&cache).expect("over-cap cache should allow starting a sweep");
    assert!(try_begin_sweep(&cache).is_none());
    drop(sweep);

    // Once `a` becomes idle, the next sweep reclaims it (oldest first) and drops back to cap.
    a.idle.set(true);
    assert!(!evict_isolates(&cache, false));
    assert_eq!(a.evictions.get(), 1);
    assert_eq!(c.evictions.get(), 0);
    assert_eq!(d.evictions.get(), 0);
    assert_eq!(cache.borrow().lru.len(), 2);
    assert!(try_begin_sweep(&cache).is_none());
}

#[test]
fn isolate_cache_pre_compile_eviction_accounts_for_in_flight_compiles() {
    let cache = cache_with_cap(3);

    let a = MockIsolate::new(true);
    let b = MockIsolate::new(true);
    let c = MockIsolate::new(true);
    {
        let mut guard = cache.borrow_mut();
        guard.register(&a);
        guard.register(&b);
        guard.register(&c);
    }
    let (g1, over_cap) = begin_compile(&cache);
    assert!(!over_cap);
    assert_eq!(a.evictions.get(), 1);
    assert_eq!(cache.borrow().lru.len(), 2);
    assert_eq!(cache.borrow().in_flight_compiles, 1);

    // Second concurrent compile evicts `b` to keep live + in_flight <= cap.
    let (g2, over_cap) = begin_compile(&cache);
    assert!(!over_cap);
    assert_eq!(b.evictions.get(), 1);
    assert_eq!(cache.borrow().lru.len(), 1);
    assert_eq!(cache.borrow().in_flight_compiles, 2);

    // Burst exceeding cap saturates target to 0 without underflow and evicts remaining idle.
    let (g3, _) = begin_compile(&cache);
    let (g4, _) = begin_compile(&cache);
    let (g5, over_cap) = begin_compile(&cache);
    assert!(!over_cap);
    assert_eq!(c.evictions.get(), 1);
    assert_eq!(cache.borrow().lru.len(), 0);
    assert_eq!(cache.borrow().in_flight_compiles, 5);

    drop((g1, g2, g3, g4, g5));
    assert_eq!(cache.borrow().in_flight_compiles, 0);
}

#[test]
fn isolate_cache_uncapped_prunes_dead_and_allows_reentrant_access() {
    // Uncapped mode (single-threaded default) ignores registrations and never evicts.
    let uncapped = RefCell::new(IsolateCache::<MockIsolate>::default());
    let a = MockIsolate::new(true);
    uncapped.borrow_mut().register(&a);
    assert_eq!(uncapped.borrow().lru.len(), 0);
    assert!(!evict_isolates(&uncapped, false));
    assert_eq!(a.evictions.get(), 0);

    // Dead Weak entries are pruned before evicting live isolates, and `try_evict_idle()` runs
    // without holding a borrow on `cache`.
    let cache = cache_with_cap(1);
    let ephemeral = MockIsolate::new(true);
    let live = MockIsolate::new(true);
    {
        let mut guard = cache.borrow_mut();
        guard.register(&ephemeral);
        guard.register(&live);
    }
    drop(ephemeral);
    assert!(!evict_isolates(&cache, false));
    assert_eq!(live.evictions.get(), 0);
    assert_eq!(cache.borrow().lru.len(), 1);

    // Registering a second live isolate evicts `live`; verify `cache` is not borrowed during
    // `try_evict_idle()` by mutably borrowing it inside the eviction callback.
    let cache_for_cb = Rc::clone(&cache);
    let live_ptr = Rc::as_ptr(&live);
    *live.on_evict.borrow_mut() = Some(Box::new(move || {
        cache_for_cb.borrow_mut().remove(live_ptr);
    }));
    let newer = MockIsolate::new(true);
    cache.borrow_mut().register(&newer);
    assert!(!evict_isolates(&cache, false));
    assert_eq!(live.evictions.get(), 1);
    assert_eq!(newer.evictions.get(), 0);
    assert_eq!(cache.borrow().lru.len(), 1);
}
