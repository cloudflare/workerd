// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0
// Copyright Joyent and Node contributors. All rights reserved. MIT license.

//! node:zlib's zlib context, as Node.js' `ZlibContext`: the seven zlib modes, gzip header
//! detection for `Unzip`, dictionaries, multi-member gzip, and `params()`.

use std::borrow::Cow;

use crate::node::ArgumentError;
use crate::node::CompressionError;
use crate::node::Context;
use crate::node::Mode;
use crate::output::Output;
use crate::zlib;
use crate::zlib::Direction;
use crate::zlib::ZlibEngine;

pub const Z_MIN_WINDOWBITS: i32 = 8;
pub const Z_MAX_WINDOWBITS: i32 = 15;
pub const Z_DEFAULT_WINDOWBITS: i32 = 15;
pub const Z_MIN_LEVEL: i32 = -1;
pub const Z_MAX_LEVEL: i32 = 9;
pub const Z_MIN_MEMLEVEL: i32 = 1;
pub const Z_MAX_MEMLEVEL: i32 = 9;
pub const Z_DEFAULT_MEMLEVEL: i32 = 8;

const GZIP_HEADER_ID1: u8 = 0x1f;
const GZIP_HEADER_ID2: u8 = 0x8b;

pub struct ZlibContext {
    engine: ZlibEngine,
    mode: Mode,
    flush: i32,
    window_bits: i32,
    level: i32,
    mem_level: i32,
    strategy: i32,
    dictionary: Vec<u8>,
    err: i32,
    gzip_id_bytes_read: u8,
    avail_in: usize,
    avail_out: usize,
}

impl ZlibContext {
    /// A context for one of the zlib modes. zlib itself is initialized by the first operation.
    #[must_use]
    pub fn new(mode: Mode) -> Self {
        Self {
            engine: ZlibEngine::new(),
            mode,
            flush: zlib::Z_NO_FLUSH,
            window_bits: 0,
            level: 0,
            mem_level: 0,
            strategy: 0,
            dictionary: Vec::new(),
            err: zlib::Z_OK,
            gzip_id_bytes_read: 0,
            avail_in: 0,
            avail_out: 0,
        }
    }

    /// Checks and stores the parameters, as Node.js' `Init()`.
    ///
    /// # Errors
    ///
    /// Node.js' errors for a parameter out of range.
    pub fn initialize(
        &mut self,
        level: i32,
        window_bits: i32,
        mem_level: i32,
        strategy: i32,
        dictionary: Option<Vec<u8>>,
    ) -> Result<(), ArgumentError> {
        let any_window =
            window_bits == 0 && matches!(self.mode, Mode::Inflate | Mode::Gunzip | Mode::Unzip);
        if !any_window {
            check_range(
                "options.windowBits",
                window_bits,
                Z_MIN_WINDOWBITS,
                Z_MAX_WINDOWBITS,
            )?;
        }
        check_range("options.level", level, Z_MIN_LEVEL, Z_MAX_LEVEL)?;
        check_range(
            "options.memLevel",
            mem_level,
            Z_MIN_MEMLEVEL,
            Z_MAX_MEMLEVEL,
        )?;
        if !matches!(
            strategy,
            zlib::Z_FILTERED
                | zlib::Z_HUFFMAN_ONLY
                | zlib::Z_RLE
                | zlib::Z_FIXED
                | zlib::Z_DEFAULT_STRATEGY
        ) {
            return Err(ArgumentError::Error("invalid strategy"));
        }

        self.level = level;
        self.mem_level = mem_level;
        self.strategy = strategy;
        self.flush = zlib::Z_NO_FLUSH;
        self.err = zlib::Z_OK;
        self.window_bits = match self.mode {
            Mode::Gzip | Mode::Gunzip => window_bits + 16,
            Mode::Unzip => window_bits + 32,
            Mode::DeflateRaw | Mode::InflateRaw => -window_bits,
            _ => window_bits,
        };
        if let Some(dictionary) = dictionary {
            self.dictionary = dictionary;
        }
        Ok(())
    }

