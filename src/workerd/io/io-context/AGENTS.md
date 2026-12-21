# src/workerd/io/io-context/

## OVERVIEW

The `io_context` crate binds C++ `IoContext` (`io/io-context.h`) for APIs implemented in Rust. Three
Rust types stand for it:

- `IoContextRef<'s>`: the handle that code under the isolate lock holds, as C++
  `IoContext::current()` returns it. Get it with `IoContextRef::current(lock)` (fails outside a
  request, with the C++ message) or `IoContextRef::try_current(lock)` (`None` outside a request). It
  stores only the `IoContext`'s id, is tied to the `jsg::Lock<'s>` it came from, is neither `Send`
  nor `Sync`, and every method that reaches the `IoContext` fails unless it is still current.
- `io_context::IoContext`: the C++ object itself, for lock-free code that delivers events, reached
  through `IncomingRequest::get_context()`.
- `IoContextWeakRef`: C++ `IoContext::WeakRef`, from `IoContextRef::weak_ref()`, for code on the
  event loop after the lock is released, such as a JS RPC call once its JavaScript settles. It never
  keeps the `IoContext` alive and is not `Send`; carry it in a `kj_rs::LoopChecked`.

Other crates' C++ shims find the C++ object from `IoContextRef::as_ffi()` with
`io_context::currentWithId()` (`current-with-id.h`).

## DIRECTIONS

- **io→js** (`await_io*`): Rust future → JavaScript. The future is first polled in the call, under
  the lock, and then on the event loop without it; the callback then runs under a new lock. C++
  `awaitIo()` / `awaitIoAndRun()`.
- **js→io** (`await_js*`, `add_wait_until`): JavaScript promise → Rust future. The returned future
  is polled without the lock. C++ `awaitJs()`.
- **js→js** (`then`, `catch`, `then_or_catch`): a reaction that runs only in this `IoContext`. C++
  `promise.then(js, ioctx.addFunctor(func))`.
- **KJ→js** (`make_reentry_callback*`, `run`, `run_in_wait_until`): enter the `IoContext` from the
  event loop and run code under a new lock. C++ `makeReentryCallback()`, `ctx.run()`. A reentry
  callback whose function returns a future that waits on JavaScript is **KJ→js→io**.
- **io** (`try_wait_for_output_locks`, `wait_for_output_locks`): a future for the `IoContext`'s own
  state, with no JavaScript on either side.
- **event delivery** (`IncomingRequest::run*`): code that delivers an event to the worker and has
  no lock to start with.

Name the direction by what is awaited: `await_io` awaits I/O and returns a JS promise; `await_js`
awaits a JS promise and returns a Rust future.

## METHODS

[`methods.md`](methods.md) lists every method: for each async and run method its direction,
whether it takes the lock, what must be `Send`, its C++ counterpart and when to use it, then the
other methods with their C++ counterparts. What holds for all of them:

Futures and callbacks are `'static`: they can't borrow `&self` or a handle, so copy or clone what
they need first (for a `BufferSource`, copy its bytes under the lock). `await_io` and
`await_io_value` return an untyped promise, which RTTI describes as `Promise<any>`, where a C++
method returning `jsg::Promise<T>` has a typed one; for a typed `jsg::Promise<'s, T>`, see "Typed
promises" in `src/rust/jsg/README.md`.

There is no `!Send` variant of `await_io*` in the tree. To await a bridged C++ `kj::Promise`
(`kj_rs::KjFuture`) inside one, call `.into_send()`; wrap other loop-bound C++ objects in
`kj_rs::LoopChecked`. See "Rust calling async C++" in `src/rust/AGENTS.md` and
`src/rust/cxx/kj-rs/README.md`.

## RULES

- **Never add `unsafe impl Send` or `Sync`** to make a future, callback or output fit one of these
  methods. The bounds are there because the event loop may move between OS threads between turns
  (see the doc comment on `await_io_and_run`). Fix the value instead: `.into_send()` for a
  `KjFuture`, `kj_rs::LoopChecked` for a loop-bound C++ object (`IoContextWeakRef`,
  `ExternalPusher`), `jsg::LockGuarded` for lock-guarded state, `add_object` for an I/O object,
  or, in event-delivery code (not an API method), run the code in `IncomingRequest::run`, which
  doesn't require `Send`. `kj_rs::LoopChecked::new` is `unsafe`: its call needs a `SAFETY`
  comment saying why the value stays on its event loop (as in
  `compile-tests/ok-io-context-weak-ref.rs`) and, outside test code, an `unsafe_code` allowance
  (see "Lint defaults" in `src/rust/AGENTS.md`). The crate's own `unsafe impl
  Send` and `Sync`s (`LoopBoundAbortWatcher` in `lib.rs`, the bridge types in `ffi.rs`) are each
  justified in a `SAFETY` comment; don't copy them.
- **Never claim `Traced` with `jsg_traced_unchecked!`** to get a value into an `IoOwned`.
  `add_object` and `await_js` need only `NoGcReferences`. Derive `#[jsg_no_gc_references]` on the
  value and the types it reaches, so that a `jsg::Rc` or `TracedGlobal` added later fails to
  compile. jsg doesn't claim `NoGcReferences` for a `KjOwn`, so a type wrapping one writes the impl
  by hand, as `SpanBuilder` does; the compiler doesn't check such an impl, so check each new one.
