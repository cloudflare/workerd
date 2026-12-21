// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

//! Under `workerd serve --multithreaded`, how much each loop serves of what the acceptor hands out
//! to the loops.
//!
//! That is the connections of a stream socket (`listen::stream`). The acceptor hands the next one
//! to the eligible loop with the fewest, and the count goes down once that one ends ([`Slot`]).
//!
//! The counts steer the placement only: nothing else is published through them, so every access
//! is relaxed. A count read on the acceptor thread may lag one that a loop on another thread just
//! dropped, which places one connection as if it had not ended yet.

use std::sync::Arc;
use std::sync::atomic::AtomicUsize;
use std::sync::atomic::Ordering;

/// How many connections each loop serves, for the acceptor that hands out the next one to pick the
/// eligible loop with the fewest.
pub struct Spread {
    active: Vec<AtomicUsize>,
    /// Where the next search starts: ties go to the loops in turn.
    next: AtomicUsize,
}

impl Spread {
    /// The counts of `loops` loops, all 0.
    #[must_use]
    pub fn new(loops: usize) -> Arc<Self> {
        Arc::new(Self {
            active: (0..loops).map(|_| AtomicUsize::new(0)).collect(),
            next: AtomicUsize::new(0),
        })
    }

    /// Number of loops tracked by this [`Spread`].
    pub(super) fn len(&self) -> usize {
        self.active.len()
    }

    /// The loop with the fewest of those that `eligible` accepts, the first from the one after
    /// the last pick on a tie, counted against from now on; none if it accepts no loop.
    pub fn pick(self: &Arc<Self>, mut eligible: impl FnMut(usize) -> bool) -> Option<Slot> {
        let loops = self.active.len();
        let start = self.next.load(Ordering::Relaxed);
        let mut fewest: Option<(usize, usize)> = None;
        for index in (0..loops).map(|offset| (start + offset) % loops) {
            let active = self.active[index].load(Ordering::Relaxed);
            if fewest.is_none_or(|(_, least)| active < least) && eligible(index) {
                fewest = Some((index, active));
            }
        }
        let (index, _) = fewest?;
        self.next.store((index + 1) % loops, Ordering::Relaxed);
        self.active[index].fetch_add(1, Ordering::Relaxed);
        Some(Slot {
            spread: Arc::clone(self),
            index,
        })
    }

    /// What loop `index` serves now.
    #[cfg(test)]
    #[must_use]
    pub fn active(&self, index: usize) -> usize {
        self.active[index].load(Ordering::Relaxed)
    }
}

/// One connection's count against loop [`Slot::index`], until dropped.
pub struct Slot {
    spread: Arc<Spread>,
    index: usize,
}

impl Slot {
    /// The loop it counts against.
    #[must_use]
    pub fn index(&self) -> usize {
        self.index
    }
}

impl Drop for Slot {
    fn drop(&mut self) {
        self.spread.active[self.index].fetch_sub(1, Ordering::Relaxed);
    }
}

// The slots of a stream socket's connections go to the loops' threads, and live in transports
// that hyper needs `Send`.
const _: () = {
    const fn send_sync<T: Send + Sync>() {}
    send_sync::<Spread>();
    send_sync::<Slot>();
};

#[cfg(test)]
#[path = "spread-test.rs"]
mod tests;
