// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0
// Copyright Joyent and Node contributors. All rights reserved. MIT license.

//! node:zlib's brotli contexts, as Node.js' `BrotliEncoderContext` and `BrotliDecoderContext`.

use crate::brotli;
use crate::brotli::BrotliDecoder;
use crate::brotli::BrotliEncoder;
use crate::node::CompressionError;
use crate::node::Context;
use crate::node::Mode;
use crate::output::Output;
use crate::zlib;

fn initialization_failed() -> CompressionError {
    CompressionError::new(
        "Could not initialize Brotli instance",
        "ERR_ZLIB_INITIALIZATION_FAILED",
        -1,
    )
}

fn param_set_failed() -> CompressionError {
    CompressionError::new(
        "Setting parameter failed",
        "ERR_BROTLI_PARAM_SET_FAILED",
        -1,
    )
}

pub struct BrotliEncoderContext {
    mode: Mode,
    // None if brotli could not allocate an instance.
    encoder: Option<BrotliEncoder>,
    flush: i32,
    last_result: bool,
    stream_end: bool,
    avail_in: usize,
    avail_out: usize,
}

impl BrotliEncoderContext {
    /// A context with a new encoder, as a stream handle has before `initialize()`. `mode` is the
    /// handle's mode number, which `work()` checks.
    #[must_use]
    pub fn new(mode: Mode) -> Self {
        let mut ctx = Self::new_uninitialized(mode);
        // As in Node.js, a failure here is reported by initialize().
        let _ = ctx.initialize();
        ctx
    }

    /// A context with no encoder yet, for a caller that calls `initialize()` straight away.
    #[must_use]
    pub fn new_uninitialized(mode: Mode) -> Self {
        Self {
            mode,
            encoder: None,
            flush: brotli::BROTLI_OPERATION_PROCESS,
            last_result: false,
            stream_end: false,
            avail_in: 0,
            avail_out: 0,
        }
    }

    /// Replaces the encoder with a new one.
    ///
    /// # Errors
    ///
    /// The error if brotli could not allocate it.
    pub fn initialize(&mut self) -> Result<(), CompressionError> {
        self.encoder = BrotliEncoder::new();
        if self.encoder.is_none() {
            return Err(initialization_failed());
        }
        Ok(())
    }

    /// `BrotliEncoderSetParameter()`.
    ///
    /// # Errors
    ///
    /// The error if brotli rejects the parameter.
    pub fn set_params(&mut self, key: i32, value: u32) -> Result<(), CompressionError> {
        if self
            .encoder
            .as_mut()
            .is_some_and(|encoder| encoder.set_parameter(key, value))
        {
            return Ok(());
        }
        Err(param_set_failed())
    }
}

// SAFETY: avail_out() is the space left by the engine, which reports what it wrote.
#[expect(unsafe_code, reason = "Context is an unsafe trait")]
unsafe impl Context for BrotliEncoderContext {
    fn set_flush(&mut self, flush: i32) {
        self.flush = flush;
    }

    fn work(&mut self, input: &[u8], output: Output<'_>) -> Result<(), &'static str> {
        let capacity = output.len();
        if self.mode != Mode::BrotliEncode {
            return Err("Mode should be BROTLI_ENCODE");
        }
        let encoder = self.encoder.as_mut().ok_or("State should not be empty")?;
        let step = encoder.compress(self.flush, input, output);
        self.last_result = step.result;
        self.stream_end = step.result && encoder.is_finished();
        self.avail_in = input.len() - step.consumed;
        self.avail_out = capacity - step.produced;
        Ok(())
    }

    fn avail_in(&self) -> usize {
        self.avail_in
    }

    fn avail_out(&self) -> usize {
        self.avail_out
    }

    fn clear_buffers(&mut self) {
        self.avail_in = 0;
        self.avail_out = 0;
    }

    fn error(&self) -> Option<CompressionError> {
        (!self.last_result).then(|| {
            CompressionError::new("Compression failed", "ERR_BROTLI_COMPRESSION_FAILED", -1)
        })
    }

    fn is_stream_end(&self) -> bool {
        self.stream_end
    }

    fn reset_stream(&mut self) -> Result<(), CompressionError> {
        self.initialize()
    }

    fn live_bytes(&self) -> usize {
        self.encoder.as_ref().map_or(0, BrotliEncoder::live_bytes)
    }
}

pub struct BrotliDecoderContext {
    mode: Mode,
    // None if brotli could not allocate an instance.
    decoder: Option<BrotliDecoder>,
    flush: i32,
    last_result: i32,
    // The Node.js error code of the last failure, if any.
    error: Option<String>,
    avail_in: usize,
    avail_out: usize,
}

impl BrotliDecoderContext {
    /// A context with a new decoder, as a stream handle has before `initialize()`. `mode` is the
    /// handle's mode number, which `work()` checks.
    #[must_use]
    pub fn new(mode: Mode) -> Self {
        let mut ctx = Self::new_uninitialized(mode);
        // As in Node.js, a failure here is reported by initialize().
        let _ = ctx.initialize();
        ctx
    }

