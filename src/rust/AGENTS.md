# src/rust/

## OVERVIEW

Rust crates — mostly libraries, plus the `gen-compile-cache` binary — linked into workerd via CXX FFI. No Cargo workspace — entirely Bazel-driven (`wd_rust_crate.bzl` / `wd_rust_binary.bzl`). Clippy pedantic+nursery enabled; `allow-unwrap-in-tests`; `clippy.toml` and `rustfmt.toml` live at the repository root and apply to every crate.

Rust does not have to live here. A crate that belongs to a component lives beside that component's C++, in a subdirectory named for the crate: e.g. workerd's entry point (`workerd-cli`, `src/workerd/server/cli/`, declared in `src/workerd/server/BUILD.bazel` with its `srcs` globbed from that subdirectory and its `cxx_bridge_hdrs` listed explicitly) and its server (`workerd-server`, `src/workerd/server/server/`, a package of its own over the C++ worker factory in `src/workerd/server/factory/`; see `src/workerd/server/AGENTS.md`). Such crates use the component's C++ namespace for their bridge (`workerd::server`, `workerd::server::cli`), and their generated bridge header sits at the crate's C++ include path (`workerd/server/cli/bridge.rs.h`, `workerd/server/server/bridge.rs.h`). This directory holds the crates that have no C++ home of their own, and the in-tree cxx fork.

