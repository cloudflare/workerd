// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0
// Copyright Joyent and Node contributors. All rights reserved. MIT license.

//! node:zlib's zstd contexts, as Node.js' `ZstdCompressContext` and `ZstdDecompressContext`.
//!
//! zstd allocates with malloc, so these contexts report no external memory; `context_size()`
//! gives their size for heap snapshots.

use crate::node::CompressionError;
use crate::node::Context;
use crate::node::Mode;
use crate::output::Output;
use crate::zstd;
use crate::zstd::ZstdCompressor;
use crate::zstd::ZstdDecompressor;
use crate::zstd::ZstdResult;

fn initialization_failed() -> CompressionError {
    CompressionError::new(
        "Could not initialize Zstd instance",
        "ERR_ZLIB_INITIALIZATION_FAILED",
        -1,
    )
}

fn param_set_failed(result: ZstdResult) -> CompressionError {
    CompressionError::new(
        format!("Setting parameter failed: {}", result.error_name()),
        "ERR_ZSTD_PARAM_SET_FAILED",
        -1,
    )
}

/// Records a failed zstd call's error code, and returns the error Node.js reports for it.
fn check(result: ZstdResult, error: &mut i32, code: &'static str) -> Result<(), CompressionError> {
    if result.is_error() {
        *error = result.error_code();
        return Err(CompressionError::new(result.error_name(), code, -1));
    }
    Ok(())
}

pub struct ZstdEncoderContext {
    mode: Mode,
    // None if zstd could not allocate a context.
    cctx: Option<ZstdCompressor>,
    flush: i32,
    last_result: ZstdResult,
    error: i32,
    // The last call ended a frame and filled the output exactly, so the caller will call again
    // with no new input to look for more output.
    frame_ended_at_output_end: bool,
    avail_in: usize,
    avail_out: usize,
}

impl ZstdEncoderContext {
    /// A context with a new zstd context. `mode` is the handle's mode number, which `work()`
    /// checks.
    #[must_use]
    pub fn new(mode: Mode) -> Self {
        Self {
            mode,
            cctx: ZstdCompressor::new(),
            flush: zstd::ZSTD_E_CONTINUE,
            last_result: ZstdResult::default(),
            error: 0,
            frame_ended_at_output_end: false,
            avail_in: 0,
            avail_out: 0,
        }
    }

    /// Sets the pledged source size, unless it is `ZSTD_CONTENTSIZE_UNKNOWN`.
    ///
    /// # Errors
    ///
    /// The error if zstd has no context or rejects the size.
    pub fn initialize(&mut self, pledged_src_size: u64) -> Result<(), CompressionError> {
        let cctx = self.cctx.as_mut().ok_or_else(initialization_failed)?;
        if pledged_src_size != zstd::ZSTD_CONTENTSIZE_UNKNOWN {
            let result = cctx.set_pledged_src_size(pledged_src_size);
            check(result, &mut self.error, "ERR_ZSTD_COMPRESSION_FAILED")?;
        }
        Ok(())
    }