    /// A context with no decoder yet, for a caller that calls `initialize()` straight away.
    #[must_use]
    pub fn new_uninitialized(mode: Mode) -> Self {
        Self {
            mode,
            decoder: None,
            flush: brotli::BROTLI_OPERATION_PROCESS,
            last_result: brotli::BROTLI_DECODER_RESULT_SUCCESS,
            error: None,
            avail_in: 0,
            avail_out: 0,
        }
    }

    /// Replaces the decoder with a new one. A previous failure stays reported, as in Node.js.
    ///
    /// # Errors
    ///
    /// The error if brotli could not allocate it.
    pub fn initialize(&mut self) -> Result<(), CompressionError> {
        self.decoder = BrotliDecoder::new();
        if self.decoder.is_none() {
            return Err(initialization_failed());
        }
        Ok(())
    }

    /// `BrotliDecoderSetParameter()`.
    ///
    /// # Errors
    ///
    /// The error if brotli rejects the parameter.
    pub fn set_params(&mut self, key: i32, value: u32) -> Result<(), CompressionError> {
        if self
            .decoder
            .as_mut()
            .is_some_and(|decoder| decoder.set_parameter(key, value))
        {
            return Ok(());
        }
        Err(param_set_failed())
    }
}

// SAFETY: avail_out() is the space left by the engine, which reports what it wrote.
#[expect(unsafe_code, reason = "Context is an unsafe trait")]
unsafe impl Context for BrotliDecoderContext {
    fn set_flush(&mut self, flush: i32) {
        self.flush = flush;
    }

    fn work(&mut self, input: &[u8], output: Output<'_>) -> Result<(), &'static str> {
        let capacity = output.len();
        if self.mode != Mode::BrotliDecode {
            return Err("Mode should have been BROTLI_DECODE");
        }
        let decoder = self.decoder.as_mut().ok_or("State should not be empty")?;
        let step = decoder.decompress(input, output);
        self.last_result = step.result;
        if step.result == brotli::BROTLI_DECODER_RESULT_ERROR {
            let code = decoder.error_code();
            self.error = (code != brotli::BROTLI_DECODER_NO_ERROR)
                .then(|| format!("ERR_{}", brotli::decoder_error_string(code)));
        }
        self.avail_in = input.len() - step.consumed;
        self.avail_out = capacity - step.produced;
        Ok(())
    }

    fn avail_in(&self) -> usize {
        self.avail_in
    }

    fn avail_out(&self) -> usize {
        self.avail_out
    }

    fn clear_buffers(&mut self) {
        self.avail_in = 0;
        self.avail_out = 0;
    }

    fn error(&self) -> Option<CompressionError> {
        if let Some(name) = &self.error {
            return Some(CompressionError::new(
                "Compression failed",
                name.clone(),
                -1,
            ));
        }
        if self.flush == brotli::BROTLI_OPERATION_FINISH
            && self.last_result == brotli::BROTLI_DECODER_RESULT_NEEDS_MORE_INPUT
        {
            // zlib's error for this, as brotli has none of its own.
            return Some(CompressionError::new(
                "Unexpected end of file",
                "Z_BUF_ERROR",
                zlib::Z_BUF_ERROR,
            ));
        }
        None
    }

    fn is_stream_end(&self) -> bool {
        self.last_result == brotli::BROTLI_DECODER_RESULT_SUCCESS
    }

    fn reset_stream(&mut self) -> Result<(), CompressionError> {
        self.initialize()
    }

    fn live_bytes(&self) -> usize {
        self.decoder.as_ref().map_or(0, BrotliDecoder::live_bytes)
    }
}

#[cfg(test)]
#[path = "node_brotli-test.rs"]
mod tests;
