// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0
// Copyright Joyent and Node contributors. All rights reserved. MIT license.

//! What node:zlib's contexts share: the modes, the error they report, and the interface the
//! stream handles and the one-shot driver use. The contexts follow Node.js' `node_zlib.cc`.

use std::borrow::Cow;

use crate::output::Output;

/// node:zlib's modes, numbered as in `zlib.constants`.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
#[repr(u8)]
pub enum Mode {
    None = 0,
    Deflate = 1,
    Inflate = 2,
    Gzip = 3,
    Gunzip = 4,
    DeflateRaw = 5,
    InflateRaw = 6,
    Unzip = 7,
    BrotliDecode = 8,
    BrotliEncode = 9,
    ZstdEncode = 10,
    ZstdDecode = 11,
}

impl Mode {
    /// The mode with this number.
    #[must_use]
    pub const fn from_u8(value: u8) -> Option<Self> {
        Some(match value {
            0 => Self::None,
            1 => Self::Deflate,
            2 => Self::Inflate,
            3 => Self::Gzip,
            4 => Self::Gunzip,
            5 => Self::DeflateRaw,
            6 => Self::InflateRaw,
            7 => Self::Unzip,
            8 => Self::BrotliDecode,
            9 => Self::BrotliEncode,
            10 => Self::ZstdEncode,
            11 => Self::ZstdDecode,
            _ => return None,
        })
    }

    /// The zlib mode with this number: `Deflate` through `Unzip`.
    #[must_use]
    pub const fn zlib_from_u8(value: u8) -> Option<Self> {
        match value {
            1..=7 => Self::from_u8(value),
            _ => None,
        }
    }
}

/// A failed operation as Node.js reports it: an Error with `code` and `errno` properties.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct CompressionError {
    pub message: Cow<'static, str>,
    pub code: Cow<'static, str>,
    pub errno: i32,
}

impl CompressionError {
    pub fn new(
        message: impl Into<Cow<'static, str>>,
        code: impl Into<Cow<'static, str>>,
        errno: i32,
    ) -> Self {
        Self {
            message: message.into(),
            code: code.into(),
            errno,
        }
    }
}

/// A rejected argument, which the binding throws as the named error type.
#[derive(Clone, Debug, PartialEq, Eq)]
pub enum ArgumentError {
    RangeError(String),
    Error(&'static str),
}

/// The interface of a node:zlib context. Each `work()` call takes its own buffers; the context
/// remembers how much of each was left, for `avail_in()`, `avail_out()` and the error checks.
///
/// # Safety
///
/// After `work()`, the first `output.len() - avail_out()` bytes of its output are initialized:
/// callers that pass uninitialized space read them.
#[expect(
    unsafe_code,
    reason = "callers read the output that avail_out() says work() wrote"
)]
pub unsafe trait Context {
    /// The flush mode of the following `work()` calls, in the library's own numbering.
    fn set_flush(&mut self, flush: i32);

    /// Node.js' `DoThreadPoolWork()`: compresses or decompresses `input` into `output`.
    ///
    /// # Errors
    ///
    /// The message of the Error to throw when the context was created with another family's mode,
    /// as a brotli or zstd handle constructed with another mode's number is.
    fn work(&mut self, input: &[u8], output: Output<'_>) -> Result<(), &'static str>;

    /// Input left unread by the last `work()`.
    fn avail_in(&self) -> usize;

    /// Output space left unused by the last `work()`.
    fn avail_out(&self) -> usize;

    /// Forgets the buffers of the last `work()`, as Node.js clears the stream's pointers after a
    /// write: `avail_in()` and `avail_out()` are 0 until the next `work()`.
    fn clear_buffers(&mut self);

    /// The error the last operation left, if any.
    fn error(&self) -> Option<CompressionError>;

    /// Whether the last `work()` reached the end of the stream.
    fn is_stream_end(&self) -> bool;

    /// Starts the stream again, keeping its parameters.
    ///
    /// # Errors
    ///
    /// The error Node.js reports if the reset fails.
    fn reset_stream(&mut self) -> Result<(), CompressionError>;

    /// The bytes the library holds for this context, for external memory accounting.
    fn live_bytes(&self) -> usize;
}

#[cfg(test)]
#[path = "node-test.rs"]
mod tests;