    /// `ZSTD_CCtx_setParameter()`, for the parameters this streaming interface supports.
    ///
    /// # Errors
    ///
    /// The error for an unsupported parameter, or one zstd rejects.
    pub fn set_params(&mut self, key: i32, value: i32) -> Result<(), CompressionError> {
        // Experimental parameters can require stable buffers across writes or change the frame
        // format, so only the stable ones are permitted.
        match key {
            zstd::ZSTD_C_COMPRESSION_LEVEL
            | zstd::ZSTD_C_WINDOW_LOG
            | zstd::ZSTD_C_HASH_LOG
            | zstd::ZSTD_C_CHAIN_LOG
            | zstd::ZSTD_C_SEARCH_LOG
            | zstd::ZSTD_C_MIN_MATCH
            | zstd::ZSTD_C_TARGET_LENGTH
            | zstd::ZSTD_C_STRATEGY
            | zstd::ZSTD_C_TARGET_CBLOCK_SIZE
            | zstd::ZSTD_C_ENABLE_LONG_DISTANCE_MATCHING
            | zstd::ZSTD_C_LDM_HASH_LOG
            | zstd::ZSTD_C_LDM_MIN_MATCH
            | zstd::ZSTD_C_LDM_BUCKET_SIZE_LOG
            | zstd::ZSTD_C_LDM_HASH_RATE_LOG
            | zstd::ZSTD_C_CONTENT_SIZE_FLAG
            | zstd::ZSTD_C_CHECKSUM_FLAG
            | zstd::ZSTD_C_DICT_ID_FLAG
            | zstd::ZSTD_C_JOB_SIZE
            | zstd::ZSTD_C_OVERLAP_LOG => {}
            // Multithreaded compression starts up to `value` threads per context. The parameter
            // is accepted for Node.js compatibility, but compression stays on the calling
            // thread; jobSize and overlapLog only affect multithreaded compression.
            zstd::ZSTD_C_NB_WORKERS => return Ok(()),
            _ => {
                return Err(CompressionError::new(
                    format!("Unsupported Zstd compression parameter: {key}"),
                    "ERR_ZSTD_PARAM_SET_FAILED",
                    -1,
                ));
            }
        }
        let cctx = self.cctx.as_mut().ok_or_else(initialization_failed)?;
        let result = cctx.set_parameter(key, value);
        if result.is_error() {
            return Err(param_set_failed(result));
        }
        Ok(())
    }

    /// The zstd context's size, for heap snapshots.
    #[must_use]
    pub fn context_size(&self) -> usize {
        self.cctx.as_ref().map_or(0, ZstdCompressor::size)
    }
}

// SAFETY: avail_out() is the space left by the engine, which reports what it wrote.
#[expect(unsafe_code, reason = "Context is an unsafe trait")]
unsafe impl Context for ZstdEncoderContext {
    fn set_flush(&mut self, flush: i32) {
        self.flush = flush;
    }