> **The "CXX FFI" above is the in-tree `src/rust/cxx` fork of [cxx-rs](https://cxx.rs/)** — not stock cxx-rs. It adds deep KJ interoperability upstream lacks: `async` fns become `kj::Promise<T>`, you can return/hold `kj::Own<T>`, `Result<T>` throws `kj::Exception`, and other KJ types cross the boundary (see CXX BRIDGE below). cxx-rs is well represented in LLM training data, so it is easy to "recall" an API that is wrong here — prefer the prior art in these crates and the in-tree CXX sources (especially its `kj-rs` crate) over upstream cxx-rs docs or memory.

Before porting C++ JSG code or reading `jsg/v8.rs`, `jsg/lib.rs` or `jsg/ffi.c++`, read [`jsg/AGENTS.md`](jsg/AGENTS.md): it says where things are, and [`jsg/cpp-to-rust.md`](jsg/cpp-to-rust.md) gives each C++ JSG construct's Rust counterpart.

## CRATES

[`README.md`](README.md) lists the crates in this directory and what each is for. Read it to find
the crate that already does something before writing it again.

## CRATE PLACEMENT

- **Beside its C++**: a crate that implements one API or one subsystem lives in
  `src/workerd/<area>/<name>/`, a Bazel package of its own, such as `api/memory-cache-api`,
  `io/io-context` or `server/server`.
- **Here, in `src/rust/<name>/`**: what no one component owns. That is JSG, the KJ and Cap'n Proto
  bindings, the cxx fork, and engines that several components or both languages use, such as
  `sqlite-rs` or `compression`; [`README.md`](README.md) lists them. An API with a reusable core
  is split: the core here, the JSG binding beside the C++ (`memory-cache` and
  `api/memory-cache-api`).
- **Outside the rule**: some API crates still sit here, such as `api/`, which serves the Rust
  `node-internal:` modules, and `compression-codec/`, the JSG binding that
  `api/compression.c++` returns. Don't copy these placements for a new API object or binding. A
  new `node-internal:` module has so far gone into `api/`, beside the others that
  `register_nodejs_modules()` registers.
- **Names**: directory, Bazel target and crate usually share one kebab-case name (`server/server`,
  whose target is `workerd-server`, is an exception); `wd_rust_crate` turns the target name into
  the snake_case Rust crate name (`memory-cache-api` is `memory_cache_api`). A crate
  that implements one JavaScript API object usually ends in `-api` (`analytics-engine-api`,
  `test-api`). The bridge is `ffi.rs` (or `bridge.rs`); C++ shims that Rust calls are
  `ffi.{h,c++}` in a `wd_cc_library(name = "ffi")` listed in `link_deps`. The Rust half of a C++
  test is a testonly `<crate>-test-bridge` crate in `test_bridge.rs`.
- **Macro**: `wd_rust_crate` (`build/wd_rust_crate.bzl`), or `wd_rust_binary`; not a bare
  `rust_library`. Its `srcs` default to every `.rs` file in the package, which is why a crate
  gets its own package. A crate that a C++ target of its parent package depends on directly may
  instead be declared in the parent's `BUILD.bazel`, with `srcs = glob(["<dir>/**/*.rs"])` and
  `crate_root`: `mimetype-rs` (`util/mimetype/`), `compat-date` (`io/compat-date/`) and
  `workerd-cli` (`server/cli/`).

## CONVENTIONS

- **CXX bridge**: `#[cxx::bridge(namespace = "workerd::rust::<crate>")]` with companion `ffi.c++`/`ffi.h` files
- **Namespace**: `workerd::rust::*` for crates in this directory; a crate living beside C++ uses that C++'s namespace (e.g. `workerd::server::cli`). Some older crates still use `workerd::rust::*` beside their C++ (`compat-date`), `kj` uses `kj::rust`, and the cxx fork's crates keep their own (`kj_rs`, `kj_rs_io`, `kj_rs_tokio`); don't copy them
- **Errors**: `thiserror` for library crates; `jsg::Error` with `ExceptionType` for JSG-facing crates
- **JSG**: before writing or changing a resource, struct, conversion, handle or anything that takes a `jsg::Lock`, read [`jsg/AGENTS.md`](jsg/AGENTS.md); it indexes the topic files (resources, handles, conversions, safety, C++ counterparts) and `jsg-macros/README.md` (macro syntax).
- **Rust JSG safety rules** (full text and examples in `src/rust/jsg/safety.md`):
  1. Never call a V8 API that takes a `v8::Local<v8::Context>` while an exception or a termination is pending: V8 either clears the exception on entry, so the script runs on, or fails a debug check and in a release build runs on with it pending. Every C++ shim that passes a context to V8 first checks `exceptionPending()` (`jsg/ffi.h`) and fails with a pending error. Never throw while execution is terminating, and never discard a `jsg::Error` from an operation that can fail with a pending error (a call, `Object::get`/`set`, a coercion, `ToJS::to_js`); pass it on with `?`. Creating strings, numbers, objects, arrays, error objects and templates is fine at any time.
  2. Never put traced state (`TracedGlobal`, `jsg::Rc`, or a type holding them) behind `std::rc::Rc`. To give a callback or another party access, give it a `jsg::Rc` or `jsg::Weak` to the resource that owns the state (a method gets one as `this: jsg::Rc<Self>`). Keep a `jsg::Rc` or `TracedGlobal` that is moved out of a field in a `jsg::Cell` or `jsg::RefCell`, which make it strong on the way out; a plain move out of a std cell would leave it neither strong nor traced, so std cells holding one do not compile ([#7976](https://github.com/cloudflare/workerd/issues/7976)). Don't put a `Global` in anything GC traces. A typed promise's reaction gets its value detached from the promise's wrapper, as a moved C++ `jsg::Ref` is, and so does a value leaving a `jsg::` cell; a `Traced` impl that visits through `GcVisitor::as_ffi` must handle the `None` it returns for such a visit (`GcVisitor::is_detaching()`).
  3. The C++ shims call V8 directly, not C++ JSG (`JSG_TRY`, `jsg::check`, `jsg::Lock::from`, `createTunneledException`, `makeInternalError`, `jsg::Data`, ...). The one reviewed exception is `throwPendingToRun()` in `src/workerd/io/io-context/ffi.c++`, which throws `jsg::JsExceptionThrown` to pass a pending exception or termination to `IoContext::run()`; only code that `run()` runs reaches it (the `io_context_await_io_and_run()` callback and a `ReentryCallback`'s function). Don't add another throw or another caller. `//src/rust/jsg:cpp-jsg-allowlist-test` enforces this for the files in `CPP_SHIMS` in `jsg/BUILD.bazel`; add shim files outside `src/rust/jsg` there.
  4. `Local<'s>` and `Lock<'s>` stay in their scope, a method's `&self` lasts for the call, and futures passed to async I/O are `'static`.
  5. Resource state is `Send`, which prevents data races on state that only the isolate lock guards (non-atomic counts, `Cell`s). The lock is a mutex over it: one thread at a time, but the lock passes between threads and a holder can move a value out and keep it, so the state must be `Send` (as `Mutex<T>: Sync` needs `T: Send`), not `Sync`. `Traced: Send` makes the compiler check it, so `std::rc::Rc`, `Arc<RefCell<_>>` and `!Send` KJ objects can't be resource state; loop-bound KJ wrappers that are `Send` for `IoContextRef::await_io` (via `kj_rs::LoopChecked`, like `io_context::SpanBuilder`) stay `!Traced` so `#[jsg_resource]`/`#[jsg_traced]` reject them, and abort in `DisallowAsyncDestructorsScope` if bypassed — hold them in a resource through `IoOwned` (`IoContextRef::add_object` / `add_span`). `jsg::Rc`, `jsg::Weak` and `jsg_cpp::Ref` are `Send` because they touch their counts only under their own isolate's lock: every operation but dropping that reaches them takes a `&Lock` and panics for another isolate's, GC and detaching visits leave another isolate's references alone (`GcVisitor::visit_rc`, `LockGuarded::get_for_visit`), and `Lock` is neither `Send` nor `Sync`. A value only the isolate lock guards that a crate outside `jsg` holds (`jsg_cpp::Ref`'s C++ `jsg::Ref`) goes in a `jsg::LockGuarded`, which lends it under its isolate's lock and drops it as a `jsg::Rc`'s parts are; `v8::WrappableRc` and the `jsg_cpp` bridge are private, since they change counts without the lock. Hand-written `Traced` impls are safe: breaking rule 2 leaks, panics or aborts, but is not UB.
- **Formatting**: `rustfmt.toml` — `group_imports = "StdExternalCrate"`, `imports_granularity = "Item"` (one `use` per import)
- **Linting**: `just clippy <crate>` for a crate here, `just clippy <label>` for one elsewhere — pedantic+nursery; `allow-unwrap-in-tests`
- **Lint defaults**: the `wd_rust_*` macros give every crate the lint levels in `//build/rust:lints`: `unsafe_code`, `unsafe_op_in_unsafe_fn`, `clippy::undocumented_unsafe_blocks` and `clippy::{unwrap_used, expect_used, panic, todo, unimplemented}` are denied. Do not repeat them as crate-root attributes, and do not relax them for a whole crate. The file or item that needs an exception says so, and says why: `clippy::allow_attributes_without_reason` is denied too, so every `allow` and `expect`, of any lint, carries a `reason`.
  - A module with `unsafe` in it, which includes every `#[cxx::bridge]` (the macro expands to `unsafe`), puts `#![allow(unsafe_code, reason = "...")]` at the top of its file. The layout to aim for is one such module per crate, `ffi.rs`, holding the bridge and every hand-written `unsafe` (`kj-rs-io`, `kj-rs-tokio`); put a new crate's bridge there.
  - In a crate root that attribute would cover the whole crate, so there the item takes `#[expect(unsafe_code, reason = "...")]` instead: the bridge module (after its `#[cxx::bridge]` line), or the function or `impl`.
  - What can fail returns a `Result`; a panic asserts what cannot happen. `unreachable!` says exactly that and is allowed everywhere. Any other deliberate panic takes `#[expect(clippy::<lint>, reason = "...")]` on its function.
  - Test code is not held to any of this. A module's `<module>-test.rs` is compiled only into the crate's `<name>_test` target, and test targets get no lint levels from the macros; neither do `testonly` crates (`wd_rust_crate(testonly = True)`: test harnesses, the Rust half of a C++ test). So a test file needs no opt-ins, and the production files are still checked where the library is built.
  - `#![forbid(unsafe_code)]` in a crate root (`memory-cache`, `jsg-macros`, `assets-router`) is stronger than the default and stays.
  - The crates derived from upstream cxx (`src/rust/cxx/{src,syntax,gen,macro,tests}`) are outside these defaults; the `kj-rs*` crates beside them are inside.
- **Differential tests**: when Rust replaces C++ behaviour, pin the C++ behaviour with a differential test: the same inputs through both, asserting identical observable results. When the C++ path is removed (with its autogate, if it has one), every case becomes a test of the Rust side against the expected value, the C++ outcome it pinned, except a case another test already asserts. See TESTS in `jsg/AGENTS.md` and `src/workerd/io/io-context/AGENTS.md` for the helpers.
- **Tests**: a module's unit tests live beside it in `<module>-test.rs` (`dns.rs` → `dns-test.rs`, `lib.rs` → `lib-test.rs`), never in an inline `mod tests { ... }`, so a diff shows production changes and test changes as separate files. See UNIT TEST FILES below. JSG tests use `jsg_test::Harness::run_in_context()`; `Harness::with_flags(|mut f| f.set_<flag>(true))` sets raw compat flags and uses workers' shared `configureJsgIsolate()` helper for isolate-level JSG settings. It starts with all flags false and applies no compatibility date or flag implications; see `jsg/README.md` §Testing with flags. `jsg_test::set_autogates(&["gate-name"])` configures the process's autogates for as long as the returned guard lives. Always run the full `src/rust/...` test suite (`bazel test //src/rust/...`) rather than targeting a single crate — changes in shared crates like `jsg` or `jsg-macros` can break downstream consumers
- **FFI pointers**: functions receiving raw pointers must be `unsafe fn` (see `jsg/README.md`)
- **`KjOwn<T>`**: dropping one runs `kj::Own<T>::~Own()` through a C++ function generated per type, so `T: kj_rs::OwnTarget` is implemented by the bridge that declares `T` (`type T;`) and holds it in a `KjOwn`. A bridge that only aliases `T` gets none; add `impl KjOwn<T> {}` to the declaring bridge. Details in `cxx/kj-rs/README.md` and `cxx/AGENTS.md`
- **Parameter ordering**: `&Lock` / `&mut Lock` must always be the first parameter in any function that takes a lock (matching the C++ convention where `jsg::Lock&` is always first). This applies to free functions, trait methods, and associated functions (excluding `&self`/`&mut self` receivers and a JSG method's `this: jsg::Rc<Self>`, which come before `lock`).
- **Method naming**: do not use `get_` prefixes on methods — e.g. `buf.backing_store()` not `buf.get_backing_store()`. The exception is a `#[jsg_property]` getter or setter, which must be named `get_<name>` or `set_<name>` (the macro rejects any other name). Static constructors belong on the marker struct (`impl ArrayBuffer { fn new(...) }`) not on `impl Local<'_, ArrayBuffer>`.

## UNIT TEST FILES

This applies to every Rust crate in the repository, wherever it lives. The module under test declares its tests as the last item in the file:

```rust
#[cfg(test)]
#[path = "dns-test.rs"]
mod tests;
```

`dns-test.rs` sits in the same directory and holds what would otherwise be the body of `mod tests { ... }`. It is an ordinary child module: `use super::*;` reaches the private items of the module under test, and a module-wide lint attribute is an inner attribute (`#![expect(...)]`) at the top of the file. The `#[path]` is required because a hyphen cannot appear in a module name.

- One test file per source file, and the module is always named `tests`.
- Production files contain no `#[test]` functions and no inline `#[cfg(test)]` modules. A helper that only tests use belongs in the test file.
- `wd_rust_crate`, `wd_rust_binary` and `wd_rust_proc_macro` take the `*-test.rs` files out of the crate's `srcs` and compile them only into its `<name>_test` target (`split_rust_test_srcs` in `build/wd_rust_test.bzl`). A crate defined with `rust_library` directly does the same by hand: `exclude = ["*-test.rs"]` in the library's `srcs` glob, and `compile_data = glob(["*-test.rs"])` on its `wd_rust_test` (a `rust_test` built from a `crate` rejects `srcs`). An unconditional `mod` declaration of a test file therefore fails the production build.
- Crates that are test code throughout are exempt: a test-support crate in a `tests/` directory (e.g. `cxx/kj-rs/tests/`), and a `wd_rust_test` built from its own `srcs` (e.g. `tsan/`).
- A test binary that must set up process state on the main thread before any test runs, such as one that starts V8 (whose memory LeakSanitizer reads from the main thread at exit), takes `main_thread_setup = True` on its `wd_rust_test`. It then has no libtest: it declares its tests with `wd_test_main::tests![...]` in each module and its `main` with `wd_test_main::main!(setup = ...; modules)` (`build/rust/test_main/`). Filters, `--exact`, `--skip`, `--list` and sharding work as with libtest; an unregistered test function is dead code, which the lint build rejects.

## CXX BRIDGE: ASYNC AND ERROR HANDLING

### C++ calling async Rust (`extern "Rust"`)

Mark an `extern "Rust"` function `async` to generate a C++ function returning `kj::Promise<T>`. If the function borrows any references (including `&self`), it needs an explicit lifetime annotation, which in turn requires `unsafe`:

```rust
extern "Rust" {
    // Borrows &self — needs explicit lifetime + unsafe.
    async unsafe fn do_work<'a>(self: &'a MyType, arg: i32) -> Result<u64>;

    // Only owned parameters — no lifetime or unsafe needed.
    async fn do_work_owned(arg: i32) -> Result<u64>;
}
```

Without the explicit lifetime, the CXX macro requires the future to be `'static`, which fails if the async body references borrowed parameters.

### Rust calling async C++ (`extern "C++"`)

Mark an `extern "C++"` function `async` to wrap a C++ function returning `kj::Promise<T>` as a `!Send`, `!Unpin` `kj_rs::KjFuture` (requires a current KJ event loop). Single-loop callers (e.g. `kj_rs_tokio::spawn`) `.await` it directly; inside a `Send` future driven on the same KJ event loop (e.g. `IoContextRef::await_io`), call `.into_send()` (and wrap non-future loop-bound KJ objects in `kj_rs::LoopChecked` at their binding's construction site — see `cxx/kj-rs/README.md`):

```rust
unsafe extern "C++" {
    async fn request(
        this_: Pin<&mut HttpService>,
        method: HttpMethod,
        url: &[u8],
    ) -> Result<()>;
}
```

Note: `this_` is used instead of `self` because CXX's `self` receiver syntax doesn't support `Pin<&mut T>`. This is needed for C++ types with virtual methods where the Rust side calls into a pinned C++ object.

To yield to the KJ event loop in a future that KJ drives, as C++ `co_await kj::yield()` does, await `kj_rs::yield_now()`, never `tokio::task::yield_now()`: kj-rs polls a future when C++ first awaits its promise, woken or not, so tokio's yield may not yield at all. See "Yielding to the event loop" in `cxx/kj-rs/README.md`.

### Error handling across FFI

Functions returning `Result<T>` in `extern "Rust"` blocks translate to C++ functions that throw `kj::Exception` on error. The error type must implement `std::error::Error` (which provides `IntoKjException`). Recommended patterns:

- **`thiserror` enums**: Define a crate-level `Error` enum for structured errors. This is the preferred pattern for crates with multiple error cases.
- **`std::io::Error`**: Acceptable for purely I/O-related errors.
- **`cxx::KjError`**: Use the `kj` crate's error macros (`kj::failed!`, `kj::overloaded!`, `kj::disconnected!`, `kj::not_implemented!` to construct a value; `kj::fail_require!`, `kj::overloaded_require!`, `kj::disconnected_require!`, `kj::not_implemented_require!` to early-return `Err(...)`) when you need direct control over the KJ exception type. These mirror C++'s `KJ_EXCEPTION`/`KJ_FAIL_REQUIRE`/`KJ_UNIMPLEMENTED` macros from `kj/debug.h`; see `src/rust/kj/macros.rs`.

To hand an exception to the other side as a value rather than throwing it (an abort reason, the reason an event failed), declare a `KjException` argument or return value: `fn io_context_abort(id: u64, reason: KjException) -> Result<()>;` is `void io_context_abort(uint64_t id, kj::Exception reason)` in C++. Rust passes a `cxx::KjException`, built from a `cxx::KjError` with `cxx::KjException::from(error)`, and ownership moves with the call. The exception keeps its type, description, location and every detail. `KjException` is allowed only as a top-level argument or return value; see `src/rust/cxx/README.md`.

The reverse direction has a stricter, non-optional rule: any `extern "C++"` shim that can throw (`jsg::check()`, `KJ_REQUIRE`/`KJ_ASSERT`, constructing a `rust::String`/`rust::Vec` that can panic, etc.) **MUST** return `Result<T>`. The fork's generated shim catches every C++ exception at the bridge. For an infallible signature, ordinary exceptions become a Rust panic, which callers cannot handle; a `Result<T>` signature turns them into an `Err` instead (`//src/rust/cxx/gen/src/write.rs`, `write_cxx_function_shim`). `kj::CanceledException` is the exception: with either signature it propagates as a dedicated Rust panic, so cancellation unwinds rather than surfacing as an `Err` (`//src/rust/cxx/src/result.rs`, `into_result`). See `//src/rust/jsg/v8.rs` "Unwrappers" section for worked examples: `unwrap_string` is fallible (it constructs a `rust::String`), while `unwrap_boolean` and `unwrap_number` are the deliberate infallible counterexamples (no `jsg::check()`, no fallible construction). An infallible shim that can't throw at all, because it calls only V8 (which never throws a C++ exception, not even from a call that runs JavaScript) and builds nothing that can throw, is also `#[nothrow]` in `v8.rs`: the bridge calls it without catching, so cross-language LTO inlines it into Rust (`//src/rust/cxx/README.md`). Fallible shims typically funnel their C++-side `TryCatch`/`KJ_REQUIRE` handling into a `cxx::KjException`, which `impl From<cxx::KjException> for jsg::Error` (`//src/rust/jsg/lib.rs`) then converts back into a throwable JS error on the Rust side. That conversion keeps only the error's type, its message and whether it is marked `worker_do_not_log`, which throwing it then logs at `INFO` rather than `ERROR`, as C++ JSG does. A shim that can run JavaScript (a call, a coercion, a property read, array iteration), whose exception must reach JavaScript unchanged as in C++ JSG, instead leaves the exception pending and returns an empty result or `false` (`local_function_call`, `unwrap_string`, `local_object_get_property`), which Rust turns into an `Error` for which `is_pending()` is true and `Lock::throw_exception` throws nothing (all through `call_into_js()` in `jsg/v8.rs`); while an exception or a termination is already pending, such a shim, like every shim that passes a context to V8, calls nothing in V8 and fails the same way (`exceptionPending()` in `jsg/ffi.h`); `Lock::try_catch` catches such exceptions explicitly, and a shim that catches one in C++ decides with `catch_exception()` (`ffi.h`), which applies `jsg::Lock::tryCatch()`'s termination rule.

## CXX BRIDGE: BUILD WIRING

`wd_rust_crate` (and `wd_rust_binary`) generate, for each `cxx_bridge_src` / `cxx_bridge_srcs` entry, a companion `:<bridge>@cxx` cc_library — the C++ side of the bridge: the cxx-generated `<bridge>.rs.{h,cc}` plus the headers the bridge `include!()`s (`cxx_bridge_hdrs`, by default every `**/*.h` in the package). C++ consumers `#include` the generated header at the package's C++ include path — `<workerd/rust/<pkg>/<bridge>.rs.h>` for `src/rust/<pkg>`, `<workerd/server/<bridge>.rs.h>` for `src/workerd/server` — and depend on the crate; depend on `:<bridge>@cxx` alone if you only need the header. Any crate with a bridge auto-gets `//src/rust/cxx:cxx` and `//src/rust/cxx/kj-rs`.

### Rust → C++ (calling a C++ function from Rust)

Template: **`gen-compile-cache`**, whose `main.rs` bridge calls C++ `compile()`. The shim header is conventionally named `cxx-bridge.h` (or `bridge.h`):

```rust
unsafe extern "C++" {
    include!("workerd/rust/gen-compile-cache/cxx-bridge.h");
    fn compile(path: &str, source_code: &str) -> Vec<u8>;
}
```

1. Put the shim header **in the package** — the macro globs `**/*.h` into the generated `@cxx` library's `hdrs`, so the `include!` resolves. Keep it light (ideally just `#include <rust/cxx.h>` for `rust::Str` / `rust::Vec`).
2. Implement the function in a `.c++` exposed as a **separate `wd_cc_library`** (e.g. `gen-compile-cache`'s `:cxx-bridge`); the heavy C++ deps (JSG, etc.) live there, not in the shim header.
3. Add that `wd_cc_library` to the crate's `link_deps` so the symbol resolves at the final link.

### Avoiding the C++ → Rust → C++ dependency cycle

If a C++ library already depends on your crate (C++ → Rust) and you also add a Rust → C++ shim, the shim **must be a separate `cc_library`** from the one that depends on the crate, or Bazel reports a cycle. To pass a cxx shared struct to the shim without a cycle (see the `worker` crate's `:bridge`):

- The shim's `.c++` includes `<workerd/rust/<pkg>/<bridge>.rs.h>` and the shim `cc_library` depends on the generated `:<bridge>@cxx` for that header. This is acyclic: `:<bridge>@cxx` depends only on cxx/kj-rs, never on the shim, and the shim's symbol is resolved at the final link.
- **Forward-declare the struct in the shim _header_** — do not `#include` the generated `<bridge>.rs.h` there, because that generated header `#include`s your shim header, so including it back is circular. A forward declaration is enough for a `const T&` parameter; the full definition is only needed in the `.c++`.

cxx also supports **reusing a binding type across bridges** ([docs](https://cxx.rs/extern-c++.html#reusing-existing-binding-types)): the `worker` crate's `error.rs` / `ok.rs` / `kill_switch.rs` bridges reuse `ffi.rs`'s types by depending on `:ffi.rs@cxx`. Still, keep a struct that only crosses FFI within one crate in that crate's bridge.

**V8 handles must always cross the FFI as the shared `jsg::v8::ffi` types, never as a bare `usize`.** When another crate's bridge passes a V8 `Local`/`Global`, reuse the jsg shared struct via a type alias (`type Local = jsg::v8::ffi::Local;`) plus `include!("workerd/rust/jsg/v8.rs.h")`, and depend on `//src/rust/jsg` (which supplies the generated header transitively). Do not smuggle the handle word through a `usize` — the shared type keeps both sides in one canonical, cxx-verified definition. See `node-exceptions/lib.rs`. A handle that may be empty crosses as `ffi::MaybeLocal`, because cxx cannot name `Option<Local>`; convert it with `Local::from_ffi_maybe` / `Local::into_ffi_maybe` at the boundary and use `Option<Local>` everywhere else. The one exception is the `extern "C"` instance-property callbacks that `jsg` hands V8 as `AccessorNameGetterCallback`/`AccessorNameSetterCallback`: V8 calls them directly with `v8::Local` arguments, so they take each handle as a `usize`, and `ffi.c++` static-asserts that `v8::Local` is one trivially copyable pointer. Keep that confined to `jsg`.

### Testing crates that cross the FFI

A `rust_test` exercising code that calls into heavy C++ (V8, etc.) must link those impl symbols itself via `test_deps` — the production binary already links them, so only the standalone test binary needs them. Symptom if missing: undefined C++ symbols at test link.
