#![allow(clippy::needless_lifetimes)]
#![allow(clippy::missing_errors_doc)]
#![allow(clippy::unused_async)]
#![allow(clippy::must_use_candidate)]
#![allow(clippy::cast_possible_truncation)]
#![allow(clippy::should_panic_without_expect)]
#![allow(clippy::missing_panics_doc)]

pub mod test_date;
mod test_futures;
mod test_loop_checked;
mod test_maybe;
pub mod test_own;
mod test_refcount;
mod test_send_kj_future;
mod test_weak_owner;
mod test_yield;

use kj_rs::KjOwn;
use test_futures::clear_retained_waker;
use test_futures::complete_joined_waker_future;
use test_futures::join_retained_wake;
use test_futures::new_awaiting_then_panicking_future_void;
use test_futures::new_drop_cancellable_promise_without_polling;
use test_futures::new_error_handling_future_void_infallible;
use test_futures::new_errored_future_void;
use test_futures::new_future_awaiting_cancellable_promise;
use test_futures::new_joined_waker_future_void;
use test_futures::new_kj_errored_future_void;
use test_futures::new_layered_ready_future_void;
use test_futures::new_naive_select_future_void;
use test_futures::new_panicking_future_i32;
use test_futures::new_panicking_future_void;
use test_futures::new_panicking_on_drop_future_void;
use test_futures::new_pending_future_void;
use test_futures::new_promise_i32_awaiting_future_void;
use test_futures::new_ready_future_i32;
use test_futures::new_ready_future_void;
use test_futures::new_retained_waker_future_void;
use test_futures::new_select_with_cancellation;
use test_futures::new_threaded_delay_future_void;
use test_futures::new_two_step_cancellable_future;
use test_futures::new_waking_future_void;
use test_futures::new_wrapped_waker_future_void;
use test_futures::poll_and_stash_promise_future;
use test_futures::start_retained_wake;
use test_futures::stash_waker_future;
use test_futures::stashed_future_poll_count;
use test_futures::unstash_and_await_promise_future;
use test_futures::wake_retained_waker_from_background_thread;
use test_futures::wake_stashed_waker;
use test_loop_checked::LendingFuture;
use test_loop_checked::LoopCheckedFuture;
use test_loop_checked::LoopCheckedSlot;
use test_loop_checked::loop_checked_drops;
use test_loop_checked::loop_checked_get;
use test_loop_checked::loop_checked_lend;
use test_loop_checked::loop_checked_set;
use test_loop_checked::loop_checked_take;
use test_loop_checked::new_lending_future;
use test_loop_checked::new_loop_checked_future;
use test_loop_checked::new_loop_checked_slot;
use test_loop_checked::poll_lending_future;
use test_loop_checked::poll_loop_checked_future;
use test_maybe::take_maybe_own;
use test_maybe::take_maybe_own_ret;
use test_maybe::take_maybe_ref;
use test_maybe::take_maybe_ref_ret;
use test_maybe::take_maybe_shared;
use test_maybe::take_maybe_shared_ret;
use test_refcount::modify_own_ret_arc;
use test_refcount::modify_own_ret_rc;
use test_refcount::take_maybe_rc_ret;
use test_send_kj_future::SendKjFutureBox;
use test_send_kj_future::new_fulfillable_send_kj_future;
use test_send_kj_future::new_pending_send_kj_future;
use test_send_kj_future::new_ready_send_kj_future;
use test_send_kj_future::poll_send_kj_future;
use test_weak_owner::WeakOwnerSlot;
use test_weak_owner::WeakRefSlot;
use test_weak_owner::new_weak_owner;
use test_weak_owner::weak_owner_add_weak;
use test_weak_owner::weak_owner_drop_inside_try_get;
use test_weak_owner::weak_owner_drop_seen_expired;
use test_weak_owner::weak_owner_drops;
use test_weak_owner::weak_owner_get;
use test_weak_owner::weak_ref_try_get;
use test_yield::new_kj_yield_future;
use test_yield::new_polled_kj_yield_future;
use test_yield::new_polled_tokio_yield_future;
use test_yield::new_tokio_yield_future;
use test_yield::yield_futures_resumed;

type Result<T> = std::io::Result<T>;
type Error = std::io::Error;

#[cxx::bridge(namespace = "kj_rs_demo")]
pub mod ffi {
    struct Shared {
        i: i64,
    }

