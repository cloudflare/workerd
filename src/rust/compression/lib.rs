// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

//! The compression engines behind node:zlib and the Compression Streams API, without JavaScript
//! bindings: zlib (through zlib-rs), brotli and zstd, the Node.js contexts over them, and the
//! one-shot driver.

pub mod alloc;
pub mod brotli;
pub mod node;
pub mod node_brotli;
pub mod node_zlib;
pub mod node_zstd;
pub mod oneshot;
pub mod output;
pub mod web;
pub mod zlib;
pub mod zstd;
