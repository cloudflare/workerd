//! [`LoopChecked`], a `Send` wrapper for a value that belongs to a KJ event loop.

#![allow(unsafe_code, reason = "makes a loop's values `Send`")]

use std::cell::Cell;
use std::future::Future;
use std::marker::PhantomData;
use std::mem::ManuallyDrop;
use std::pin::Pin;
use std::task::Context;
use std::task::Poll;

use cxx::ExternType;
use cxx::KjException;

use crate::promise::SendKjFuture;

/// A `kj::EventLoop::Id`: the id of a KJ event loop, unique for the life of the process.
#[derive(Copy, Clone, PartialEq, Eq)]
#[repr(transparent)]
pub struct EventLoopId(usize);

impl EventLoopId {
    /// The id of the current thread's event loop.
    ///
    /// # Panics
    ///
    /// Panics if the thread has no event loop.
    fn current() -> Self {
        crate::ffi::event_loop_id_current()
    }

    /// Whether the event loop is the current thread's.
    pub(crate) fn is_current(self) -> bool {
        crate::ffi::event_loop_id_is_current(self)
    }

    /// Fails unless the event loop is the current thread's.
    pub(crate) fn require_current(self) -> Result<(), KjException> {
        if self.is_current() {
            Ok(())
        } else {
            crate::ffi::event_loop_id_wrong_loop()
        }
    }

    /// Aborts the process unless the event loop is the current thread's, before a value that
    /// belongs to the loop is dropped or polled.
    ///
    /// Off its loop, neither destroying the value nor leaking it is sound in general. A leaked
    /// promise, or future of one, would go on running on its loop, using what its C++ function
    /// borrowed and waking its waker after both are gone. A poll off the loop aborts too, rather
    /// than return an error, since an `.await` that got one would drop the future there.
    pub(crate) fn abort_unless_current(self, off_loop: OffLoop) {
        if !self.is_current() {
            match off_loop {
                OffLoop::Drop => crate::ffi::loop_checked_dropped_off_loop(),
                OffLoop::Poll => crate::ffi::loop_checked_polled_off_loop(),
            }
            std::process::abort();
        }
    }
}

/// What [`EventLoopId::abort_unless_current()`] is checking for.
#[derive(Copy, Clone)]
pub(crate) enum OffLoop {
    Drop,
    Poll,
}

// SAFETY: `loop-checked.c++` asserts that `kj_rs::EventLoopId` has this type's size and
// alignment, and is trivially copyable.
unsafe impl ExternType for EventLoopId {
    type Id = cxx::type_id!("::kj_rs::EventLoopId");
    type Kind = cxx::kind::Trivial;
}

/// A value that belongs to a KJ event loop, and may move between OS threads with that loop.
///
/// It is `Send`, so a `Send` future can hold it, even across an `.await`. Every use of the value
/// checks that its event loop is current: the value is reached only inside a closure, so no borrow
/// of it outlives the check, as one held across an `.await` would. A C++ `async` function can still
/// borrow the value until its promise settles: [`lend()`](Self::lend) passes the closure's
/// [`SendKjFuture`] on, and that future checks the loop itself. Dropping the value off its loop
/// aborts the process, as destroying a KJ object there would be unsound. It is not `Sync`. Like a
/// KJ async object, it also aborts the process if dropped in a `kj::DisallowAsyncDestructorsScope`,
/// as C++ JSG uses to catch a JavaScript object that holds a KJ I/O object other than through an
/// `IoOwn`.
///
/// It wraps a future too: polling it polls the future, and aborts the process off the loop, as
/// dropping it does, since an `.await` that got an error back would drop it there. The future may
/// borrow from its caller, as one that a C++ `async` function returns does, since it is always
/// dropped at once rather than on a later turn of the loop.
pub struct LoopChecked<T> {
    value: ManuallyDrop<T>,
    loop_id: EventLoopId,
    _not_sync: PhantomData<Cell<()>>,
}

// SAFETY: `value` is used and dropped only while the event loop of `loop_id` is current, and
// `new()`'s contract makes it sound to move between OS threads with that loop, whatever value it
// holds by then. Not being `Sync` keeps a `&T` from reaching another thread.
unsafe impl<T> Send for LoopChecked<T> {}

impl<T> LoopChecked<T> {
    /// Wraps `value`, which belongs to the current thread's event loop.
    ///
    /// # Safety
    ///
    /// `value` must belong to the current event loop: state it shares that is not thread-safe,
    /// such as a non-atomic refcount, it must share only with values that are used and dropped only
    /// while this event loop is current. A `kj::Refcounted` object whose other references belong
    /// to the loop meets this, and so does a `std::rc::Rc` whose every clone is held by such
    /// values.
    ///
    /// `value` must have no affinity to the OS thread: it must be sound to use and drop on
    /// whichever OS thread runs the current event loop, since an embedder may run an event loop on
    /// different OS threads between turns. So it must keep no thread-local state across a return
    /// to the event loop. A thread-local set and cleared within a turn, as for a
    /// `kj::DisallowAsyncDestructorsScope`, is fine, so KJ objects meet this as long as they keep
    /// no other. Values tied to their OS thread do not: a `std::sync::MutexGuard`, which must be
    /// unlocked on the thread that locked it, or a value with state that a `thread_local!` keeps
    /// between turns, such as an `Rc` with a clone in one.
    ///
    /// Both must hold for every value the `LoopChecked` holds, not only `value`: safe code can
    /// replace it through `with_mut()`, or change it through interior mutability from `with()`. So
    /// unless every value of `T` meets them, keep the `LoopChecked` where only code that keeps
    /// them can reach it, such as a private field of the type that wraps the value.
    ///
    /// # Panics
    ///
    /// Panics if the thread has no event loop, dropping `value`.
    pub unsafe fn new(value: T) -> Self {
        let loop_id = EventLoopId::current();
        Self {
            value: ManuallyDrop::new(value),
            loop_id,
            _not_sync: PhantomData,
        }
    }