    unsafe extern "C++" {
        include!("kj-rs-demo/test-promises.h");

        async fn new_ready_promise_void();
        async fn new_pending_promise_void();
        async fn new_coroutine_promise_void();

        async fn new_errored_promise_void();
        async fn new_ready_promise_i32(value: i32) -> i32;
        /// Reads `value` on a later turn of the event loop.
        async fn new_promise_reading_u32(value: &u32) -> u32;
        async fn new_ready_promise_shared_type() -> Shared;

        // Cancellation testing helpers.
        fn reset_cancellation_counter();
        fn get_cancellation_counter() -> u64;
        async fn new_cancellation_detecting_promise_void();

        // Manually fulfillable promise helpers.
        async fn new_fulfillable_promise_void();
        fn fulfill_stored_promise();
    }

    // Helper functions to test `kj_rs::KjOwn`
    unsafe extern "C++" {
        include!("kj-rs-demo/test-own.h");
        type OpaqueCxxClass;

        #[cxx_name = "getData"]
        fn get_data(&self) -> u64;
        #[cxx_name = "setData"]
        fn set_data(self: Pin<&mut OpaqueCxxClass>, val: u64);

        fn cxx_kj_own() -> KjOwn<OpaqueCxxClass>;
        fn null_kj_own() -> KjOwn<OpaqueCxxClass>;
        fn give_own_back(own: KjOwn<OpaqueCxxClass>);
        fn modify_own_return_test();
        fn breaking_things() -> KjOwn<OpaqueCxxClass>;

        fn own_integer() -> KjOwn<i64>;
        fn own_integer_attached() -> KjOwn<i64>;

        fn cxx_try_return_own() -> Result<KjOwn<OpaqueCxxClass>>;
        fn cxx_fail_return_own() -> Result<KjOwn<OpaqueCxxClass>>;

        fn null_exception_test_driver_1() -> String;
        fn null_exception_test_driver_2() -> String;
        fn rust_take_own_driver();
    }

    // A polymorphic base that is not at offset 0 of the complete object it is held through.
    unsafe extern "C++" {
        include!("kj-rs-demo/test-own.h");
        type SecondBase;
        fn second(&self) -> u64;

        fn heap_two_base() -> KjOwn<SecondBase>;
        fn rust_drop_recorded_two_base_driver() -> bool;
        fn rust_drop_heap_two_base_driver() -> u64;
        fn two_base_destroyed() -> u64;
    }

    // Declared here without a `KjOwn<TwoBase>`, so this bridge generates no `OwnTarget` for it;
    // `test_own::alias_ffi` aliases it and asks for one with `impl KjOwn<TwoBase> {}`.
    unsafe extern "C++" {
        include!("kj-rs-demo/test-own.h");
        type TwoBase;
        fn first(&self) -> u64;
    }

    unsafe extern "C++" {
        include!("kj-rs-demo/test-refcount.h");

        type OpaqueRefcountedClass;

        fn get_rc() -> KjRc<OpaqueRefcountedClass>;
        #[cxx_name = "getData"]
        fn get_data(&self) -> u64;
        #[cxx_name = "setData"]
        fn set_data(self: Pin<&mut OpaqueRefcountedClass>, data: u64);

        fn give_rc_back(rc: KjRc<OpaqueRefcountedClass>);

        fn return_maybe_rc_some() -> KjMaybe<KjRc<OpaqueRefcountedClass>>;
        fn return_maybe_rc_none() -> KjMaybe<KjRc<OpaqueRefcountedClass>>;
        fn take_maybe_rc(maybe: KjMaybe<KjRc<OpaqueRefcountedClass>>);
        fn take_maybe_rc_none(maybe: KjMaybe<KjRc<OpaqueRefcountedClass>>);
        fn maybe_rc_rust_driver();
    }

    unsafe extern "C++" {
        include!("kj-rs-demo/test-refcount.h");

        type OpaqueAtomicRefcountedClass;

        fn get_arc() -> KjArc<OpaqueAtomicRefcountedClass>;

        #[cxx_name = "getData"]
        fn get_data(&self) -> u64;
        #[cxx_name = "setData"]
        fn set_data(self: Pin<&mut OpaqueAtomicRefcountedClass>, data: u64);

        fn give_arc_back(arc: KjArc<OpaqueAtomicRefcountedClass>);

        fn return_maybe_arc_some() -> KjMaybe<KjArc<OpaqueAtomicRefcountedClass>>;
        fn return_maybe_arc_none() -> KjMaybe<KjArc<OpaqueAtomicRefcountedClass>>;
        fn take_maybe_arc_none(maybe: KjMaybe<KjArc<OpaqueAtomicRefcountedClass>>);
    }

