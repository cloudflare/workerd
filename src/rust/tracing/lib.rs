// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

//! Wrapper around the upstream `tracing` crate for workerd and edgeworker.
//!
//! Re-exports the upstream `tracing` API under the same crate name (`tracing`) so callers keep
//! standard `tracing::*` paths while allowing local extensions (such as [`LogPeriodically`] and
//! [`log_periodically!`]) and future macro or backend evolution in one place.

#![forbid(unsafe_code)]

pub mod periodic;

pub use periodic::DEFAULT_LOG_INTERVAL;
pub use periodic::LogPeriodically;
pub use tracing_upstream::*;

#[cfg(test)]
#[path = "lib-test.rs"]
mod tests;