    /// Whether the value's event loop is the current thread's.
    #[must_use]
    pub fn is_current(&self) -> bool {
        self.loop_id.is_current()
    }

    /// Calls `f` with the value.
    ///
    /// # Errors
    ///
    /// Fails off the value's event loop, without calling `f`.
    pub fn with<R>(&self, f: impl FnOnce(&T) -> R) -> Result<R, KjException> {
        self.loop_id.require_current()?;
        Ok(f(&self.value))
    }

    /// Calls `f` with the value.
    ///
    /// # Errors
    ///
    /// Fails off the value's event loop, without calling `f`.
    pub fn with_mut<R>(&mut self, f: impl FnOnce(&mut T) -> R) -> Result<R, KjException> {
        self.loop_id.require_current()?;
        Ok(f(&mut self.value))
    }

    /// Calls `f` with the pinned value.
    ///
    /// # Errors
    ///
    /// Fails off the value's event loop, without calling `f`.
    pub fn with_pin_mut<R>(
        self: Pin<&mut Self>,
        f: impl FnOnce(Pin<&mut T>) -> R,
    ) -> Result<R, KjException> {
        self.loop_id.require_current()?;
        // SAFETY: `value` is structurally pinned: nothing moves it out of a pinned `Self`, since
        // `into_inner()` takes `Self` by value, and `drop()` drops it in place.
        let value = unsafe { self.map_unchecked_mut(|this| &mut *this.value) };
        Ok(f(value))
    }

    /// Lends the value to the C++ `async` function that `f` calls, until the returned future is
    /// dropped. `f` may also lend what it captures, such as a buffer:
    ///
    /// ```ignore
    /// self.stream.lend(|stream| ffi::write(stream.get(), buffer).into_send())?.await
    /// ```
    ///
    /// # Errors
    ///
    /// Fails off the value's event loop, without calling `f`.
    pub fn lend<'a, 'env: 'a, R>(
        &'a self,
        f: impl for<'b> FnOnce(Lent<'b, 'env, &'b T>) -> SendKjFuture<'b, R>,
    ) -> Result<SendKjFuture<'a, R>, KjException> {
        self.loop_id.require_current()?;
        Ok(f(Lent::new(&self.value)))
    }

    /// Lends the value, as [`lend()`](Self::lend) does, for the C++ function to change.
    ///
    /// # Errors
    ///
    /// Fails off the value's event loop, without calling `f`.
    pub fn lend_mut<'a, 'env: 'a, R>(
        &'a mut self,
        f: impl for<'b> FnOnce(Lent<'b, 'env, &'b mut T>) -> SendKjFuture<'b, R>,
    ) -> Result<SendKjFuture<'a, R>, KjException> {
        self.loop_id.require_current()?;
        Ok(f(Lent::new(&mut self.value)))
    }

    /// Unwraps the value, or returns `self` off the value's event loop.
    ///
    /// # Errors
    ///
    /// Returns `self` off the value's event loop.
    pub fn into_inner(self) -> Result<T, Self> {
        if !self.is_current() {
            return Err(self);
        }
        let mut this = ManuallyDrop::new(self);
        // SAFETY: `this` is never used again, nor dropped, so `value` is taken once.
        Ok(unsafe { ManuallyDrop::take(&mut this.value) })
    }
}

/// A borrow `P` of a [`LoopChecked`]'s value, lent for `'b` to the closure of
/// [`lend()`](LoopChecked::lend).
///
/// `'b` is any lifetime, as far as the closure knows, so the borrow can leave the closure only in
/// the [`SendKjFuture`] it returns. `'env` outlives `'b`, and is what lets that future also borrow
/// what the closure captured.
pub struct Lent<'b, 'env, P> {
    borrow: P,
    _env: PhantomData<&'b &'env ()>,
}

impl<P> Lent<'_, '_, P> {
    fn new(borrow: P) -> Self {
        Self {
            borrow,
            _env: PhantomData,
        }
    }

    /// The borrow, to pass to the C++ function.
    #[must_use]
    pub fn get(self) -> P {
        self.borrow
    }
}

impl<T> Drop for LoopChecked<T> {
    fn drop(&mut self) {
        self.loop_id.abort_unless_current(OffLoop::Drop);
        crate::ffi::require_async_destructors_allowed();
        // SAFETY: `value` is not used again.
        unsafe { ManuallyDrop::drop(&mut self.value) }
    }
}

impl<F: Future> Future for LoopChecked<F> {
    type Output = F::Output;

    /// Aborts the process off the future's event loop.
    fn poll(self: Pin<&mut Self>, cx: &mut Context<'_>) -> Poll<F::Output> {
        self.loop_id.abort_unless_current(OffLoop::Poll);
        // SAFETY: `value` is structurally pinned, as for `with_pin_mut()`.
        unsafe { self.map_unchecked_mut(|this| &mut *this.value) }.poll(cx)
    }
}

#[cfg(test)]
#[path = "loop_checked-test.rs"]
mod tests;