    extern "Rust" {
        fn modify_own_ret_rc(rc: KjRc<OpaqueRefcountedClass>) -> KjRc<OpaqueRefcountedClass>;
        fn modify_own_ret_arc(
            arc: KjArc<OpaqueAtomicRefcountedClass>,
        ) -> KjArc<OpaqueAtomicRefcountedClass>;

        // Receives a `Maybe<Rc>` from C++ and returns one back, mutating the
        // pointee when present. Exercises `kj::Maybe<kj::Rc>` as a Rust return type.
        fn take_maybe_rc_ret(
            maybe: KjMaybe<KjRc<OpaqueRefcountedClass>>,
        ) -> KjMaybe<KjRc<OpaqueRefcountedClass>>;
    }

    // Helper function to test moving `Own` to C++
    extern "Rust" {
        fn modify_own_return(cpp_own: KjOwn<OpaqueCxxClass>) -> KjOwn<OpaqueCxxClass>;
        fn take_own(cpp_own: KjOwn<OpaqueCxxClass>);
        fn get_null() -> KjOwn<OpaqueCxxClass>;
        fn take_second_base(own: KjOwn<SecondBase>);
    }

    unsafe extern "C++" {
        include!("kj-rs-demo/test-maybe.h");

        fn test_maybe_reference_shared_own_driver();

        fn return_maybe() -> KjMaybe<i64>;
        fn return_maybe_none() -> KjMaybe<i64>;
        fn return_maybe_ref_some<'a>() -> KjMaybe<&'a i64>;
        fn return_maybe_ref_none<'a>() -> KjMaybe<&'a i64>;
        fn return_maybe_shared_some() -> KjMaybe<Shared>;
        fn return_maybe_shared_none() -> KjMaybe<Shared>;
        fn return_maybe_own_some() -> KjMaybe<KjOwn<OpaqueCxxClass>>;
        fn return_maybe_own_none() -> KjMaybe<KjOwn<OpaqueCxxClass>>;
        fn take_maybe_own_cxx(own: KjMaybe<KjOwn<OpaqueCxxClass>>);

        fn cxx_take_maybe_shared_some(maybe: KjMaybe<Shared>);
        fn cxx_take_maybe_shared_none(maybe: KjMaybe<Shared>);
        fn cxx_take_maybe_ref_shared_some(maybe: KjMaybe<&Shared>);
        fn cxx_take_maybe_ref_shared_none(maybe: KjMaybe<&Shared>);
    }

