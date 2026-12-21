# src/rust/jsg-cpp/

## OVERVIEW

Interop between Rust JSG and C++ JSG resources, for as long as both exist. Rust holds, takes and
returns a C++ JSG resource as a `jsg_cpp::Ref<T>`; C++ holds a Rust resource as a `RustRef<Tag>`
(`jsg-cpp.h`). It also resolves internal modules through `jsg::Lock::resolveInternalModule()`.
Its C++ side (`jsg-cpp.h`, `ffi.c++`) is the only Rust JSG shim code that may add uses of the C++
JSG constructs `INTEROP_CONSTRUCTS` lists; other shims may add only what rule 3, "Don't build on C++
JSG", in [`../jsg/safety.md`](../jsg/safety.md#3-dont-build-on-c-jsg) allows, and keep the uses
`src/rust/jsg/cpp-jsg-allowlist.txt` counts.

## WHEN TO USE

- A Rust API must take, return or hold an existing C++ JSG resource (`Fetcher`,
  `DurableObjectClass`), or call one of its methods.
- A C++ API must take, return or hold a Rust resource.

## WHEN NOT TO USE

- To reach V8, a context, a compat flag, the `IoContext` or KJ I/O. Use `jsg` (`v8`, `Lock`),
  `io-context` (`IoContextRef`) or `kj`. A shim that wraps C++ JSG only to get at one of those is
  rejected in review.
- To port a C++ helper that isn't a resource. Write it in Rust, or call the underlying KJ/V8
  through a plain bridge.
- To add a second path to a class that already has one: reuse its `CppResource` impl
  (`src/workerd/api/channel-interop` declares `Fetcher` and `DurableObjectClass`).
- To use more of C++ JSG in `jsg-cpp.h` or `ffi.c++` than the interop constructs that
  `INTEROP_CONSTRUCTS` in `src/rust/jsg/cpp-jsg-allowlist-test.py` lists.
  `//src/rust/jsg:cpp-jsg-allowlist-test` rejects any other construct not counted in
  `src/rust/jsg/cpp-jsg-allowlist.txt`, and those counts may only go down.

The per-type and per-method shims for a C++ class live with that class, as C++ API code (e.g.
`src/workerd/api/channel-interop/ffi.{h,c++}`), not here. They are interim: they go away with the
C++ class they bind, or with C++ JSG. The header comment of each shim file ends with a
`// TODO(cleanup): remove once ... are ported to Rust.` naming every C++ class or function the
file binds, as `channel-interop/ffi.h` does; a new shim file gets one too.

## API

- `CppResource` (unsafe trait): declares a cxx opaque type as a C++ class. Its `try_unwrap` and
  `wrap` call per-type shims that instantiate `cppRefTryUnwrap<T>()` / `cppRefWrap<T>()`.
- `Ref<T>`: strong, GC-traced reference; `get(lock)` lends `&T`, `clone(lock)` (it takes
  `&mut Lock`, unlike `jsg::Rc::clone`, which takes `&Lock`), `as_cpp(lock)`. Implements
  `FromJS`/`ToJS`/`TypeInfo`, so it works as a parameter, return or struct field. It is a
  `jsg::LockGuarded`: `Send` but not `Sync`, and every method panics given another isolate's
  `Lock`. A `Ref` field that is replaced or taken goes in a `jsg::Cell` or `jsg::RefCell`
  ([safety rule 2](../jsg/safety.md)).
- `call_cpp(lock, shim)`: call a per-method shim, which runs its C++ in `callCpp()`. A C++ exception
  becomes a pending JS exception and the Rust side gets `jsg::Error::pending()`. A shim that returns
  a value stores it in an out-slot, which Rust reads with `jsg_cpp::set_by_shim` after the call.
  Copy `Fetcher::subrequest_channel` in `src/workerd/api/channel-interop/ffi.rs` and its
  `fetcher_subrequest_channel` shim in `ffi.c++`.
- `unsafe call_cpp_for_ref::<T>(lock, shim)`: the same for a shim that returns a C++ resource
  through `callCppForRef<Class>()`; the shim must name exactly the class `T` stands for, not a
  subclass, because a base class may be at an offset in a subclass.
- `unsafe Ref::from_cpp(lock, inner)`: takes the reference a per-type shim, such as a getter,
  returns; `inner` must come from a `jsg::Ref` of exactly `T`'s class, for an object of `lock`'s
  isolate.
- `resolve_internal_module(lock, specifier)`: internal modules only, such as
  `node-internal:internal_inspect`. Pass only a specifier that exists.
- C++: `RustRef<Tag>` (`tryFrom`, `fromFfi`, `toFfi`), and `RustResourceWrapper`, a
  `jsg::TypeWrapperExtension` that lets C++ JSG signatures take and return a `RustRef<Tag>`.
  `tryFrom` accepts an object that inherits from a `Tag` wrapper, such as
  `Object.create(wrapper)`, as C++ JSG does for its own resources. The prototype walk is
  `findRustInstance(isolate, value, isInstance)`, for C++ that checks a Rust type without a
  `RustRef` (`ExecutionContext::tryUnwrapRust()` in `src/workerd/api/global-scope.c++`).

## TESTS

- `src/rust/jsg-test/tests/cpp_interop.rs` with `src/rust/jsg-test/cpp_interop.rs` and
  `cpp-interop.{h,c++}`: a Rust resource that takes, returns and holds C++ resources, and the
  reverse. Copy this when you add a `CppResource`.
- `src/workerd/api/channel-interop/channel-interop-test.c++` with its testonly
  `channel-interop-test-bridge` crate: the same against real `Fetcher`s in a running worker.
- `src/rust/jsg-compile-tests/cpp-ref-bridge-is-private.rs`: the raw bridge stays private.

While a Rust binding and the C++ API it replaces coexist, pin the C++ behaviour with a
differential test, as [TESTS in `../jsg/AGENTS.md`](../jsg/AGENTS.md#tests) describes.