    /// `deflateParams()`, as Node.js' `SetParams()`. Node.js' binding ignores the result and
    /// reports `error()` instead.
    ///
    /// # Errors
    ///
    /// The error if zlib could not be initialized or the parameters set.
    pub fn set_params(&mut self, level: i32, strategy: i32) -> Result<(), CompressionError> {
        if self.initialize_zlib() && self.err != zlib::Z_OK {
            return Err(self.construct_error("Failed to init stream before set parameters"));
        }
        self.err = zlib::Z_OK;
        if matches!(self.mode, Mode::Deflate | Mode::DeflateRaw) {
            self.err = self.engine.deflate_params(level, strategy);
        }
        if self.err != zlib::Z_OK && self.err != zlib::Z_BUF_ERROR {
            return Err(self.construct_error("Failed to set parameters"));
        }
        Ok(())
    }

    /// The dictionary's size, for heap snapshots.
    #[must_use]
    pub fn dictionary_len(&self) -> usize {
        self.dictionary.len()
    }

    fn direction(&self) -> Option<Direction> {
        match self.mode {
            Mode::Deflate | Mode::Gzip | Mode::DeflateRaw => Some(Direction::Compress),
            Mode::Inflate | Mode::Gunzip | Mode::InflateRaw | Mode::Unzip => {
                Some(Direction::Decompress)
            }
            _ => None,
        }
    }

    /// Initializes zlib on first use. Returns whether this call tried to; `err` then holds the
    /// result.
    fn initialize_zlib(&mut self) -> bool {
        if self.engine.is_initialized() {
            return false;
        }
        self.err = zlib::Z_OK;
        // A context whose initialization failed has no mode left, and stays failed.
        let Some(direction) = self.direction() else {
            self.err = zlib::Z_STREAM_ERROR;
            return true;
        };
        let options = zlib::Options {
            window_bits: self.window_bits,
            level: self.level,
            mem_level: self.mem_level,
            strategy: self.strategy,
        };
        if let Err(code) = self.engine.init(direction, options) {
            self.err = code;
            self.dictionary.clear();
            self.mode = Mode::None;
            return true;
        }
        // As in Node.js, a dictionary that fails here is reported by the first operation.
        let _ = self.set_dictionary();
        true
    }

    fn set_dictionary(&mut self) -> Result<(), CompressionError> {
        if self.dictionary.is_empty() {
            return Ok(());
        }
        self.err = match self.mode {
            Mode::Deflate | Mode::DeflateRaw => {
                self.engine.deflate_set_dictionary(&self.dictionary)
            }
            Mode::InflateRaw => self.engine.inflate_set_dictionary(&self.dictionary),
            _ => zlib::Z_OK,
        };
        if self.err != zlib::Z_OK {
            return Err(self.construct_error("Failed to set dictionary"));
        }
        Ok(())
    }

    /// Settles `Unzip` into `Inflate` or `Gunzip` once the first two input bytes are known.
    fn detect_gzip_header(&mut self, input: &[u8]) {
        let mut next = input.iter();
        if self.gzip_id_bytes_read == 0 {
            let Some(&byte) = next.next() else {
                return;
            };
            if byte != GZIP_HEADER_ID1 {
                self.mode = Mode::Inflate;
                return;
            }
            self.gzip_id_bytes_read = 1;
        }
        if self.gzip_id_bytes_read == 1 {
            let Some(&byte) = next.next() else {
                return;
            };
            if byte == GZIP_HEADER_ID2 {
                self.gzip_id_bytes_read = 2;
                self.mode = Mode::Gunzip;
            } else {
                // There is no difference between Inflate and InflateRaw once initialized.
                self.mode = Mode::Inflate;
            }
        }
    }

    fn construct_error(&self, message: &'static str) -> CompressionError {
        let message = self.engine.msg().map_or(Cow::Borrowed(message), Cow::Owned);
        CompressionError::new(message, zlib::error_code_name(self.err), self.err)
    }

