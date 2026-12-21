// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

//! The Rust half of `io-context-test.c++` and `request-ops-test.c++`, which call these functions
//! inside and outside a request of a real worker.
//!
//! Those that take an `isolate` take the `v8::Isolate*` of the caller: locked by the calling
//! thread, with a context entered and a `v8::HandleScope` open.

use std::cell::Cell;
use std::cell::RefCell;
use std::future::Future;
use std::pin::Pin;
use std::sync::Mutex;
use std::sync::PoisonError;
use std::sync::atomic::AtomicBool;
use std::sync::atomic::AtomicU8;
use std::sync::atomic::AtomicU32;
use std::sync::atomic::AtomicU64;
use std::sync::atomic::AtomicUsize;
use std::sync::atomic::Ordering;
use std::time::UNIX_EPOCH;

use channel_interop::Fetcher;
use channel_interop::SubrequestChannel;
use execution_context::new_gate;
use execution_context::new_rust_execution_context;
use execution_context::open_gate;
use futures::FutureExt;
use futures::channel::oneshot;
use io_context::AwaitJs;
use io_context::IoContextRef;
use io_context::IoOwned;
use io_context::IoOwnedSpan;
use io_context::ReentryCallFuture;
use io_context::ReentryCallback;
use io_context::ReentryHold;
use io_context::ReentryTopUp;
use io_context::SpanBuilder;
use jsg::FromJS;
use jsg::ToJS;
use jsg::v8;
use kj_rs::LoopChecked;
use kj_rs::WeakOwner;
use kj_rs::WeakRef;

/// C++ receives an error as an exception whose description is the `jsg::Error`'s name and
/// message.
type Result<T> = std::io::Result<T>;

fn to_io(err: &jsg::Error) -> std::io::Error {
    std::io::Error::other(err.to_string())
}

#[cxx::bridge(namespace = "workerd::io_context::test")]
mod ffi {
    /// What the closure of the module `register_probe_module()` registers saw when it last ran.
    #[derive(Clone, Copy, Debug, PartialEq, Eq)]
    enum ProbeObservation {
        NotRun,
        NoRequest,
        Request,
    }

    #[namespace = "workerd::rust::jsg"]
    unsafe extern "C++" {
        include!("workerd/rust/jsg/ffi.h");
        include!("workerd/rust/jsg/v8.rs.h");

        type ModuleRegistry = jsg::v8::ffi::ModuleRegistry;
        type Isolate = jsg::v8::ffi::Isolate;
        type MaybeLocal = jsg::v8::ffi::MaybeLocal;
        type Local = jsg::v8::ffi::Local;
    }

    /// How the last `await_released()` ends once its future has a value.
    #[derive(Clone, Copy, Debug, PartialEq, Eq)]
    enum AwaitEnding {
        /// The callback succeeds.
        Succeed,
        /// The callback returns an error.
        Fail,
        /// The callback panics.
        PanicInCallback,
        /// The future panics, so the callback never runs.
        PanicInFuture,
    }

    /// What the callback of the last `await_released()` did.
    #[derive(Clone, Copy, Debug, PartialEq, Eq)]
    enum AwaitObservation {
        /// It has not run, and still exists.
        Pending,
        /// It ran.
        Ran,
        /// It was dropped without running.
        Dropped,
    }

    /// How the function that the last `run_in_wait_until()` runs ends.
    #[derive(Clone, Copy, Debug, PartialEq, Eq)]
    enum RunEnding {
        /// The function returns a future that succeeds.
        Succeed,
        /// The function fails with a JavaScript error.
        Throw,
        /// The function fails with a KJ exception.
        FailWithKj,
        /// The function throws a JavaScript exception, which stays pending, and then fails with a
        /// KJ exception.
        FailWithKjWhilePending,
        /// The function panics.
        PanicInFunction,
        /// The future that the function returns panics.
        PanicInFuture,
        /// The prelude throws a JavaScript exception, so the function never runs.
        PreludeThrows,
        /// The future that the function returns never completes.
        Pend,
    }

    /// What the value of the last `hold_teardown_probe()` has seen.
    #[derive(Clone, Copy, Debug, PartialEq, Eq)]
    enum TeardownProbeObservation {
        /// The function of the run that holds it has not run.
        NotHeld,
        /// Its waitUntil task holds it.
        Held,
        /// It was dropped while its weak reference was alive.
        DroppedAlive,
        /// It was dropped once its `IoContext` was gone.
        DroppedGone,
    }

    /// How the callback of the last `await_promise()` ends once its future has a value.
    #[derive(Clone, Copy, Debug, PartialEq, Eq)]
    enum PromiseEnding {
        /// The callback returns the value.
        Value,
        /// The callback returns a promise resolved with the value plus one.
        Promise,
        /// The callback returns an error.
        Fail,
        /// The callback calls a function that throws.
        Throw,
        /// The callback panics.
        PanicInCallback,
        /// The future panics, so the callback never runs.
        PanicInFuture,
        /// The future panics when it is dropped, after its output is taken or when it is
        /// cancelled.
        PanicDroppingFuture,
        /// The callback returns what calling the function `keep_js_function()` kept returns.
        CallJs,
        /// The callback terminates execution, then calls the function `keep_js_function()` kept:
        /// the termination takes effect when V8 next runs JavaScript, which calling a Rust
        /// function doesn't.
        Terminate,
    }

    /// How `await_js_start()` starts its wait.
    #[derive(Clone, Copy, Debug, PartialEq, Eq)]
    enum AwaitJsStart {
        /// Keeps the promise's resolver, for `settle_awaited_js()`.
        KeepResolver,
        /// Keeps nothing, so that the promise and its reactions are unreachable.
        DropResolver,
        /// Keeps the resolver, and races the wait with `cancel_awaited_js()`.
        Cancellable,
        /// Keeps the resolver, with a conversion that calls a function that throws a
        /// `RangeError`.
        MapThrows,
        /// Keeps the resolver, with a conversion that returns a `RangeError`.
        MapFails,
        /// Keeps the resolver, with a conversion that returns an internal error.
        MapFailsInternally,
        /// Keeps the resolver, and holds the wait outside the request, for
        /// `poll_held_awaited_js()`, so that it can outlive the `IoContext`.
        Held,
    }

    /// What `register_reaction()` registers with.
    #[derive(Clone, Copy, Debug, PartialEq, Eq)]
    enum ReactionKind {
        /// `IoContextRef::then()`.
        Then,
        /// `IoContextRef::catch()`.
        Catch,
        /// `IoContextRef::then_or_catch()`.
        ThenOrCatch,
    }

    /// The `UncaughtExceptionSource` that `log_uncaught_exception()` logs from.
    #[derive(Clone, Copy, Debug, PartialEq, Eq)]
    enum LogSource {
        Internal,
        InternalAsync,
    }

    /// What the function of a `make_reentry_callback()` callback does.
    #[derive(Clone, Copy, Debug, PartialEq, Eq)]
    enum ReentryBehavior {
        /// Calls the JavaScript function, and waits for its promise with `await_js()`, whose
        /// conversion takes a string.
        CallJs,
        /// Returns a future that is ready with "ready", without JavaScript.
        Ready,
        /// Returns a `RangeError`.
        Fail,
        /// Calls the JavaScript function, terminates execution, then calls it again.
        Terminate,
        /// Calls the JavaScript function, aborts the IoContext with a `RangeError`, which
        /// terminates execution, then calls the function again.
        Abort,
        /// Calls the JavaScript function, then panics.
        Panic,
    }

    #[namespace = "workerd::io_context"]
    unsafe extern "C++" {
        include!("workerd/io/io-context/ffi.h");

        type IncomingRequest = io_context::IncomingRequest;
        type RunPrelude = io_context::RunPrelude;
        type ExternalPusherImpl = io_context::ExternalPusherImpl;
    }

    #[namespace = "workerd::io_channels"]
    unsafe extern "C++" {
        include!("workerd/io/io-channels/ffi.h");
        type SubrequestChannel = io_channels::ffi::SubrequestChannel;
    }

    unsafe extern "C++" {
        include!("workerd/io/io-context/test-bridge.h");

        fn record_async_context(isolate: usize);
        fn record_await_context();
        fn record_drop_context();
        fn keep_channel(channel: KjRc<SubrequestChannel>);
        fn top_up_count() -> u32;
        fn new_run_prelude(throws: bool) -> KjOwn<RunPrelude>;
    }

    extern "Rust" {
        fn deliver_from_rust(request: Pin<&mut IncomingRequest>) -> Result<String>;
        unsafe fn await_and_record_async_context(isolate: usize) -> Result<()>;
        fn register_probe_module(registry: Pin<&mut ModuleRegistry>);
        fn register_failing_module(registry: Pin<&mut ModuleRegistry>);
        fn register_terminating_module(registry: Pin<&mut ModuleRegistry>);
        fn take_probe_observation() -> ProbeObservation;
        unsafe fn resolved_export_type(
            isolate: usize,
            specifier: &str,
            name: &str,
        ) -> Result<String>;
        unsafe fn resolve_leaves_termination(isolate: usize, specifier: &str) -> Result<bool>;
        unsafe fn await_released(isolate: usize, ending: AwaitEnding) -> Result<()>;
        fn run_in_wait_until(request: &IncomingRequest, ending: RunEnding) -> Result<()>;
        /// A run that `IncomingRequest::run()` started.
        type StartedRun;
        fn start_run_in_context(
            request: &IncomingRequest,
            ending: RunEnding,
        ) -> Result<Box<StartedRun>>;
        async fn wait_started_run(run: Box<StartedRun>) -> Result<()>;
        fn start_run_with_empty_prelude(request: &IncomingRequest) -> Result<Box<StartedRun>>;
        /// As `start_run_in_context()`, through `weak_ref`, outside the lock, with
        /// `IoContextWeakRef::run()`.
        fn start_run_through_weak_ref(
            weak_ref: &HeldIoContextWeakRef,
            ending: RunEnding,
        ) -> Result<Box<StartedRun>>;
        fn empty_prelude_handles() -> usize;
        /// An event that `IoContext::register_pending_event()` registered.
        type HeldPendingEvent;
        fn register_pending_event_of_request(
            request: &IncomingRequest,
        ) -> Result<Box<HeldPendingEvent>>;
        async fn drain_and_wait_from_rust(request: KjOwn<IncomingRequest>) -> Result<bool>;
        fn context_of_request(request: &IncomingRequest) -> usize;
        /// # Safety
        /// `request` must outlive the returned promise.
        async unsafe fn wait_for_output_locks_of_request<'a>(
            request: &'a IncomingRequest,
        ) -> Result<()>;
        fn run_observation() -> AwaitObservation;
        fn run_future_done() -> bool;
        fn run_future_dropped() -> bool;
        fn run_handle() -> f64;
        fn release_await(value: i32);
        fn release_await_from_thread(value: i32);
        fn await_observation() -> AwaitObservation;
        fn awaited_value() -> i32;
        fn awaited_future_dropped() -> bool;
        unsafe fn await_promise(isolate: usize, ending: PromiseEnding) -> Result<()>;
        unsafe fn await_value(isolate: usize, fail: bool) -> Result<()>;
        unsafe fn awaited_promise_outcome(isolate: usize) -> Result<String>;
        unsafe fn awaited_promise(isolate: usize) -> Result<usize>;
        unsafe fn keep_js_function(isolate: usize, function: usize);
        unsafe fn add_owned_value(isolate: usize) -> Result<()>;
        fn owned_value_dropped() -> bool;
        unsafe fn take_owned_value(isolate: usize) -> Result<bool>;
        fn drop_owned_handle();
        unsafe fn use_owned_value(isolate: usize) -> Result<i32>;
        unsafe fn register_reaction(
            isolate: usize,
            kind: ReactionKind,
            promise: Local,
            held: Local,
        ) -> Result<usize>;
        unsafe fn add_owned_span(isolate: usize) -> Result<()>;
        unsafe fn tag_owned_span(isolate: usize) -> Result<bool>;
        fn drop_owned_span_handle();
        unsafe fn record_trace_spans(isolate: usize) -> Result<()>;
        unsafe fn hold_trace_span(isolate: usize) -> Result<()>;
        fn drop_held_trace_span();
        unsafe fn await_in_user_trace_span(isolate: usize) -> Result<()>;
        unsafe fn await_after_detached_user_trace_span(isolate: usize) -> Result<()>;

        pub unsafe fn new_rust_execution_context(isolate: *mut Isolate) -> MaybeLocal;
        pub unsafe fn new_gate(isolate: *mut Isolate) -> MaybeLocal;
        fn open_gate() -> bool;
        unsafe fn request_ops_while_terminating(isolate: usize) -> Result<()>;

        unsafe fn await_js_start(isolate: usize, start: AwaitJsStart) -> Result<()>;
        unsafe fn settle_awaited_js(isolate: usize, fulfill: bool) -> Result<()>;
        unsafe fn reject_awaited_js(isolate: usize, reason: Local) -> Result<()>;
        unsafe fn abort_request(isolate: usize, reason: Local) -> Result<()>;
        fn forget_awaited_js_resolver();
        fn cancel_awaited_js() -> bool;
        fn awaited_js_outcome() -> String;
        fn awaited_js_map_runs() -> u32;
        fn awaited_js_detail_ids() -> Vec<u64>;
        fn take_awaited_js_error() -> Result<()>;
        fn poll_held_awaited_js() -> bool;

        unsafe fn composed_call_start(isolate: usize) -> Result<()>;
        unsafe fn settle_composed_call(isolate: usize, fulfill: bool) -> Result<()>;
        fn cancel_composed_call() -> bool;
        fn composed_call_report() -> String;
        fn forget_composed_resolver();
        unsafe fn log_uncaught_exception(
            isolate: usize,
            source: LogSource,
            exception: Local,
        ) -> Result<()>;

