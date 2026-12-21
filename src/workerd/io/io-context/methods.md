# IoContext methods in Rust

Every method of the `io_context` crate, with its direction, its bounds and its C++ counterpart.
Read [`AGENTS.md`](AGENTS.md) first: it defines the directions and the rules for fitting a value to
these bounds.

## Async and run methods

These tables follow the signatures in `lib.rs`, and in `ffi.rs` for `IncomingRequest` and
`RunPrelude`; when one changes, update its row here and its case in `compile-tests/`. All `Send`
bounds below are enforced by the signatures. `D: jsg::Traced` implies `Send`;
`jsg::NoGcReferences` alone does not, so `await_js` and `add_object` also require `Send`.

| Method | Direction | Takes `lock` | Must be `Send` | C++ counterpart | Use when |
| --- | --- | --- | --- | --- | --- |
| `IoContextRef::await_io_and_run(future, callback)` | io→js | no (handle implies it) | `future`, its output, `callback` | `awaitIoAndRun()` | Wait for I/O, then run code under the lock; no promise returned, failures go to the `waitUntil` status as for `addTask()` |
| `IoContextRef::await_io(lock, future, callback)` → `v8::Local<v8::Promise>` | io→js | yes | same | `awaitIo(js, promise, func)` | Return a JS promise for I/O whose result `callback` converts |
| `IoContextRef::await_io_value(lock, future)` → `v8::Local<v8::Promise>` | io→js | yes | `future`, `T: ToJS`, `E` | `awaitIo(js, promise)` | As `await_io`, output `Result<T, E>` converts with `jsg::ToJS` |
| `IoContextRef::await_js(lock, promise, map)` → `AwaitJs<T>` | js→io | yes | `map` (also `Copy`), `T: NoGcReferences + Send` | `awaitJs(js, promise, func)` | Wait in Rust for a JS promise; `map` converts without the `IoContext`; `T` need not be `Traced`, so it may be a `kj_rs::LoopChecked` or hold a span, if the future and its output are dropped on this event loop |
| `IoContextRef::await_js_value(lock, promise)` → `AwaitJs<T>` | js→io | yes | `T: FromJS + NoGcReferences + Send` | `awaitJs(js, promise)` | As `await_js`, converting with `jsg::FromJS` |
| `IoContextRef::await_js_with_context(lock, promise, map)` → `AwaitJsWithContext<T>` | js→io | yes | `map` (also `Copy`), `T` | `awaitJs(js, promise, ioctx.addFunctor(func))` | `map` needs `&IoContextRef`, or the output holds GC refs (held untraced, strongly) |
| `IoContextRef::add_wait_until(lock, promise)` | js→io | yes | — | `addWaitUntil(awaitJs(...))` | `ctx.waitUntil()`; take a `jsg::v8::VoidPromise` argument |
| `IoContextRef::then(lock, promise, data, on_fulfilled)` | js→js | yes | `data: Traced`; fn must be zero-sized, `Copy` and `'static` | `promise.then(js, ioctx.addFunctor(func))` | A reaction that must run in the registering `IoContext` |
| `IoContextRef::catch(...)` / `then_or_catch(...)` | js→js | yes | same | `catch_(js, addFunctor(...))` / `then(js, addFunctor(f), addFunctor(e))` | As `then`; `await_js(then_or_catch(...))` serves a JS RPC call as `JsRpcTargetBase::callImpl()` does (see the `then_or_catch` doc) |
| `IoContextRef::run_in_wait_until(span_name, failure, function)` | KJ→js | no | `function` | `addWaitUntil(ctx.run(f))` | Run sync code under a later lock as a `waitUntil` task; `WaitUntilFailure` says whether its failure is reported |
| `IoContextRef::make_reentry_callback(hold, top_up, function)` → `ReentryCallback<T, A>` | KJ→js→io | no | `function`, its argument `A`, its futures, `T` | `makeReentryCallback()` / `makeReentryCallbackWeak()`, `TOP_UP` | Hand C++ or RPC a callback that re-enters this request; `ReentryHold::Open` keeps a Durable Object's request open, `ReentryTopUp::Yes` tops up before the lock; return an `await_js_with_context` future to wait on JS |
| `IoContextRef::make_reentry_callback_weak(function)` → `ReentryCallback<T>` | KJ→js→io | no | same | `makeReentryCallbackWeak()` | `make_reentry_callback(Weak, No, ...)` without an argument |
| `ReentryCallback::try_call_with(arg)` / `call_with(arg)` / `call()` | KJ→js→io | no | `A` | calling the C++ callback | `try_call_with` returns `Err`, argument dropped, where C++ throws synchronously, so a caller can annotate only the future's failures as `JsRpcTargetBase::call()` does, with `jsg::maybe_add_durable_object_id()` and `jsg::add_remote_exception_prefix_if_tunneled()`; `call_with` folds both into the future |
| `IoContextWeakRef::run(prelude, f)` | KJ→js | no | `f`, its future | `ctx.run()` on an `IoContext` held by reference | Enter an entrypoint's `IoContext` without an `IncomingRequest` handle (the `IoContext` must still have a request in progress), as C++ JS RPC does; waits for the input gate, not the output gate, no top-up; fails at once if the `IoContext` is gone |
| `IoContextWeakRef::run_in_wait_until(span_name, failure, function)` → `bool` | KJ→js | no | `function` | `runIfAlive()` + `addWaitUntil(ctx.run(f))` | Lock-free or `Drop` code; drops `function` and returns `false` if the `IoContext` is gone or has no current request |
| `IoContextWeakRef::try_wait_for_output_locks()` → `Option<future>` | io | no | future is `!Send` | `tryGet()` + `waitForOutputLocks()` | After a call settles, outside the lock; `None` if gone; canceled with the `IoContext`'s pending work (`wrapCanceledWithContext()`) |
| `IncomingRequest::run(prelude, f)` (`&self`) | event delivery | no (gives one) | **not required** (`'static`) | `context.run(...)` | Run an event handler and wait for it, from lock-free delivery code |
| `IncomingRequest::run_in_wait_until(prelude, f)` (`&self`) | event delivery | no | **not required** | `addWaitUntil(context.run(...))` | As `run`, as a `waitUntil` task |
| `IoContext::wait_for_output_locks()` | io | no | future is `!Send` | `waitForOutputLocks()` | Durable Object output-gate wait, from delivery code; not canceled with pending work |

