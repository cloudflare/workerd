// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

//! Per-loop LRU cache for lazily compiled Worker isolates.
//!
//! Each event loop tracks its live lazy-eligible config Worker isolates in an [`IsolateCache`]
//! bounded by [`IsolateLimits`]. The cap is soft: busy isolates are never force-evicted, so a
//! concurrent burst can temporarily exceed the cap until a subsequent compile or the deferred
//! sweep reclaims idle isolates.

use std::cell::RefCell;
use std::rc::Rc;
use std::rc::Weak;
use std::time::Duration;

use hashlink::LinkedHashMap;

use crate::worker::WorkerService;

/// Target soft budget of lazy-compiled Worker isolates across all event loops in a process
/// (the worker threads plus the coordinator loop in `--multithreaded` mode, or the single loop on
/// a 1-loop fallback), keeping typical usage well below V8's 4 GiB shared pointer-compression cage
/// (~2,000 isolates) and physical RSS / `vm.max_map_count` limits. The cap is soft: busy isolates
/// are never force-evicted, so concurrent bursts can temporarily exceed this budget. When a finite
/// Linux cgroup memory limit is present, the budget scales down proportionally so small
/// multi-worker containers evict idle isolates instead of OOM-killing.
pub(crate) const PROCESS_ISOLATE_BUDGET: usize = 1024;
/// Minimum per-loop isolate cap when no finite cgroup memory limit is configured, so
/// high-core-count machines still retain a small working set.
pub(crate) const MIN_ISOLATES_PER_LOOP: usize = 8;
/// Estimated RSS cost per cached Worker isolate when scaling the isolate budget to a finite cgroup
/// memory limit (using half the cgroup limit for cached isolates, reserving the rest for runtime
/// state, active request heaps, and Durable Objects).
pub(crate) const ISOLATE_MEMORY_ESTIMATE_BYTES: u64 = 6 * 1024 * 1024;
/// Default interval between deferred sweeps when all tracked isolates were busy at eviction time.
pub(crate) const DEFAULT_SWEEP_INTERVAL: Duration = Duration::from_secs(5);

#[must_use]
pub(crate) fn process_isolate_budget(memory_limit_bytes: Option<u64>) -> usize {
    let Some(bytes) = memory_limit_bytes else {
        return PROCESS_ISOLATE_BUDGET;
    };
    let from_memory = usize::try_from((bytes / 2) / ISOLATE_MEMORY_ESTIMATE_BYTES)
        .unwrap_or(PROCESS_ISOLATE_BUDGET);
    from_memory.clamp(1, PROCESS_ISOLATE_BUDGET)
}

#[must_use]
pub(crate) fn isolates_per_loop_for_memory(
    worker_count: usize,
    memory_limit_bytes: Option<u64>,
) -> usize {
    let workers = worker_count.max(1);
    if memory_limit_bytes.is_some() {
        // When multithreaded (`workers >= 2`), the coordinator loop also compiles lazy isolates on
        // its own cache alongside the worker loops, so divide the process budget across all
        // `workers + 1` loops.
        let total_loops = if workers > 1 {
            workers.saturating_add(1)
        } else {
            1
        };
        (process_isolate_budget(memory_limit_bytes) / total_loops).max(1)
    } else {
        (PROCESS_ISOLATE_BUDGET / workers).max(MIN_ISOLATES_PER_LOOP)
    }
}

/// Per-loop isolate eviction limits.
///
/// `max_isolates = None` disables eviction (single-threaded default). When `Some(cap)`, idle
/// lazy-compiled isolates are evicted in LRU order to stay within `cap`, with a deferred sweep
/// every `sweep_interval` when busy isolates temporarily push the loop over cap.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct IsolateLimits {
    pub max_isolates: Option<usize>,
    pub sweep_interval: Duration,
}

impl Default for IsolateLimits {
    fn default() -> Self {
        Self {
            max_isolates: None,
            sweep_interval: DEFAULT_SWEEP_INTERVAL,
        }
    }
}

impl IsolateLimits {
    /// Default limits for a `--multithreaded` loop in a pool of `worker_count` threads, scaled to
    /// any finite Linux cgroup memory limit.
    #[must_use]
    pub fn for_multithread(worker_count: usize) -> Self {
        Self {
            max_isolates: Some(isolates_per_loop_for_memory(
                worker_count,
                crate::cgroup_memory_limit_bytes(),
            )),
            sweep_interval: DEFAULT_SWEEP_INTERVAL,
        }
    }

    /// Limits for single-threaded lazy eviction when `--multithreaded` automatically resolves to
    /// one loop on a small container.
    #[must_use]
    pub fn for_single_thread() -> Self {
        Self {
            max_isolates: Some(isolates_per_loop_for_memory(
                1,
                crate::cgroup_memory_limit_bytes(),
            )),
            sweep_interval: DEFAULT_SWEEP_INTERVAL,
        }
    }
}

/// An isolate entry managed by [`IsolateCache`].
pub(crate) trait EvictableIsolate {
    /// Evicts this worker's compiled isolate if it is currently idle.
    /// Returns `true` when the isolate was evicted and is no longer live.
    fn try_evict_idle(&self) -> bool;
}

/// Per-loop LRU tracker for lazy-compiled Worker isolates.
///
/// Oldest (least recently used) entries sit at the front of `lru`; most recently used sit at the
/// back. The cap is soft: busy isolates are never force-evicted, so live count may temporarily
/// exceed `cap` until a subsequent compile or the deferred sweep reclaims idle isolates.
pub(crate) struct IsolateCache<T = WorkerService> {
    limits: IsolateLimits,
    lru: LinkedHashMap<*const T, Weak<T>>,
    in_flight_compiles: usize,
    sweep_running: bool,
}