        unsafe fn has_current(isolate: usize) -> bool;
        unsafe fn now_nanos(isolate: usize) -> Result<i64>;
        fn now_in_current_request_nanos() -> Result<i64>;
        unsafe fn write_logfwdr(isolate: usize, channel: u32, message: &[u8]) -> Result<()>;
        unsafe fn write_logfwdr_without_output_gate(
            isolate: usize,
            channel: u32,
            message: &[u8],
        ) -> Result<()>;
        unsafe fn write_logfwdr_with(
            isolate: usize,
            channel: u32,
            message: &[u8],
            panic: bool,
        ) -> Result<()>;
        fn logfwdr_build_times() -> Vec<i64>;
        unsafe fn new_analytics_engine_request(isolate: usize) -> Result<()>;

        /// A `ReentryCallback`, as a crate that hands one to C++ wraps it.
        type HeldReentryCallback;
        unsafe fn make_reentry_callback(
            isolate: usize,
            behavior: ReentryBehavior,
            function: Local,
        ) -> Result<Box<HeldReentryCallback>>;
        async unsafe fn call_reentry_callback<'a>(
            callback: &'a HeldReentryCallback,
        ) -> Result<String>;
        async unsafe fn call_and_drop_reentry_callback(
            callback: Box<HeldReentryCallback>,
        ) -> Result<String>;
        fn reentry_function_runs() -> u32;
        fn reentry_function_dropped() -> bool;
        fn reentry_function_dropped_with_callback() -> bool;

        /// A `ReentryCallback` whose calls take an argument, made with
        /// `make_reentry_callback()` as `open` and `top_up` say.
        type HeldArgReentryCallback;
        unsafe fn make_arg_reentry_callback(
            isolate: usize,
            open: bool,
            top_up: bool,
        ) -> Result<Box<HeldArgReentryCallback>>;
        async unsafe fn call_arg_reentry_callback<'a>(
            callback: &'a HeldArgReentryCallback,
            arg: String,
        ) -> Result<String>;
        /// Calls the callback with `arg`, drops the call's future before it settles, and
        /// returns whether `arg` was dropped by then.
        fn cancel_arg_reentry_call(callback: &HeldArgReentryCallback, arg: String) -> bool;
        /// A call that `try_call_arg_reentry_callback()` started.
        type StartedArgReentryCall;
        /// `try_call_with(arg)`, which fails as the call fails before it starts.
        fn try_call_arg_reentry_callback(
            callback: &HeldArgReentryCallback,
            arg: String,
        ) -> Result<Box<StartedArgReentryCall>>;
        /// Waits for `call`, and returns its output, or the exception it failed with as it is.
        async fn wait_arg_reentry_call(call: Box<StartedArgReentryCall>) -> Result<String>;
        fn arg_reentry_function_runs() -> u32;
        fn arg_reentry_arg_drops() -> u32;
        fn arg_reentry_function_dropped() -> bool;

        /// An `IoContextWeakRef` taken in a request, which C++ holds outside the lock.
        type HeldIoContextWeakRef;
        unsafe fn take_io_context_weak_ref(isolate: usize) -> Result<Box<HeldIoContextWeakRef>>;
        unsafe fn current_has_output_gate(isolate: usize) -> Result<bool>;
        /// `IoContextRef::current()?.actor_id()`, or `"<none>"` for `None`.
        unsafe fn current_actor_id(isolate: usize) -> Result<String>;
        /// A clone of `IoContextRef::current()?.external_pusher()`, handed back to C++.
        unsafe fn current_external_pusher(isolate: usize) -> Result<KjRc<ExternalPusherImpl>>;
        fn io_context_weak_ref_alive(weak_ref: &HeldIoContextWeakRef) -> bool;
        /// `try_wait_for_output_locks()`, called when this function is: false at once if it
        /// returned `None`, otherwise true once the wait completes.
        ///
        /// # Safety
        /// The returned future borrows nothing; the lifetime is only for the bridge.
        async unsafe fn wait_for_output_locks_of_weak_ref<'a>(
            weak_ref: &'a HeldIoContextWeakRef,
        ) -> Result<bool>;
        /// `IoContextRef::current()?.run_in_wait_until()`, with a function that records the run
        /// (`run_observation()`) and its `IoContext`, then succeeds, throws or panics, as
        /// `ending` says. Ignores the task's failure if `ignore_failure`.
        unsafe fn run_in_wait_until_of_current(
            isolate: usize,
            ending: RunEnding,
            ignore_failure: bool,
        ) -> Result<()>;
        /// As `run_in_wait_until_of_current()`, through `weak_ref`, outside the lock. Returns
        /// whether it added the task.
        fn run_in_wait_until_through_weak_ref(
            weak_ref: &HeldIoContextWeakRef,
            ending: RunEnding,
            ignore_failure: bool,
        ) -> bool;
        /// Has a waitUntil task of `request` hold a value until the `IoContext` drops it, as a
        /// crate's value may be. Dropped, the value records whether `weak_ref` is alive
        /// (`teardown_probe_observation()`), calls `run_in_wait_until_through_weak_ref()` with
        /// `RunEnding::Succeed`, and starts a wait for output locks through `weak_ref`, which
        /// `take_teardown_probe_wait()` takes.
        fn hold_teardown_probe(
            request: &IncomingRequest,
            weak_ref: Box<HeldIoContextWeakRef>,
        ) -> Result<()>;
        fn teardown_probe_observation() -> TeardownProbeObservation;
        /// The wait the last `hold_teardown_probe()` value started when it was dropped, as
        /// `wait_for_output_locks_of_weak_ref()` returns it.
        async fn take_teardown_probe_wait() -> Result<bool>;

        /// A `ReentryCallback` whose output, a channel, is not `Send`.
        type HeldChannelReentryCallback;
        unsafe fn make_channel_reentry_callback(
            isolate: usize,
            function: Local,
        ) -> Result<Box<HeldChannelReentryCallback>>;
        async unsafe fn call_channel_reentry_callback<'a>(
            callback: &'a HeldChannelReentryCallback,
        ) -> Result<()>;
        fn channel_conversion_runs() -> u32;
        /// The id of the `IoContext` the conversion last got, or 0.
        fn channel_conversion_context() -> u64;

    }
}

/// The address of the `IoContext` of `request`, from `IncomingRequest::get_context()`.
fn context_of_request(request: &ffi::IncomingRequest) -> usize {
    std::ptr::from_ref(request.get_context()).addr()
}

/// `wait_for_output_locks()` on the `IoContext` of `request`, from
/// `IncomingRequest::get_context()`. It is called when this function is, and the returned future
/// fails with its exception, unchanged.
fn wait_for_output_locks_of_request(
    request: &ffi::IncomingRequest,
) -> impl Future<Output = std::result::Result<(), cxx::KjException>> + use<'_> {
    request.get_context().wait_for_output_locks()
}

/// An `IoContextWeakRef` that C++ holds, as a crate that keeps one past the lock would.
struct HeldIoContextWeakRef(io_context::IoContextWeakRef);

/// `IoContextRef::current()?.weak_ref()`.
unsafe fn take_io_context_weak_ref(isolate: usize) -> Result<Box<HeldIoContextWeakRef>> {
    // SAFETY: see the module documentation.
    jsg::callback_scope!(unsafe let lock, isolate as *mut v8::ffi::Isolate);
    let weak_ref = IoContextRef::current(lock)
        .and_then(|context| context.weak_ref())
        .map_err(|err| to_io(&err))?;
    Ok(Box::new(HeldIoContextWeakRef(weak_ref)))
}

/// `IoContextRef::current()?.has_output_gate()`.
unsafe fn current_has_output_gate(isolate: usize) -> Result<bool> {
    // SAFETY: see the module documentation.
    jsg::callback_scope!(unsafe let lock, isolate as *mut v8::ffi::Isolate);
    IoContextRef::current(lock)
        .and_then(|context| context.has_output_gate())
        .map_err(|err| to_io(&err))
}

unsafe fn current_actor_id(isolate: usize) -> Result<String> {
    // SAFETY: see the module documentation.
    jsg::callback_scope!(unsafe let lock, isolate as *mut v8::ffi::Isolate);
    let id = IoContextRef::current(lock)
        .and_then(|context| context.actor_id())
        .map_err(|err| to_io(&err))?;
    Ok(id.unwrap_or_else(|| "<none>".to_owned()))
}

unsafe fn current_external_pusher(
    isolate: usize,
) -> Result<kj_rs::KjRc<io_context::ExternalPusherImpl>> {
    // SAFETY: see the module documentation.
    jsg::callback_scope!(unsafe let lock, isolate as *mut v8::ffi::Isolate);
    let pusher = IoContextRef::current(lock)
        .and_then(|context| context.external_pusher())
        .map_err(|err| to_io(&err))?;
    let clone = pusher.clone();
    assert_eq!(clone.as_kj().get(), pusher.as_kj().get());
    Ok(clone.into_kj())
}

fn io_context_weak_ref_alive(weak_ref: &HeldIoContextWeakRef) -> bool {
    weak_ref.0.is_alive()
}

fn wait_for_output_locks_of_weak_ref(
    weak_ref: &HeldIoContextWeakRef,
) -> impl Future<Output = std::result::Result<bool, cxx::KjException>> + use<> {
    let wait = weak_ref.0.try_wait_for_output_locks();
    async move {
        match wait {
            Some(wait) => wait.await.map(|()| true),
            None => Ok(false),
        }
    }
}

unsafe fn run_in_wait_until_of_current(
    isolate: usize,
    ending: ffi::RunEnding,
    ignore_failure: bool,
) -> Result<()> {
    // SAFETY: see the module documentation.
    jsg::callback_scope!(unsafe let lock, isolate as *mut v8::ffi::Isolate);
    let function = wait_until_function(ending);
    IoContextRef::current(lock)
        .and_then(|context| {
            context.run_in_wait_until(
                c"run_in_wait_until test",
                wait_until_failure(ignore_failure),
                function,
            )
        })
        .map_err(|err| to_io(&err))
}

fn run_in_wait_until_through_weak_ref(
    weak_ref: &HeldIoContextWeakRef,
    ending: ffi::RunEnding,
    ignore_failure: bool,
) -> bool {
    weak_ref.0.run_in_wait_until(
        c"run_in_wait_until test",
        wait_until_failure(ignore_failure),
        wait_until_function(ending),
    )
}

fn wait_until_failure(ignore_failure: bool) -> io_context::WaitUntilFailure {
    if ignore_failure {
        io_context::WaitUntilFailure::Ignore
    } else {
        io_context::WaitUntilFailure::Report
    }
}

/// The function of `run_in_wait_until_of_current()` and `run_in_wait_until_through_weak_ref()`,
/// which resets the run's observation, so that `run_observation()` says whether it ran or was
/// dropped unrun.
fn wait_until_function(
    ending: ffi::RunEnding,
) -> impl for<'s> FnOnce(&mut jsg::Lock<'s>, &IoContextRef<'s>) -> jsg::Result<()> + Send + 'static
{
    RUN_OBSERVATION.store(ffi::AwaitObservation::Pending.repr, Ordering::SeqCst);
    let observer = RunDropObserver;
    move |_lock, _context| {
        let _observer = observer;
        ffi::record_await_context();
        RUN_OBSERVATION.store(ffi::AwaitObservation::Ran.repr, Ordering::SeqCst);
        match ending {
            ffi::RunEnding::Throw => Err(jsg::Error::new_type_error("the function threw")),
            ffi::RunEnding::PanicInFunction => panic!("the function panicked"),
            _ => Ok(()),
        }
    }
}

/// What the value of the last `hold_teardown_probe()` has seen, as a `TeardownProbeObservation`.
static TEARDOWN_PROBE_OBSERVATION: AtomicU8 =
    AtomicU8::new(ffi::TeardownProbeObservation::NotHeld.repr);

/// A wait for output locks, as `wait_for_output_locks_of_weak_ref()` returns it.
type OutputLocksWait = Pin<Box<dyn Future<Output = std::result::Result<bool, cxx::KjException>>>>;

thread_local! {
    /// The wait the value of the last `hold_teardown_probe()` started when it was dropped.
    static TEARDOWN_PROBE_WAIT: RefCell<Option<OutputLocksWait>> = const { RefCell::new(None) };
}

/// The value of `hold_teardown_probe()`, which uses its `IoContext` through a weak reference when
/// it is dropped.
struct TeardownProbe(Box<HeldIoContextWeakRef>);

impl Drop for TeardownProbe {
    fn drop(&mut self) {
        let observation = if self.0.0.is_alive() {
            ffi::TeardownProbeObservation::DroppedAlive
        } else {
            ffi::TeardownProbeObservation::DroppedGone
        };
        TEARDOWN_PROBE_OBSERVATION.store(observation.repr, Ordering::SeqCst);
        run_in_wait_until_through_weak_ref(&self.0, ffi::RunEnding::Succeed, false);
        let wait = wait_for_output_locks_of_weak_ref(&self.0);
        TEARDOWN_PROBE_WAIT.set(Some(Box::pin(wait)));
    }
}

fn hold_teardown_probe(
    request: &io_context::IncomingRequest,
    weak_ref: Box<HeldIoContextWeakRef>,
) -> Result<()> {
    TEARDOWN_PROBE_OBSERVATION.store(
        ffi::TeardownProbeObservation::NotHeld.repr,
        Ordering::SeqCst,
    );
    TEARDOWN_PROBE_WAIT.set(None);
    let probe = TeardownProbe(weak_ref);
    request
        .run_in_wait_until(
            io_context::RunPrelude::empty(c"teardown probe test"),
            move |_lock, _handles| {
                TEARDOWN_PROBE_OBSERVATION
                    .store(ffi::TeardownProbeObservation::Held.repr, Ordering::SeqCst);
                Ok(async move {
                    let _probe = probe;
                    std::future::pending().await
                })
            },
        )
        .map_err(|exception| std::io::Error::other(exception.to_string()))
}

fn teardown_probe_observation() -> ffi::TeardownProbeObservation {
    ffi::TeardownProbeObservation {
        repr: TEARDOWN_PROBE_OBSERVATION.load(Ordering::SeqCst),
    }
}

async fn take_teardown_probe_wait() -> std::result::Result<bool, cxx::KjException> {
    let wait = TEARDOWN_PROBE_WAIT
        .take()
        .expect("the value of hold_teardown_probe() has not been dropped");
    wait.await
}

