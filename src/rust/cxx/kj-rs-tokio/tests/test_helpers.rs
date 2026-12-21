use std::future::Future;
use std::pin::Pin;
use std::sync::Arc;
use std::sync::atomic::AtomicBool;
use std::sync::atomic::AtomicU64;
use std::sync::atomic::Ordering;
use std::task::Context;
use std::task::Poll;
use std::time::Duration;

use crate::Error;
use crate::Result;

/// Process-wide counter of completed `spawn_task_on_runtime` tasks, so C++ tests can verify the
/// spawned task really ran (on the loop runtime) rather than the value being produced some other
/// way.
static COMPLETED_TASKS: AtomicU64 = AtomicU64::new(0);

pub fn completed_task_count() -> u64 {
    COMPLETED_TASKS.load(Ordering::SeqCst)
}

/// What `start_progress` last started watching, for `progress_count` to read on any thread.
static PROGRESS: std::sync::Mutex<Option<kj_rs_tokio::Progress>> = std::sync::Mutex::new(None);

pub fn start_progress(beat_ms: u64) -> bool {
    let progress = kj_rs_tokio::watch_progress(Duration::from_millis(beat_ms));
    let started = progress.is_ok();
    *PROGRESS
        .lock()
        .unwrap_or_else(std::sync::PoisonError::into_inner) = progress.ok();
    started
}

pub fn progress_count() -> u64 {
    PROGRESS
        .lock()
        .unwrap_or_else(std::sync::PoisonError::into_inner)
        .as_ref()
        .map_or(0, kj_rs_tokio::Progress::count)
}

pub fn has_loop_runtime_handle() -> bool {
    kj_rs_tokio::current_handle().is_some()
}

pub async fn spawn_task_on_runtime(delay_ms: u64, value: u32) -> Result<u32> {
    let join_handle = kj_rs_tokio::spawn(async move {
        tokio::time::sleep(Duration::from_millis(delay_ms)).await;
        COMPLETED_TASKS.fetch_add(1, Ordering::SeqCst);
        value
    });
    join_handle.await.map_err(Error::other)
}

pub async fn tokio_sleep_on_runtime(delay_ms: u64) -> Result<()> {
    let join_handle = kj_rs_tokio::spawn(async move {
        tokio::time::sleep(Duration::from_millis(delay_ms)).await;
    });
    join_handle.await.map_err(Error::other)
}

pub fn spawn_pending_task() {
    // Deliberately detached: dropping the JoinHandle does not cancel the task; it stays pending
    // in the runtime until the runtime itself is dropped with the TokioEventPort.
    drop(kj_rs_tokio::spawn(std::future::pending::<()>()));
}

/// A future that, on its first poll, spawns a task on the loop's own tokio runtime which sleeps
/// briefly and then wakes a clone of the future's waker. Because that runtime is driven by the
/// `TokioEventPort` on the event loop's own thread, the wake arrives *same-thread*. Exercises a
/// bridged future being suspended and re-driven by an asynchronous same-thread wake (via a cloned
/// waker) under the tokio-backed event port.
struct DelayedWakeFuture {
    spawned: bool,
    done: Arc<AtomicBool>,
}

impl Future for DelayedWakeFuture {
    type Output = ();

    fn poll(mut self: Pin<&mut Self>, cx: &mut Context<'_>) -> Poll<()> {
        if self.done.load(Ordering::SeqCst) {
            return Poll::Ready(());
        }
        if !self.spawned {
            self.spawned = true;
            let waker = cx.waker().clone();
            let done = Arc::clone(&self.done);
            // Detached task on the loop runtime; it runs on the loop thread when the port drives
            // the runtime, so `waker.wake()` arms the FuturePollEvent same-thread.
            drop(kj_rs_tokio::spawn(async move {
                tokio::time::sleep(Duration::from_millis(10)).await;
                done.store(true, Ordering::SeqCst);
                waker.wake();
            }));
        }
        Poll::Pending
    }
}

pub async fn threaded_wake_future() -> Result<()> {
    DelayedWakeFuture {
        spawned: false,
        done: Arc::new(AtomicBool::new(false)),
    }
    .await;
    Ok(())
}

/// See the bridge doc on `spawn_task_holding_kj_timer` (lib.rs).
pub fn spawn_task_holding_kj_timer() {
    drop(kj_rs_tokio::spawn(async {
        let _ = crate::ffi::kj_timer_delay(60_000).await;
    }));
}