- **Never suppress a lint** to make a continuation compile: neither the clang-tidy checks
  `workerd-unsafe-continuation-capture` and `jsg-thread-bound-member` in the C++ shims (`ffi.c++`)
  nor a clippy lint. Restructure the capture.
- **Before adding a helper**, check [`methods.md`](methods.md) and `io-context.h`. Name a new
  method after its C++ counterpart (`awaitIoAndRun` → `await_io_and_run`), and add it to the tables
  in `methods.md`. No `Promise::then_function`, third `run` entry point or duplicate result struct:
  `then`/`catch`/`then_or_catch`, `IncomingRequest::run`, `IoContextWeakRef::run` and the existing
  types cover those.
- A binding takes four steps; copy `set_fail_open`: the method in `lib.rs` calls
  `bridge::io_context_<name>(self.id)`, declared in `ffi.rs` (returning `Result`) and `ffi.h`, and
  implemented in `ffi.c++` on `currentWithId(id)`. Test it as `current_has_output_gate` in
  `test_bridge.rs` is tested, from a `KJ_TEST` in `io-context-test.c++`.
- Bind a new C++ `IoContext` method here, not in the crate that needs it; in new code, other
  crates call `currentWithId()` only to pass the `IoContext` to C++ calls on their own types (as
  `api/channel-interop/ffi.c++` does for `Fetcher::getSubrequestChannel()`). Two older shims call
  `IoContext` methods directly, `ioctx.addObject()` in `api/channel-interop/ffi.c++` and
  `context.makeUserTraceSpan()` in `api/kv-handle/ffi.c++`; don't copy them.
- Reaction functions (`then`, `catch`, `then_or_catch`) capture nothing; put state in `data`
  (traced) or, for I/O objects, an `IoOwned` inside `data`. A `kj_rs::WeakRef`, the counterpart of a
  C++ `WeakOwner` handle, goes inside that `IoOwned`, never directly in `data`: GC may drop `data`
  where the `LoopChecked` it holds aborts. `await_js`'s `map` may capture only `Copy + Send` values,
  so what it captures holds no GC references.
- When describing a change, state the direction as in "DIRECTIONS" above; check it against the
  method's signature, not the name you remember.

## TESTS

| What | Where | Copy for a new method |
| --- | --- | --- |
| Unit tests without a request (`jsg_test::Harness`) | `lib-test.rs` | `registering_reactions_requires_the_io_context_to_be_current` |
| Behavior inside real requests and Durable Objects, including as the `IoContext` is aborted or destroyed | `io-context-test.c++` (KJ test) calling Rust in `test_bridge.rs`, which calls C++ helpers in `test-bridge.c++`; `FailingErrorHandler` fails a test on a task error | the case for the closest existing method; `composed_call_*` in `test_bridge.rs` for JS RPC composition |
| `ctx.waitUntil()`, `passThroughOnException()`, `abort()` and `await_js()` compared with C++ `ExecutionContext` | `request-ops-test.c++` | `runOnBoth()`; for `await_js()`, `runAwaitingOnBoth()` |
| Signatures that must or must not compile (`wd_rust_compile_test`) | `compile-tests/`: a snippet without `//~` annotations must compile; one with them must fail with exactly those errors | `ok-await-io.rs` and `await-io-future-is-send.rs`; for a `NoGcReferences` bound, `ok-await-js-output-is-not-traced.rs` and `await-js-output-holds-no-gc-references.rs` |

Every new `Send`, `Copy`, `NoGcReferences` or lifetime bound gets a compile-fail test that breaks
only that bound, and every new method with a generic, closure or lifetime bound an `ok-*` one.

When a Rust method replaces C++ behavior, pin the C++ behavior with a differential test: the same
inputs through both, asserting identical observable results (values, exceptions, the order of
callbacks and of `waitUntil` completion). Copy `request-ops-test.c++`: each scenario script runs
once on the C++ `ExecutionContext` and once on `RustExecutionContext` (in `test_bridge.rs`), and
`runOnBoth()` compares the two outcomes after normalizing stack traces. When the C++ path is removed
(with its autogate, if it has one), every case becomes a test of the Rust side against the expected
value, the C++ outcome it pinned, except a case another test already asserts.