    unsafe extern "C++" {
        include!("kj-rs-demo/test-maybe.h");

        fn test_maybe_u8_some() -> KjMaybe<u8>;
        fn test_maybe_u16_some() -> KjMaybe<u16>;
        fn test_maybe_u32_some() -> KjMaybe<u32>;
        fn test_maybe_u64_some() -> KjMaybe<u64>;
        fn test_maybe_usize_some() -> KjMaybe<usize>;
        fn test_maybe_i8_some() -> KjMaybe<i8>;
        fn test_maybe_i16_some() -> KjMaybe<i16>;
        fn test_maybe_i32_some() -> KjMaybe<i32>;
        fn test_maybe_i64_some() -> KjMaybe<i64>;
        fn test_maybe_isize_some() -> KjMaybe<isize>;
        fn test_maybe_f32_some() -> KjMaybe<f32>;
        fn test_maybe_f64_some() -> KjMaybe<f64>;
        fn test_maybe_bool_some() -> KjMaybe<bool>;
        fn test_maybe_str_some() -> KjMaybe<&'static str>;
        fn test_maybe_u8_slice_some() -> KjMaybe<&'static [u8]>;
        fn test_maybe_pin_mut_some<'a>() -> KjMaybe<Pin<&'a mut u64>>;

        fn test_maybe_u8_none() -> KjMaybe<u8>;
        fn test_maybe_u16_none() -> KjMaybe<u16>;
        fn test_maybe_u32_none() -> KjMaybe<u32>;
        fn test_maybe_u64_none() -> KjMaybe<u64>;
        fn test_maybe_usize_none() -> KjMaybe<usize>;
        fn test_maybe_i8_none() -> KjMaybe<i8>;
        fn test_maybe_i16_none() -> KjMaybe<i16>;
        fn test_maybe_i32_none() -> KjMaybe<i32>;
        fn test_maybe_i64_none() -> KjMaybe<i64>;
        fn test_maybe_isize_none() -> KjMaybe<isize>;
        fn test_maybe_f32_none() -> KjMaybe<f32>;
        fn test_maybe_f64_none() -> KjMaybe<f64>;
        fn test_maybe_bool_none() -> KjMaybe<bool>;

        fn test_maybe_str_none() -> KjMaybe<&'static str>;
        fn test_maybe_u8_slice_none() -> KjMaybe<&'static [u8]>;
        fn test_maybe_pin_mut_none<'a>() -> KjMaybe<Pin<&'a mut u64>>;

        // `KjMaybe<String>` (owned string) round-trip: distinct from `KjMaybe<&str>` above, which
        // is only borrows. The `_empty` variant proves that `Some("")` survives the FFI without
        // being conflated with `None`.
        fn test_maybe_string_some() -> KjMaybe<String>;
        fn test_maybe_string_empty() -> KjMaybe<String>;
        fn test_maybe_string_none() -> KjMaybe<String>;

        // Round-trip: C++ verifies whether the Rust-supplied `KjMaybe<String>` was Some/empty/None.
        fn cxx_take_maybe_string_some(maybe: KjMaybe<String>);
        fn cxx_take_maybe_string_empty(maybe: KjMaybe<String>);
        fn cxx_take_maybe_string_none(maybe: KjMaybe<String>);
    }

