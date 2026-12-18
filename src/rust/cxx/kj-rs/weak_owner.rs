//! [`WeakOwner`] and [`WeakRef`], an owner and weak handles of a value that belongs to a KJ event
//! loop, as C++ `workerd::WeakOwner<T>` and its `addWeak()` handles are.

#![allow(
    unsafe_code,
    reason = "wraps the Rc and Weak in LoopChecked, whose contract the types keep"
)]

use std::cell::Cell;
use std::rc::Rc;
use std::rc::Weak;

use cxx::KjException;

use crate::LoopChecked;

/// Owns a value of a KJ event loop and hands out [`WeakRef`]s to it.
///
/// It is the counterpart of C++ `workerd::WeakOwner<T>` (`workerd/util/weak-refs.h`) and its
/// `addWeak()`. Use it where the waiting side of an operation owns something that a continuation
/// reaches only weakly, so that the continuation sees it gone once the waiting side is: for
/// example, a call's result target, owned by the call's future and reached by the continuation
/// of a JavaScript promise that runs whether or not the call was canceled.
///
/// The guarantee is C++'s: every handle expires as the owner is dropped, before the value's
/// destructor runs, so a [`WeakRef::try_get()`] made during that destructor, or after it, returns
/// `None`. That holds even while a `try_get()` that started earlier keeps the value alive.
///
/// Both types are `Send`, so a `Send` future or the data of a promise reaction can hold them,
/// and neither is `Sync`. As for a [`LoopChecked`], every use checks that the value's event loop
/// is current, and dropping either off the loop aborts the process. The value is shared through an
/// `Rc` whose every clone, strong or weak, lives in a `LoopChecked` of these types, which is what
/// makes them sound to send: the `Rc` is never exposed.
pub struct WeakOwner<T> {
    // The only strong reference, apart from the temporary one `WeakRef::try_get()` holds while
    // its closure runs.
    value: LoopChecked<Rc<Shared<T>>>,
}

/// A weak handle to the value of a [`WeakOwner`], from [`WeakOwner::add_weak()`].
pub struct WeakRef<T> {
    value: LoopChecked<Weak<Shared<T>>>,
}

/// The value, and whether its owner still exists. A `try_get()` in progress keeps the value
/// alive after the owner is dropped, so the `Rc` alone can't tell later handles that it is gone,
/// as C++ `~WeakOwner()` tells them with `invalidateWeak()`.
struct Shared<T> {
    owned: Cell<bool>,
    value: T,
}

impl<T: Send> WeakOwner<T> {
    /// Owns `value`, on the current thread's event loop.
    ///
    /// `value` is `Send`, so it has no affinity to the OS thread. A C++ object that belongs to the
    /// loop, such as a `KjRc`, goes in a [`LoopChecked`] inside it.
    ///
    /// # Panics
    ///
    /// Panics if the thread has no event loop, dropping `value`.
    pub fn new(value: T) -> Self {
        let value = Rc::new(Shared {
            owned: Cell::new(true),
            value,
        });
        // SAFETY: `T` is `Send`, so it is sound to use and drop on whichever OS thread runs the
        // loop. The state the `Rc` shares, its refcounts and the `owned` flag, is touched only
        // through clones that these types keep in a `LoopChecked` of this loop, and through the
        // temporary clone that `WeakRef::try_get()` makes and drops while that loop is current.
        let value = unsafe { LoopChecked::new(value) };
        Self { value }
    }
}

impl<T> WeakOwner<T> {
    /// Calls `f` with the value.
    ///
    /// # Errors
    ///
    /// Fails off the value's event loop, without calling `f`.
    pub fn get<R>(&self, f: impl FnOnce(&T) -> R) -> Result<R, KjException> {
        self.value.with(|shared| f(&shared.value))
    }

    /// Returns a new weak handle to the value.
    ///
    /// # Errors
    ///
    /// Fails off the value's event loop.
    pub fn add_weak(&self) -> Result<WeakRef<T>, KjException> {
        let weak = self.value.with(Rc::downgrade)?;
        // SAFETY: as for `new()`. The loop is current: `with()` just checked it.
        let value = unsafe { LoopChecked::new(weak) };
        Ok(WeakRef { value })
    }
}

impl<T> Drop for WeakOwner<T> {
    fn drop(&mut self) {
        // Off the loop, this fails without touching the value, and the `LoopChecked` aborts as it
        // drops.
        let _ = self.value.with(|shared| shared.owned.set(false));
    }
}

impl<T> WeakRef<T> {
    /// Calls `f` with the value, or returns `None` if its [`WeakOwner`] has been dropped, or is
    /// being dropped. The value stays alive until `f` returns, even if `f` drops the owner.
    ///
    /// # Errors
    ///
    /// Fails off the value's event loop, without calling `f`.
    pub fn try_get<R>(&self, f: impl FnOnce(&T) -> R) -> Result<Option<R>, KjException> {
        self.value.with(|weak| {
            let shared = weak.upgrade().filter(|shared| shared.owned.get())?;
            Some(f(&shared.value))
        })
    }
}

#[cfg(test)]
#[path = "weak_owner-test.rs"]
mod tests;
