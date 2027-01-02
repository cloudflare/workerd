# src/rust/kj/

## OVERVIEW

Rust wrappers for a few KJ classes: `kj::HttpService` and its responses, `kj::HttpHeaders`,
and KJ's async streams. Also KJ-style error macros. The crate is named `kj`, and its bridges
use the C++ namespace `kj::rust` (`ffi.h`), an exception to the `workerd::rust::*` convention in
`src/rust/AGENTS.md`. Wrapping the KJ types themselves (`KjOwn`,
`KjMaybe`, `KjRc`, promises and futures, `KjDate`) and the event loop's own calls
(`kj_rs::yield_now()`, which is `kj::yield()`) is the job of `//src/rust/cxx/kj-rs`, not this
crate; see `src/rust/cxx/kj-rs/README.md`.

## WHEN TO USE

- Rust implements an HTTP service that C++ calls in-process: implement `http::Service` and hand
  C++ a `DynHttpService`, which C++ calls directly. It is not a `kj::HttpService`, and nothing
  adapts it into one, so it can't go where C++ expects a `kj::HttpService`.
- Rust calls a C++ `kj::HttpService` that C++ hands it as a `KjOwn`: wrap it in
  `http::CxxService`.
- Rust reads or writes a `kj::AsyncInputStream` / `kj::AsyncOutputStream` that C++ handed it,
  or passes a `kj::TaskSet` on to C++ (`io::TaskSet`).
- Any crate returns `kj::Result<T>` (`Result<T, cxx::KjError>`) and builds its errors with the
  macros in `macros.rs` (see "Error handling across FFI" in `src/rust/AGENTS.md`).

## WHEN NOT TO USE

- For HTTP on a real socket in the Rust server, use `src/rust/cxx/kj-hyper`. For tokio-backed
  KJ I/O, use `src/rust/cxx/kj-rs-io`.
- Don't bind a KJ type a second time in another crate's bridge: a C++ type gets one binding, and
  for KJ types it is this crate's, which other crates reuse through a cxx type alias (see
  "Porting C++ to Rust" in `src/workerd/io/AGENTS.md`).
- Don't add workerd types here: the crate's C++ side depends only on KJ
  (`@capnp-cpp//src/kj`, `@capnp-cpp//src/kj/compat:kj-http`) and `//src/rust/cxx-integration`.

## API

- `http::Service` (async trait, `?Send`): `request()` and `connect()`, returning
  `ServiceResult`, whose error is the whole `kj::Exception`. `Service::into_ffi()` boxes an
  implementation as `DynHttpService`, which C++ receives as `rust::Box<DynHttpService>` and
  calls through its `request`/`connect`. `connect()` has an immediate outbound parameter,
  `settings.tls_starter`, which must be set before the call returns: an implementation that sets
  it can't be an `async fn`, whose body runs only when first polled. Set it, then return a future
  made with an `async` block (see the `Service::connect` docs).
- `http::CxxService`: a C++ `kj::HttpService`, owned through a `KjOwn`, seen as a `Service`.
- `http::HeaderTable`, `Headers`, `HeadersRef` (`get`, `get_by_id`, `get_by_name`,
  `clone_shallow`), `HeaderId` (built-in headers), `CustomHeaderId`; `Method`;
  `ServiceResponse::send`/`accept_websocket`; `ConnectResponse::accept`/`reject`.
- `io::AsyncInputStream::try_read`/`try_get_length`, `io::AsyncOutputStream::write`,
  `io::AsyncIoStream`.
- `OwnOrRef` and `OwnOrMut` (`own.rs`): how a wrapper holds a C++ object that it may own as
  `KjOwn<T>` or borrow. Use `OwnOrMut` when C++ never lends a `const T&`.

The raw bridge functions in `http::ffi` that return headers as a `KjOwn` are `unsafe`, because
the `KjOwn` doesn't keep alive what the headers refer to: `new_http_headers` refers to its table,
and `clone_shallow` to the source headers' table, names and values, which must stay alive and
unchanged. Use the safe wrappers (`Headers::new`, `HeadersRef::clone_shallow`), which do that.

## TESTS

- `tests/`: a testonly Rust crate (`tests/lib.rs`, whose bridge exports Rust functions) driven by a
  C++ `kj_test` (`tests/ffi-test.c++`). Copy this when you add a wrapper: C++ builds the KJ
  objects, calls into Rust and checks the result.
- `compile-tests/`: `wd_rust_compile_test` snippets that must not compile, each annotating the
  error it expects (`//~ ERROR E0133`).
