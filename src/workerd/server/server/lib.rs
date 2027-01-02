// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

//! workerd's server: the single-tenant Workers runtime.
//!
//! The server reads the config (workerd.capnp), builds the service graph, binds the sockets, and
//! runs the event loop. Everything that touches the isolate is delegated to the C++ worker
//! factory (worker-factory.h) through the bridge in `bridge`; the server owns the rest:
//! config interpretation, bindings and channel numbering, services, listeners, actors, dynamic
//! workers, drain and the test and bench runners.

pub mod actor;
pub mod actor_alarms;
pub mod alarm_elsewhere;
pub mod alarm_scheduler;
pub mod alarm_store;
pub mod alarm_system;
pub mod bench;
pub mod bindings;
pub mod bridge;
pub mod channels;
pub mod cluster;
pub mod config;
pub mod container;
pub mod cron;
pub mod entry;
pub mod in_process;
pub mod isolate_cache;
pub mod listen;
pub mod loader;
pub mod log;
#[cfg(target_os = "linux")]
mod memory;
pub mod moved;
pub mod multithread;
pub mod otlp_export;
pub mod process;
pub mod pyodide;
pub mod run;
pub mod services;
pub mod tasks;
pub mod telemetry;
pub mod worker;

pub use bindings::MAX_ISOLATE_MEMORY_MB;

/// Tightest finite Linux cgroup memory limit governing this process, in bytes (`None` outside
/// Linux or when no finite cgroup limit is configured).
#[must_use]
pub(crate) fn cgroup_memory_limit_bytes() -> Option<u64> {
    #[cfg(target_os = "linux")]
    {
        memory::limit_bytes()
    }
    #[cfg(not(target_os = "linux"))]
    {
        None
    }
}

pub type Error = cxx::KjError;
pub type Result<T> = std::result::Result<T, Error>;

fn random_bytes<const N: usize>() -> [u8; N] {
    let mut bytes = [0; N];
    boring::rand::rand_bytes(&mut bytes)
        .unwrap_or_else(|_| unreachable!("BoringSSL RAND_bytes always returns 1"));
    bytes
}
