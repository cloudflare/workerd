// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

//! The synchronous codec behind `CompressionStream` and `DecompressionStream`.
//!
//! It holds the spec's errors and the `strict_compression_checks` handling over a zlib or
//! brotli engine, and the buffered output.
//!
//! Pacing is deliberately eager: `push()` runs the codec over the whole chunk and buffers all of
//! the output. The spec runs the codec inside the `TransformStream`'s transform and flush
//! algorithms, so corrupt input must reject the write, and a strict-mode incomplete stream must
//! reject the close; that error timing is observable and pinned by WPT.

use std::collections::VecDeque;
use std::mem::MaybeUninit;

use crate::brotli;
use crate::brotli::BrotliDecoder;
use crate::brotli::BrotliEncoder;
use crate::output::Output;
use crate::zlib;
use crate::zlib::Direction;
use crate::zlib::ZlibEngine;

/// The error for a format that is not one of the spec's.
pub const INVALID_FORMAT_MESSAGE: &str =
    "The compression format must be either 'deflate', 'deflate-raw', 'gzip' or 'brotli'.";

/// The size of the scratch buffer each pump step writes into.
const PUMP_BUFFER_SIZE: usize = 16384;

/// The quality and window of the encoder behind the "brotli" format, as the fetch
/// Content-Encoding path uses.
const BROTLI_QUALITY: u32 = 5;
const BROTLI_WINDOW_BITS: u32 = 19;

/// A Compression Streams format.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Format {
    Gzip,
    Deflate,
    DeflateRaw,
    Brotli,
}

impl Format {
    /// The format with this name, if it is one of the spec's.
    #[must_use]
    pub fn parse(name: &str) -> Option<Self> {
        Some(match name {
            "gzip" => Self::Gzip,
            "deflate" => Self::Deflate,
            "deflate-raw" => Self::DeflateRaw,
            "brotli" => Self::Brotli,
            _ => return None,
        })
    }
}