/// Delivers `request` from Rust, as an event's code does, and returns the location it records as
/// where the request was delivered, as `kj::SourceLocation` prints it.
fn deliver_from_rust(request: Pin<&mut ffi::IncomingRequest>) -> Result<String> {
    let location = io_context::delivered_location!();
    request
        .delivered("test-event", location)
        .map_err(|err| std::io::Error::other(err.to_string()))?;
    Ok(format!(
        "{}:{}:{} in {}",
        location.file.to_string_lossy(),
        location.line,
        location.column,
        location.function.to_string_lossy()
    ))
}

/// In a request, terminates execution, then calls `IoContextRef::add_wait_until()` and
/// `IoContextRef::abort()` with a reason and without one, as Rust can after catching a termination,
/// and fails unless each fails with a pending error. C++ checks that the request was not aborted,
/// and cancels the termination.
unsafe fn request_ops_while_terminating(isolate: usize) -> Result<()> {
    // SAFETY: see the module documentation.
    jsg::callback_scope!(unsafe let lock, isolate as *mut v8::ffi::Isolate);
    let context = IoContextRef::current(lock).map_err(|err| to_io(&err))?;
    // Created before terminating, since V8 creates no objects while terminating.
    let promise = v8::PromiseResolver::new(lock)
        .map_err(|err| to_io(&err))?
        .promise();
    let reason = lock.null();
    let termination = lock.terminate_execution_now();
    assert!(termination.is_pending());

    let wait_until = context.add_wait_until(lock, promise);
    let abort_with_reason = context.abort(lock, Some(reason));
    let abort_without_reason = context.abort(lock, None);
    if wait_until.as_ref().is_err_and(jsg::Error::is_pending)
        && abort_with_reason.is_pending()
        && abort_without_reason.is_pending()
    {
        Ok(())
    } else {
        Err(std::io::Error::other(format!(
            "add_wait_until: {wait_until:?}, abort with a reason: {abort_with_reason:?}, abort \
             without one: {abort_without_reason:?}"
        )))
    }
}

/// Whether `IoContextRef::try_current()` finds a request.
unsafe fn has_current(isolate: usize) -> bool {
    // SAFETY: see the module documentation.
    jsg::callback_scope!(unsafe let lock, isolate as *mut v8::ffi::Isolate);
    IoContextRef::try_current(lock).is_some()
}

/// `IoContextRef::current()?.now()`, in nanoseconds since the Unix epoch.
unsafe fn now_nanos(isolate: usize) -> Result<i64> {
    // SAFETY: see the module documentation.
    jsg::callback_scope!(unsafe let lock, isolate as *mut v8::ffi::Isolate);
    let now = IoContextRef::current(lock)
        .and_then(|context| context.now())
        .map_err(|err| to_io(&err))?;
    let nanos = now
        .duration_since(UNIX_EPOCH)
        .map_err(std::io::Error::other)?
        .as_nanos();
    i64::try_from(nanos).map_err(std::io::Error::other)
}

/// `IoContextRef::now_in_current_request()`, in nanoseconds since the Unix epoch, failing outside a
/// request. Takes no isolate, since it needs no lock.
fn now_in_current_request_nanos() -> Result<i64> {
    let now = IoContextRef::now_in_current_request()
        .ok_or_else(|| std::io::Error::other("not in a request"))?;
    let nanos = now
        .duration_since(UNIX_EPOCH)
        .map_err(std::io::Error::other)?
        .as_nanos();
    i64::try_from(nanos).map_err(std::io::Error::other)
}

/// `IoContextRef::current()?.write_logfwdr(channel, message)`.
unsafe fn write_logfwdr(isolate: usize, channel: u32, message: &[u8]) -> Result<()> {
    // SAFETY: see the module documentation.
    jsg::callback_scope!(unsafe let lock, isolate as *mut v8::ffi::Isolate);
    IoContextRef::current(lock)
        .and_then(|context| context.write_logfwdr(channel, message))
        .map_err(|err| to_io(&err))
}

/// `IoContextRef::current()?.write_logfwdr_without_output_gate(channel, message)`.
unsafe fn write_logfwdr_without_output_gate(
    isolate: usize,
    channel: u32,
    message: &[u8],
) -> Result<()> {
    // SAFETY: see the module documentation.
    jsg::callback_scope!(unsafe let lock, isolate as *mut v8::ffi::Isolate);
    IoContextRef::current(lock)
        .and_then(|context| context.write_logfwdr_without_output_gate(channel, message))
        .map_err(|err| to_io(&err))
}

thread_local! {
    /// For each message that `write_logfwdr_with()` built, the request's clock as the build read
    /// it, in nanoseconds since the Unix epoch, or -1 if there was no current request.
    static LOGFWDR_BUILD_TIMES: RefCell<Vec<i64>> = const { RefCell::new(Vec::new()) };
}

/// `IoContextRef::current()?.write_logfwdr_with(channel, ...)`, building a copy of `message`, or
/// panicking if `panic` is set. Each build is recorded for `logfwdr_build_times()`.
unsafe fn write_logfwdr_with(
    isolate: usize,
    channel: u32,
    message: &[u8],
    panic: bool,
) -> Result<()> {
    // SAFETY: see the module documentation.
    jsg::callback_scope!(unsafe let lock, isolate as *mut v8::ffi::Isolate);
    let message = message.to_vec();
    let build = move || {
        let nanos = IoContextRef::now_in_current_request().map_or(-1, |now| {
            let nanos = now
                .duration_since(UNIX_EPOCH)
                .unwrap_or_default()
                .as_nanos();
            i64::try_from(nanos).unwrap_or(i64::MAX)
        });
        LOGFWDR_BUILD_TIMES.with_borrow_mut(|times| times.push(nanos));
        assert!(!panic, "the build was told to panic");
        message
    };
    IoContextRef::current(lock)
        .and_then(|context| context.write_logfwdr_with(channel, build))
        .map_err(|err| to_io(&err))
}

/// Takes what `write_logfwdr_with()` has recorded since this was last called.
fn logfwdr_build_times() -> Vec<i64> {
    LOGFWDR_BUILD_TIMES.take()
}

/// `IoContextRef::current()?.new_analytics_engine_request()`.
unsafe fn new_analytics_engine_request(isolate: usize) -> Result<()> {
    // SAFETY: see the module documentation.
    jsg::callback_scope!(unsafe let lock, isolate as *mut v8::ffi::Isolate);
    IoContextRef::current(lock)
        .and_then(|context| context.new_analytics_engine_request())
        .map_err(|err| to_io(&err))
}

thread_local! {
    static PROBE_OBSERVATION: Cell<ffi::ProbeObservation> =
        const { Cell::new(ffi::ProbeObservation::NotRun) };
}

/// The exports of `test:io-context-probe`, which has no members. It is in a module of its own
/// because the code `#[jsg_resource]` generates names `Result`, which this file redefines.
mod probe {
    #[jsg_macros::jsg_resource]
    pub struct Probe;

    #[jsg_macros::jsg_resource]
    impl Probe {}
}

/// Registers the internal module `test:io-context-probe`, whose closure records whether it sees a
/// request.
fn register_probe_module(registry: Pin<&mut ffi::ModuleRegistry>) {
    jsg::modules::add_builtin(
        registry,
        "test:io-context-probe",
        |lock| {
            let observation = if IoContextRef::try_current(lock).is_some() {
                ffi::ProbeObservation::Request
            } else {
                ffi::ProbeObservation::NoRequest
            };
            PROBE_OBSERVATION.with(|cell| cell.set(observation));
            Ok(jsg::Rc::new(lock, probe::Probe))
        },
        jsg::modules::ModuleType::Internal,
    );
}

/// Registers the internal module `test:io-context-failing`, whose callback returns an error.
fn register_failing_module(registry: Pin<&mut ffi::ModuleRegistry>) {
    jsg::modules::add_builtin(
        registry,
        "test:io-context-failing",
        |_lock| -> jsg::Result<jsg::Rc<probe::Probe>> {
            Err(jsg::Error::new_type_error("the module failed"))
        },
        jsg::modules::ModuleType::Internal,
    );
}

/// Registers the internal module `test:io-context-terminating`, whose callback terminates
/// execution.
fn register_terminating_module(registry: Pin<&mut ffi::ModuleRegistry>) {
    jsg::modules::add_builtin(
        registry,
        "test:io-context-terminating",
        |lock| -> jsg::Result<jsg::Rc<probe::Probe>> { Err(lock.terminate_execution_now()) },
        jsg::modules::ModuleType::Internal,
    );
}

/// What the probe module's closure saw when it last ran, which is then forgotten.
fn take_probe_observation() -> ffi::ProbeObservation {
    PROBE_OBSERVATION.with(|cell| cell.replace(ffi::ProbeObservation::NotRun))
}

/// Resolves `specifier` with `jsg_cpp::resolve_internal_module()`: `typeof` the namespace's
/// export `name`, `none` if there is no such module, or `threw: ` and what resolving threw.
unsafe fn resolved_export_type(isolate: usize, specifier: &str, name: &str) -> Result<String> {
    // SAFETY: see the module documentation.
    jsg::callback_scope!(unsafe let lock, isolate as *mut v8::ffi::Isolate);
    let outcome = lock
        .try_catch(|lock| {
            let Some(module) = jsg_cpp::resolve_internal_module(lock, specifier)? else {
                return Ok("none".to_owned());
            };
            Ok(module.get(lock, name)?.type_of(lock))
        })
        .map_err(|err| to_io(&err))?;
    match outcome {
        Ok(description) => Ok(description),
        Err(exception) => {
            let detail = exception
                .to_detail_string(lock)
                .map_err(|err| to_io(&err))?;
            Ok(format!("threw: {detail}"))
        }
    }
}

/// Resolves `specifier` with `jsg_cpp::resolve_internal_module()`: whether it failed with a
/// pending error and execution terminating, as for a module whose evaluation terminates. The
/// termination is left for the caller to cancel.
unsafe fn resolve_leaves_termination(isolate: usize, specifier: &str) -> Result<bool> {
    // SAFETY: see the module documentation.
    jsg::callback_scope!(unsafe let lock, isolate as *mut v8::ffi::Isolate);
    match jsg_cpp::resolve_internal_module(lock, specifier) {
        Ok(_) => Err(std::io::Error::other("the module resolved")),
        Err(err) => Ok(err.is_pending() && lock.is_execution_terminating()),
    }
}

/// What the callback of the last `await_released()` did, as an `AwaitObservation`.
static AWAIT_OBSERVATION: AtomicU8 = AtomicU8::new(ffi::AwaitObservation::Pending.repr);
static AWAITED_VALUE: Mutex<i32> = Mutex::new(0);
/// Whether the future of the last `await_released()` has been dropped.
static AWAITED_FUTURE_DROPPED: AtomicBool = AtomicBool::new(false);
/// What completes the future of the last `await_released()`.
static AWAIT_SENDER: Mutex<Option<oneshot::Sender<i32>>> = Mutex::new(None);

/// Sets the observation to `Dropped` when dropped while it is still `Pending`, that is, if the
/// callback holding it never ran.
struct CallbackDropObserver;

impl Drop for CallbackDropObserver {
    fn drop(&mut self) {
        let _ = AWAIT_OBSERVATION.compare_exchange(
            ffi::AwaitObservation::Pending.repr,
            ffi::AwaitObservation::Dropped.repr,
            Ordering::SeqCst,
            Ordering::SeqCst,
        );
    }
}

/// Sets `AWAITED_FUTURE_DROPPED` when dropped.
struct FutureDropObserver;

impl Drop for FutureDropObserver {
    fn drop(&mut self) {
        AWAITED_FUTURE_DROPPED.store(true, Ordering::SeqCst);
    }
}

/// In a request, awaits a value that `release_await()` or `release_await_from_thread()` sends,
/// with a callback that records the value and has C++ record the `IoContext` it runs in, then
/// ends as `ending` says.
unsafe fn await_released(isolate: usize, ending: ffi::AwaitEnding) -> Result<()> {
    AWAIT_OBSERVATION.store(ffi::AwaitObservation::Pending.repr, Ordering::SeqCst);
    AWAITED_FUTURE_DROPPED.store(false, Ordering::SeqCst);
    let (sender, receiver) = oneshot::channel();
    *AWAIT_SENDER.lock().unwrap_or_else(PoisonError::into_inner) = Some(sender);

    // SAFETY: see the module documentation.
    jsg::callback_scope!(unsafe let lock, isolate as *mut v8::ffi::Isolate);
    let future_observer = FutureDropObserver;
    let future = async move {
        let _observer = future_observer;
        let value = receiver.await.unwrap_or(-1);
        assert!(
            ending != ffi::AwaitEnding::PanicInFuture,
            "the future panicked"
        );
        value
    };
    let callback_observer = CallbackDropObserver;
    IoContextRef::current(lock)
        .and_then(|context| {
            context.await_io_and_run(future, move |_lock, value| {
                let _observer = callback_observer;
                ffi::record_await_context();
                *AWAITED_VALUE.lock().unwrap_or_else(PoisonError::into_inner) = value;
                AWAIT_OBSERVATION.store(ffi::AwaitObservation::Ran.repr, Ordering::SeqCst);
                match ending {
                    ffi::AwaitEnding::Fail => {
                        Err(jsg::Error::new_type_error("the callback failed"))
                    }
                    ffi::AwaitEnding::PanicInCallback => panic!("the callback panicked"),
                    _ => Ok(()),
                }
            })
        })
        .map_err(|err| to_io(&err))
}

/// What the function of the last `run_in_wait_until()` did, as an `AwaitObservation`.
static RUN_OBSERVATION: AtomicU8 = AtomicU8::new(ffi::AwaitObservation::Pending.repr);
/// Whether the future of the last `run_in_wait_until()` has completed.
static RUN_FUTURE_DONE: AtomicBool = AtomicBool::new(false);
/// Whether the future of the last run was dropped before it completed.
static RUN_FUTURE_DROPPED: AtomicBool = AtomicBool::new(false);
/// The number that the function of the last `run_in_wait_until()` received from its prelude.
static RUN_HANDLE: Mutex<f64> = Mutex::new(0.0);