    fn inflate(&mut self, input: &[u8], mut output: Output<'_>) -> (usize, usize) {
        let mut step = self.engine.run(input, output.tail(0), self.flush);
        let (mut consumed, mut produced) = (step.consumed, step.produced);
        self.err = step.code;

        // Data compressed with a dictionary. InflateRaw set its dictionary at initialization.
        if self.mode != Mode::InflateRaw
            && self.err == zlib::Z_NEED_DICT
            && !self.dictionary.is_empty()
        {
            self.err = self.engine.inflate_set_dictionary(&self.dictionary);
            if self.err == zlib::Z_OK {
                step = self
                    .engine
                    .run(&input[consumed..], output.tail(produced), self.flush);
                consumed += step.consumed;
                produced += step.produced;
                self.err = step.code;
            } else if self.err == zlib::Z_DATA_ERROR {
                // Both inflateSetDictionary() and inflate() return Z_DATA_ERROR; this tells a bad
                // dictionary from bad input.
                self.err = zlib::Z_NEED_DICT;
            }
        }

        // Input left after a gzip member is another member, or trailing garbage. Trailing zero
        // bytes are padding.
        while self.mode == Mode::Gunzip
            && self.err == zlib::Z_STREAM_END
            && input.get(consumed).is_some_and(|&byte| byte != 0)
        {
            let _ = self.reset_stream();
            step = self
                .engine
                .run(&input[consumed..], output.tail(produced), self.flush);
            consumed += step.consumed;
            produced += step.produced;
            self.err = step.code;
        }
        (consumed, produced)
    }
}

// SAFETY: avail_out() is the space left by the engine, which reports what it wrote.
#[expect(unsafe_code, reason = "Context is an unsafe trait")]
unsafe impl Context for ZlibContext {
    fn set_flush(&mut self, flush: i32) {
        self.flush = flush;
    }

    fn work(&mut self, input: &[u8], output: Output<'_>) -> Result<(), &'static str> {
        let capacity = output.len();
        let (consumed, produced) = if self.initialize_zlib() && self.err != zlib::Z_OK {
            (0, 0)
        } else {
            match self.mode {
                Mode::Deflate | Mode::Gzip | Mode::DeflateRaw => {
                    let step = self.engine.run(input, output, self.flush);
                    self.err = step.code;
                    (step.consumed, step.produced)
                }
                Mode::Unzip | Mode::Inflate | Mode::Gunzip | Mode::InflateRaw => {
                    if self.mode == Mode::Unzip {
                        self.detect_gzip_header(input);
                    }
                    self.inflate(input, output)
                }
                _ => (0, 0),
            }
        };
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
        match self.err {
            zlib::Z_OK | zlib::Z_BUF_ERROR => (self.avail_out != 0 && self.flush == zlib::Z_FINISH)
                .then(|| self.construct_error("unexpected end of file")),
            zlib::Z_STREAM_END => None,
            zlib::Z_NEED_DICT => Some(self.construct_error(if self.dictionary.is_empty() {
                "Missing dictionary"
            } else {
                "Bad dictionary"
            })),
            _ => Some(self.construct_error("Zlib error")),
        }
    }

    fn is_stream_end(&self) -> bool {
        self.err == zlib::Z_STREAM_END
    }

    fn reset_stream(&mut self) -> Result<(), CompressionError> {
        if self.initialize_zlib() && self.err != zlib::Z_OK {
            return Err(self.construct_error("Failed to init stream before reset"));
        }
        self.err = zlib::Z_OK;
        if matches!(
            self.mode,
            Mode::Deflate
                | Mode::DeflateRaw
                | Mode::Gzip
                | Mode::Inflate
                | Mode::InflateRaw
                | Mode::Gunzip
        ) {
            self.err = self.engine.reset();
        }
        if self.err != zlib::Z_OK {
            return Err(self.construct_error("Failed to reset stream"));
        }
        self.set_dictionary()
    }

    fn live_bytes(&self) -> usize {
        self.engine.live_bytes()
    }
}

/// Node.js' range check for a zlib option, which throws a `RangeError` without a code.
fn check_range(name: &str, value: i32, min: i32, max: i32) -> Result<(), ArgumentError> {
    if (min..=max).contains(&value) {
        return Ok(());
    }
    Err(ArgumentError::RangeError(format!(
        "The value of \"{name}\" is out of range. It must be >= {min} and <= {max}. Received \
         {value}"
    )))
}

#[cfg(test)]
#[path = "node_zlib-test.rs"]
mod tests;
