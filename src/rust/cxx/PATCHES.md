# Differences from upstream cxx

The in-tree fork contains these major behavioral changes:

- **Exception handling instead of aborts.** Every FFI function except a `#[nothrow]` one reports
  failure through its return value in both directions. An `extern "Rust"` function that panics
  reports a `kj::Exception` to C++, while an `extern "C++"` function that throws reports the
  exception to Rust. Infallible Rust signatures panic when C++ throws. Return values travel through
  out parameters so no bridge shim is treated as truly `noexcept`. A Rust future that panics while
  C++ polls it rejects its `kj::Promise`, and a panic while C++ drops one is logged.
- **`#[nothrow]` extern C++ functions.** An `extern "C++"` function marked `#[nothrow]` is called
  without catching exceptions: its bridge shim calls the C++ function with no `try`/`catch` and
  returns its value through an out parameter as other shims do, and Rust declares the shim
  `extern "C-unwind"`. The shim then has no exception-handling personality, so cross-language LTO
  can inline it, and the C++ function, into Rust; LLVM doesn't inline a function into one with a
  different personality, and a C++ `noexcept` function that calls anything not known not to throw
  has one. A C++ exception that escapes anyway unwinds into Rust, which aborts the process at
  `catch_unwind` or at a function that can't unwind, as Rust can't catch a foreign exception.
- **Required lifetime annotations on returned references.** This supports the exception-safe bridge
  ABI.
- **KJ interoperability.** Bridge generation and `kj-rs` support KJ ownership, refcounting,
  `kj::Maybe`, `kj::Date`, exceptions, promises, and Rust futures.
- **`__WORKERD_CXX__`.** This preprocessor definition identifies the fork even though its crate and
  generated symbol names remain compatible with cxx.
- **Workerd build integration.** Bazel targets use workerd's in-tree Rust toolchain, crate vendor
  repository, Cap'n Proto/KJ dependency, formatting, and lint configuration.
- **No `scratch` dependency in `cxx-build`.** When no Cargo target directory can be found, the
  shared debugging directory is `$OUT_DIR/cxxbridge/shared/` rather than a `scratch` directory.
  `scratch` embeds the absolute `OUT_DIR` of its own build, which under Bazel is a per-build sandbox
  path, so depending on it made `cxx-build`'s metadata nondeterministic.
- **Generated code includes `rust/cxx.h`.** Upstream copies the parts of `rust/cxx.h` that a
  bridge uses, and the private helpers its generated code calls, into every generated file, so
  that the header doesn't have to be on the include path. Here every generated header and source
  includes `rust/cxx.h`, which defines all of those helpers unconditionally, so a generated file
  holds only the bridge's own declarations; `cxx.h` has no `CXXBRIDGE1_*` guards to copy by.