/// Sets the run observation to `Dropped` when dropped while it is still `Pending`, that is, if the
/// function holding it never ran.
struct RunDropObserver;

impl Drop for RunDropObserver {
    fn drop(&mut self) {
        let _ = RUN_OBSERVATION.compare_exchange(
            ffi::AwaitObservation::Pending.repr,
            ffi::AwaitObservation::Dropped.repr,
            Ordering::SeqCst,
            Ordering::SeqCst,
        );
    }
}

/// Outside the lock, runs a function in a waitUntil task of `request` with
/// `io_context::IncomingRequest::run_in_wait_until()`, after a C++ prelude that returns the number
/// 42, or throws if `ending` says so. The function records that it ran, the number and the
/// `IoContext` it runs in, then ends as `ending` says.
fn run_in_wait_until(request: &io_context::IncomingRequest, ending: ffi::RunEnding) -> Result<()> {
    let prelude = start_run(ending);
    request
        .run_in_wait_until(prelude, run_function(ending))
        .map_err(|exception| std::io::Error::other(exception.to_string()))
}

/// The future of a run that `IncomingRequest::run()` started.
struct StartedRun(Pin<Box<dyn Future<Output = std::result::Result<(), cxx::KjException>>>>);

/// As `run_in_wait_until()`, with `io_context::IncomingRequest::run()`, which starts the run before
/// this returns. Fails as `IncomingRequest::run()` does when it is called.
fn start_run_in_context(
    request: &io_context::IncomingRequest,
    ending: ffi::RunEnding,
) -> Result<Box<StartedRun>> {
    let prelude = start_run(ending);
    let run = request
        .run(prelude, run_function(ending))
        .map_err(|exception| std::io::Error::other(exception.to_string()))?;
    Ok(Box::new(StartedRun(Box::pin(run))))
}

fn start_run_through_weak_ref(
    weak_ref: &HeldIoContextWeakRef,
    ending: ffi::RunEnding,
) -> Result<Box<StartedRun>> {
    let prelude = start_run(ending);
    let run = weak_ref
        .0
        .run(prelude, run_function(ending))
        .map_err(|exception| std::io::Error::other(exception.to_string()))?;
    Ok(Box::new(StartedRun(Box::pin(run))))
}

/// Completes once the function's future of `run` has, and fails as the run does.
async fn wait_started_run(run: Box<StartedRun>) -> Result<()> {
    run.0
        .await
        .map_err(|exception| std::io::Error::other(exception.to_string()))
}

/// How many handles the function of the last `start_run_with_empty_prelude()` received;
/// `usize::MAX` until it runs.
static EMPTY_PRELUDE_HANDLES: AtomicUsize = AtomicUsize::new(usize::MAX);

/// Starts a run with `RunPrelude::empty()`, whose function records how many handles it receives.
fn start_run_with_empty_prelude(request: &io_context::IncomingRequest) -> Result<Box<StartedRun>> {
    EMPTY_PRELUDE_HANDLES.store(usize::MAX, Ordering::SeqCst);
    let run = request
        .run(
            io_context::RunPrelude::empty(c"empty prelude test"),
            |_lock, handles| -> std::result::Result<RunFuture, io_context::RunError> {
                EMPTY_PRELUDE_HANDLES.store(handles.len(), Ordering::SeqCst);
                Ok(Box::pin(std::future::ready(Ok(()))))
            },
        )
        .map_err(|exception| std::io::Error::other(exception.to_string()))?;
    Ok(Box::new(StartedRun(Box::pin(run))))
}

fn empty_prelude_handles() -> usize {
    EMPTY_PRELUDE_HANDLES.load(Ordering::SeqCst)
}

/// What `register_pending_event_of_request()` returns: the event, registered until this is
/// dropped.
struct HeldPendingEvent(
    #[expect(dead_code, reason = "held for its drop")] kj_rs::KjOwn<io_context::PendingEvent>,
);

/// `IoContext::register_pending_event()` on the `IoContext` of `request`.
fn register_pending_event_of_request(
    request: &ffi::IncomingRequest,
) -> Result<Box<HeldPendingEvent>> {
    let event = request
        .get_context()
        .register_pending_event()
        .map_err(|exception| std::io::Error::other(exception.to_string()))?;
    Ok(Box::new(HeldPendingEvent(event)))
}

/// `IncomingRequest::drain_and_wait()`: whether the request's waitUntil outcome is `Ok`.
async fn drain_and_wait_from_rust(request: kj_rs::KjOwn<ffi::IncomingRequest>) -> Result<bool> {
    let outcome = io_context::IncomingRequest::drain_and_wait(request)
        .await
        .map_err(|exception| std::io::Error::other(exception.to_string()))?;
    Ok(outcome == io_context::EventOutcome::Ok)
}

/// Resets what the run records, and returns its prelude.
fn start_run(ending: ffi::RunEnding) -> kj_rs::KjOwn<ffi::RunPrelude> {
    RUN_OBSERVATION.store(ffi::AwaitObservation::Pending.repr, Ordering::SeqCst);
    RUN_FUTURE_DONE.store(false, Ordering::SeqCst);
    RUN_FUTURE_DROPPED.store(false, Ordering::SeqCst);
    *RUN_HANDLE.lock().unwrap_or_else(PoisonError::into_inner) = 0.0;
    ffi::new_run_prelude(ending == ffi::RunEnding::PreludeThrows)
}

/// The future that the function of a run returns.
/// The future of a run's function, `Send` as [`io_context::IoContextWeakRef::run`] requires.
type RunFuture = Pin<Box<dyn Future<Output = std::result::Result<(), cxx::KjException>> + Send>>;

/// The function of a run: see `run_in_wait_until()`.
fn run_function(
    ending: ffi::RunEnding,
) -> impl for<'s> FnOnce(
    &mut jsg::Lock<'s>,
    &[v8::Local<'s, v8::Value>],
) -> std::result::Result<RunFuture, io_context::RunError>
+ Send
+ 'static {
    let observer = RunDropObserver;
    move |lock, handles| {
        let _observer = observer;
        ffi::record_await_context();
        RUN_OBSERVATION.store(ffi::AwaitObservation::Ran.repr, Ordering::SeqCst);
        let [handle] = handles else {
            panic!("the prelude returned {} handles", handles.len())
        };
        *RUN_HANDLE.lock().unwrap_or_else(PoisonError::into_inner) = f64::from_js(lock, *handle)?;
        match ending {
            ffi::RunEnding::Throw => {
                return Err(jsg::Error::new_type_error("the function threw").into());
            }
            ffi::RunEnding::FailWithKj => {
                return Err(io_context::RunError::Kj(
                    kj::failed!("jsg.Error: the function failed").into(),
                ));
            }
            ffi::RunEnding::FailWithKjWhilePending => {
                lock.throw_exception(&jsg::Error::new_type_error("the pending exception"));
                return Err(io_context::RunError::Kj(
                    kj::failed!("jsg.Error: the dropped failure").into(),
                ));
            }
            ffi::RunEnding::PanicInFunction => panic!("the function panicked"),
            _ => {}
        }
        let future: RunFuture = Box::pin(async move {
            let dropped = RunFutureDropObserver;
            if ending == ffi::RunEnding::Pend {
                std::future::pending::<()>().await;
            }
            std::mem::forget(dropped);
            assert!(
                ending != ffi::RunEnding::PanicInFuture,
                "the future panicked"
            );
            RUN_FUTURE_DONE.store(true, Ordering::SeqCst);
            Ok(())
        });
        Ok(future)
    }
}

fn run_handle() -> f64 {
    *RUN_HANDLE.lock().unwrap_or_else(PoisonError::into_inner)
}

fn run_observation() -> ffi::AwaitObservation {
    ffi::AwaitObservation {
        repr: RUN_OBSERVATION.load(Ordering::SeqCst),
    }
}

fn run_future_done() -> bool {
    RUN_FUTURE_DONE.load(Ordering::SeqCst)
}

fn run_future_dropped() -> bool {
    RUN_FUTURE_DROPPED.load(Ordering::SeqCst)
}

/// Sets `RUN_FUTURE_DROPPED` when dropped, that is, if the future of a run holding it is dropped
/// while it waits; the future forgets it once the wait is over.
struct RunFutureDropObserver;

impl Drop for RunFutureDropObserver {
    fn drop(&mut self) {
        RUN_FUTURE_DROPPED.store(true, Ordering::SeqCst);
    }
}

thread_local! {
    /// The promise the last `await_promise()` or `await_value()` returned.
    static AWAITED_PROMISE: RefCell<Option<v8::Global<v8::Promise>>> = const { RefCell::new(None) };
    /// The function the last `keep_js_function()` kept, until a callback calls it.
    static JS_FUNCTION: RefCell<Option<v8::Global<v8::Function>>> = const { RefCell::new(None) };
}

/// A future that panics when it is dropped.
struct PanicOnDrop<F>(Pin<Box<F>>);

impl<F: Future> Future for PanicOnDrop<F> {
    type Output = F::Output;

    fn poll(
        mut self: Pin<&mut Self>,
        cx: &mut std::task::Context<'_>,
    ) -> std::task::Poll<F::Output> {
        self.0.as_mut().poll(cx)
    }
}

impl<F> Drop for PanicOnDrop<F> {
    fn drop(&mut self) {
        panic!("the future panicked when dropped");
    }
}

/// Starts waiting, as `await_released()` does, and returns a new oneshot receiver for the value.
/// Forgets the promise an earlier await kept, which may be of an earlier test's isolate.
fn new_await() -> oneshot::Receiver<i32> {
    AWAITED_PROMISE.with(|cell| cell.borrow_mut().take());
    AWAIT_OBSERVATION.store(ffi::AwaitObservation::Pending.repr, Ordering::SeqCst);
    AWAITED_FUTURE_DROPPED.store(false, Ordering::SeqCst);
    let (sender, receiver) = oneshot::channel();
    *AWAIT_SENDER.lock().unwrap_or_else(PoisonError::into_inner) = Some(sender);
    receiver
}

fn keep_promise<'s>(lock: &mut jsg::Lock<'s>, promise: v8::Local<'s, v8::Promise>) {
    let promise = promise.to_global(lock);
    AWAITED_PROMISE.with(|cell| *cell.borrow_mut() = Some(promise));
}

/// In a request, `IoContextRef::await_io()`s a value that `release_await()` or
/// `release_await_from_thread()` sends, then ends as `ending` says. `awaited_promise_outcome()`
/// tells how the promise it returned settled.
unsafe fn await_promise(isolate: usize, ending: ffi::PromiseEnding) -> Result<()> {
    let receiver = new_await();
    // SAFETY: see the module documentation.
    jsg::callback_scope!(unsafe let lock, isolate as *mut v8::ffi::Isolate);
    let future_observer = FutureDropObserver;
    let future = async move {
        let _observer = future_observer;
        let value = receiver.await.unwrap_or(-1);
        assert!(
            ending != ffi::PromiseEnding::PanicInFuture,
            "the future panicked"
        );
        value
    };
    let result = IoContextRef::current(lock).and_then(|context| {
        if ending == ffi::PromiseEnding::PanicDroppingFuture {
            start_await_io(lock, &context, PanicOnDrop(Box::pin(future)), ending)
        } else {
            start_await_io(lock, &context, future, ending)
        }
    });
    let promise = result.map_err(|err| to_io(&err))?;
    keep_promise(lock, promise);
    Ok(())
}

/// `context.await_io(lock, future, ..)` with a callback that ends as `ending` says.
fn start_await_io<'s, F>(
    lock: &mut jsg::Lock<'s>,
    context: &IoContextRef<'s>,
    future: F,
    ending: ffi::PromiseEnding,
) -> jsg::Result<v8::Local<'s, v8::Promise>>
where
    F: Future<Output = i32> + Send + 'static,
{
    let callback_observer = CallbackDropObserver;
    context.await_io(lock, future, move |lock, value| {
        let _observer = callback_observer;
        AWAIT_OBSERVATION.store(ffi::AwaitObservation::Ran.repr, Ordering::SeqCst);
        finish(lock, ending, value)
    })
}

fn finish<'t>(
    lock: &mut jsg::Lock<'t>,
    ending: ffi::PromiseEnding,
    value: i32,
) -> jsg::Result<v8::Local<'t, v8::Value>> {
    match ending {
        ffi::PromiseEnding::Promise => {
            let next = f64::from(value + 1).to_js(lock)?;
            Ok(v8::Promise::resolved(lock, next)?.into())
        }
        ffi::PromiseEnding::Fail => Err(jsg::Error::new_type_error("the callback failed")),
        ffi::PromiseEnding::Throw => {
            let thrower = v8::Function::new(lock, (), |_lock, (), _args| {
                Err(jsg::Error::new_range_error("thrown by JavaScript"))
            })?;
            thrower.call(lock, None, &[])
        }
        ffi::PromiseEnding::PanicInCallback => panic!("the callback panicked"),
        ffi::PromiseEnding::CallJs => take_js_function(lock).call(lock, None, &[]),
        ffi::PromiseEnding::Terminate => {
            let function = take_js_function(lock);
            lock.terminate_execution();
            function.call(lock, None, &[])
        }
        _ => f64::from(value).to_js(lock),
    }
}

/// In a request, `IoContextRef::await_io_value()`s a value that `release_await()` sends, which the
/// future returns, or fails with a `TypeError` if `fail` is set.
unsafe fn await_value(isolate: usize, fail: bool) -> Result<()> {
    let receiver = new_await();
    // SAFETY: see the module documentation.
    jsg::callback_scope!(unsafe let lock, isolate as *mut v8::ffi::Isolate);
    let future = async move {
        let value = receiver.await.unwrap_or(-1);
        if fail {
            Err(jsg::Error::new_type_error("the future failed"))
        } else {
            Ok(f64::from(value))
        }
    };
    let promise = IoContextRef::current(lock)
        .and_then(|context| context.await_io_value(lock, future))
        .map_err(|err| to_io(&err))?;
    keep_promise(lock, promise);
    Ok(())
}