/// Like `spawn_task_holding_kj_timer`, but the detached task awaits a bridged KJ promise that
/// never resolves (`kjNeverPromise`): at teardown it holds an `OwnPromiseNode` and an armed
/// `RustPromiseAwaiter` event registered with the loop, which the `LocalSet` cancellation must
/// drop while the loop still exists.
pub fn spawn_task_awaiting_kj_never_promise() {
    drop(kj_rs_tokio::spawn(async {
        let _ = crate::ffi::kj_never_promise().await;
    }));
}

/// Like `spawn_task_awaiting_kj_never_promise`, but the task holds the promise's future as a
/// `kj_rs::SendKjFuture`, which aborts the process if dropped off its event loop.
pub fn spawn_task_awaiting_send_kj_never_promise() {
    drop(kj_rs_tokio::spawn(async {
        let _ = kj_rs::KjFuture::into_send(crate::ffi::kj_never_promise()).await;
    }));
}

/// A bridged future woken from a plain `std::thread` (no tokio, no KJ) ~20ms after its first
/// poll, while the loop is parked in the port's `wait()`. Exercises the full cross-thread path
/// into a PARKED tokio port: `FutureWakerCell` cross-thread fulfiller -> loop `Executor` -> port
/// `wake()` -> `block_on` unpark. (Prep's cross-thread tests all run on a plain `kj::EventLoop`.)
pub async fn std_thread_wake_future() -> Result<()> {
    struct F {
        woken: std::sync::Arc<std::sync::atomic::AtomicBool>,
        spawned: bool,
    }
    impl std::future::Future for F {
        type Output = ();
        fn poll(
            mut self: std::pin::Pin<&mut Self>,
            cx: &mut std::task::Context<'_>,
        ) -> std::task::Poll<()> {
            if self.woken.load(Ordering::SeqCst) {
                return std::task::Poll::Ready(());
            }
            if !self.spawned {
                self.spawned = true;
                let waker = cx.waker().clone();
                let woken = std::sync::Arc::clone(&self.woken);
                std::thread::spawn(move || {
                    std::thread::sleep(Duration::from_millis(20));
                    woken.store(true, Ordering::SeqCst);
                    waker.wake();
                });
            }
            std::task::Poll::Pending
        }
    }
    F {
        woken: std::sync::Arc::new(std::sync::atomic::AtomicBool::new(false)),
        spawned: false,
    }
    .await;
    Ok(())
}

/// Detaches a task that re-readies itself forever (`yield_now` in a loop). `poll()` must stay
/// bounded (`POLL_YIELD_BUDGET`) and the KJ loop must not be starved; the task is cancelled at
/// teardown.
pub fn spawn_yield_loop_task() {
    drop(kj_rs_tokio::spawn(async {
        loop {
            tokio::task::yield_now().await;
        }
    }));
}

/// Spawns a task that re-enters `promise.wait()` on the loop thread (via the C++ helper
/// `nestedWait`): a `wait()` inside the loop's `wait()`, which KJ refuses. The refusal must
/// surface to the task as a catchable `kj::Exception` (an `Err` here), never an abort, and the
/// outer loop must keep working. Resolves `Ok` if the task observed KJ's refusal.
pub async fn nested_wait_from_task() -> Result<()> {
    let observed_error = kj_rs_tokio::spawn(async {
        crate::ffi::nested_wait().is_err_and(|error| {
            let refusal = "wait() is not allowed from within event callbacks";
            error.to_string().contains(refusal)
        })
    })
    .await
    .map_err(Error::other)?;
    if observed_error {
        Ok(())
    } else {
        Err(Error::other(
            "nested wait() inside a spawned task was not refused by KJ",
        ))
    }
}

/// Spawns a task that panics and awaits its `JoinHandle`. tokio isolates the panic into a
/// `JoinError` (never an abort), which this maps to an `Err` -> a rejected bridged promise. The
/// C++ test asserts it throws and that the loop stays healthy afterward. This is the only
/// coverage of the `JoinHandle` error path (`join_handle.await.map_err(...)`).
pub async fn spawn_panicking_task() -> Result<()> {
    kj_rs_tokio::spawn(async {
        panic!("deliberate panic in a spawned task");
    })
    .await
    .map_err(Error::other)?;
    Ok(())
}

