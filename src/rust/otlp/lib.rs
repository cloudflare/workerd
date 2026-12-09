// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

//! Turns one invocation's spans and logs into OTLP/HTTP export requests.
//!
//! C++ reports each span's open, updates and close to a `SpanBuffer` (`bridge`), and gets back
//! encoded `ExportTraceServiceRequest`s to POST to a collector's `/v1/traces` as
//! `application/x-protobuf`, or re-encoded as OTLP/JSON (`json`). Likewise it reports logs to a
//! `LogBuffer` and gets back `ExportLogsServiceRequest`s for `/v1/logs`. Everything between is decided here: what a span
//! looks like in OTLP (`rules`), how spans and logs are batched (`buffer`, `logs`), and the wire
//! format (`proto`). Sending the request is left to the caller.
//!
//! `proto` is public so that a caller handed a request encoded by another instance of this
//! exporter, one it does not trust, can decode it and encode it again before sending it on.

mod attributes;
mod bridge;
mod buffer;
mod json;
mod logs;
pub mod proto;
mod rules;

pub use json::encode as encode_json;