impl<T> Default for IsolateCache<T> {
    fn default() -> Self {
        Self {
            limits: IsolateLimits::default(),
            lru: LinkedHashMap::new(),
            in_flight_compiles: 0,
            sweep_running: false,
        }
    }
}

impl<T> IsolateCache<T> {
    pub(crate) const fn set_limits(&mut self, limits: IsolateLimits) {
        self.limits = limits;
    }

    pub(crate) const fn sweep_interval(&self) -> Duration {
        self.limits.sweep_interval
    }

    const fn is_capped(&self) -> bool {
        self.limits.max_isolates.is_some()
    }

    pub(crate) fn is_over_cap(&self) -> bool {
        self.limits
            .max_isolates
            .is_some_and(|cap| self.lru.len() > cap)
    }

    const fn target_live(&self, include_in_flight: bool) -> Option<usize> {
        let Some(cap) = self.limits.max_isolates else {
            return None;
        };
        if include_in_flight {
            Some(cap.saturating_sub(self.in_flight_compiles))
        } else {
            Some(cap)
        }
    }

    pub(crate) fn register(&mut self, service: &Rc<T>) {
        if self.limits.max_isolates.is_none() {
            return;
        }
        self.lru.insert(Rc::as_ptr(service), Rc::downgrade(service));
    }

    pub(crate) fn touch(&mut self, ptr: *const T) {
        if self.limits.max_isolates.is_none() {
            return;
        }
        let _ = self.lru.to_back(&ptr);
    }

    pub(crate) fn remove(&mut self, ptr: *const T) {
        let _ = self.lru.remove(&ptr);
    }

    /// Prunes dead `Weak` entries and returns live candidates in LRU order (oldest first) when the
    /// cache currently exceeds `target_live`. Never drops an `Rc<T>` while `self` is borrowed.
    fn eviction_candidates(&mut self, include_in_flight: bool) -> Vec<(*const T, Rc<T>)> {
        let Some(target) = self.target_live(include_in_flight) else {
            return Vec::new();
        };
        if self.lru.len() <= target {
            return Vec::new();
        }
        self.lru.retain(|_, weak| weak.strong_count() > 0);
        if self.lru.len() <= target {
            return Vec::new();
        }
        self.lru
            .iter()
            .filter_map(|(&ptr, weak)| weak.upgrade().map(|service| (ptr, service)))
            .collect()
    }
}

/// Evicts idle isolates from `cache` in LRU order until `lru.len() <= target_live` (or no
/// remaining entries are idle). Never holds `cache.borrow_mut()` across `try_evict_idle()`.
/// Returns `true` if `lru.len() > cap` after the pass (caller should ensure the deferred sweep
/// timer is running).
pub(crate) fn evict_isolates<T: EvictableIsolate>(
    cache: &RefCell<IsolateCache<T>>,
    include_in_flight: bool,
) -> bool {
    let candidates = cache.borrow_mut().eviction_candidates(include_in_flight);
    for (ptr, service) in candidates {
        let should_try = {
            let state = cache.borrow();
            let Some(target) = state.target_live(include_in_flight) else {
                return false;
            };
            if state.lru.len() <= target {
                break;
            }
            state.lru.contains_key(&ptr)
        };
        if !should_try {
            continue;
        }
        if service.try_evict_idle() {
            cache.borrow_mut().remove(ptr);
        }
    }
    cache.borrow().is_over_cap()
}

/// RAII counter for a lazy-eligible compilation in flight on this loop.
pub(crate) struct InFlightCompileGuard<T = WorkerService>(Weak<RefCell<IsolateCache<T>>>);

impl<T> Drop for InFlightCompileGuard<T> {
    fn drop(&mut self) {
        if let Some(cache) = self.0.upgrade() {
            let mut state = cache.borrow_mut();
            state.in_flight_compiles = state.in_flight_compiles.saturating_sub(1);
        }
    }
}

/// RAII guard for the single deferred sweep task on a loop.
pub(crate) struct SweepGuard<T = WorkerService>(Weak<RefCell<IsolateCache<T>>>);

impl<T> Drop for SweepGuard<T> {
    fn drop(&mut self) {
        if let Some(cache) = self.0.upgrade() {
            cache.borrow_mut().sweep_running = false;
        }
    }
}

/// Records a lazy-eligible compilation starting on `cache` and evicts idle isolates so
/// `live + in_flight <= cap` when possible. Returns the RAII guard (whose drop decrements
/// `in_flight_compiles`) and whether `cache` remains over cap after eviction.
pub(crate) fn begin_compile<T: EvictableIsolate>(
    cache: &Rc<RefCell<IsolateCache<T>>>,
) -> (InFlightCompileGuard<T>, bool) {
    let should_evict = {
        let mut state = cache.borrow_mut();
        state.in_flight_compiles += 1;
        state.is_capped()
    };
    let guard = InFlightCompileGuard(Rc::downgrade(cache));
    let over_cap = should_evict && evict_isolates(cache, true);
    (guard, over_cap)
}

/// Claims the single deferred sweep slot if `cache` is over cap and no sweep is running.
/// Dropping the returned guard releases the slot.
pub(crate) fn try_begin_sweep<T>(cache: &Rc<RefCell<IsolateCache<T>>>) -> Option<SweepGuard<T>> {
    let mut state = cache.borrow_mut();
    if state.is_over_cap() && !state.sweep_running {
        state.sweep_running = true;
        Some(SweepGuard(Rc::downgrade(cache)))
    } else {
        None
    }
}

#[cfg(test)]
#[path = "isolate_cache-test.rs"]
mod tests;
