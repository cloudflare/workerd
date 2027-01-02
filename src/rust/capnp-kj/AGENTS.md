# src/rust/capnp-kj/

## OVERVIEW

Cap'n Proto RPC from Rust over KJ's C++ RPC system. The `Client` types and `Server` traits that
capnpc-rust generates run unchanged: this crate implements capnp-rust's capability hooks over
C++ `capnp::ClientHook`s. The process has one RPC system, KJ's. A Rust server is wrapped in a
C++ `capnp::Capability::Server`, either when it becomes a client or when it is handed to C++
without one, so KJ does promise resolution, embargoes, pipelining and local calls. There is no
`capnp-rpc` crate in the tree; this is the only way Rust makes or serves Cap'n Proto calls.

## WHEN TO USE

- Rust implements a Cap'n Proto interface that C++ (or a remote peer over a C++ `RpcSystem`)
  calls, or Rust calls a capability that C++ holds.
- Generated Rust code comes from `wd_capnp_library`, which declares `<file>_capnp_rust` next to
  the C++ `<file>_capnp`; depend on that and on `@crates_vendor//capnp`.
- To hand a capability to C++, your bridge includes `workerd/rust/capnp-kj/ffi.h` and aliases
  the two C++ types, each in its own C++ namespace:

  ```rust
  include!("workerd/rust/capnp-kj/ffi.h");

  #[namespace = "capnp"]
  type ClientHook = capnp_kj::ClientHook;

  #[namespace = "workerd::rust::capnp_kj"]
  type CapabilityServer = capnp_kj::CapabilityServer; // only to hand over a server
  ```

  Your crate lists `//src/rust/capnp-kj:ffi` in `cxx_bridge_deps` and depends on
  `//src/rust/capnp-kj`. `tests/ffi.rs` and `tests/BUILD.bazel` are a complete example.

## WHEN NOT TO USE

- For Cap'n Proto data with no capabilities (reading or building messages), use the generated
  code and the `capnp` crate directly.
- For JSON whose shape a schema defines, use `src/rust/capnp-serde-json`.
- With an untrusted peer, such as one in another trust domain. Params and results are copied
  eagerly at the bridge in both directions, and a message with aliased pointers can grow on deep
  copy up to the reader's traversal limit.
- To port a C++ server that calls `setPipeline()` or `tailCall()`: a Rust server's
  `set_pipeline`, `tail_call` and `direct_tail_call` fail with `UNIMPLEMENTED` (`server.rs`).

## API

- `new_client(server, Cancellation)`: a client for a Rust server, as `capnp_rpc::new_client`
  would make one. Read `Cancellation`'s doc comment in `server.rs` before choosing a variant:
  nothing checks it against the schema.
- `new_server(server, Cancellation)`: the Rust server as a `KjOwn<CapabilityServer>`, a C++
  `capnp::Capability::Server` with no client yet, for C++ to own and serve. Use it when C++ must
  control the server's lifetime, such as revoking it.
- Both are generic over the generated client type `C`, with `C: FromServer<S> + HasTypeId`,
  which every generated client meets; a generic caller states that bound. `new_server` returns
  no `C`, so name it: `new_server::<my_capnp::foo::Client, _>(server, cancellation)`.
- `client_from_kj(KjRc<ClientHook>)` / `client_into_kj(client)`: move a capability between C++
  and a typed Rust client. In C++, `clientToRust()` and `clientFromRust<Interface>()` (`ffi.h`)
  do the other half.
- In C++, `RevocableRustServer<T>` (`ffi.h`) serves a `new_server()` result under
  `capnp::RevocableServer`: revoking or destroying it fails new and in-flight calls at once, as for
  a C++ server, and drops in-flight futures whatever `Cancellation` says. Use it rather than a
  `RevocableServer` built by hand; its comment in `ffi.h` says what that gets wrong. `T` must be
  exactly the interface the server was made for (not a superclass; cast the client up instead) and
  must not be generic. It can be neither copied nor moved: hold it in place, in `kj::heap()` or in
  `kj::Maybe::emplace()`.
- `from_kj` / `to_kj`: convert between a KJ exception and a `capnp::Error`.
- The re-exported `capnp` crate, for code that names its types.

Everything is bound to the thread of one KJ event loop: no client, server or call is `Send`.
Do work inside the `async` body or the returned future, not before it: if copying a call's
params fails, the bridge may call the method with unavailable params and drop the future unpolled
to learn whether it is a `-> stream` method (`new_client` docs).

## PERFORMANCE

Each crossing copies the message. `tests/bench-capnp-kj.c++` (`wd_cc_benchmark`
`bench-capnp-kj`) measures a call between each pair of C++ and Rust client and server, against
C++ to C++, and the copy alone at 0 B to 256 KiB. `RustMessage` starts with a 2 KiB first segment
when no size hint is given (`message.rs`). Run the benchmark before you route a hot path or large
payloads through the bridge.

## TESTS

`tests/`: `test.capnp` (via `wd_capnp_library`), the testonly crate `capnp-kj-test-rust`
(`lib.rs`, with its bridge in `ffi.rs`, which exports Rust `TestEcho` servers as
`KjRc<ClientHook>`, or as `KjOwn<CapabilityServer>` for C++ to serve, and Rust clients that take
a C++ capability as a `KjRc<ClientHook>`), and the C++ `kj_test` `capnp-kj-test.c++` that drives
them on a KJ event loop. Add a case to both: a Rust function in `tests/lib.rs`, exported in
`tests/ffi.rs`, and a `KJ_TEST` that calls it. `message-test.rs`, beside `message.rs`, unit-tests
`RustMessage`'s segment sizing.
