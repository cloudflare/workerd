// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

use crate::drop_kept_results;
use crate::hang_drops;
use crate::hang_starts;
use crate::new_cancelable_echo_server;
use crate::new_echo_capability_server;
use crate::new_echo_server;
use crate::new_panicking_cancellation_echo_server;
use crate::new_partial_results_server;
use crate::new_per_method_echo_server;
use crate::new_results_keeping_server;
use crate::new_self_streaming_server;
use crate::rust_bounce;
use crate::rust_bounce_n;
use crate::rust_call_back;
use crate::rust_call_back_foreign;
use crate::rust_child_echo;
use crate::rust_direct_call_echo;
use crate::rust_echo;
use crate::rust_fail;
use crate::rust_hang;
use crate::rust_hang_cancelable;
use crate::rust_noop;
use crate::rust_pipeline_through_cap;
use crate::rust_resolve_echo;
use crate::rust_tail_echo;
use crate::rust_when_more_resolved;
use crate::rust_when_resolved;
use crate::rust_write;
use crate::rust_write_awaited_in_reverse;

#[cxx::bridge(namespace = "workerd::rust::capnp_kj::test")]
pub mod bridge {
    unsafe extern "C++" {
        include!("workerd/rust/capnp-kj/ffi.h");

        #[namespace = "capnp"]
        type ClientHook = capnp_kj::ClientHook;

        #[namespace = "workerd::rust::capnp_kj"]
        type CapabilityServer = capnp_kj::CapabilityServer;
    }

    extern "Rust" {
        /// A Rust `TestEcho` server that prefixes what it echoes with `prefix`.
        fn new_echo_server(prefix: &str) -> KjRc<ClientHook>;
        /// An `EchoServer` as a C++ `capnp::Capability::Server`, for C++ to own; canceling a
        /// call drops the server's future if `cancelable`.
        fn new_echo_capability_server(prefix: &str, cancelable: bool) -> KjOwn<CapabilityServer>;
        /// Like `new_echo_server`, but canceling a call drops the server's future.
        fn new_cancelable_echo_server(prefix: &str) -> KjRc<ClientHook>;
        /// Like `new_echo_server`, but only `hang()` may be canceled, and only if `cancel_hang`.
        fn new_per_method_echo_server(prefix: &str, cancel_hang: bool) -> KjRc<ClientHook>;
        /// Like `new_echo_server`, but its `Cancellation` panics.
        fn new_panicking_cancellation_echo_server(prefix: &str) -> KjRc<ClientHook>;
        /// A Rust `TestEcho` server whose methods write partial results and then fail or panic;
        /// see `PartialResultsServer`.
        fn new_partial_results_server() -> KjRc<ClientHook>;
        /// A Rust `TestEcho` server whose methods write their results and keep them past the end
        /// of the call; see `ResultsKeeper`. Only its `hang()` calls may be canceled.
        fn new_results_keeping_server() -> KjRc<ClientHook>;
        /// Drops the results that servers from `new_results_keeping_server` kept.
        fn drop_kept_results();
        /// A Rust `TestEcho` server whose `callBack()` streams to its callee; see `SelfStreamer`.
        fn new_self_streaming_server() -> KjRc<ClientHook>;
        /// How many Rust `hang()` calls have started.
        fn hang_starts() -> u32;
        /// How many Rust `hang()` calls have been dropped.
        fn hang_drops() -> u32;

        async fn rust_echo(echo: KjRc<ClientHook>, text: String) -> Result<String>;
        async fn rust_child_echo(
            echo: KjRc<ClientHook>,
            prefix: String,
            text: String,
        ) -> Result<String>;
        async fn rust_call_back(
            echo: KjRc<ClientHook>,
            callee: KjRc<ClientHook>,
            text: String,
        ) -> Result<String>;
        /// Calls `echo.callBack()` with a callee that `capnp_kj::new_client` didn't make.
        async fn rust_call_back_foreign(echo: KjRc<ClientHook>) -> Result<String>;
        async fn rust_noop(echo: KjRc<ClientHook>) -> Result<()>;
        async fn rust_pipeline_through_cap(echo: KjRc<ClientHook>) -> Result<String>;
        async fn rust_resolve_echo(
            echo: KjRc<ClientHook>,
            prefix: String,
            text: String,
        ) -> Result<String>;
        /// Awaits `ClientHook::when_more_resolved()` on `echo`, then calls `child(prefix).echo(text)`.
        async fn rust_when_more_resolved(
            echo: KjRc<ClientHook>,
            prefix: String,
            text: String,
        ) -> Result<String>;
        /// Awaits `Client::when_resolved()` on `echo`.
        async fn rust_when_resolved(echo: KjRc<ClientHook>) -> Result<()>;
        async fn rust_tail_echo(
            echo: KjRc<ClientHook>,
            callee: KjRc<ClientHook>,
            text: String,
        ) -> Result<String>;
        async fn rust_write(echo: KjRc<ClientHook>, chunks: Vec<String>) -> Result<String>;
        async fn rust_write_awaited_in_reverse(echo: KjRc<ClientHook>) -> Result<String>;
        async fn rust_fail(echo: KjRc<ClientHook>, description: String) -> Result<()>;
        async fn rust_hang(echo: KjRc<ClientHook>) -> Result<()>;
        async fn rust_hang_cancelable(echo: KjRc<ClientHook>) -> Result<()>;
        /// Calls `echo.bounce()` with `data` and returns the echoed bytes.
        async fn rust_bounce(echo: KjRc<ClientHook>, data: Vec<u8>) -> Result<Vec<u8>>;
        /// Calls `echo.echo()` directly through `ClientHook::call()`.
        async fn rust_direct_call_echo(echo: KjRc<ClientHook>, text: String) -> Result<String>;
        /// Calls `echo.bounce()` `count` times with `size` bytes; see lib.rs.
        async fn rust_bounce_n(echo: KjRc<ClientHook>, size: usize, count: u32) -> Result<()>;
    }
}
