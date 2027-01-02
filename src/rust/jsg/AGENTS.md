# src/rust/jsg/

## OVERVIEW

Rust JSG: the Rust counterpart of C++ JSG (`src/workerd/jsg/`). Resources, structs and unions are
declared with the proc macros in `../jsg-macros`; V8 handles live in the `jsg::v8` module
(`v8.rs`); the C++ shims (`ffi.h`, `ffi.c++`, `ser.c++`) call V8 directly.

Before you open `v8.rs` (several thousand lines), `lib.rs` or `ffi.c++`, check
[`crate-map.md`](crate-map.md) (by topic) and [`cpp-to-rust.md`](cpp-to-rust.md) (by C++
construct): they say which file and symbol to read, so `rg` for the symbol rather than reading the
file top to bottom.

## READING C++ JSG

[Safety rule 3](safety.md#3-dont-build-on-c-jsg), "Don't build on C++ JSG", means Rust JSG must not
*call* C++ JSG: no `jsg::Lock`, `JSG_TRY`, `jsg::Ref` and the rest in the shims, except what the
rule allows. It does not mean "don't read C++ JSG". A port must match the C++ behaviour (error types
and messages, property placement, conversion order, edge cases), so read the C++ implementation,
including `src/workerd/jsg/jsg.h`, `value.h`, `resource.h` and `struct.h`, and the C++ API being
ported. The C++ is the specification until it is deleted.

## DOCS

[`README.md`](README.md) lists this directory's topic files under "Topic files": `safety.md`
(required before changing Rust JSG or its C++ shims), `resources.md`, `handles.md`,
`conversions.md`, `cpp-to-rust.md` and `crate-map.md`. Elsewhere:

| File | Read it for |
| --- | --- |
| [`README.md`](README.md) | RTTI and TypeScript, core types (`Lock`, `Rc`, `Weak`, `Realm`, nullish types, `Function<S>`), typed promises, errors, serialization, JSON, compiling scripts and Wasm, compatibility flags, Fast API |
| [`../jsg-macros/README.md`](../jsg-macros/README.md) | Attribute syntax of every `#[jsg_*]` macro, `custom_members`, GC tracing, heap snapshots |
| [`../jsg-cpp/AGENTS.md`](../jsg-cpp/AGENTS.md) | Taking, returning or holding a C++ JSG resource from Rust, or a Rust resource from C++ |
| [`../../workerd/io/io-context/AGENTS.md`](../../workerd/io/io-context/AGENTS.md) | Awaiting I/O or a JavaScript promise in a request: `IoContextRef` |
| [`../../../docs/reference/rust-review-checklist.md`](../../../docs/reference/rust-review-checklist.md) | What reviewers check in Rust JSG code |

## BEFORE ADDING A HELPER

Look it up in [`crate-map.md`](crate-map.md), which maps each topic to its file and symbols and
lists the helpers agents have rewritten, and `rg` for the name. Whatever you use, these rules
hold:

- Never add a method to `v8.rs` that converts between a Rust and a JavaScript value; implement
  `jsg::ToJS` / `jsg::FromJS`. See
  [Conventions of the `v8` module](handles.md#conventions-of-the-v8-module).
- For bytes a Worker sized, use `v8::ArrayBuffer::try_new` and `try_to_vec`, which throw a
  `RangeError` rather than abort. `BufferSource` has no `try_to_vec`: match its `Buffer` or
  `View` and call `try_to_vec` on the handle.
- Never rebuild a `kj::Exception` as a `KjError`, which drops its context and traces; use
  `cxx::KjException::set_description`.
- Never use `jsg_traced_unchecked!` to get past a `HoldsNoGcReferences` bound
  (`Traced + NoGcReferences`): give a type with nothing to trace `#[jsg_traced]`. Use
  `#[jsg_no_gc_references]`, which derives only `NoGcReferences`, for a value held untraced in an
  `IoOwned`.
- Yield to the KJ event loop with `kj_rs::yield_now`, never `tokio::task::yield_now`.

## TESTS

- `../jsg-test/`: integration tests that run in a real isolate through `jsg_test::Harness`
  (`Harness::new`, `Harness::with_flags`, `run_in_context`, whose callback gets an `EvalContext`
  with `eval`). One file per feature under
  `../jsg-test/tests/`; copy the nearest one (for example `resource_this.rs`, `typed_function.rs`,
  `termination.rs`).
- `../jsg-compile-tests/`: signatures that must or must not compile, for the lifetime and `Send`
  rules (`wd_rust_compile_test`). A snippet without `//~` annotations must compile; one with them
  must fail with exactly the errors they name, one annotation per error (see
  `build/wd_rust_compile_test.bzl`). Add one for every new lifetime or `Send`/`Sync` rule, and
  prefer error codes (`//~ ERROR E0597`) to message text, which changes between rustc versions.
- `jsg_test::Harness` runs outside any request, so a method that needs an `IoContext` can't run
  there; test it in a running worker, as `src/workerd/api/channel-interop/channel-interop-test.c++`
  does, or with a `.wd-test`.
- Unit tests sit beside their module as `<module>-test.rs` (`lib-test.rs`, `v8-test.rs`).

Differential tests follow "Differential tests" in [`../AGENTS.md`](../AGENTS.md). In Rust JSG
they compare values, exception types and messages, property descriptors, serialized bytes and
exception descriptions. Copy one of these:

- `../jsg-test/tests/exception_helpers.rs` is the simplest to copy: one table of edge-case inputs,
  `DESCRIPTIONS`, runs through each Rust function in `exception.rs` and the C++ JSG function it
  reimplements, and `assert_same_exception` compares the results. The C++ functions take no
  isolate, so the test calls them through `ffi::cpp_*` in the CXX bridge of `../jsg-test/lib.rs`.
- `../jsg-test/tests/serialization.rs` does the same inside an isolate: its `assert_round_trip`
  checks that `jsg::ser::serialize` writes the bytes `Harness::cpp_serialize` writes and that both
  implementations read them back alike, and `assert_deserialization_throws` checks that both throw
  the same error. `../jsg-test/tests/tunneled_exception.rs` does the same for tunneled exceptions.

The C++ side is reached through the `cpp_*` functions in `../jsg-test/lib.rs`, declared in
`../jsg-test/ffi.h`, with a `Harness::cpp_*` wrapper for one that needs the isolate; add one there
for the behaviour under test.