/// How the promise the last `await_promise()` or `await_value()` returned has settled: "pending",
/// "fulfilled: <number>" or "rejected: <name>: <message>".
unsafe fn awaited_promise_outcome(isolate: usize) -> Result<String> {
    // SAFETY: see the module documentation.
    jsg::callback_scope!(unsafe let lock, isolate as *mut v8::ffi::Isolate);
    let promise = AWAITED_PROMISE.with(|cell| {
        cell.borrow()
            .as_ref()
            .map(|promise| promise.as_local(lock))
            .ok_or_else(|| std::io::Error::other("no promise has been awaited"))
    })?;
    let Some(result) = promise.result(lock) else {
        return Ok("pending".to_owned());
    };
    if promise.state() == v8::PromiseState::Fulfilled {
        let value = f64::from_js(lock, result).map_err(|err| to_io(&err))?;
        Ok(format!("fulfilled: {value}"))
    } else {
        let error = jsg::Error::from_js(lock, result).map_err(|err| to_io(&err))?;
        Ok(format!("rejected: {error}"))
    }
}

/// The promise the last `await_promise()` or `await_value()` returned, as a `v8::Local` in the
/// caller's `HandleScope`.
unsafe fn awaited_promise(isolate: usize) -> Result<usize> {
    // SAFETY: see the module documentation.
    jsg::callback_scope!(unsafe let lock, isolate as *mut v8::ffi::Isolate);
    let promise = AWAITED_PROMISE.with(|cell| {
        cell.borrow()
            .as_ref()
            .map(|promise| promise.as_local(lock))
            .ok_or_else(|| std::io::Error::other("no promise has been awaited"))
    })?;
    // SAFETY: the handle is the caller's to use in its `HandleScope`, which outlives this call.
    Ok(unsafe { promise.into_ffi() }.ptr)
}

/// Keeps `function`, a `v8::Local<v8::Function>` in the caller's `HandleScope`, for the callback
/// of an `await_promise()` that calls it.
unsafe fn keep_js_function(isolate: usize, function: usize) {
    // SAFETY: see the module documentation.
    jsg::callback_scope!(unsafe let lock, isolate as *mut v8::ffi::Isolate);
    // SAFETY: the caller passes a function handle in its `HandleScope`.
    let function: v8::Local<'_, v8::Function> =
        unsafe { v8::Local::from_ffi(v8::ffi::Local { ptr: function }) };
    let function = function.to_global(lock);
    JS_FUNCTION.with(|cell| *cell.borrow_mut() = Some(function));
}

fn take_js_function<'t>(lock: &mut jsg::Lock<'t>) -> v8::Local<'t, v8::Function> {
    JS_FUNCTION
        .with(|cell| cell.borrow_mut().take())
        .expect("keep_js_function() has not been called")
        .as_local(lock)
}

fn take_await_sender() -> oneshot::Sender<i32> {
    AWAIT_SENDER
        .lock()
        .unwrap_or_else(PoisonError::into_inner)
        .take()
        .expect("await_released() has not been called, or was already released")
}

/// Completes the future of the last `await_released()` with `value`, on this thread.
fn release_await(value: i32) {
    let _ = take_await_sender().send(value);
}

/// Completes the future of the last `await_released()` with `value`, on a new thread.
fn release_await_from_thread(value: i32) {
    let sender = take_await_sender();
    std::thread::spawn(move || {
        let _ = sender.send(value);
    });
}

fn await_observation() -> ffi::AwaitObservation {
    ffi::AwaitObservation {
        repr: AWAIT_OBSERVATION.load(Ordering::SeqCst),
    }
}

fn awaited_value() -> i32 {
    *AWAITED_VALUE.lock().unwrap_or_else(PoisonError::into_inner)
}

fn awaited_future_dropped() -> bool {
    AWAITED_FUTURE_DROPPED.load(Ordering::SeqCst)
}

thread_local! {
    static OWNED: RefCell<Option<IoOwned<DropFlag>>> = const { RefCell::new(None) };
    static OWNED_SPAN: RefCell<Option<IoOwnedSpan>> = const { RefCell::new(None) };
    static HELD_SPAN: RefCell<Option<SpanBuilder>> = const { RefCell::new(None) };
}

static OWNED_DROPPED: AtomicBool = AtomicBool::new(false);

/// Sets `OWNED_DROPPED` when dropped, and counts its uses.
#[jsg_macros::jsg_traced]
struct DropFlag {
    uses: i32,
}

impl Drop for DropFlag {
    fn drop(&mut self) {
        OWNED_DROPPED.store(true, Ordering::SeqCst);
    }
}

/// Gives the current request a value, whose handle this thread keeps.
unsafe fn add_owned_value(isolate: usize) -> Result<()> {
    OWNED_DROPPED.store(false, Ordering::SeqCst);
    // SAFETY: see the module documentation.
    jsg::callback_scope!(unsafe let lock, isolate as *mut v8::ffi::Isolate);
    let owned = IoContextRef::current(lock)
        .and_then(|context| context.add_object(DropFlag { uses: 0 }))
        .map_err(|err| to_io(&err))?;
    OWNED.with(|cell| *cell.borrow_mut() = Some(owned));
    Ok(())
}

/// Whether the value `add_owned_value()` gave its request has been dropped.
fn owned_value_dropped() -> bool {
    OWNED_DROPPED.load(Ordering::SeqCst)
}

/// Takes the value `add_owned_value()` gave its request and drops it, keeping the handle; false
/// if it was already taken.
unsafe fn take_owned_value(isolate: usize) -> Result<bool> {
    // SAFETY: see the module documentation.
    jsg::callback_scope!(unsafe let lock, isolate as *mut v8::ffi::Isolate);
    OWNED.with(|cell| {
        let owned = cell.borrow();
        let owned = owned
            .as_ref()
            .ok_or_else(|| std::io::Error::other("add_owned_value() has not been called"))?;
        Ok(owned.take(lock).map_err(|err| to_io(&err))?.is_some())
    })
}

/// Drops the handle `add_owned_value()` kept, without taking its value.
fn drop_owned_handle() {
    OWNED.with(|cell| cell.borrow_mut().take());
}

/// Uses the value `add_owned_value()` gave its request, in place, and returns how many times it
/// has been used, or -1 if it was taken.
unsafe fn use_owned_value(isolate: usize) -> Result<i32> {
    // SAFETY: see the module documentation.
    jsg::callback_scope!(unsafe let lock, isolate as *mut v8::ffi::Isolate);
    OWNED.with(|cell| {
        let owned = cell.borrow();
        let owned = owned
            .as_ref()
            .ok_or_else(|| std::io::Error::other("add_owned_value() has not been called"))?;
        let uses = owned
            .with(lock, |flag| {
                flag.uses += 1;
                flag.uses
            })
            .map_err(|err| to_io(&err))?;
        Ok(uses.unwrap_or(-1))
    })
}

/// The data of the reactions `register_reaction()` registers: a value they return, which only
/// they hold, so the garbage collector keeps it only by tracing them. Dropping it records the
/// `IoContext` that is current then.
struct HeldValue(v8::TracedGlobal<v8::Value>);

impl Drop for HeldValue {
    fn drop(&mut self) {
        ffi::record_drop_context();
    }
}

impl jsg::Traced for HeldValue {
    fn trace(&self, visitor: &mut v8::GcVisitor) {
        self.0.trace(visitor);
    }
}

/// In a request, registers reactions on `promise`, a promise in the caller's `HandleScope`, with
/// `IoContextRef::then()`, `catch()` or `then_or_catch()` as `kind` says, and returns the promise
/// they return, in that scope. Their data holds `held`, a value in that scope. Each reaction
/// records the `IoContext` it runs in, as C++ sees it, and checks that the one it gets can be
/// used. The fulfillment reaction returns `held`; the rejection reaction returns "caught".
unsafe fn register_reaction(
    isolate: usize,
    kind: ffi::ReactionKind,
    promise: v8::ffi::Local,
    held: v8::ffi::Local,
) -> Result<usize> {
    fn on_fulfilled<'a>(
        lock: &mut jsg::Lock<'a>,
        context: &IoContextRef<'a>,
        held: &HeldValue,
        _value: v8::Local<'a, v8::Value>,
    ) -> jsg::Result<v8::Local<'a, v8::Value>> {
        ffi::record_await_context();
        context.now()?;
        Ok(held.0.as_local(lock))
    }
    fn on_rejected<'a>(
        lock: &mut jsg::Lock<'a>,
        context: &IoContextRef<'a>,
        _held: &HeldValue,
        _exception: v8::Local<'a, v8::Value>,
    ) -> jsg::Result<v8::Local<'a, v8::Value>> {
        ffi::record_await_context();
        context.now()?;
        "caught".to_owned().to_js(lock)
    }

    // SAFETY: see the module documentation.
    jsg::callback_scope!(unsafe let lock, isolate as *mut v8::ffi::Isolate);
    // SAFETY: C++ passes a promise handle and a value handle of the scope `lock` stands for.
    let (promise, held) = unsafe {
        (
            v8::Local::<v8::Promise>::from_ffi(promise),
            v8::Local::<v8::Value>::from_ffi(held),
        )
    };
    let held = HeldValue(held.to_traced_global(lock));
    let returned = IoContextRef::current(lock)
        .and_then(|context| match kind {
            ffi::ReactionKind::Then => context.then(lock, promise, held, on_fulfilled),
            ffi::ReactionKind::Catch => context.catch(lock, promise, held, on_rejected),
            ffi::ReactionKind::ThenOrCatch => {
                context.then_or_catch(lock, promise, held, on_fulfilled, on_rejected)
            }
            _ => unreachable!(),
        })
        .map_err(|err| to_io(&err))?;
    // SAFETY: the handle is the caller's to use in its `HandleScope`, which outlives this call.
    Ok(unsafe { returned.into_ffi() }.ptr)
}

/// In a request, starts the span `owned_span` and gives it to the request, keeping the handle
/// on this thread.
unsafe fn add_owned_span(isolate: usize) -> Result<()> {
    // SAFETY: see the module documentation.
    jsg::callback_scope!(unsafe let lock, isolate as *mut v8::ffi::Isolate);
    let owned = IoContextRef::current(lock)
        .and_then(|context| {
            let span = context.make_trace_span(c"owned_span")?;
            context.add_span(span)
        })
        .map_err(|err| to_io(&err))?;
    OWNED_SPAN.with(|cell| *cell.borrow_mut() = Some(owned));
    Ok(())
}

/// Tags the span `add_owned_span()` gave its request with `tagged=bool:true`; false if it was
/// taken.
unsafe fn tag_owned_span(isolate: usize) -> Result<bool> {
    // SAFETY: see the module documentation.
    jsg::callback_scope!(unsafe let lock, isolate as *mut v8::ffi::Isolate);
    OWNED_SPAN.with(|cell| {
        let owned = cell.borrow();
        let owned = owned
            .as_ref()
            .ok_or_else(|| std::io::Error::other("add_owned_span() has not been called"))?;
        let tagged = owned
            .with(lock, |span| span.set_tag(c"tagged", true))
            .map_err(|err| to_io(&err))?;
        Ok(tagged.is_some())
    })
}

/// Drops the handle `add_owned_span()` kept.
fn drop_owned_span_handle() {
    OWNED_SPAN.with(|cell| cell.borrow_mut().take());
}

/// In a request, makes the spans `io-context-test.c++` expects, with a tag of each kind, and ends
/// them.
unsafe fn record_trace_spans(isolate: usize) -> Result<()> {
    // SAFETY: see the module documentation.
    jsg::callback_scope!(unsafe let lock, isolate as *mut v8::ffi::Isolate);
    let context = IoContextRef::current(lock).map_err(|err| to_io(&err))?;
    let mut span = context
        .make_trace_span(c"rust_span")
        .map_err(|err| to_io(&err))?;
    span.set_tag(c"bool", true);
    span.set_tag(c"int", 42);
    span.set_tag(c"float", 1.5);
    let dynamic = String::from("dynamic");
    span.set_tag(c"str", &dynamic);
    span.set_tag(c"literal", c"literal");
    let mut child = span.new_child(c"rust_child");
    child.set_tag(c"unsigned", 2_u32);
    let mut user = context
        .make_user_trace_span(c"rust_user_span")
        .map_err(|err| to_io(&err))?;
    user.set_tag(c"bool", false);
    user.set_tag(c"int", 7_i64);
    user.set_tag(c"float", 0.5);
    user.set_tag(c"str", "user");
    user.set_tag(c"literal", c"user_literal");
    Ok(())
}

/// In a request, starts a span that this thread keeps until `drop_held_trace_span()`.
unsafe fn hold_trace_span(isolate: usize) -> Result<()> {
    // SAFETY: see the module documentation.
    jsg::callback_scope!(unsafe let lock, isolate as *mut v8::ffi::Isolate);
    let span = IoContextRef::current(lock)
        .and_then(|context| context.make_trace_span(c"held_span"))
        .map_err(|err| to_io(&err))?;
    HELD_SPAN.with(|cell| *cell.borrow_mut() = Some(span));
    Ok(())
}

/// Drops the span `hold_trace_span()` started.
fn drop_held_trace_span() {
    HELD_SPAN.with(|cell| cell.borrow_mut().take());
}

/// In a request, starts a user trace span, then awaits a future that is already complete, ending
/// the span in the callback.
unsafe fn await_in_user_trace_span(isolate: usize) -> Result<()> {
    // SAFETY: see the module documentation.
    jsg::callback_scope!(unsafe let lock, isolate as *mut v8::ffi::Isolate);
    IoContextRef::current(lock)
        .and_then(|context| {
            let span = context.make_user_trace_span(c"rust_operation")?;
            context.await_io_and_run(std::future::ready(()), move |_lock, ()| {
                drop(span);
                Ok(())
            })
        })
        .map_err(|err| to_io(&err))
}

