#![allow(
    unsafe_code,
    reason = "owns C++ promise nodes and pin-projects the awaiter that drives them"
)]

use std::cell::Cell;
use std::ffi::c_void;
use std::future::Future;
use std::marker::PhantomData;
use std::mem::ManuallyDrop;
use std::pin::Pin;
use std::task::Context;
use std::task::Poll;

use cxx::ExternType;
use cxx::core::mem::MaybeUninit;

use crate::PromiseAwaiter;
use crate::loop_checked::EventLoopId;
use crate::loop_checked::OffLoop;

type CxxResult<T> = std::result::Result<T, cxx::KjException>;

#[repr(transparent)]
pub struct OwnPromiseNode(*mut c_void /* kj::_::PromiseNode* */);

// Note: drop is not the only way for OwnPromiseNode to be destroyed.
// It is forgotten using `MaybeUninit` and its ownership passed over to c++ in `unwrap`.
impl Drop for OwnPromiseNode {
    fn drop(&mut self) {
        // Safety:
        // 1. Pointer to self is non-null, and obviously points to valid memory.
        // 2. We do not read or write to the OwnPromiseNode's memory, so there are no atomicity nor
        //    interleaved pointer/reference access concerns.
        //
        // https://doc.rust-lang.org/std/ptr/index.html#safety
        // Safety: the KJ bridge representation and ownership invariants satisfy this operation.
        unsafe {
            crate::ffi::own_promise_node_drop_in_place(self);
        }
    }
}

// Safety: We have a static_assert in promise.c++ which breaks if you change the size or alignment
// of the C++ definition of OwnPromiseNode, with a comment directing the reader to adjust the
// OwnPromiseNode definition in this .rs file.
//
// https://docs.rs/cxx/latest/cxx/trait.ExternType.html#integrating-with-bindgen-generated-types
// Safety: the KJ bridge representation and ownership invariants satisfy this operation.
unsafe impl ExternType for OwnPromiseNode {
    type Id = cxx::type_id!("::kj_rs::OwnPromiseNode");
    type Kind = cxx::kind::Trivial;
}

pub trait KjPromise: Sized {
    type Output;
    type Data;
    fn into_own_promise_node(self) -> OwnPromiseNode;

    /// # Errors
    ///
    /// Returns an error when C++ side generated an exception.
    ///
    /// # Safety
    ///
    /// You must guarantee that `node` was previously returned from this same type's
    /// `into_own_promise_node()` implementation.
    /// node is supposed to be already resolved
    unsafe fn unwrap(node: OwnPromiseNode, data: &Self::Data) -> CxxResult<Self::Output>;
}

/// A future of a KJ promise, which belongs to the event loop that made the promise.
pub struct PromiseFuture<P: KjPromise> {
    awaiter: PromiseAwaiter<P::Data>,
    _marker: PhantomData<P>,
}

impl<P: KjPromise> PromiseFuture<P> {
    /// `loop_id` is the id of the event loop `promise` belongs to.
    pub(crate) fn new(promise: P, data: P::Data, loop_id: EventLoopId) -> Self {
        Self {
            awaiter: PromiseAwaiter::new(promise.into_own_promise_node(), data, loop_id),
            _marker: PhantomData,
        }
    }
}

impl<P: KjPromise> Future for PromiseFuture<P> {
    type Output = CxxResult<P::Output>;
    fn poll(self: Pin<&mut Self>, cx: &mut Context) -> Poll<Self::Output> {
        // Safety: `awaiter` is structurally pinned within `PromiseFuture` -- it is never moved
        // after pinning, and `PromiseFuture` has no `Drop` impl that could move it.
        // Safety: the KJ bridge representation and ownership invariants satisfy this operation.
        let mut awaiter = unsafe { self.map_unchecked_mut(|s| &mut s.awaiter) };
        if awaiter.as_mut().poll(cx) {
            let node = awaiter.as_mut().take_own_promise_node();
            // Safety: `node` was created by `P::into_own_promise_node()` in `PromiseFuture::new()`,
            // and the promise is resolved (poll returned true).
            // Safety: the KJ bridge representation and ownership invariants satisfy this operation.
            let value = unsafe { P::unwrap(node, &awaiter.data) };
            Poll::Ready(value)
        } else {
            Poll::Pending
        }
    }
}

