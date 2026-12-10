// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

//! Conversions between capnp-rust errors and KJ exceptions.
//!
//! Both have the same four kinds. capnp-rust's decoding error kinds become `Failed`.
//!
//! A `capnp::Error` holds a kind, a description and detail entries, so a `kj::Exception` that
//! passes through Rust keeps its type, its description and its details, which decide what callers
//! do: whether a request reached a Durable Object, whether to retry it, whether an error is the
//! user's, why a script was killed (see `jsg/exception.h`, `worker-interface.h` and
//! `util/exception.h`). The description is kept whole, embedded NUL bytes included, but as a
//! `String`, so bytes that aren't UTF-8 become U+FFFD. The exception loses its file and line, which
//! become a location in the bridge, its context, and its remote and stack traces.

use capnp::Error;
use capnp::ErrorKind;
use cxx::KjError;
use cxx::KjException;
use cxx::KjExceptionType;

/// Converts the exception of a failed C++ call.
pub fn from_kj(e: &KjException) -> Error {
    let kind = match e.r#type() {
        KjExceptionType::Failed => ErrorKind::Failed,
        KjExceptionType::Overloaded => ErrorKind::Overloaded,
        KjExceptionType::Disconnected => ErrorKind::Disconnected,
        KjExceptionType::Unimplemented => ErrorKind::Unimplemented,
    };
    let description = String::from_utf8_lossy(e.description_bytes()).into_owned();
    let mut error = Error::new(kind, description);
    for (id, data) in e.details().unwrap_or_default() {
        error.set_detail(id, data);
    }
    error
}

/// Converts an error for C++.
pub fn to_kj(mut e: Error) -> KjError {
    let exception_type = match e.kind {
        ErrorKind::Overloaded => KjExceptionType::Overloaded,
        ErrorKind::Disconnected => KjExceptionType::Disconnected,
        ErrorKind::Unimplemented => KjExceptionType::Unimplemented,
        _ => KjExceptionType::Failed,
    };
    let description = match e.kind {
        // The kind already says what the error is; keep the description as C++ wrote it.
        ErrorKind::Failed
        | ErrorKind::Overloaded
        | ErrorKind::Disconnected
        | ErrorKind::Unimplemented => e.extra().to_owned(),
        _ => e.to_string(),
    };
    let error = KjError::new(exception_type, description);
    let ids: Vec<u64> = e.get_details().iter().map(|detail| detail.id).collect();
    if ids.is_empty() {
        return error;
    }
    // Moved out rather than copied; the ids are unique, as `set_detail()` keeps them.
    let details = ids
        .into_iter()
        .filter_map(|id| e.release_detail(id).map(|data| (id, data)))
        .collect();
    error.with_details(details)
}