/// In a request, starts a user trace span and detaches it from async tracing, then awaits a future
/// that is already complete, ending the span in the callback.
unsafe fn await_after_detached_user_trace_span(isolate: usize) -> Result<()> {
    // SAFETY: see the module documentation.
    jsg::callback_scope!(unsafe let lock, isolate as *mut v8::ffi::Isolate);
    IoContextRef::current(lock)
        .and_then(|context| {
            let mut span = context.make_user_trace_span(c"rust_detached")?;
            span.detach_async();
            context.await_io_and_run(std::future::ready(()), move |_lock, ()| {
                drop(span);
                Ok(())
            })
        })
        .map_err(|err| to_io(&err))
}

/// In a request, awaits a future that is already complete, and from its callback has C++ record
/// the async context frame that is current.
unsafe fn await_and_record_async_context(isolate: usize) -> Result<()> {
    // SAFETY: see the module documentation.
    jsg::callback_scope!(unsafe let lock, isolate as *mut v8::ffi::Isolate);
    IoContextRef::current(lock)
        .and_then(|context| {
            context.await_io_and_run(std::future::ready(()), move |_lock, ()| {
                ffi::record_async_context(isolate);
                Ok(())
            })
        })
        .map_err(|err| to_io(&err))
}

thread_local! {
    /// The resolver of the promise the last `await_js_start()` waits for, if it kept it.
    static AWAITED_JS_RESOLVER: RefCell<Option<v8::Global<v8::PromiseResolver>>> =
        const { RefCell::new(None) };
}

/// How the wait of the last `await_js_start()` ended: "pending" until it does.
static AWAITED_JS_OUTCOME: Mutex<String> = Mutex::new(String::new());
/// How many times the conversion of the last `await_js_start()` ran.
static AWAITED_JS_MAP_RUNS: AtomicU32 = AtomicU32::new(0);
/// The exception the wait of the last `await_js_start()` failed with, if it failed.
static AWAITED_JS_ERROR: Mutex<Option<cxx::KjException>> = Mutex::new(None);
/// What cancels the wait of the last `await_js_start(Cancellable)`.
static AWAITED_JS_CANCEL: Mutex<Option<oneshot::Sender<()>>> = Mutex::new(None);
/// The wait of the last `await_js_start(Held)`, until `poll_held_awaited_js()` finds it ended.
static AWAITED_JS_HELD: Mutex<Option<AwaitJs<f64>>> = Mutex::new(None);

fn set_awaited_js_outcome(outcome: String) {
    *AWAITED_JS_OUTCOME
        .lock()
        .unwrap_or_else(PoisonError::into_inner) = outcome;
}

/// Records the exception the wait failed with, if it did, and returns how the wait ended.
fn record_awaited_js(result: std::result::Result<f64, cxx::KjException>) -> String {
    match result {
        Ok(value) => format!("fulfilled: {value}"),
        Err(err) => {
            let outcome = format!("rejected: {}", err.what());
            *AWAITED_JS_ERROR
                .lock()
                .unwrap_or_else(PoisonError::into_inner) = Some(err);
            outcome
        }
    }
}

/// The conversion of `await_js_start()`'s wait, which counts its runs.
fn count_and_convert<'a>(
    lock: &mut jsg::Lock<'a>,
    value: v8::Local<'a, v8::Value>,
) -> jsg::Result<f64> {
    AWAITED_JS_MAP_RUNS.fetch_add(1, Ordering::SeqCst);
    f64::from_js(lock, value)
}

/// The conversion of `await_js_start(MapThrows)`'s wait: calls a function that throws.
fn count_and_throw<'a>(
    lock: &mut jsg::Lock<'a>,
    _value: v8::Local<'a, v8::Value>,
) -> jsg::Result<f64> {
    AWAITED_JS_MAP_RUNS.fetch_add(1, Ordering::SeqCst);
    let thrower = v8::Function::new(lock, (), |_lock, (), _args| {
        Err(jsg::Error::new_range_error("thrown by JavaScript"))
    })?;
    thrower.call(lock, None, &[])?;
    unreachable!("the function throws")
}

/// The conversion of `await_js_start(MapFails)`'s wait.
fn count_and_fail<'a>(
    _lock: &mut jsg::Lock<'a>,
    _value: v8::Local<'a, v8::Value>,
) -> jsg::Result<f64> {
    AWAITED_JS_MAP_RUNS.fetch_add(1, Ordering::SeqCst);
    Err(jsg::Error::new_range_error("the conversion failed"))
}

/// The conversion of `await_js_start(MapFailsInternally)`'s wait.
fn count_and_fail_internally<'a>(
    _lock: &mut jsg::Lock<'a>,
    _value: v8::Local<'a, v8::Value>,
) -> jsg::Result<f64> {
    AWAITED_JS_MAP_RUNS.fetch_add(1, Ordering::SeqCst);
    Err(jsg::Error::new_internal_error(
        "the conversion failed internally",
    ))
}

/// In a request, `IoContextRef::await_js()`s a new promise as `start` says, and records how the
/// wait ends from the future that an `await_io_and_run()` waits for, so that it is recorded even
/// once the request is aborted, when the callback no longer runs.
unsafe fn await_js_start(isolate: usize, start: ffi::AwaitJsStart) -> Result<()> {
    set_awaited_js_outcome("pending".to_owned());
    AWAITED_JS_MAP_RUNS.store(0, Ordering::SeqCst);
    AWAITED_JS_ERROR
        .lock()
        .unwrap_or_else(PoisonError::into_inner)
        .take();
    AWAITED_JS_HELD
        .lock()
        .unwrap_or_else(PoisonError::into_inner)
        .take();
    AWAITED_JS_RESOLVER.with(|cell| cell.borrow_mut().take());
    let (cancel, cancelled) = oneshot::channel::<()>();
    // Without `Cancellable`, the future holds the sender, so that the wait is never cancelled.
    let held_cancel = if start == ffi::AwaitJsStart::Cancellable {
        *AWAITED_JS_CANCEL
            .lock()
            .unwrap_or_else(PoisonError::into_inner) = Some(cancel);
        None
    } else {
        Some(cancel)
    };

    // SAFETY: see the module documentation.
    jsg::callback_scope!(unsafe let lock, isolate as *mut v8::ffi::Isolate);
    let context = IoContextRef::current(lock).map_err(|err| to_io(&err))?;
    let resolver = v8::PromiseResolver::new(lock).map_err(|err| to_io(&err))?;
    let promise = resolver.promise();
    let wait = match start {
        ffi::AwaitJsStart::MapThrows => context.await_js(lock, promise, count_and_throw),
        ffi::AwaitJsStart::MapFails => context.await_js(lock, promise, count_and_fail),
        ffi::AwaitJsStart::MapFailsInternally => {
            context.await_js(lock, promise, count_and_fail_internally)
        }
        _ => context.await_js(lock, promise, count_and_convert),
    }
    .map_err(|err| to_io(&err))?;
    if start != ffi::AwaitJsStart::DropResolver {
        let resolver = resolver.to_global(lock);
        AWAITED_JS_RESOLVER.with(|cell| *cell.borrow_mut() = Some(resolver));
    }
    if start == ffi::AwaitJsStart::Held {
        *AWAITED_JS_HELD
            .lock()
            .unwrap_or_else(PoisonError::into_inner) = Some(wait);
        return Ok(());
    }
    let future = async move {
        let _held_cancel = held_cancel;
        let outcome = match futures::future::select(wait, cancelled).await {
            futures::future::Either::Left((result, _)) => record_awaited_js(result),
            futures::future::Either::Right(_) => "cancelled".to_owned(),
        };
        set_awaited_js_outcome(outcome);
    };
    context
        .await_io_and_run(future, |_lock, ()| Ok(()))
        .map_err(|err| to_io(&err))
}

/// In a request, aborts it as `ctx.abort(reason)` does, through `IoContextRef::abort()`, with
/// `reason`, a handle in the caller's scope, and fails unless that leaves the termination pending,
/// for C++ to cancel.
unsafe fn abort_request(isolate: usize, reason: v8::ffi::Local) -> Result<()> {
    // SAFETY: see the module documentation.
    jsg::callback_scope!(unsafe let lock, isolate as *mut v8::ffi::Isolate);
    // SAFETY: C++ passes a handle of the scope `lock` stands for.
    let reason = unsafe { v8::Local::<v8::Value>::from_ffi(reason) };
    let context = IoContextRef::current(lock).map_err(|err| to_io(&err))?;
    let termination = context.abort(lock, Some(reason));
    if termination.is_pending() {
        Ok(())
    } else {
        Err(to_io(&termination))
    }
}

/// Fulfills the promise of the last `await_js_start()` with 42, or rejects it with a
/// `TypeError`, from the request this is called in.
unsafe fn settle_awaited_js(isolate: usize, fulfill: bool) -> Result<()> {
    // SAFETY: see the module documentation.
    jsg::callback_scope!(unsafe let lock, isolate as *mut v8::ffi::Isolate);
    let resolver = AWAITED_JS_RESOLVER
        .with(|cell| cell.borrow_mut().take())
        .ok_or_else(|| std::io::Error::other("await_js_start() kept no resolver"))?
        .as_local(lock);
    if fulfill {
        let value = 42.0_f64.to_js(lock).map_err(|err| to_io(&err))?;
        resolver.resolve(lock, value)
    } else {
        let reason = lock
            .exception(&jsg::Error::new_type_error("boom"))
            .map_err(|err| to_io(&err))?;
        resolver.reject(lock, reason)
    }
    .map_err(|err| to_io(&err))
}

/// Rejects the promise of the last `await_js_start()` with `reason`, a handle in the caller's
/// scope.
unsafe fn reject_awaited_js(isolate: usize, reason: v8::ffi::Local) -> Result<()> {
    // SAFETY: see the module documentation.
    jsg::callback_scope!(unsafe let lock, isolate as *mut v8::ffi::Isolate);
    // SAFETY: C++ passes a handle of the scope `lock` stands for.
    let reason = unsafe { v8::Local::<v8::Value>::from_ffi(reason) };
    AWAITED_JS_RESOLVER
        .with(|cell| cell.borrow_mut().take())
        .ok_or_else(|| std::io::Error::other("await_js_start() kept no resolver"))?
        .as_local(lock)
        .reject(lock, reason)
        .map_err(|err| to_io(&err))
}

/// Drops the resolver the last `await_js_start()` kept.
fn forget_awaited_js_resolver() {
    AWAITED_JS_RESOLVER.with(|cell| cell.borrow_mut().take());
}

/// Cancels the wait of the last `await_js_start(Cancellable)`; false if there was none.
fn cancel_awaited_js() -> bool {
    AWAITED_JS_CANCEL
        .lock()
        .unwrap_or_else(PoisonError::into_inner)
        .take()
        .is_some_and(|cancel| cancel.send(()).is_ok())
}

fn awaited_js_outcome() -> String {
    AWAITED_JS_OUTCOME
        .lock()
        .unwrap_or_else(PoisonError::into_inner)
        .clone()
}

fn awaited_js_map_runs() -> u32 {
    AWAITED_JS_MAP_RUNS.load(Ordering::SeqCst)
}

fn awaited_js_detail_ids() -> Vec<u64> {
    AWAITED_JS_ERROR
        .lock()
        .unwrap_or_else(PoisonError::into_inner)
        .as_ref()
        .and_then(cxx::KjException::details)
        .map_or_default(|details| details.iter().map(|(id, _)| *id).collect())
}

/// Takes the exception the wait of the last `await_js_start()` failed with and fails with it,
/// which C++ receives as that exception, or succeeds if it has not failed.
fn take_awaited_js_error() -> std::result::Result<(), cxx::KjException> {
    AWAITED_JS_ERROR
        .lock()
        .unwrap_or_else(PoisonError::into_inner)
        .take()
        .map_or(Ok(()), Err)
}

/// Polls the wait of the last `await_js_start(Held)` once, and, if it has ended, records how, as
/// for the other waits, and returns true.
fn poll_held_awaited_js() -> bool {
    let mut held = AWAITED_JS_HELD
        .lock()
        .unwrap_or_else(PoisonError::into_inner);
    let Some(result) = held.as_mut().and_then(FutureExt::now_or_never) else {
        return false;
    };
    held.take();
    drop(held);
    set_awaited_js_outcome(record_awaited_js(result));
    true
}

/// In a request, `IoContextRef::log_uncaught_exception()`s `exception`, a handle in the caller's
/// scope, as from `source`.
unsafe fn log_uncaught_exception(
    isolate: usize,
    source: ffi::LogSource,
    exception: v8::ffi::Local,
) -> Result<()> {
    let source = if source == ffi::LogSource::Internal {
        io_context::UncaughtExceptionSource::Internal
    } else {
        io_context::UncaughtExceptionSource::InternalAsync
    };
    // SAFETY: see the module documentation.
    jsg::callback_scope!(unsafe let lock, isolate as *mut v8::ffi::Isolate);
    // SAFETY: C++ passes a handle of the scope `lock` stands for.
    let exception = unsafe { v8::Local::<v8::Value>::from_ffi(exception) };
    IoContextRef::current(lock)
        .and_then(|context| context.log_uncaught_exception(lock, source, exception))
        .map_err(|err| to_io(&err))
}

/// A `ReentryCallback`, held in a type of this bridge, as a crate that hands one to C++ holds it:
/// C++ calls it through `call_reentry_callback()`.
struct HeldReentryCallback(ReentryCallback<String>);

/// How many times the function of a `make_reentry_callback()` callback has run.
static REENTRY_FUNCTION_RUNS: AtomicU32 = AtomicU32::new(0);
/// Whether the function of the last `make_reentry_callback()` callback has been dropped.
static REENTRY_FUNCTION_DROPPED: AtomicBool = AtomicBool::new(false);

/// Sets `REENTRY_FUNCTION_DROPPED` when the function that holds it is dropped.
struct ReentryDropFlag;

impl Drop for ReentryDropFlag {
    fn drop(&mut self) {
        REENTRY_FUNCTION_DROPPED.store(true, Ordering::SeqCst);
    }
}

type ReentryOutputFuture =
    Pin<Box<dyn Future<Output = std::result::Result<String, cxx::KjException>> + Send>>;