/// An error for the frontend to throw.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum CodecError {
    TypeError(&'static str),
    Error(&'static str),
}

enum Engine {
    Zlib(ZlibEngine),
    BrotliEncoder(BrotliEncoder),
    BrotliDecoder(BrotliDecoder),
}

impl Engine {
    fn new(direction: Direction, format: Format) -> Result<Self, CodecError> {
        const FAILED: CodecError = CodecError::Error("Failed to initialize compression context.");
        let window_bits = match format {
            Format::Gzip => 15 + 16,
            Format::Deflate => 15,
            Format::DeflateRaw => -15,
            Format::Brotli => {
                return match direction {
                    Direction::Compress => {
                        let mut encoder = BrotliEncoder::new().ok_or(FAILED)?;
                        let quality =
                            encoder.set_parameter(brotli::BROTLI_PARAM_QUALITY, BROTLI_QUALITY);
                        let window =
                            encoder.set_parameter(brotli::BROTLI_PARAM_LGWIN, BROTLI_WINDOW_BITS);
                        debug_assert!(quality && window);
                        Ok(Self::BrotliEncoder(encoder))
                    }
                    Direction::Decompress => {
                        Ok(Self::BrotliDecoder(BrotliDecoder::new().ok_or(FAILED)?))
                    }
                };
            }
        };
        let mut engine = ZlibEngine::new();
        engine
            .init(direction, zlib::Options::with_window_bits(window_bits))
            .map_err(|_| FAILED)?;
        Ok(Self::Zlib(engine))
    }

    /// One step, reported in zlib's codes: `Z_OK` for progress, `Z_BUF_ERROR` when no progress
    /// is possible without more input, `Z_STREAM_END` when finished, `Z_DATA_ERROR` for corrupt
    /// input or an encoder failure.
    fn run(&mut self, input: &[u8], output: Output<'_>, flush: i32) -> zlib::Step {
        match self {
            Self::Zlib(engine) => engine.run(input, output, flush),
            Self::BrotliEncoder(encoder) => {
                if encoder.is_finished() {
                    return zlib::Step {
                        code: zlib::Z_STREAM_END,
                        consumed: 0,
                        produced: 0,
                    };
                }
                let op = if flush == zlib::Z_FINISH {
                    brotli::BROTLI_OPERATION_FINISH
                } else {
                    brotli::BROTLI_OPERATION_PROCESS
                };
                let step = encoder.compress(op, input, output);
                let code = if !step.result {
                    zlib::Z_DATA_ERROR
                } else if encoder.is_finished() {
                    zlib::Z_STREAM_END
                } else if op == brotli::BROTLI_OPERATION_PROCESS
                    && step.consumed == input.len()
                    && !encoder.has_more_output()
                {
                    // Without FINISH the encoder may hold input back in its window; once all
                    // input is read and no output is pending, nothing more happens until the next
                    // push.
                    zlib::Z_BUF_ERROR
                } else {
                    zlib::Z_OK
                };
                zlib::Step {
                    code,
                    consumed: step.consumed,
                    produced: step.produced,
                }
            }
            Self::BrotliDecoder(decoder) => {
                if decoder.is_finished() {
                    return zlib::Step {
                        code: zlib::Z_STREAM_END,
                        consumed: 0,
                        produced: 0,
                    };
                }
                let step = decoder.decompress(input, output);
                let code = match step.result {
                    brotli::BROTLI_DECODER_RESULT_SUCCESS => zlib::Z_STREAM_END,
                    brotli::BROTLI_DECODER_RESULT_NEEDS_MORE_OUTPUT => zlib::Z_OK,
                    brotli::BROTLI_DECODER_RESULT_NEEDS_MORE_INPUT => zlib::Z_BUF_ERROR,
                    _ => zlib::Z_DATA_ERROR,
                };
                zlib::Step {
                    code,
                    consumed: step.consumed,
                    produced: step.produced,
                }
            }
        }
    }

    fn live_bytes(&self) -> usize {
        match self {
            Self::Zlib(engine) => engine.live_bytes(),
            Self::BrotliEncoder(encoder) => encoder.live_bytes(),
            Self::BrotliDecoder(decoder) => decoder.live_bytes(),
        }
    }
}

/// The buffered output, in production order: one block per pump step, released as it is pulled.
/// A burst of output costs its own size, with no growth copy, and is given back block by block.
#[derive(Default)]
struct OutputBuffer {
    blocks: VecDeque<Box<[u8]>>,
    // Bytes of the front block already pulled.
    head_offset: usize,
    total: usize,
}

/// An emptied block queue keeps its room for up to this many blocks, and is freed if it grew.
const INITIAL_BLOCKS: usize = 16;

impl OutputBuffer {
    /// Buffers a copy of `chunk`. Allocation failure is an error, not an abort, as C++'s throwing
    /// allocation unwinds.
    fn write(&mut self, chunk: &[u8]) -> Result<(), CodecError> {
        const FAILED: CodecError = CodecError::Error("Failed to allocate the codec's output.");
        if chunk.is_empty() {
            return Ok(());
        }
        let mut block = Vec::new();
        block.try_reserve_exact(chunk.len()).map_err(|_| FAILED)?;
        block.extend_from_slice(chunk);
        self.blocks.try_reserve(1).map_err(|_| FAILED)?;
        self.blocks.push_back(block.into_boxed_slice());
        self.total += chunk.len();
        Ok(())
    }

    fn pull(&mut self, dest: &mut [MaybeUninit<u8>]) -> usize {
        let mut copied = 0;
        while copied < dest.len() {
            let Some(front) = self.blocks.front() else {
                break;
            };
            let unread = &front[self.head_offset..];
            let n = unread.len().min(dest.len() - copied);
            for (slot, &byte) in dest[copied..copied + n].iter_mut().zip(&unread[..n]) {
                slot.write(byte);
            }
            copied += n;
            if n < unread.len() {
                // Leave the rest of this block for the next pull.
                self.head_offset += n;
                break;
            }
            self.blocks.pop_front();
            self.head_offset = 0;
        }
        self.total -= copied;
        if self.blocks.is_empty() {
            self.release_blocks();
        }
        copied
    }

    /// Frees an emptied queue that grew past `INITIAL_BLOCKS`. `shrink_to()` would reallocate,
    /// which aborts if it fails; the next push allocates again, fallibly.
    fn release_blocks(&mut self) {
        if self.blocks.capacity() > INITIAL_BLOCKS {
            self.blocks = VecDeque::new();
        }
    }

    fn clear(&mut self) {
        self.blocks.clear();
        self.release_blocks();
        self.head_offset = 0;
        self.total = 0;
    }
}

/// The codec stage of one `CompressionStream` or `DecompressionStream`.
pub struct CodecStage {
    engine: Engine,
    direction: Direction,
    // The strict_compression_checks flag's checks for decompression. brotli always has them, as
    // it has no earlier behavior to keep.
    strict: bool,
    // Input of the last push the engine left unread: only ever data after the end of the
    // compressed stream, which the strict check at close looks at again.
    avail_in: usize,
    // Uninitialized until a step writes it, as C++'s is.
    buffer: Box<[MaybeUninit<u8>]>,
    output: OutputBuffer,
    finished: bool,
}

impl CodecStage {
    /// A codec for `format`. `strict` is the `strict_compression_checks` flag, which applies to
    /// decompression.
    ///
    /// # Errors
    ///
    /// The Error to throw if the library could not be initialized.
    pub fn new(direction: Direction, format: Format, strict: bool) -> Result<Self, CodecError> {
        let engine = Engine::new(direction, format)?;
        let mut buffer = Vec::new();
        buffer
            .try_reserve_exact(PUMP_BUFFER_SIZE)
            .map_err(|_| CodecError::Error("Failed to allocate the codec's buffer."))?;
        buffer.resize(PUMP_BUFFER_SIZE, MaybeUninit::uninit());
        Ok(Self {
            engine,
            direction,
            strict: strict || format == Format::Brotli,
            avail_in: 0,
            buffer: buffer.into_boxed_slice(),
            output: OutputBuffer::default(),
            finished: false,
        })
    }

    /// Runs the codec over one chunk until it is all read; the output is buffered.
    ///
    /// # Errors
    ///
    /// The spec's `TypeError` for corrupt input, or for trailing data in strict mode. Output
    /// produced before the error stays buffered.
    pub fn push(&mut self, input: &[u8]) -> Result<(), CodecError> {
        self.avail_in = input.len();
        self.pump(input, zlib::Z_NO_FLUSH)
    }

    /// Finishes the codec, which runs the strict-mode end checks for decompression. Calls after
    /// the first do nothing.
    ///
    /// # Errors
    ///
    /// As `push()`, and in strict mode the `TypeError` for a decompression stream closed with
    /// incomplete data.
    pub fn end(&mut self) -> Result<(), CodecError> {
        if self.finished {
            return Ok(());
        }
        self.finished = true;
        self.pump(&[], zlib::Z_FINISH)
    }

    /// Moves up to `dest.len()` buffered bytes into `dest`, returning how many.
    pub fn pull(&mut self, dest: &mut [u8]) -> usize {
        // SAFETY: `u8` and `MaybeUninit<u8>` have the same layout, and the pull writes only
        // initialized bytes, so `dest` stays initialized.
        #[expect(unsafe_code, reason = "views initialized bytes as maybe-uninitialized")]
        let dest = unsafe { &mut *(std::ptr::from_mut(dest) as *mut [MaybeUninit<u8>]) };
        self.output.pull(dest)
    }

    /// Like `pull()`, into memory that may not be initialized yet, such as a new
    /// `ArrayBuffer` made without zeroing. The first bytes it returns are initialized.
    pub fn pull_uninit(&mut self, dest: &mut [MaybeUninit<u8>]) -> usize {
        self.output.pull(dest)
    }

    /// The buffered output's size.
    #[must_use]
    pub const fn available(&self) -> usize {
        self.output.total
    }

    /// Drops the buffered output.
    pub fn clear(&mut self) {
        self.output.clear();
    }

    /// The bytes the library holds, for external memory accounting.
    #[must_use]
    pub fn live_bytes(&self) -> usize {
        self.engine.live_bytes()
    }

    #[expect(
        unsafe_code,
        reason = "reads the output a step wrote into the pump buffer"
    )]
    fn pump(&mut self, mut input: &[u8], flush: i32) -> Result<(), CodecError> {
        loop {
            let step = self.engine.run(input, (&mut self.buffer[..]).into(), flush);
            input = &input[step.consumed..];
            self.avail_in -= step.consumed;
            if !matches!(
                step.code,
                zlib::Z_OK | zlib::Z_BUF_ERROR | zlib::Z_STREAM_END
            ) {
                return Err(CodecError::TypeError(match self.direction {
                    Direction::Compress => "Compression failed.",
                    Direction::Decompress => "Decompression failed.",
                }));
            }
            // Buffer the output before the strict checks: one step can produce the stream's
            // final bytes and also find trailing data, and those bytes stay deliverable.
            // SAFETY: the step initialized the first `produced` bytes of the buffer, which it
            // reports from what the library wrote.
            let produced = unsafe {
                std::slice::from_raw_parts(self.buffer.as_ptr().cast::<u8>(), step.produced)
            };
            self.output.write(produced)?;
            self.check_strict(flush, step)?;
            if step.produced == 0 {
                if step.code == zlib::Z_OK {
                    // Input was read without output; keep going.
                    continue;
                }
                return Ok(());
            }
        }
    }

    fn check_strict(&self, flush: i32, step: zlib::Step) -> Result<(), CodecError> {
        if self.direction != Direction::Decompress || !self.strict {
            return Ok(());
        }
        if step.code == zlib::Z_STREAM_END && self.avail_in > 0 {
            return Err(CodecError::TypeError(
                "Trailing bytes after end of compressed data",
            ));
        }
        if flush == zlib::Z_FINISH && step.code == zlib::Z_BUF_ERROR && step.produced == 0 {
            return Err(CodecError::TypeError(
                "Called close() on a decompression stream with incomplete data",
            ));
        }
        Ok(())
    }
}

#[cfg(test)]
#[path = "web-test.rs"]
mod tests;