    extern "Rust" {
        fn take_maybe_own_ret(
            val: KjMaybe<KjOwn<OpaqueCxxClass>>,
        ) -> KjMaybe<KjOwn<OpaqueCxxClass>>;
        fn take_maybe_own(val: KjMaybe<KjOwn<OpaqueCxxClass>>);
        unsafe fn take_maybe_ref_ret<'a>(val: KjMaybe<&'a u64>) -> KjMaybe<&'a u64>;
        fn take_maybe_ref(val: KjMaybe<&u64>);
        fn take_maybe_shared_ret(val: KjMaybe<Shared>) -> KjMaybe<Shared>;
        fn take_maybe_shared(val: KjMaybe<Shared>);
    }

    enum CloningAction {
        None,
        CloneSameThread,
        CloneBackgroundThread,
        WakeByRefThenCloneSameThread,
    }

    enum WakingAction {
        None,
        WakeByRefSameThread,
        WakeByRefBackgroundThread,
        WakeSameThread,
        WakeBackgroundThread,
    }

    // Helper functions to create BoxFutureVoids for testing purposes.
    extern "Rust" {
        async fn new_pending_future_void();
        async fn new_ready_future_void();
        async fn new_ready_future_shared_type() -> Shared;
        async fn new_waking_future_void(cloning_action: CloningAction, waking_action: WakingAction);
        async fn new_threaded_delay_future_void();

        /// A bridged future that stashes a clone of its waker on every Pending poll (as a channel
        /// or oneshot would) and completes once `wake_stashed_waker()` has run; counts its polls.
        async fn stash_waker_future() -> Result<()>;
        /// Wakes the stashed waker on the calling (loop) thread.
        fn wake_stashed_waker();
        /// How many times `stash_waker_future`'s future has been polled.
        fn stashed_future_poll_count() -> u64;
        async fn new_retained_waker_future_void();
        async fn new_joined_waker_future_void() -> Result<()>;
        fn complete_joined_waker_future();
        fn start_retained_wake();
        fn join_retained_wake();
        fn wake_retained_waker_from_background_thread();
        fn clear_retained_waker();
        async fn new_layered_ready_future_void() -> Result<()>;

        async fn new_naive_select_future_void() -> Result<()>;
        async fn new_wrapped_waker_future_void() -> Result<()>;

        async fn new_errored_future_void() -> Result<()>;

        async fn new_kj_errored_future_void() -> Result<()>;

        async fn new_error_handling_future_void_infallible();

        // Panic test helpers.
        async fn new_panicking_future_void() -> Result<()>;
        async fn new_panicking_future_i32() -> i32;
        async fn new_awaiting_then_panicking_future_void();
        async fn new_panicking_on_drop_future_void() -> Result<()>;

        async fn new_promise_i32_awaiting_future_void() -> Result<()>;
        async fn new_ready_future_i32(value: i32) -> Result<i32>;
        async fn new_pass_through_feature_shared() -> Shared;

        async unsafe fn work_before_poll<'a>(target: &'a mut u64) -> Result<()>;

        // Cancellation test helpers.
        async fn new_future_awaiting_cancellable_promise() -> Result<()>;
        async fn new_two_step_cancellable_future() -> Result<()>;
        async fn new_select_with_cancellation() -> Result<()>;
        async fn new_drop_cancellable_promise_without_polling() -> Result<()>;

        // Futures that yield once, then count themselves in `yield_futures_resumed()`, for
        // yield-test.c++: with `kj_rs::yield_now()` or with `tokio::task::yield_now()`, and
        // polled once before C++ awaits them, as capnp-kj polls a Rust server's call, or not.
        async fn new_kj_yield_future() -> Result<()>;
        async fn new_tokio_yield_future();
        async fn new_polled_kj_yield_future() -> Result<()>;
        async fn new_polled_tokio_yield_future();
        fn yield_futures_resumed() -> u32;

        // NaughtyFuture test helpers.
        async fn poll_and_stash_promise_future() -> Result<()>;
        async fn unstash_and_await_promise_future() -> Result<()>;
    }

    extern "Rust" {
        type LoopCheckedSlot;
        /// A `LoopChecked` value that counts its drops.
        #[expect(clippy::unnecessary_box_returns)]
        fn new_loop_checked_slot(value: u32) -> Box<LoopCheckedSlot>;
        fn loop_checked_get(slot: &LoopCheckedSlot) -> Result<u32>;
        fn loop_checked_set(slot: &mut LoopCheckedSlot, value: u32) -> Result<()>;
        /// Takes the value out of its `LoopChecked`, leaving it in `slot` if that fails.
        fn loop_checked_take(slot: &mut LoopCheckedSlot) -> Result<u32>;
        /// How many `LoopChecked` values have been dropped.
        fn loop_checked_drops() -> usize;

        /// Lends the value to a KJ promise, and drops the promise's future at once.
        fn loop_checked_lend(slot: &LoopCheckedSlot) -> Result<()>;

        type LendingFuture;
        /// A future that lends a `LoopChecked` value to a KJ promise and awaits it.
        #[expect(clippy::unnecessary_box_returns)]
        fn new_lending_future(value: u32) -> Box<LendingFuture>;
        /// Polls `future` once, returning the value its promise read, or `u32::MAX` if it is
        /// pending.
        fn poll_lending_future(future: &mut LendingFuture) -> Result<u32>;

        type LoopCheckedFuture;
        /// A ready KJ promise's future, wrapped to be `Send`.
        #[expect(clippy::unnecessary_box_returns)]
        fn new_loop_checked_future(value: i32) -> Box<LoopCheckedFuture>;
        /// Polls `future` once, returning its value, or -1 if it is pending.
        fn poll_loop_checked_future(future: &mut LoopCheckedFuture) -> Result<i32>;
    }

    extern "Rust" {
        type WeakOwnerSlot;
        type WeakRefSlot;
        /// A `WeakOwner` of a value that counts its drops, and on its drop records whether a
        /// `WeakRef` to it has expired.
        #[expect(clippy::unnecessary_box_returns)]
        fn new_weak_owner(value: u32) -> Box<WeakOwnerSlot>;
        fn weak_owner_get(owner: &WeakOwnerSlot) -> Result<u32>;
        fn weak_owner_add_weak(owner: &WeakOwnerSlot) -> Result<Box<WeakRefSlot>>;
        /// The value, or -1 if its owner is gone.
        fn weak_ref_try_get(weak: &WeakRefSlot) -> Result<i64>;
        /// Drops `owner` from inside a `try_get()` on `weak`, and returns what a second
        /// `try_get()` there finds, or -1 if nothing.
        fn weak_owner_drop_inside_try_get(
            owner: Box<WeakOwnerSlot>,
            weak: &WeakRefSlot,
        ) -> Result<i64>;
        /// How many values of `new_weak_owner()` have been dropped.
        fn weak_owner_drops() -> usize;
        /// Whether the last value dropped saw its own `WeakRef` expired, from its destructor.
        fn weak_owner_drop_seen_expired() -> bool;
    }

    extern "Rust" {
        type SendKjFutureBox;
        /// The `Send` future of a ready KJ promise.
        #[expect(clippy::unnecessary_box_returns)]
        fn new_ready_send_kj_future() -> Box<SendKjFutureBox>;
        /// The `Send` future of a KJ promise that never settles.
        #[expect(clippy::unnecessary_box_returns)]
        fn new_pending_send_kj_future() -> Box<SendKjFutureBox>;
        /// The `Send` future of a KJ promise that `fulfill_stored_promise()` fulfills.
        #[expect(clippy::unnecessary_box_returns)]
        fn new_fulfillable_send_kj_future() -> Box<SendKjFutureBox>;
        /// Polls `future` once and returns whether it is ready.
        fn poll_send_kj_future(future: &mut SendKjFutureBox) -> Result<bool>;
    }

    // these are used to check compilation only
    extern "Rust" {

        async unsafe fn lifetime_arg_void<'a>(buf: &'a [u8]);
        async unsafe fn lifetime_arg_result<'a>(buf: &'a [u8]) -> Result<()>;
    }

    struct StructWithMaybe {
        b: bool,
        u: KjMaybe<u64>,
    }

    extern "Rust" {
        async unsafe fn pass_struct_with_maybe(x: StructWithMaybe) -> Result<()>;
    }
}