/// In a request, makes a reentry callback whose function records the `IoContext` it runs in,
/// then does as `behavior` says, with `function`, a JavaScript function in the caller's scope.
unsafe fn make_reentry_callback(
    isolate: usize,
    behavior: ffi::ReentryBehavior,
    function: v8::ffi::Local,
) -> Result<Box<HeldReentryCallback>> {
    REENTRY_FUNCTION_RUNS.store(0, Ordering::SeqCst);
    REENTRY_FUNCTION_DROPPED.store(false, Ordering::SeqCst);
    // SAFETY: see the module documentation.
    jsg::callback_scope!(unsafe let lock, isolate as *mut v8::ffi::Isolate);
    // SAFETY: C++ passes a function handle of the scope `lock` stands for.
    let function = unsafe { v8::Local::<v8::Function>::from_ffi(function) }.to_global(lock);
    let drop_flag = ReentryDropFlag;
    let callback = IoContextRef::current(lock)
        .and_then(|context| {
            context.make_reentry_callback_weak(move |lock, context| {
                let _ = &drop_flag;
                ffi::record_await_context();
                REENTRY_FUNCTION_RUNS.fetch_add(1, Ordering::SeqCst);
                let future: ReentryOutputFuture = match behavior {
                    ffi::ReentryBehavior::CallJs => {
                        let result = function.as_local(lock).call(lock, None, &[])?;
                        let promise = v8::Promise::resolved(lock, result)?;
                        Box::pin(context.await_js(lock, promise, |lock, value| {
                            // The conversion runs in the IoContext too.
                            ffi::record_await_context();
                            String::from_js(lock, value)
                        })?)
                    }
                    ffi::ReentryBehavior::Ready => {
                        Box::pin(std::future::ready(Ok("ready".to_owned())))
                    }
                    ffi::ReentryBehavior::Fail => {
                        return Err(jsg::Error::new_range_error("the function failed"));
                    }
                    ffi::ReentryBehavior::Terminate => {
                        function.as_local(lock).call(lock, None, &[])?;
                        lock.terminate_execution();
                        function.as_local(lock).call(lock, None, &[])?;
                        unreachable!("execution is terminating")
                    }
                    ffi::ReentryBehavior::Abort => {
                        function.as_local(lock).call(lock, None, &[])?;
                        let reason = jsg::Error::new_range_error("the abort reason");
                        let reason = lock.exception(&reason)?;
                        let termination = context.abort(lock, Some(reason));
                        assert!(termination.is_pending());
                        function.as_local(lock).call(lock, None, &[])?;
                        unreachable!("execution is terminating")
                    }
                    ffi::ReentryBehavior::Panic => {
                        function.as_local(lock).call(lock, None, &[])?;
                        panic!("the reentry function panicked")
                    }
                    _ => unreachable!(),
                };
                Ok(future)
            })
        })
        .map_err(|err| to_io(&err))?;
    Ok(Box::new(HeldReentryCallback(callback)))
}

/// Calls `callback`, as the `kj::Function` that C++ wraps it in does, and returns its output, or
/// the exception it failed with as it is.
async unsafe fn call_reentry_callback(
    callback: &HeldReentryCallback,
) -> std::result::Result<String, cxx::KjException> {
    callback.0.call().await
}

/// Whether the function of the callback that `call_and_drop_reentry_callback()` dropped had been
/// dropped by the time the callback was.
static REENTRY_FUNCTION_DROPPED_WITH_CALLBACK: AtomicBool = AtomicBool::new(false);

/// Calls `callback`, then drops it while the call is in flight, then waits for the call.
async unsafe fn call_and_drop_reentry_callback(
    callback: Box<HeldReentryCallback>,
) -> std::result::Result<String, cxx::KjException> {
    let call = callback.0.call();
    drop(callback);
    REENTRY_FUNCTION_DROPPED_WITH_CALLBACK.store(
        REENTRY_FUNCTION_DROPPED.load(Ordering::SeqCst),
        Ordering::SeqCst,
    );
    call.await
}

fn reentry_function_dropped_with_callback() -> bool {
    REENTRY_FUNCTION_DROPPED_WITH_CALLBACK.load(Ordering::SeqCst)
}

fn reentry_function_runs() -> u32 {
    REENTRY_FUNCTION_RUNS.load(Ordering::SeqCst)
}

fn reentry_function_dropped() -> bool {
    REENTRY_FUNCTION_DROPPED.load(Ordering::SeqCst)
}

/// The argument of a `make_arg_reentry_callback()` callback, which counts its drops.
struct CountedArg(String);

impl Drop for CountedArg {
    fn drop(&mut self) {
        ARG_REENTRY_ARG_DROPS.fetch_add(1, Ordering::SeqCst);
    }
}

/// A `ReentryCallback` whose calls take an argument, held as `HeldReentryCallback` holds its
/// callback.
struct HeldArgReentryCallback(ReentryCallback<String, CountedArg>);

/// How many times the function of a `make_arg_reentry_callback()` callback has run.
static ARG_REENTRY_FUNCTION_RUNS: AtomicU32 = AtomicU32::new(0);
/// How many arguments of `make_arg_reentry_callback()` callbacks have been dropped.
static ARG_REENTRY_ARG_DROPS: AtomicU32 = AtomicU32::new(0);
/// Whether the function of the last `make_arg_reentry_callback()` callback has been dropped.
static ARG_REENTRY_FUNCTION_DROPPED: AtomicBool = AtomicBool::new(false);

/// Sets `ARG_REENTRY_FUNCTION_DROPPED` when the function holding it is dropped.
struct ArgReentryDropFlag;

impl Drop for ArgReentryDropFlag {
    fn drop(&mut self) {
        ARG_REENTRY_FUNCTION_DROPPED.store(true, Ordering::SeqCst);
    }
}

/// In a request, makes a reentry callback with `make_reentry_callback()`, holding its request
/// open if `open` and topping up if `top_up`, whose function records the `IoContext` it runs in
/// and returns its argument with the number of top-ups the limit enforcer had made by then.
unsafe fn make_arg_reentry_callback(
    isolate: usize,
    open: bool,
    top_up: bool,
) -> Result<Box<HeldArgReentryCallback>> {
    ARG_REENTRY_FUNCTION_RUNS.store(0, Ordering::SeqCst);
    ARG_REENTRY_ARG_DROPS.store(0, Ordering::SeqCst);
    ARG_REENTRY_FUNCTION_DROPPED.store(false, Ordering::SeqCst);
    // SAFETY: see the module documentation.
    jsg::callback_scope!(unsafe let lock, isolate as *mut v8::ffi::Isolate);
    let hold = if open {
        ReentryHold::Open
    } else {
        ReentryHold::Weak
    };
    let top_up = if top_up {
        ReentryTopUp::Yes
    } else {
        ReentryTopUp::No
    };
    let drop_flag = ArgReentryDropFlag;
    let callback = IoContextRef::current(lock)
        .and_then(|context| {
            context.make_reentry_callback(hold, top_up, move |_lock, _context, arg: CountedArg| {
                let _ = &drop_flag;
                ffi::record_await_context();
                ARG_REENTRY_FUNCTION_RUNS.fetch_add(1, Ordering::SeqCst);
                let output = format!("{} after {} top-ups", arg.0, ffi::top_up_count());
                Ok(std::future::ready(Ok(output)))
            })
        })
        .map_err(|err| to_io(&err))?;
    Ok(Box::new(HeldArgReentryCallback(callback)))
}

/// Calls `callback` with `arg`, and returns its output, or the exception it failed with as it is.
async unsafe fn call_arg_reentry_callback(
    callback: &HeldArgReentryCallback,
    arg: String,
) -> std::result::Result<String, cxx::KjException> {
    callback.0.call_with(CountedArg(arg)).await
}

fn cancel_arg_reentry_call(callback: &HeldArgReentryCallback, arg: String) -> bool {
    let drops = ARG_REENTRY_ARG_DROPS.load(Ordering::SeqCst);
    drop(callback.0.call_with(CountedArg(arg)));
    ARG_REENTRY_ARG_DROPS.load(Ordering::SeqCst) > drops
}

/// The future of a call that `try_call_arg_reentry_callback()` started.
struct StartedArgReentryCall(ReentryCallFuture<String>);

fn try_call_arg_reentry_callback(
    callback: &HeldArgReentryCallback,
    arg: String,
) -> std::result::Result<Box<StartedArgReentryCall>, cxx::KjException> {
    Ok(Box::new(StartedArgReentryCall(
        callback.0.try_call_with(CountedArg(arg))?,
    )))
}

async fn wait_arg_reentry_call(
    call: Box<StartedArgReentryCall>,
) -> std::result::Result<String, cxx::KjException> {
    call.0.await
}

fn arg_reentry_function_runs() -> u32 {
    ARG_REENTRY_FUNCTION_RUNS.load(Ordering::SeqCst)
}

fn arg_reentry_arg_drops() -> u32 {
    ARG_REENTRY_ARG_DROPS.load(Ordering::SeqCst)
}

fn arg_reentry_function_dropped() -> bool {
    ARG_REENTRY_FUNCTION_DROPPED.load(Ordering::SeqCst)
}

/// A `ReentryCallback` whose output is the channel of the `Fetcher` its function resolves, as
/// `WorkerLoader.get()`'s takes a dynamic Worker's outbound channels from the code it resolves,
/// held as `HeldReentryCallback` holds its callback.
struct HeldChannelReentryCallback(ReentryCallback<LoopChecked<SubrequestChannel>>);

/// How many times the conversion of a `make_channel_reentry_callback()` callback has run.
static CHANNEL_CONVERSION_RUNS: AtomicU32 = AtomicU32::new(0);
/// The id of the `IoContext` the conversion of a `make_channel_reentry_callback()` callback last got,
/// or 0.
static CHANNEL_CONVERSION_CONTEXT: AtomicU64 = AtomicU64::new(0);

/// In a request, makes a reentry callback whose function calls `function`, a JavaScript function in
/// the caller's scope, and converts the value of the promise it returns with
/// `IoContextRef::await_js_with_context()`, from a `Fetcher` into its channel, taken to keep past
/// the request, recording the `IoContext` the conversion runs in.
unsafe fn make_channel_reentry_callback(
    isolate: usize,
    function: v8::ffi::Local,
) -> Result<Box<HeldChannelReentryCallback>> {
    CHANNEL_CONVERSION_RUNS.store(0, Ordering::SeqCst);
    CHANNEL_CONVERSION_CONTEXT.store(0, Ordering::SeqCst);
    // SAFETY: see the module documentation.
    jsg::callback_scope!(unsafe let lock, isolate as *mut v8::ffi::Isolate);
    // SAFETY: C++ passes a function handle of the scope `lock` stands for.
    let function = unsafe { v8::Local::<v8::Function>::from_ffi(function) }.to_global(lock);
    let callback = IoContextRef::current(lock)
        .and_then(|context| {
            context.make_reentry_callback_weak(move |lock, context| {
                let result = function.as_local(lock).call(lock, None, &[])?;
                let promise = v8::Promise::resolved(lock, result)?;
                context.await_js_with_context(lock, promise, |lock, context, value| {
                    ffi::record_await_context();
                    CHANNEL_CONVERSION_CONTEXT.store(context.as_ffi(), Ordering::SeqCst);
                    CHANNEL_CONVERSION_RUNS.fetch_add(1, Ordering::SeqCst);
                    let fetcher = jsg_cpp::Ref::<Fetcher>::from_js(lock, value)?;
                    let channel = fetcher.get(lock).subrequest_channel(lock, context)?;
                    // Kept past the request, as Worker Loader keeps a dynamic Worker's outbound.
                    let channel = channel.require_allows_transfer(lock)?;
                    // SAFETY: a `SubrequestChannel` is `kj::Refcounted`, so it and every reference
                    // to it belong to this IoContext's event loop, and it ties nothing to the OS
                    // thread.
                    Ok(unsafe { LoopChecked::new(channel) })
                })
            })
        })
        .map_err(|err| to_io(&err))?;
    Ok(Box::new(HeldChannelReentryCallback(callback)))
}

/// Calls `callback`, and hands the channel it produces to C++, through `keep_channel()`.
async unsafe fn call_channel_reentry_callback(
    callback: &HeldChannelReentryCallback,
) -> std::result::Result<(), cxx::KjException> {
    let Ok(channel) = callback.0.call().await?.into_inner() else {
        unreachable!("the call completes on its IoContext's event loop")
    };
    ffi::keep_channel(channel.into_kj());
    Ok(())
}

fn channel_conversion_runs() -> u32 {
    CHANNEL_CONVERSION_RUNS.load(Ordering::SeqCst)
}

fn channel_conversion_context() -> u64 {
    CHANNEL_CONVERSION_CONTEXT.load(Ordering::SeqCst)
}

/// Resources for the JavaScript of `request-ops-test.c++`, in a module of their own because the
/// resource macros expect the prelude's `Result`.
mod execution_context {
    use std::cell::RefCell;

    use io_context::IoContextRef;
    use jsg::ToJS;
    use jsg::v8;
    use jsg_macros::jsg_method;
    use jsg_macros::jsg_resource;

    /// `ctx.waitUntil()`, `ctx.passThroughOnException()` and `ctx.abort()`, implemented as a Rust
    /// `ExecutionContext` would implement them, for `request-ops-test.c++` to compare with the C++
    /// `ExecutionContext`. The shipped Rust `ExecutionContext` (src/workerd/api/execution-context)
    /// depends on this crate, so this test can't use it; keep these three methods the same as
    /// its.
    #[jsg_resource(name = "ExecutionContext")]
    struct RustExecutionContext;

    #[jsg_resource]
    impl RustExecutionContext {
        #[jsg_method]
        fn wait_until<'s>(
            &self,
            lock: &mut jsg::Lock<'s>,
            promise: v8::VoidPromise<'s>,
        ) -> jsg::Result<()> {
            IoContextRef::current(lock)?.add_wait_until(lock, promise)
        }