## Other methods

| Rust | C++ counterpart |
| --- | --- |
| `IoContextRef::add_object(value)` → `IoOwned<T>` (`with`, `take`) | `addObject()` → `IoOwn<T>`; `T: jsg::NoGcReferences + Send`, not necessarily `Traced`, so a `LoopChecked` or a span fits; the `IoOwned` is `Traced`, and is how such a value reaches a resource or a reaction's data |
| `IoContextRef::add_span(span)` → `IoOwnedSpan` (an alias of `IoOwned<SpanBuilder>`) | `addObject()` of a span; the same as `add_object(span)`, kept so spans have a method to find; use when GC decides the holder's lifetime |
| `IoContextRef::make_trace_span(name)` → `SpanBuilder` | `makeTraceSpan()` |
| `IoContextRef::make_user_trace_span(name)` → `TraceContext` | `makeUserTraceSpan()`; `TraceContext::detach_async()` |
| `IoContextRef::now()`, `IoContextRef::now_in_current_request()` (no lock) | `now()`, `dateNow()` |
| `IoContextRef::write_logfwdr`, `write_logfwdr_without_output_gate`, `write_logfwdr_with` | `writeLogfwdr()` is `write_logfwdr_without_output_gate`; the other two also wait for the output gate (`waitForOutputLocksIfNecessary()`) |
| `IoContextRef::new_analytics_engine_request()` | `getLimitEnforcer().newAnalyticsEngineRequest()`, the only method of the request's limit enforcer that Rust calls directly |
| `IoContextRef::set_fail_open()` | `setFailOpen()` |
| `IoContextRef::abort(lock, reason)` → `jsg::Error` (return it) | `abort()`, then terminates execution |
| `IoContextRef::log_uncaught_exception(lock, source, exception)` | `logUncaughtException(source, exception)` |
| `IoContextRef::has_output_gate()` | `hasOutputGate()`; check it before `try_wait_for_output_locks()` |
| `IoContextRef::actor_id()` → `Option<String>` | `getCurrentDurableObjectId()`; `None` outside a Durable Object or for a plain-string id |
| `IoContextRef::external_pusher()` → `ExternalPusher` (`into_kj`, `as_kj`, `Clone`) | `getExternalPusher()`; Rust only holds it and hands it back to C++ through a cxx alias of `io_context::ExternalPusherImpl`; not `Send` |
| `IoContextRef::weak_ref()` → `IoContextWeakRef`; `IoContextWeakRef::is_alive()` | `getWeakRef()`; `tryGet() != nullptr` |
| `IoContext::register_pending_event()` | `registerPendingEvent()` |
| `IncomingRequest::delivered`, `drain`, `finish_scheduled` | the `IoContext::IncomingRequest` methods of the same names |
| `IncomingRequest::set_*_event_info` | `getWorkerTracer()`, then the tracer's `setEventInfo()` |
| `IncomingRequest::drain_and_wait` | `drain()` into a task set that logs failures, then waiting for it to empty |

`trace.rs` holds `SpanBuilder`, `TraceContext` and `TagValue`. Span names and tag keys are `&'static
CStr` (`c"..."`), which C++ does not copy. Spans are loop-bound: `SpanBuilder` and `TraceContext`
are `NoGcReferences` but not `Traced`, so a `#[jsg_no_gc_references]` struct or an `await_js` output
may hold one, and a resource or a reaction's data holds one only through its `IoOwned`.