mod sealed {
    use super::CallbacksFuture;
    use super::CxxResult;
    use super::PromiseFuture;

    /// The output of a bridged promise's future, a `CxxResult<Value>`, which names `Value` for a
    /// future whose own type is opaque.
    pub trait Output {
        type Value;
    }

    impl<T> Output for CxxResult<T> {
        type Value = T;
    }

    pub trait Sealed: Future<Output: Output> {
        /// The future, with its arguments' types dropped.
        fn into_promise_future(
            self,
        ) -> PromiseFuture<CallbacksFuture<<Self::Output as Output>::Value>>;
    }
}

/// The type of the value a [`KjFuture`] resolves to: `T` for one whose output is `Result<T, _>`.
pub type KjFutureValue<F> = <<F as Future>::Output as sealed::Output>::Value;

/// The future of the KJ promise that a C++ `async` function returns. It belongs to the event loop
/// that made the promise, so it is not `Send`; [`into_send()`](Self::into_send) makes it so.
pub trait KjFuture: Future + Sized + sealed::Sealed {
    /// The Rust types that the promise holds: of the arguments the C++ function took by value, of
    /// its result, and, as `&'static` references, of the Rust values it borrowed. C++ objects,
    /// which belong to the event loop as the promise does, are left out. The lifetimes are
    /// `'static`, which does not change whether the types are `Send`.
    type Holds;

    /// Makes the future `Send`, so that a `Send` future can hold it while its event loop drives
    /// both, as `IoContextRef::await_io` does. `'a` is how long the arguments the C++ function
    /// borrowed stay borrowed. What the promise holds moves between OS threads with it, so it must
    /// be `Send`.
    fn into_send<'a>(self) -> SendKjFuture<'a, KjFutureValue<Self>>
    where
        Self: 'a,
        Self::Holds: Send,
    {
        SendKjFuture {
            inner: ManuallyDrop::new(self.into_promise_future()),
            _borrows: PhantomData,
            _not_sync: PhantomData,
        }
    }
}

impl<T, H> sealed::Sealed for PromiseFuture<CallbacksFuture<T, H>> {
    fn into_promise_future(self) -> PromiseFuture<CallbacksFuture<T>> {
        PromiseFuture {
            awaiter: self.awaiter,
            _marker: PhantomData,
        }
    }
}

impl<T, H> KjFuture for PromiseFuture<CallbacksFuture<T, H>> {
    type Holds = H;
}

/// The future of a C++ `async` function returning `T`, made `Send` by [`KjFuture::into_send()`].
///
/// It may move between OS threads with its event loop. `'a` is the lifetime of the arguments the
/// C++ function borrowed.
///
/// Polling or dropping it off its event loop aborts the process, even once the loop is gone, as
/// destroying its promise there would be unsound, and so would leaking it. It is not `Sync`.
pub struct SendKjFuture<'a, T> {
    inner: ManuallyDrop<PromiseFuture<CallbacksFuture<T>>>,
    _borrows: PhantomData<&'a ()>,
    _not_sync: PhantomData<Cell<()>>,
}

// SAFETY: `inner` holds only its KJ promise, the id of the promise's event loop, and a waker, and
// is polled and dropped only while that event loop is current. A KJ promise depends on its event
// loop, not on the OS thread that runs it, and an embedder may run an event loop, with its
// promises, on different OS threads between turns. The rest of what the promise holds is C++
// objects, which belong to the loop too, and Rust values: the arguments the C++ function took by
// value and its result, which `into_send()` requires to be `Send`, and the ones it borrowed, whose
// borrows `into_send()` requires to be `Send`. Not being `Sync` keeps a `&SendKjFuture` from
// reaching another thread.
unsafe impl<T> Send for SendKjFuture<'_, T> {}