/// Detaches (drops the `JoinHandle` of) a task that, after a short delay, bumps
/// `COMPLETED_TASKS`. The positive counterpart of `spawn_pending_task`: a detached task still
/// runs to completion (dropping the handle does not cancel it).
pub fn spawn_detached_completing_task() {
    drop(kj_rs_tokio::spawn(async {
        tokio::time::sleep(Duration::from_millis(5)).await;
        COMPLETED_TASKS.fetch_add(1, Ordering::SeqCst);
    }));
}

static YIELDING_STEPS: AtomicU64 = AtomicU64::new(0);

/// See the bridge doc (lib.rs).
pub fn spawn_detached_yielding_task(yields: u32) {
    drop(kj_rs_tokio::spawn(async move {
        for _ in 0..yields {
            YIELDING_STEPS.fetch_add(1, Ordering::SeqCst);
            tokio::task::yield_now().await;
        }
        COMPLETED_TASKS.fetch_add(1, Ordering::SeqCst);
    }));
}

pub fn yielding_task_steps() -> u64 {
    YIELDING_STEPS.load(Ordering::SeqCst)
}

/// See the bridge doc on `task_fulfills_kj_fulfiller` (lib.rs).
pub fn task_fulfills_kj_fulfiller(delay_ms: u64, value: i32) {
    drop(kj_rs_tokio::spawn(async move {
        tokio::time::sleep(Duration::from_millis(delay_ms)).await;
        let _ = crate::ffi::fulfill_test_fulfiller(value);
    }));
}

/// See the bridge doc on `task_awaits_kj_timer` (lib.rs).
pub async fn task_awaits_kj_timer(delay_ms: u64, timer_ms: u64) -> Result<()> {
    kj_rs_tokio::spawn(async move {
        tokio::time::sleep(Duration::from_millis(delay_ms)).await;
        // Infallible on the C++ side; the bridge still types it as a Result.
        let _ = crate::ffi::kj_timer_delay(timer_ms).await;
    })
    .await
    .map_err(Error::other)
}

// =======================================================================================
// kj_rs_tokio::Runtime with C++ on its loop (see the C++ test that calls this)

/// See the bridge doc on `runtime_context_waits_after_block_on` (lib.rs).
pub fn runtime_context_waits_after_block_on() {
    let mut runtime = kj_rs_tokio::Runtime::new().expect("Runtime::new");
    runtime.block_on(async {}).expect("block_on");
    crate::ffi::wait_for_timer(runtime.context(), 1).expect("wait after block_on");
}

// =======================================================================================
// Stored-waker ordering under the tokio port (see the C++ test of the same name)

static STASHED_WAKER: std::sync::Mutex<Option<std::task::Waker>> = std::sync::Mutex::new(None);
static STASHED_POLLS: AtomicU64 = AtomicU64::new(0);
static STASHED_WOKEN: AtomicBool = AtomicBool::new(false);

/// Counts its polls and stashes a clone of its waker on every Pending poll; completes once
/// `wake_stashed_waker()` has been called. The stash is what a channel or oneshot would hold.
struct StashWakerFuture;

impl Future for StashWakerFuture {
    type Output = ();

    fn poll(self: Pin<&mut Self>, cx: &mut Context<'_>) -> Poll<()> {
        STASHED_POLLS.fetch_add(1, Ordering::SeqCst);
        if STASHED_WOKEN.load(Ordering::SeqCst) {
            return Poll::Ready(());
        }
        *STASHED_WAKER
            .lock()
            .unwrap_or_else(std::sync::PoisonError::into_inner) = Some(cx.waker().clone());
        Poll::Pending
    }
}

pub async fn stash_waker_future() -> Result<()> {
    STASHED_POLLS.store(0, Ordering::SeqCst);
    STASHED_WOKEN.store(false, Ordering::SeqCst);
    StashWakerFuture.await;
    Ok(())
}

/// Wakes the most recently stashed waker (on the calling thread) and lets the future complete.
pub fn wake_stashed_waker() {
    STASHED_WOKEN.store(true, Ordering::SeqCst);
    let waker = STASHED_WAKER
        .lock()
        .unwrap_or_else(std::sync::PoisonError::into_inner)
        .take();
    if let Some(waker) = waker {
        waker.wake();
    }
}

pub fn stashed_future_poll_count() -> u64 {
    STASHED_POLLS.load(Ordering::SeqCst)
}
