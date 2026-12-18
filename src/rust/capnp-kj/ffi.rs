// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

//! The bridge between capnp-rust's capability hooks and KJ's C++ RPC system.
//!
//! Every capability Rust holds is a C++ `capnp::ClientHook`, and a Rust server is wrapped in a C++
//! `capnp::Capability::Server` (`RustServerAdapter` in ffi.c++), so KJ delivers every call.
//! Messages cross as standalone copies, each with its own capability table, which the receiving
//! side reads in place:
//!
//! - A call from Rust copies its params into a KJ request (`client_send()`), and Rust reads a
//!   copy of its results (`call_response()`).
//! - A call to a Rust server gives the server a copy of its params (`dispatch_call()`), and the
//!   server's results are copied into the call's context (`context_set_results()`).
//!
//! `dispatch_call()` runs the Rust server's method until it first waits, as KJ runs a C++
//! server's until its first `co_await`; C++ takes the rest of a call that waits or fails with
//! `take_pending_call()`.

#![allow(
    unsafe_code,
    reason = "holds the cxx bridge, which expands to unsafe FFI glue"
)]

use crate::message::RustMessage;
use crate::server::RustServer;
use crate::server::dispatch_call;
use crate::server::take_pending_call;

#[cxx::bridge(namespace = "workerd::rust::capnp_kj")]
#[expect(
    clippy::elidable_lifetime_names,
    reason = "cxx needs explicit lifetimes on unsafe fns"
)]
pub mod bridge {
    unsafe extern "C++" {
        include!("workerd/rust/capnp-kj/ffi.h");

        /// A C++ `capnp::ClientHook`: a reference to a capability.
        #[namespace = "capnp"]
        type ClientHook;

        /// A C++ `capnp::PipelineHook`: the promised results of a call that is still running.
        #[namespace = "capnp"]
        type PipelineHook;

        /// A standalone C++ message with its own capability table.
        type CxxMessage;

        /// A call that C++ has sent for Rust: a promise for its response.
        type CxxCall;

        /// A pending resolution of a capability, from `ClientHook::whenMoreResolved()`.
        type CxxResolve;

        fn client_ptr(hook: &ClientHook) -> usize;
        fn client_get_resolved(hook: &ClientHook) -> KjMaybe<KjRc<ClientHook>>;
        fn client_when_more_resolved(hook: &ClientHook) -> Result<KjMaybe<KjOwn<CxxResolve>>>;
        async fn resolve_wait(resolve: KjOwn<CxxResolve>) -> Result<KjRc<ClientHook>>;
        async fn client_when_resolved(hook: KjRc<ClientHook>) -> Result<()>;
        /// A capability whose calls fail with `exception`.
        fn new_broken_cap(exception: KjException) -> KjRc<ClientHook>;

        /// Sends a call to `hook`, copying `params` into the request.
        fn client_send(
            hook: &ClientHook,
            interface_id: u64,
            method_id: u16,
            params: &RustMessage,
        ) -> Result<SentCall>;

        /// Sends a `-> stream` call to `hook`, copying `params` into the request.
        async fn client_send_streaming(
            hook: KjRc<ClientHook>,
            interface_id: u64,
            method_id: u16,
            params: Box<RustMessage>,
        ) -> Result<()>;

        /// Resolves to a copy of the results of a call that `client_send()` sent, once the call
        /// completes.
        async fn call_response(call: KjOwn<CxxCall>) -> Result<KjOwn<CxxMessage>>;

        /// `pointer_indices` is the path through the results to the capability, one pointer
        /// field index per level. Fails if the results are in and the path doesn't lead to a
        /// capability.
        fn pipeline_get_cap(
            pipeline: &PipelineHook,
            pointer_indices: &[u16],
        ) -> Result<KjRc<ClientHook>>;

        fn message_segment<'a>(message: &'a CxxMessage) -> &'a [u8];
        fn message_cap_count(message: &CxxMessage) -> usize;
        /// Returns a new reference to capability `index`.
        fn message_get_cap(
            message: Pin<&mut CxxMessage>,
            index: usize,
        ) -> KjMaybe<KjRc<ClientHook>>;

        /// A Rust server as a C++ `capnp::Capability::Server`, which KJ delivers calls to.
        type CapabilityServer;

        /// Wraps a Rust server of the interface with id `interface_id` in a C++
        /// `capnp::Capability::Server`.
        fn new_rust_server(server: Box<RustServer>, interface_id: u64) -> KjOwn<CapabilityServer>;
        /// Returns a client for `server`, which it owns.
        fn server_into_client(server: KjOwn<CapabilityServer>) -> KjRc<ClientHook>;

        /// A C++ `capnp::CallContextHook`: a call that C++ made to a Rust server.
        #[namespace = "capnp"]
        type CallContextHook;

        /// Copies `results` into the results of the call `context`.
        fn context_set_results(context: &CallContextHook, results: &RustMessage) -> Result<()>;
    }

    /// A call that C++ has sent for Rust.
    struct SentCall {
        /// The call, for `call_response()`.
        call: KjOwn<CxxCall>,
        /// The call's pipeline, if pipelining was enabled.
        pipeline: KjMaybe<KjRc<PipelineHook>>,
    }

    /// A call a Rust server was given, once dispatched.
    struct Dispatched {
        /// Whether the call succeeded when it was dispatched; if not, C++ takes the rest of the
        /// call, which waits or has failed, with `take_pending_call()`.
        complete: bool,
        /// Whether the method is a `-> stream` method.
        is_streaming: bool,
    }

    /// A segment of a Rust message.
    struct RustSegment<'a> {
        bytes: &'a [u8],
    }

    /// A Rust message's segments, returned in one FFI call. When the message has a single segment,
    /// `first` holds it and `all` is empty (no allocation). When it has more than one segment,
    /// `all` holds every segment and `first` is empty.
    struct RustSegments<'a> {
        first: &'a [u8],
        all: Vec<RustSegment<'a>>,
    }

    extern "Rust" {
        type RustMessage;
        /// The message's segments, in one FFI call. Slices are valid while the message lives and
        /// isn't written to, which the C++ caller must uphold, as nothing checks the lifetime in
        /// C++. The function is `unsafe` only because cxx requires it of a Rust function whose
        /// signature names a lifetime; calling it is safe.
        unsafe fn segments<'a>(self: &'a RustMessage) -> RustSegments<'a>;
        fn cap_count(self: &RustMessage) -> usize;
        fn get_cap(self: &RustMessage, index: usize) -> KjMaybe<KjRc<ClientHook>>;

        type RustServer;
        fn allows_cancellation(self: &RustServer, interface_id: u64, method_id: u16) -> bool;
        fn is_streaming_method(self: &RustServer, interface_id: u64, method_id: u16) -> bool;
        fn dispatch_call(
            server: &RustServer,
            interface_id: u64,
            method_id: u16,
            params: KjOwn<CxxMessage>,
            context: KjRc<CallContextHook>,
        ) -> Dispatched;
        /// The rest of the call that the server last dispatched, if `Dispatched::complete` was
        /// false; C++ takes it at once.
        async fn take_pending_call(server: &RustServer) -> Result<()>;
    }

    impl KjOwn<CapabilityServer> {}
    impl KjOwn<CxxMessage> {}
    impl KjOwn<CxxCall> {}
    impl KjOwn<CxxResolve> {}
}