    fn work(&mut self, input: &[u8], output: Output<'_>) -> Result<(), &'static str> {
        let capacity = output.len();
        if self.mode != Mode::ZstdEncode {
            return Err("Mode should be ZSTD_ENCODE");
        }
        let cctx = self
            .cctx
            .as_mut()
            .ok_or("Zstd context should not be null")?;
        self.avail_in = input.len();
        self.avail_out = capacity;

        // When a frame ends exactly at the end of the output, the one-shot driver and the
        // stream's JavaScript loop call again with no new input in case more output is pending.
        // With ZSTD_e_end that call would begin a new frame and end it at once, appending an
        // empty frame.
        if self.frame_ended_at_output_end && self.flush == zstd::ZSTD_E_END && input.is_empty() {
            self.frame_ended_at_output_end = false;
            return Ok(());
        }

        let step = cctx.compress(input, output, self.flush);
        self.last_result = step.result;
        if step.result.is_error() {
            self.error = step.result.error_code();
        }
        self.avail_in -= step.consumed;
        self.avail_out -= step.produced;
        self.frame_ended_at_output_end = !step.result.is_error()
            && step.result.value() == 0
            && self.flush == zstd::ZSTD_E_END
            && self.avail_out == 0;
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
        (self.error != 0).then(|| {
            CompressionError::new(
                format!(
                    "Zstd compression failed: {}",
                    zstd::error_string(self.error)
                ),
                "ERR_ZSTD_COMPRESSION_FAILED",
                -1,
            )
        })
    }

    fn is_stream_end(&self) -> bool {
        // ZSTD_compressStream2() returns 0 once ZSTD_e_end has flushed the whole frame.
        !self.last_result.is_error() && self.last_result.value() == 0
    }

    fn reset_stream(&mut self) -> Result<(), CompressionError> {
        if let Some(cctx) = &mut self.cctx {
            let result = cctx.reset_session();
            check(result, &mut self.error, "ERR_ZSTD_COMPRESSION_FAILED")?;
        }
        self.frame_ended_at_output_end = false;
        Ok(())
    }

    fn live_bytes(&self) -> usize {
        0
    }
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
enum FrameState {
    BeforeFirstFrame,
    InFrame,
    BetweenFrames,
    // Input after the last frame that doesn't start another frame. It is ignored, as in Node.js.
    TrailingInput,
}

pub struct ZstdDecoderContext {
    mode: Mode,
    // None if zstd could not allocate a context.
    dctx: Option<ZstdDecompressor>,
    flush: i32,
    error: i32,
    frame_state: FrameState,
    // After a frame ends, the first 4 bytes of what follows are checked against the zstd and
    // skippable frame magic numbers, possibly across several writes. 4 means no check is pending.
    next_frame_prefix_size: usize,
    may_be_zstd_frame: bool,
    may_be_skippable_frame: bool,
    avail_in: usize,
    avail_out: usize,
}

/// The n-th byte of a little-endian 32-bit magic number.
const fn magic_byte(magic: u32, i: usize) -> u8 {
    magic.to_le_bytes()[i]
}

impl ZstdDecoderContext {
    /// A context with a new zstd context. `mode` is the handle's mode number, which `work()`
    /// checks.
    #[must_use]
    pub fn new(mode: Mode) -> Self {
        Self {
            mode,
            dctx: ZstdDecompressor::new(),
            flush: zstd::ZSTD_E_CONTINUE,
            error: 0,
            frame_state: FrameState::BeforeFirstFrame,
            next_frame_prefix_size: 4,
            may_be_zstd_frame: false,
            may_be_skippable_frame: false,
            avail_in: 0,
            avail_out: 0,
        }
    }

    /// Checks that zstd allocated a context.
    ///
    /// # Errors
    ///
    /// The error if it could not.
    pub fn initialize(&self) -> Result<(), CompressionError> {
        if self.dctx.is_none() {
            return Err(initialization_failed());
        }
        Ok(())
    }

    /// `ZSTD_DCtx_setParameter()`, for `ZSTD_d_windowLogMax`, the one parameter supported.
    ///
    /// # Errors
    ///
    /// The error for another parameter, or a value zstd rejects.
    pub fn set_params(&mut self, key: i32, value: i32) -> Result<(), CompressionError> {
        if key != zstd::ZSTD_D_WINDOW_LOG_MAX {
            return Err(CompressionError::new(
                format!("Unsupported Zstd decompression parameter: {key}"),
                "ERR_ZSTD_PARAM_SET_FAILED",
                -1,
            ));
        }
        let dctx = self.dctx.as_mut().ok_or_else(initialization_failed)?;
        let result = dctx.set_parameter(key, value);
        if result.is_error() {
            return Err(param_set_failed(result));
        }
        Ok(())
    }

    /// The zstd context's size, for heap snapshots.
    #[must_use]
    pub fn context_size(&self) -> usize {
        self.dctx.as_ref().map_or(0, ZstdDecompressor::size)
    }

    /// Checks the next bytes of input against the frame magic numbers. Returns false once they
    /// can't start a frame.
    fn check_next_frame_prefix(&mut self, input: &[u8]) -> bool {
        let wanted = 4 - self.next_frame_prefix_size;
        for &byte in input.iter().take(wanted) {
            let i = self.next_frame_prefix_size;
            self.next_frame_prefix_size += 1;
            if byte != magic_byte(zstd::ZSTD_MAGICNUMBER, i) {
                self.may_be_zstd_frame = false;
            }
            // The low 4 bits of a skippable frame's magic number vary.
            #[expect(clippy::cast_possible_truncation, reason = "the mask's low byte")]
            let skippable_byte = if i == 0 {
                byte & zstd::ZSTD_MAGIC_SKIPPABLE_MASK as u8
            } else {
                byte
            };
            if skippable_byte != magic_byte(zstd::ZSTD_MAGIC_SKIPPABLE_START, i) {
                self.may_be_skippable_frame = false;
            }
        }
        self.may_be_zstd_frame || self.may_be_skippable_frame
    }

    fn decode(&mut self, input: &[u8], mut output: Output<'_>) -> (usize, usize) {
        let (mut consumed, mut produced) = (0, 0);
        // Like Node.js, keep decoding while a frame has just ended and input is left, so
        // concatenated and skippable frames are all decoded. This continues even when the output
        // is full: classifying trailing junk and skipping a skippable frame need no output space,
        // and is_stream_end() relies on them having happened when the output exactly fills
        // maxOutputLength.
        loop {
            let rest = &input[consumed..];
            // The one-shot driver and the stream's loop call again after filling the output.
            // Between frames with no input left there is nothing to decode, and zstd would return
            // the next frame's header size as if one had started.
            if self.frame_state == FrameState::TrailingInput
                || (self.frame_state == FrameState::BetweenFrames && rest.is_empty())
            {
                return (consumed, produced);
            }
            if self.frame_state == FrameState::BetweenFrames {
                self.next_frame_prefix_size = 0;
                self.may_be_zstd_frame = true;
                self.may_be_skippable_frame = true;
            }
            if self.next_frame_prefix_size < 4 && !self.check_next_frame_prefix(rest) {
                self.frame_state = FrameState::TrailingInput;
                return (consumed, produced);
            }

            let Some(dctx) = self.dctx.as_mut() else {
                return (consumed, produced);
            };
            let step = dctx.decompress(rest, output.tail(produced));
            if step.result.is_error() {
                self.error = step.result.error_code();
                return (consumed, produced);
            }
            consumed += step.consumed;
            produced += step.produced;
            if step.result.value() == 0 {
                self.frame_state = FrameState::BetweenFrames;
            } else {
                // A call that reads no input only drains buffered output, so it starts no frame.
                if step.consumed > 0 {
                    self.frame_state = FrameState::InFrame;
                }
                return (consumed, produced);
            }
        }
    }
}

// SAFETY: avail_out() is the space left by the engine, which reports what it wrote.
#[expect(unsafe_code, reason = "Context is an unsafe trait")]
unsafe impl Context for ZstdDecoderContext {
    fn set_flush(&mut self, flush: i32) {
        self.flush = flush;
    }

    fn work(&mut self, input: &[u8], output: Output<'_>) -> Result<(), &'static str> {
        let capacity = output.len();
        if self.mode != Mode::ZstdDecode {
            return Err("Mode should be ZSTD_DECODE");
        }
        if self.dctx.is_none() {
            return Err("Zstd context should not be null");
        }
        let (consumed, produced) = self.decode(input, output);
        self.avail_in = input.len() - consumed;
        self.avail_out = capacity - produced;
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
        if self.error != 0 {
            return Some(CompressionError::new(
                format!(
                    "Zstd decompression failed: {}",
                    zstd::error_string(self.error)
                ),
                "ERR_ZSTD_DECOMPRESSION_FAILED",
                -1,
            ));
        }
        // On the final flush, a frame that was started but not finished, with all input read and
        // output space left, means the input was truncated. Fewer than 4 bytes after the last
        // frame can't be told apart from trailing junk, so like Node.js they're ignored.
        if self.flush == zstd::ZSTD_E_END
            && self.frame_state == FrameState::InFrame
            && self.avail_in == 0
            && self.avail_out > 0
            && self.next_frame_prefix_size == 4
        {
            return Some(CompressionError::new(
                "unexpected end of file",
                "ERR_ZSTD_DECOMPRESSION_FAILED",
                -1,
            ));
        }
        None
    }

    fn is_stream_end(&self) -> bool {
        // The last frame is fully decoded and flushed, and nothing follows it but input that is
        // ignored: trailing junk, or fewer than 4 bytes, as in error().
        if self.frame_state == FrameState::TrailingInput {
            return true;
        }
        if self.avail_in != 0 {
            return false;
        }
        self.frame_state == FrameState::BetweenFrames
            || (self.frame_state == FrameState::InFrame && self.next_frame_prefix_size < 4)
    }

    fn reset_stream(&mut self) -> Result<(), CompressionError> {
        if let Some(dctx) = &mut self.dctx {
            let result = dctx.reset_session();
            check(result, &mut self.error, "ERR_ZSTD_DECOMPRESSION_FAILED")?;
        }
        self.frame_state = FrameState::BeforeFirstFrame;
        self.next_frame_prefix_size = 4;
        Ok(())
    }

    fn live_bytes(&self) -> usize {
        0
    }
}

#[cfg(test)]
#[path = "node_zstd-test.rs"]
mod tests;