impl<T> Future for SendKjFuture<'_, T> {
    type Output = CxxResult<T>;

    /// Aborts the process off the future's event loop.
    fn poll(self: Pin<&mut Self>, cx: &mut Context<'_>) -> Poll<Self::Output> {
        self.inner
            .awaiter
            .loop_id()
            .abort_unless_current(OffLoop::Poll);
        // SAFETY: `inner` is structurally pinned: nothing moves it out of `self`, and `drop()`
        // drops it in place.
        let inner = unsafe { self.map_unchecked_mut(|this| &mut *this.inner) };
        inner.poll(cx)
    }
}

impl<T> Drop for SendKjFuture<'_, T> {
    fn drop(&mut self) {
        self.inner
            .awaiter
            .loop_id()
            .abort_unless_current(OffLoop::Drop);
        // SAFETY: `inner` is not used again, and is dropped in place, on its event loop.
        unsafe { ManuallyDrop::drop(&mut self.inner) }
    }
}

type UnwrapCallback =
    unsafe extern "C" fn(node: *mut c_void, ret: *mut c_void) -> cxx::private::Result;

#[derive(Copy, Clone)]
#[repr(C)]
pub struct KjPromiseNodeImpl {
    pub node: *mut c_void,
    pub unwrap: UnwrapCallback,
    /// The id of the event loop `node` belongs to.
    pub loop_id: EventLoopId,
}

/// Makes a future of the `kj::Promise<T>` that `impl` describes. Generated bridge code calls this
/// with the value an `async` C++ function returned.
///
/// # Safety
///
/// `impl.node` must point to a `kj::_::PromiseNode` that nothing else owns, since the future takes
/// ownership of it, and `impl.loop_id` must be the id of the event loop that node belongs to.
/// `impl.unwrap` must be the callback C++ made for that node, whose result is a `T`. `H` must
/// be [`KjFuture::Holds`] for the C++ function that returned it.
pub unsafe fn new_callbacks_promise_future<T, H>(
    r#impl: &KjPromiseNodeImpl,
) -> impl KjFuture<Output = CxxResult<T>, Holds = H> + use<T, H> {
    PromiseFuture::new(
        CallbacksFuture {
            node: r#impl.node,
            _phantom: PhantomData,
            _holds: PhantomData,
        },
        FutureCallbacks {
            unwrap: r#impl.unwrap,
        },
        r#impl.loop_id,
    )
}

pub struct FutureCallbacks {
    pub unwrap: UnwrapCallback,
}

/// The promise of a C++ `async` function returning `T` that holds Rust values of types `H`, as for
/// [`KjFuture::Holds`].
pub struct CallbacksFuture<T, H = ()> {
    pub node: *mut c_void,
    _phantom: PhantomData<T>,
    _holds: PhantomData<fn() -> H>,
}

impl<T, H> KjPromise for CallbacksFuture<T, H> {
    type Output = T;
    type Data = FutureCallbacks;

    fn into_own_promise_node(self) -> OwnPromiseNode {
        OwnPromiseNode(self.node)
    }

    unsafe fn unwrap(node: OwnPromiseNode, callbacks: &FutureCallbacks) -> CxxResult<Self::Output> {
        let mut ret = MaybeUninit::<Self::Output>::uninit();
        // unwrap will take over node ownership
        let node = ManuallyDrop::new(node);

        // Safety: the KJ bridge representation and ownership invariants satisfy this operation.
        unsafe { (callbacks.unwrap)(node.0, ret.as_mut_ptr().cast::<c_void>()).into_result() }?;
        // Safety: the KJ bridge representation and ownership invariants satisfy this operation.
        Ok(unsafe { ret.assume_init() })
    }
}

// Safety: the KJ bridge representation and ownership invariants satisfy this operation.
unsafe impl<T: Send, A> Send for CallbacksFuture<T, A> {}

#[cfg(test)]
#[path = "promise-test.rs"]
mod tests;
