//! Futures that yield once, with `kj_rs::yield_now()` or with `tokio::task::yield_now()`, for
//! `yield-test.c++`, which compares them with `co_await kj::yield()` in C++.

use std::cell::Cell;
use std::future::Future;
use std::pin::Pin;
use std::task::Context;
use std::task::Waker;

thread_local! {
    /// How many of these futures have run past their yield on this thread.
    static RESUMED: Cell<u32> = const { Cell::new(0) };
}

pub fn yield_futures_resumed() -> u32 {
    RESUMED.with(Cell::get)
}

fn resumed() {
    RESUMED.with(|resumed| resumed.set(resumed.get() + 1));
}

pub async fn new_kj_yield_future() -> Result<(), cxx::KjException> {
    kj_rs::yield_now().await?;
    resumed();
    Ok(())
}

pub async fn new_tokio_yield_future() {
    tokio::task::yield_now().await;
    resumed();
}

/// `future`, polled once with a waker that does nothing, as capnp-kj's dispatch polls a Rust
/// server's call before C++ awaits it.
fn polled_once<F: Future + Unpin>(mut future: F) -> F {
    let poll = Pin::new(&mut future).poll(&mut Context::from_waker(Waker::noop()));
    assert!(poll.is_pending(), "the future did not yield");
    future
}

pub fn new_polled_kj_yield_future() -> impl Future<Output = Result<(), cxx::KjException>> {
    polled_once(Box::pin(new_kj_yield_future()))
}

pub fn new_polled_tokio_yield_future() -> impl Future<Output = ()> {
    polled_once(Box::pin(new_tokio_yield_future()))
}