async fn pass_struct_with_maybe(_x: ffi::StructWithMaybe) -> Result<()> {
    Ok(())
}

// Safety: the test type follows the thread-safety contract of its C++ implementation.
unsafe impl Send for ffi::OpaqueAtomicRefcountedClass {}
// Safety: the test type follows the thread-safety contract of its C++ implementation.
unsafe impl Sync for ffi::OpaqueAtomicRefcountedClass {}

pub fn modify_own_return(mut own: KjOwn<ffi::OpaqueCxxClass>) -> KjOwn<ffi::OpaqueCxxClass> {
    own.pin_mut().set_data(72);
    own
}

pub fn get_null() -> KjOwn<ffi::OpaqueCxxClass> {
    ffi::null_kj_own()
}

pub fn take_own(cpp_own: KjOwn<ffi::OpaqueCxxClass>) {
    assert_eq!(cpp_own.get_data(), 14);
    // The point of this function is to drop the [`Own`] from rust and this makes
    // it explicit, while avoiding a clippy lint
    std::mem::drop(cpp_own);
}

pub fn take_second_base(own: KjOwn<ffi::SecondBase>) {
    assert_eq!(own.second(), 2);
    std::mem::drop(own);
}

pub async fn lifetime_arg_void<'a>(_buf: &'a [u8]) {}

pub async fn lifetime_arg_result<'a>(_buf: &'a [u8]) -> Result<()> {
    Ok(())
}

/// # Panics
/// - if c++ side throws exception
pub async fn new_pass_through_feature_shared() -> ffi::Shared {
    match ffi::new_ready_promise_shared_type().await {
        Ok(value) => value,
        Err(error) => panic!("C++ promise failed: {error}"),
    }
}

async fn new_ready_future_shared_type() -> ffi::Shared {
    ffi::Shared { i: 42 }
}

fn work_before_poll(target: &mut u64) -> impl Future<Output = Result<()>> {
    *target = 42;

    async move {
        unimplemented!("not expected to be polled");
    }
}

#[cfg(test)]
mod tests {
    use crate::ffi;

    #[test]
    fn async_fn_requires_event_loop() {
        // C++ makes each promise, but the bridge then fails to get the event loop's id and must
        // destroy the promise, which LSan checks.
        let calls: [fn(); 3] = [
            || drop(ffi::new_ready_promise_void()),
            || drop(ffi::new_ready_promise_i32(42)),
            || drop(ffi::new_ready_promise_shared_type()),
        ];
        for call in calls {
            let panic = std::panic::catch_unwind(call).expect_err("no event loop should panic");
            let message = panic.downcast_ref::<String>().map(String::as_str);
            assert!(
                message.is_some_and(|m| m.contains("No event loop is running on this thread")),
                "{message:?}"
            );
        }
    }
}