        /// Has the request wait for `promise` through `IoContextRef::await_js()`, ignoring how the
        /// wait ends. `ctx.waitUntil()`, which waits through C++ `IoContext::awaitJs()`, is its
        /// counterpart in the C++ `ExecutionContext`.
        #[jsg_method]
        fn await_js<'s>(
            &self,
            lock: &mut jsg::Lock<'s>,
            promise: v8::VoidPromise<'s>,
        ) -> jsg::Result<()> {
            let context = IoContextRef::current(lock)?;
            let wait = context.await_js(lock, promise, |_lock, _value| Ok(()))?;
            context.await_io_and_run(
                async move {
                    let _ = wait.await;
                },
                |_lock, ()| Ok(()),
            )
        }

        #[jsg_method]
        fn pass_through_on_exception(&self, lock: &mut jsg::Lock) -> jsg::Result<()> {
            IoContextRef::current(lock)?.set_fail_open()
        }

        #[jsg_method]
        fn abort<'s>(
            &self,
            lock: &mut jsg::Lock<'s>,
            reason: Option<v8::Local<'s, v8::Value>>,
        ) -> jsg::Result<()> {
            Err(IoContextRef::current(lock)?.abort(lock, reason))
        }
    }

    /// Creates a `RustExecutionContext` for C++ to hand to JavaScript.
    ///
    /// # Safety
    /// C++ calls this with the isolate locked, a context entered and a `HandleScope` open.
    pub unsafe fn new_rust_execution_context(
        isolate: *mut v8::ffi::Isolate,
    ) -> v8::ffi::MaybeLocal {
        // SAFETY: forwarded from the caller.
        unsafe {
            v8::run_ffi_callback(isolate, |lock| {
                jsg::Rc::new(lock, RustExecutionContext).to_js(lock)
            })
        }
    }

    thread_local! {
        /// What opens the gate the last `Gate.wait()` returned a promise for.
        static GATE: RefCell<Option<futures::channel::oneshot::Sender<()>>> =
            const { RefCell::new(None) };
    }

    /// A promise that only C++ settles, through `open_gate()`, as I/O would.
    #[jsg_resource]
    struct Gate;

    #[jsg_resource]
    impl Gate {
        /// Returns a promise that resolves, in the request, once C++ calls `open_gate()`.
        #[jsg_method]
        fn wait<'s>(&self, lock: &mut jsg::Lock<'s>) -> jsg::Result<v8::Local<'s, v8::Promise>> {
            let resolver = v8::PromiseResolver::new(lock)?;
            let promise = resolver.promise();
            let resolver = v8::Global::new(lock, resolver);
            let (sender, receiver) = futures::channel::oneshot::channel();
            GATE.with(|cell| *cell.borrow_mut() = Some(sender));
            IoContextRef::current(lock)?.await_io_and_run(receiver, move |lock, _| {
                let resolver = resolver.as_local(lock);
                let undefined = lock.undefined();
                resolver.resolve(lock, undefined)
            })?;
            Ok(promise)
        }
    }

    /// Creates a `Gate` for C++ to hand to JavaScript.
    ///
    /// # Safety
    /// As for `new_rust_execution_context()`.
    pub unsafe fn new_gate(isolate: *mut v8::ffi::Isolate) -> v8::ffi::MaybeLocal {
        // SAFETY: forwarded from the caller.
        unsafe { v8::run_ffi_callback(isolate, |lock| jsg::Rc::new(lock, Gate).to_js(lock)) }
    }

    /// Opens the gate of the last `Gate.wait()`; false if there was none.
    pub fn open_gate() -> bool {
        GATE.with(|cell| cell.borrow_mut().take())
            .is_some_and(|sender| sender.send(()).is_ok())
    }
}

// =======================================================================================
// A call served as C++ `JsRpcTargetBase::callImpl()`'s `handleResult()` serves one, composed from
// the existing APIs: C++ `ctx.awaitJs(js, promise.then(js, ctx.addFunctor(f),
// ctx.addFunctor(r)))` as `await_js(then_or_catch(promise, data, f, r))`. As in C++, the call's
// future owns the result target, which holds the call context, and the continuations reach it
// weakly, through a `kj_rs::WeakOwner` as C++ uses a `WeakOwner`, so a cancelled call releases
// the call context at once and its continuation disposes of the value rather than writing it.
// The argument stubs are owned by the continuations' data and disposed of by whichever runs, or
// through a weak reference when the call is cancelled, as `awaitCancelableIncomingCall()` does.

/// Stands for the capnp call context, which the result target holds.
#[jsg_macros::jsg_no_gc_references]
struct ComposedCallContext;

impl Drop for ComposedCallContext {
    fn drop(&mut self) {
        COMPOSED_CONTEXT_RELEASES.fetch_add(1, Ordering::SeqCst);
    }
}

/// Stands for C++ `JsRpcCallResultTarget`: where the result is written.
#[jsg_macros::jsg_no_gc_references]
struct ComposedResultTarget {
    _call_context: ComposedCallContext,
    written: Cell<Option<f64>>,
}

/// Stands for C++ `JsRpcParamStubs`: disposes of the argument stubs once.
#[jsg_macros::jsg_no_gc_references]
struct ComposedStubs {
    disposed: Cell<bool>,
}

impl ComposedStubs {
    fn dispose_all(&self) {
        if !self.disposed.replace(true) {
            COMPOSED_STUB_DISPOSALS.fetch_add(1, Ordering::SeqCst);
        }
    }
}

impl Drop for ComposedStubs {
    fn drop(&mut self) {
        self.dispose_all();
    }
}

/// The per-call state in the continuations' data, in an `IoOwned`, as `addFunctor()` gives the
/// `IoContext` the functors and their captures.
#[jsg_macros::jsg_no_gc_references]
struct ComposedCallState {
    target: WeakRef<ComposedResultTarget>,
    stubs: WeakOwner<ComposedStubs>,
}

thread_local! {
    static COMPOSED_RESOLVER: RefCell<Option<v8::Global<v8::PromiseResolver>>> =
        const { RefCell::new(None) };
}

static COMPOSED_OUTCOME: Mutex<String> = Mutex::new(String::new());
static COMPOSED_CANCEL: Mutex<Option<oneshot::Sender<()>>> = Mutex::new(None);
static COMPOSED_WRITTEN: Mutex<Option<f64>> = Mutex::new(None);
static COMPOSED_DISPOSED_VALUES: AtomicU32 = AtomicU32::new(0);
static COMPOSED_STUB_DISPOSALS: AtomicU32 = AtomicU32::new(0);
static COMPOSED_CONTEXT_RELEASES: AtomicU32 = AtomicU32::new(0);

/// The fulfillment continuation: writes the result if the call still wants it, and otherwise
/// disposes of the value, as the C++ functor does with `tryCallDisposeMethod()`. The state, and
/// with it the argument stubs, is dropped when it returns.
fn composed_on_fulfilled<'a>(
    lock: &mut jsg::Lock<'a>,
    _context: &IoContextRef<'a>,
    data: &IoOwned<ComposedCallState>,
    value: v8::Local<'a, v8::Value>,
) -> jsg::Result<v8::Local<'a, v8::Value>> {
    let Some(state) = data.take(lock)? else {
        return Err(jsg::Error::new_internal_error(
            "the state was already taken",
        ));
    };
    let written = f64::from_js(lock, value)?;
    if state
        .target
        .try_get(|target| target.written.set(Some(written)))?
        .is_none()
    {
        COMPOSED_DISPOSED_VALUES.fetch_add(1, Ordering::SeqCst);
    }
    Ok(lock.undefined())
}

/// The rejection continuation: disposes of the argument stubs, then rethrows.
fn composed_on_rejected<'a>(
    lock: &mut jsg::Lock<'a>,
    _context: &IoContextRef<'a>,
    data: &IoOwned<ComposedCallState>,
    reason: v8::Local<'a, v8::Value>,
) -> jsg::Result<v8::Local<'a, v8::Value>> {
    if let Some(state) = data.take(lock)? {
        state.stubs.get(ComposedStubs::dispose_all)?;
    }
    Err(lock.throw_value(reason))
}

#[expect(
    clippy::unnecessary_wraps,
    reason = "the signature of an await_js() conversion"
)]
fn composed_ignore<'a>(
    _lock: &mut jsg::Lock<'a>,
    _value: v8::Local<'a, v8::Value>,
) -> jsg::Result<bool> {
    Ok(true)
}

fn record_composed(outcome: String) {
    *COMPOSED_OUTCOME
        .lock()
        .unwrap_or_else(PoisonError::into_inner) = outcome;
}

/// In a request, starts a call on a new promise, as `handleResult()` would for a method that
/// returned it.
unsafe fn composed_call_start(isolate: usize) -> Result<()> {
    record_composed("pending".to_owned());
    *COMPOSED_WRITTEN
        .lock()
        .unwrap_or_else(PoisonError::into_inner) = None;
    COMPOSED_DISPOSED_VALUES.store(0, Ordering::SeqCst);
    COMPOSED_STUB_DISPOSALS.store(0, Ordering::SeqCst);
    COMPOSED_CONTEXT_RELEASES.store(0, Ordering::SeqCst);
    let (cancel, cancelled) = oneshot::channel::<()>();
    *COMPOSED_CANCEL
        .lock()
        .unwrap_or_else(PoisonError::into_inner) = Some(cancel);

    // SAFETY: see the module documentation.
    jsg::callback_scope!(unsafe let lock, isolate as *mut v8::ffi::Isolate);
    let context = IoContextRef::current(lock).map_err(|err| to_io(&err))?;
    let resolver = v8::PromiseResolver::new(lock).map_err(|err| to_io(&err))?;
    let promise = resolver.promise();

    // The call's future owns the result target and reaches the stubs weakly; the continuations'
    // data owns the stubs and reaches the target weakly.
    let owned_target = WeakOwner::new(ComposedResultTarget {
        _call_context: ComposedCallContext,
        written: Cell::new(None),
    });
    let owned_stubs = WeakOwner::new(ComposedStubs {
        disposed: Cell::new(false),
    });
    let weak_target = owned_target.add_weak().map_err(|err| to_io(&err.into()))?;
    let weak_stubs = owned_stubs.add_weak().map_err(|err| to_io(&err.into()))?;
    let state = context
        .add_object(ComposedCallState {
            target: weak_target,
            stubs: owned_stubs,
        })
        .map_err(|err| to_io(&err))?;
    let settled = context
        .then_or_catch(
            lock,
            promise,
            state,
            composed_on_fulfilled,
            composed_on_rejected,
        )
        .map_err(|err| to_io(&err))?;
    let wait = context
        .await_js(lock, settled, composed_ignore)
        .map_err(|err| to_io(&err))?;
    let resolver = resolver.to_global(lock);
    COMPOSED_RESOLVER.with(|cell| *cell.borrow_mut() = Some(resolver));

    let future = async move {
        let outcome = match futures::future::select(wait, cancelled).await {
            futures::future::Either::Left((Ok(_), _)) => {
                let written = owned_target
                    .get(|target| target.written.get())
                    .ok()
                    .flatten();
                *COMPOSED_WRITTEN
                    .lock()
                    .unwrap_or_else(PoisonError::into_inner) = written;
                "fulfilled".to_owned()
            }
            futures::future::Either::Left((Err(err), _)) => format!("rejected: {}", err.what()),
            futures::future::Either::Right((_, wait)) => {
                // As awaitCancelableIncomingCall() does: the wait is dropped, then the argument
                // stubs are disposed of through their weak reference.
                drop(wait);
                let _ = weak_stubs.try_get(ComposedStubs::dispose_all);
                "cancelled".to_owned()
            }
        };
        // The result target, and with it the call context, is released with the future.
        drop(owned_target);
        drop(weak_stubs);
        record_composed(outcome);
    };
    context
        .await_io_and_run(future, |_lock, ()| Ok(()))
        .map_err(|err| to_io(&err))
}

/// Fulfills the promise of the last `composed_call_start()` with 42, or rejects it with a
/// `TypeError`, from the request this is called in.
unsafe fn settle_composed_call(isolate: usize, fulfill: bool) -> Result<()> {
    // SAFETY: see the module documentation.
    jsg::callback_scope!(unsafe let lock, isolate as *mut v8::ffi::Isolate);
    let resolver = COMPOSED_RESOLVER
        .with(|cell| cell.borrow_mut().take())
        .ok_or_else(|| std::io::Error::other("composed_call_start() kept no resolver"))?
        .as_local(lock);
    if fulfill {
        let value = 42.0_f64.to_js(lock).map_err(|err| to_io(&err))?;
        resolver.resolve(lock, value)
    } else {
        let reason = lock
            .exception(&jsg::Error::new_type_error("boom"))
            .map_err(|err| to_io(&err))?;
        resolver.reject(lock, reason)
    }
    .map_err(|err| to_io(&err))
}

/// Cancels the call of the last `composed_call_start()`, as capnp does when the caller drops it.
fn cancel_composed_call() -> bool {
    COMPOSED_CANCEL
        .lock()
        .unwrap_or_else(PoisonError::into_inner)
        .take()
        .is_some_and(|cancel| cancel.send(()).is_ok())
}

/// Drops the resolver of the last `composed_call_start()`'s promise, which then never settles.
fn forget_composed_resolver() {
    COMPOSED_RESOLVER.with(|cell| cell.borrow_mut().take());
}

/// What the last `composed_call_start()`'s call did, for the test to compare.
fn composed_call_report() -> String {
    let written = COMPOSED_WRITTEN
        .lock()
        .unwrap_or_else(PoisonError::into_inner)
        .map_or_else(|| "none".to_owned(), |value| value.to_string());
    format!(
        "{}; written: {}; disposed values: {}; stub disposals: {}; context releases: {}",
        COMPOSED_OUTCOME
            .lock()
            .unwrap_or_else(PoisonError::into_inner),
        written,
        COMPOSED_DISPOSED_VALUES.load(Ordering::SeqCst),
        COMPOSED_STUB_DISPOSALS.load(Ordering::SeqCst),
        COMPOSED_CONTEXT_RELEASES.load(Ordering::SeqCst),
    )
}
