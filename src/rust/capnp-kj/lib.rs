// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

//! Cap'n Proto RPC from Rust over KJ's C++ RPC system.
//!
//! The code capnpc-rust generates (`Client` types and `Server` traits) runs unchanged: this
//! crate implements capnp-rust's capability hooks over C++ `capnp::ClientHook`s. There is one
//! RPC system in the process, KJ's. A Rust server is wrapped in a C++ `capnp::Capability::Server`
//! as soon as it becomes a client, so every capability Rust holds is a KJ capability, and KJ
//! does promise resolution, embargoes, pipelining and local calls.
//!
//! The API:
//!
//! - [`new_client`] turns a Rust server into a client, as `capnp_rpc::new_client` does, with the
//!   server's [`Cancellation`] stated.
//! - [`client_from_kj`] and [`client_into_kj`] move a capability between a C++
//!   `kj::Own<capnp::ClientHook>` ([`ClientHook`]) and a typed Rust client.
//! - [`from_kj`] and [`to_kj`] convert between a KJ exception and a `capnp::Error`, for Rust code
//!   that returns errors from capabilities to C++ or takes them from C++.
//! - In C++, `clientToRust()` and `clientFromRust<Interface>()` in `ffi.h` move a typed C++
//!   client to and from the `kj::Own<capnp::ClientHook>` that Rust takes.
//!
//! Everything is bound to one KJ event loop's thread, as KJ's capabilities are: a client, a
//! server and the calls between them must be used on the thread whose event loop they were
//! created on, and none of them is `Send`.
//!
//! Params and results are currently copied eagerly at the bridge in both directions. Because a
//! Cap'n Proto message with aliased pointers can expand on deep copy up to the reader's traversal
//! limit, neither a Rust server nor a Rust client should receive messages from an untrusted peer
//! (such as a sandboxed worker process calling into or answering the supervisor) until in-place
//! reads replace the copy.

mod client;
mod error;
mod ffi;
mod message;
mod server;

use std::rc::Rc;

/// The capnp crate whose types this crate's API uses, for code that names them.
pub use capnp;
use capnp::capability::FromClientHook;
use capnp::capability::FromServer;
use kj_rs::KjOwn;

pub use crate::error::from_kj;
pub use crate::error::to_kj;
pub use crate::ffi::bridge::ClientHook;
pub use crate::server::Cancellation;

/// Returns a client for `server`, served through KJ.
///
/// `cancellation` says what canceling a call does, as `$Cxx.allowCancellation` does for a C++
/// server, and must match the `$Cxx.allowCancellation` annotations on the file, the interface, and
/// its methods; see [`Cancellation`].
///
/// If copying a call's params fails, the bridge may still call the method once with unavailable
/// params and drop the returned future unpolled to learn whether it is a `-> stream` method. Put
/// handler work inside an `async fn` body or inside the returned future, so any code that runs
/// before the future is returned has no side effects and does not panic.
pub fn new_client<C, S>(server: S, cancellation: Cancellation) -> C
where
    C: FromServer<S>,
{
    let dispatch = C::from_server(Rc::new(server));
    let hook = ffi::bridge::new_rust_server_client(Box::new(server::RustServer::new(
        dispatch,
        cancellation,
    )));
    client_from_kj(hook)
}

/// Wraps a C++ capability as a typed Rust client.
pub fn client_from_kj<C: FromClientHook>(hook: KjOwn<ClientHook>) -> C {
    C::new(Box::new(client::KjClient::new(hook)))
}

/// Returns the C++ capability behind a typed Rust client.
pub fn client_into_kj<C: FromClientHook>(client: C) -> KjOwn<ClientHook> {
    client::KjClient::into_kj(client.into_client_hook())
}
