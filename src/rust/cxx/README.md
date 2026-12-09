# In-tree CXX fork

This directory contains Cloudflare's fork of [cxx](https://cxx.rs/), the C++/Rust
interop layer used by workerd. It was imported from the former
[`cloudflare/workerd-cxx`](https://github.com/cloudflare/workerd-cxx) repository and is now
built directly as part of workerd. The fork remains based on cxx, but adds the KJ integration
required by workerd.

The source is intentionally kept in tree so bridge changes can be developed, reviewed, and tested
atomically with their workerd consumers. Rust dependencies are resolved by
[`deps/rust/Cargo.toml`](../../../deps/rust/Cargo.toml), and the Bazel targets in this directory use
workerd's toolchains and external dependencies.

## Build targets

The main targets are:

- `//src/rust/cxx:cxx` — Rust runtime crate.
- `//src/rust/cxx:core` — C++ runtime and `<rust/cxx.h>`.
- `//src/rust/cxx:codegen` — bridge code generator used by `wd_rust_crate`.
- `//src/rust/cxx/kj-rs` — KJ smart-pointer, data-type, exception, and async integration.

Build or test the component from the workerd repository root:

```sh
bazel build //src/rust/cxx/...
bazel test //src/rust/cxx/...
```

Workerd bridge rules depend on these targets through in-tree labels; no external
`workerd-cxx` repository is involved.

## Fork-specific behavior

### `kj::Exception` and panic handling

Generated bridges use KJ's exception model:

- C++ exceptions cross into Rust as errors for `Result` signatures and as panics for infallible
  signatures.
- Rust `Result<T, E>` errors cross into C++ as `kj::Exception` values.
- `cxx::KjError` allows Rust code to control the KJ exception type and description.
- `KjException` in a bridge signature passes an exception as a value, in either direction: a
  function can take one as an argument or return one, also as the value of a `Result` return
  (`-> Result<KjException>`), and C++ sees a `kj::Exception` by value. On the Rust side it is
  `cxx::KjException` (`cxx::KjException::from(kj_error)` builds one), which owns a heap
  `kj::Exception`; ownership moves with the call, and the receiving side takes over the
  exception before the callee runs. It keeps the type, description, file, line and every detail.
  It is rejected anywhere else: behind a reference or pointer, in a slice, array, `Vec`, `Box`,
  `KjMaybe` or other container, in a struct field or a function pointer, and as the output of an
  `async fn`.
- A Rust function or future whose error is a `cxx::KjException` (`Result<T, cxx::KjException>`
  in its Rust signature) fails in C++ with that exception as it is, stack trace included, rather
  than with a new `FAILED` exception holding only its description.
- `kj::CanceledException` is preserved in both directions, except out of a Rust future: a
  promise rejects only with a `kj::Exception`, so a future that panics with a
  `CanceledException` payload while C++ polls it fails with a `FAILED` exception.
- Rust panics cross into C++ as `kj::Exception` rather than aborting the process. A panic while
  C++ polls a Rust future, whatever its output type, rejects the future's promise with a `FAILED`
  exception that holds the panic's message; a panic while C++ drops one, when it cancels the
  promise, is logged with `KJ_LOG(ERROR)`.
- `cxx::panic_message()` reads the message of a caught panic from its payload, for code that
  catches panics of its own.

### `#[nothrow]` C++ functions

Catching exceptions costs a few instructions per call, and stops LTO from inlining the call into
Rust. An `extern "C++"` function that can't throw can opt out with `#[nothrow]`:

```rust
unsafe extern "C++" {
    #[nothrow]
    unsafe fn fci_get_isolate(args: *mut FunctionCallbackInfo) -> *mut Isolate;
}
```

The bridge calls the function directly, with no `try`/`catch` and no error check. Its C++
declaration needs no `noexcept`, and shouldn't have one: a `noexcept` function that calls anything
not known not to throw gets an exception-handling personality (`__gxx_personality_v0`), and LLVM
doesn't inline it into a Rust function, which has Rust's. If the function throws anyway, the
exception unwinds into Rust (the bridge declares it `extern "C-unwind"`), which aborts the process
at `catch_unwind` or at a function that can't unwind, as Rust can't catch a foreign exception.
`#[nothrow]` can't be combined with a `Result` return, `async`, or a function pointer argument.

### KJ types

The `kj-rs` bridge supports:

- `kj::Own<T>`, `kj::Rc<T>`, and `kj::Arc<T>`.
- `kj::Maybe<T>` and `kj::Date`.
- Conversions provided by [`kj-rs/convert.h`](kj-rs/convert.h).

`kj_rs::KjWeakRc<T>` mirrors `kj::WeakRc<T>` for Rust code, which makes one with
`KjRc::downgrade()`; a bridge signature can't use it.

### Async functions

Bridge declarations support async calls in both directions:

- A C++ `kj::Promise<T>` is exposed to Rust as a `Future<Output = T>`.
- A Rust future is exposed to C++ as a `kj::Promise<T>`.

These bridge futures and promises are driven by the KJ event loop. Rust-native futures that do not
cross the bridge can still use executors such as Tokio.

Calling a C++ `async` function needs an event loop on the thread. The future it returns, a
`kj_rs::KjFuture`, belongs to that loop, so it is not `Send`. Its `into_send()` makes it a
`kj_rs::SendKjFuture`, which is `Send` and may move between OS threads with its loop: polling or
dropping it off the loop aborts the process. To hold another value of the loop in a `Send` future,
wrap it in a `kj_rs::LoopChecked`. See
[`kj-rs/README.md`](kj-rs/README.md#event-loop-bound-values-in-send-futures) for when to use each.

### Shared Rust type aliases

The fork includes support for reusing Rust type aliases across bridge modules, based on
[cxx pull request 1181](https://github.com/dtolnay/cxx/pull/1181).

See [`PATCHES.md`](PATCHES.md) for a concise inventory of the fork's major differences from
upstream cxx.
