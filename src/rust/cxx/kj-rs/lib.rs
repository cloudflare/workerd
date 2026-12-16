use awaiter::OptionWaker;
pub(crate) use awaiter::PromiseAwaiter;
use awaiter::WakerRef;
pub use date::KjDate;
pub use future::FuturePollStatus;
pub use future::map_err;
pub use loop_checked::Lent;
pub use loop_checked::LoopChecked;
pub use maybe::repr::KjMaybe;
pub use own::OwnTarget;
pub use own::repr::KjOwn;
pub use promise::KjFuture;
pub use promise::KjPromise;
pub use promise::KjPromiseNodeImpl;
pub use promise::OwnPromiseNode;
pub use promise::PromiseFuture;
pub use promise::SendKjFuture;
pub use promise::new_callbacks_promise_future;
pub use refcount::repr::KjArc;
pub use refcount::repr::KjRc;
pub use refcount::repr::KjWeakRc;
pub use weak_owner::WeakOwner;
pub use weak_owner::WeakRef;

pub use crate::ffi::KjWaker;
pub use crate::ffi::yield_now;

// The bridge's `async fn` expands to paths through `::kj_rs`, which within this crate is the crate
// itself.
extern crate self as kj_rs;

mod awaiter;
mod date;
mod future;
mod loop_checked;
pub mod maybe;
mod own;
mod promise;
pub mod refcount;
mod waker;
mod weak_owner;

pub mod repr {
    pub use crate::future::repr::*;
    pub use crate::maybe::repr::*;
    pub use crate::own::repr::*;
    pub use crate::refcount::repr::*;
}

pub type Result<T> = std::io::Result<T>;
pub type Error = std::io::Error;

pub trait JsgStruct {}

#[cxx::bridge(namespace = "kj_rs")]
#[expect(unsafe_code, reason = "the cxx bridge expands to unsafe FFI glue")]
mod ffi {

    /// Representation of a `GuardedRustPromiseAwaiter` in C++. The size of the blob should match.
    #[derive(Debug)]
    pub struct GuardedRustPromiseAwaiterRepr {
        _bindgen_opaque_blob: [u64; 13usize],
    }

    extern "Rust" {
        type WakerRef<'a>;
    }

    extern "Rust" {
        // We expose the Rust Waker type to C++ through this OptionWaker reference wrapper. cxx-rs
        // does not allow us to export types defined outside this crate, such as Waker, directly.
        //
        // `LazyRustPromiseAwaiter` (the implementation of `.await` syntax/the IntoFuture trait),
        // stores a OptionWaker immediately after `GuardedRustPromiseAwaiter` in declaration order.
        // pass the Waker to the `RustPromiseAwaiter` class, which is implemented in C++
        type OptionWaker;
        fn set(&mut self, waker: &WakerRef);
        fn set_none(&mut self);
        fn wake_if_some(&mut self);
    }

    unsafe extern "C++" {
        include!("kj-rs/waker.h");

        // Match the definition of the abstract virtual class in the C++ header.
        type KjWaker;
        #[cxx_name = "clone"]
        fn clone_kj_waker(&self) -> *const KjWaker;
        fn wake(&self);
        fn wake_by_ref(&self);
        fn drop(&self);
    }

    unsafe extern "C++" {
        include!("kj-rs/promise.h");

        type OwnPromiseNode = crate::OwnPromiseNode;

        /// # Safety
        /// `node` must point to a live `OwnPromiseNode`.
        unsafe fn own_promise_node_drop_in_place(node: *mut OwnPromiseNode);
    }

    unsafe extern "C++" {
        include!("kj-rs/yield.h");

        /// Yields to the KJ event loop once, as `co_await kj::yield()` does in C++: the future
        /// completes in a later turn, after the events already queued have run.
        ///
        /// Use this, not `tokio::task::yield_now()`, in a future that KJ drives. tokio's yield
        /// wakes the future's waker and returns `Pending` once, and is ready when polled again,
        /// so it yields only if the next poll waits for that wake. A future that kj-rs polls is
        /// also polled when C++ first awaits its promise, woken or not, and capnp-kj polls a
        /// server's call once with a waker that does nothing, before C++ awaits it. A Rust server
        /// whose call starts with tokio's yield runs on in the turn that dispatched the call,
        /// where a C++ server that starts with `co_await kj::yield()` waits for a later turn. This
        /// future waits on a `kj::yield()` promise, which KJ queues itself, so it yields whoever
        /// polls it and whatever waker it gets.
        ///
        /// `kj::yield()` never rejects, so the result is always `Ok`.
        pub async fn yield_now();
    }

    unsafe extern "C++" {
        include!("kj-rs/loop-checked.h");

        type EventLoopId = crate::loop_checked::EventLoopId;

        fn event_loop_id_current() -> EventLoopId;
        #[nothrow]
        fn event_loop_id_is_current(id: EventLoopId) -> bool;
        /// Fails with the exception for using a value off its event loop.
        fn event_loop_id_wrong_loop() -> Result<()>;
        /// Aborts the process.
        #[nothrow]
        fn loop_checked_dropped_off_loop();
        /// Aborts the process.
        #[nothrow]
        fn loop_checked_polled_off_loop();
        /// Aborts the process in a `kj::DisallowAsyncDestructorsScope`.
        #[nothrow]
        fn require_async_destructors_allowed();
    }

    unsafe extern "C++" {
        include!("kj-rs/awaiter.h");

        type GuardedRustPromiseAwaiter;

        /// # Safety
        /// The pointers must identify valid storage and a live waker for the awaiter's lifetime.
        unsafe fn guarded_rust_promise_awaiter_new_in_place(
            ptr: *mut GuardedRustPromiseAwaiter,
            rust_waker_ptr: *mut OptionWaker,
            node: OwnPromiseNode,
        );
        /// # Safety
        /// `ptr` must point to an initialized guarded awaiter.
        unsafe fn guarded_rust_promise_awaiter_drop_in_place(ptr: *mut GuardedRustPromiseAwaiter);

        /// # Safety
        /// `maybe_kj_waker`, when non-null, must point to a live `KjWaker`.
        unsafe fn poll(
            self: Pin<&mut GuardedRustPromiseAwaiter>,
            waker: &WakerRef,
            maybe_kj_waker: *const KjWaker,
        ) -> bool;

        #[must_use]
        fn take_own_promise_node(self: Pin<&mut GuardedRustPromiseAwaiter>) -> OwnPromiseNode;
    }
}
