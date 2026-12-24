// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

//! A `z_stream` over Chromium's zlib that allocates through an [`Allocator`].

#![allow(unsafe_code, reason = "zlib's C API over a boxed z_stream")]

use std::ffi::CStr;
use std::ffi::c_int;

use crate::alloc::Allocator;
use crate::output::Output;

// zlib.h's flush values, return codes, compression levels and strategies.
pub const Z_NO_FLUSH: c_int = 0;
pub const Z_PARTIAL_FLUSH: c_int = 1;
pub const Z_SYNC_FLUSH: c_int = 2;
pub const Z_FULL_FLUSH: c_int = 3;
pub const Z_FINISH: c_int = 4;
pub const Z_BLOCK: c_int = 5;
pub const Z_TREES: c_int = 6;

pub const Z_OK: c_int = 0;
pub const Z_STREAM_END: c_int = 1;
pub const Z_NEED_DICT: c_int = 2;
pub const Z_ERRNO: c_int = -1;
pub const Z_STREAM_ERROR: c_int = -2;
pub const Z_DATA_ERROR: c_int = -3;
pub const Z_MEM_ERROR: c_int = -4;
pub const Z_BUF_ERROR: c_int = -5;
pub const Z_VERSION_ERROR: c_int = -6;

pub const Z_DEFAULT_COMPRESSION: c_int = -1;

pub const Z_FILTERED: c_int = 1;
pub const Z_HUFFMAN_ONLY: c_int = 2;
pub const Z_RLE: c_int = 3;
pub const Z_FIXED: c_int = 4;
pub const Z_DEFAULT_STRATEGY: c_int = 0;

/// Whether a stream deflates or inflates.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Direction {
    Compress,
    Decompress,
}

/// The parameters of `deflateInit2()` and `inflateInit2()`.
#[derive(Clone, Copy, Debug)]
pub struct Options {
    /// The final windowBits, with any format adjustment applied (+16 for gzip, +32 for automatic
    /// header detection, negated for raw).
    pub window_bits: c_int,
    /// The remaining options apply to `Direction::Compress` only.
    pub level: c_int,
    pub mem_level: c_int,
    pub strategy: c_int,
}

impl Options {
    /// zlib's defaults for the given windowBits.
    #[must_use]
    pub const fn with_window_bits(window_bits: c_int) -> Self {
        Self {
            window_bits,
            level: Z_DEFAULT_COMPRESSION,
            mem_level: 8,
            strategy: Z_DEFAULT_STRATEGY,
        }
    }
}

/// The outcome of one `deflate()` or `inflate()` call.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct Step {
    /// zlib's return code.
    pub code: c_int,
    /// Input bytes read.
    pub consumed: usize,
    /// Output bytes written.
    pub produced: usize,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
enum State {
    Uninitialized,
    Live,
    Ended,
}

/// A deflate or inflate stream. Between calls it holds no pointer to the caller's buffers: each
/// call takes its input and output, and clears them from the stream before it returns.
pub struct ZlibEngine {
    // Boxed because zlib keeps a pointer back to the stream in its state.
    strm: Box<z::ZStream>,
    // Boxed because the stream reaches it through `strm.opaque`.
    allocator: Box<Allocator>,
    direction: Direction,
    state: State,
}

// SAFETY: the stream's pointers point into its own state, which zlib allocated through
// `allocator`, never into memory another thread owns; between calls it holds no pointer to a
// caller's buffer. Nothing in it is tied to the thread that created it.
unsafe impl Send for ZlibEngine {}

impl Default for ZlibEngine {
    fn default() -> Self {
        Self::new()
    }
}

impl ZlibEngine {
    /// A stream that is not yet initialized: see `init()`.
    #[must_use]
    pub fn new() -> Self {
        let mut allocator = Box::<Allocator>::default();
        let strm = Box::new(z::ZStream::new((&raw mut *allocator).cast()));
        Self {
            strm,
            allocator,
            direction: Direction::Compress,
            state: State::Uninitialized,
        }
    }

    /// `deflateInit2()` or `inflateInit2()`. May be called once.
    ///
    /// # Errors
    ///
    /// zlib's code if it fails, leaving the stream uninitialized.
    pub fn init(&mut self, direction: Direction, options: Options) -> Result<(), c_int> {
        debug_assert_eq!(self.state, State::Uninitialized);
        self.direction = direction;
        // SAFETY: takes no arguments and returns a static string.
        let version = unsafe { z::zlibVersion() };
        #[expect(
            clippy::cast_possible_truncation,
            clippy::cast_possible_wrap,
            reason = "z_stream is about a hundred bytes"
        )]
        let size = std::mem::size_of::<z::ZStream>() as c_int;
        // SAFETY: the stream is boxed, and its allocator hooks point to the boxed allocator.
        let code = unsafe {
            match direction {
                Direction::Compress => z::deflateInit2_(
                    &raw mut *self.strm,
                    options.level,
                    z::Z_DEFLATED,
                    options.window_bits,
                    options.mem_level,
                    options.strategy,
                    version,
                    size,
                ),
                Direction::Decompress => {
                    z::inflateInit2_(&raw mut *self.strm, options.window_bits, version, size)
                }
            }
        };
        if code != Z_OK {
            return Err(code);
        }
        self.state = State::Live;
        Ok(())
    }

    #[must_use]
    pub fn is_initialized(&self) -> bool {
        self.state != State::Uninitialized
    }

    /// The bytes zlib holds for this stream.
    #[must_use]
    pub fn live_bytes(&self) -> usize {
        self.allocator.live_bytes()
    }

    /// `deflateReset()` or `inflateReset()`; the code is `Z_STREAM_ERROR` unless the stream is
    /// live.
    pub fn reset(&mut self) -> c_int {
        if self.state != State::Live {
            return Z_STREAM_ERROR;
        }
        // SAFETY: the stream is live.
        unsafe {
            match self.direction {
                Direction::Compress => z::deflateReset(&raw mut *self.strm),
                Direction::Decompress => z::inflateReset(&raw mut *self.strm),
            }
        }
    }

    /// `deflateEnd()` or `inflateEnd()`. Returns `Z_OK` if the stream is not live.
    pub fn end(&mut self) -> c_int {
        if self.state != State::Live {
            return Z_OK;
        }
        self.state = State::Ended;
        // SAFETY: the stream is live.
        unsafe {
            match self.direction {
                Direction::Compress => z::deflateEnd(&raw mut *self.strm),
                Direction::Decompress => z::inflateEnd(&raw mut *self.strm),
            }
        }
    }

    /// One `deflate()` or `inflate()` call over `input` and `output`.
    #[must_use]
    pub fn run(&mut self, input: &[u8], mut output: Output<'_>, flush: c_int) -> Step {
        if self.state != State::Live {
            return Step {
                code: Z_STREAM_ERROR,
                consumed: 0,
                produced: 0,
            };
        }
        let avail_in = clamp_u32(input.len());
        let avail_out = clamp_u32(output.len());
        self.strm.next_in = input.as_ptr();
        self.strm.avail_in = avail_in;
        self.strm.next_out = output.as_mut_ptr();
        self.strm.avail_out = avail_out;
        // SAFETY: the stream is live, and its buffers are the caller's, which outlive the call.
        let code = unsafe {
            match self.direction {
                Direction::Compress => z::deflate(&raw mut *self.strm, flush),
                Direction::Decompress => z::inflate(&raw mut *self.strm, flush),
            }
        };
        let step = Step {
            code,
            consumed: (avail_in - self.strm.avail_in) as usize,
            produced: (avail_out - self.strm.avail_out) as usize,
        };
        self.clear_buffers();
        step
    }

    /// `deflateSetDictionary()`.
    pub fn deflate_set_dictionary(&mut self, dictionary: &[u8]) -> c_int {
        if self.state != State::Live || self.direction != Direction::Compress {
            return Z_STREAM_ERROR;
        }
        // SAFETY: the stream is live, and the dictionary outlives the call.
        unsafe {
            z::deflateSetDictionary(
                &raw mut *self.strm,
                dictionary.as_ptr(),
                clamp_u32(dictionary.len()),
            )
        }
    }

    /// `inflateSetDictionary()`.
    pub fn inflate_set_dictionary(&mut self, dictionary: &[u8]) -> c_int {
        if self.state != State::Live || self.direction != Direction::Decompress {
            return Z_STREAM_ERROR;
        }
        // SAFETY: as in deflate_set_dictionary().
        unsafe {
            z::inflateSetDictionary(
                &raw mut *self.strm,
                dictionary.as_ptr(),
                clamp_u32(dictionary.len()),
            )
        }
    }

    /// `deflateParams()`, with no output space: any output it would flush stays pending, and the
    /// code is then `Z_BUF_ERROR`.
    pub fn deflate_params(&mut self, level: c_int, strategy: c_int) -> c_int {
        if self.state != State::Live || self.direction != Direction::Compress {
            return Z_STREAM_ERROR;
        }
        // SAFETY: the stream is live and holds no caller buffer.
        unsafe { z::deflateParams(&raw mut *self.strm, level, strategy) }
    }

    /// The stream's message for its last error (`strm.msg`), if any.
    #[must_use]
    pub fn msg(&self) -> Option<String> {
        if self.strm.msg.is_null() {
            return None;
        }
        // SAFETY: zlib sets msg to a static NUL-terminated string.
        Some(
            unsafe { CStr::from_ptr(self.strm.msg) }
                .to_string_lossy()
                .into_owned(),
        )
    }

    fn clear_buffers(&mut self) {
        // deflate() rejects a null next_out even with no output space, so this is an empty
        // slice's dangling pointer instead.
        self.strm.next_in = std::ptr::null();
        self.strm.avail_in = 0;
        self.strm.next_out = std::ptr::NonNull::<u8>::dangling().as_ptr();
        self.strm.avail_out = 0;
    }
}

impl Drop for ZlibEngine {
    fn drop(&mut self) {
        self.end();
    }
}

/// zlib counts bytes in 32 bits. The callers pass at most `Z_MAX_CHUNK` bytes.
fn clamp_u32(len: usize) -> u32 {
    u32::try_from(len).unwrap_or(u32::MAX)
}

/// The name of a zlib return code, such as `"Z_DATA_ERROR"`.
#[must_use]
pub const fn error_code_name(code: c_int) -> &'static str {
    match code {
        Z_OK => "Z_OK",
        Z_STREAM_END => "Z_STREAM_END",
        Z_NEED_DICT => "Z_NEED_DICT",
        Z_ERRNO => "Z_ERRNO",
        Z_STREAM_ERROR => "Z_STREAM_ERROR",
        Z_DATA_ERROR => "Z_DATA_ERROR",
        Z_MEM_ERROR => "Z_MEM_ERROR",
        Z_BUF_ERROR => "Z_BUF_ERROR",
        Z_VERSION_ERROR => "Z_VERSION_ERROR",
        _ => "Z_UNKNOWN_ERROR",
    }
}

/// zlib's CRC-32 of `data`, continuing from `value`.
#[must_use]
pub fn crc32(value: u32, data: &[u8]) -> u32 {
    // zlib's C API takes 32-bit lengths.
    data.chunks(u32::MAX as usize).fold(value, |crc, chunk| {
        // SAFETY: the chunk outlives the call.
        let next = unsafe { z::crc32(crc.into(), chunk.as_ptr(), clamp_u32(chunk.len())) };
        #[expect(clippy::cast_possible_truncation, reason = "a CRC-32 fits in 32 bits")]
        let next = next as u32;
        next
    })
}

/// Chromium's zlib, whose `chromeconf.h` gives every symbol a `Cr_z_` prefix.
mod z {
    use std::ffi::c_char;
    use std::ffi::c_int;
    use std::ffi::c_uint;
    use std::ffi::c_ulong;
    use std::ffi::c_void;

    use crate::alloc;

    pub const Z_DEFLATED: c_int = 8;

    /// zlib's `z_stream`.
    #[repr(C)]
    pub struct ZStream {
        pub next_in: *const u8,
        pub avail_in: c_uint,
        pub total_in: c_ulong,
        pub next_out: *mut u8,
        pub avail_out: c_uint,
        pub total_out: c_ulong,
        pub msg: *const c_char,
        state: *mut c_void,
        zalloc: Option<unsafe extern "C" fn(*mut c_void, c_uint, c_uint) -> *mut c_void>,
        zfree: Option<unsafe extern "C" fn(*mut c_void, *mut c_void)>,
        opaque: *mut c_void,
        data_type: c_int,
        adler: c_ulong,
        reserved: c_ulong,
    }

    impl ZStream {
        /// A stream that allocates through the `alloc::Allocator` that `opaque` points to.
        pub const fn new(opaque: *mut c_void) -> Self {
            Self {
                next_in: std::ptr::null(),
                avail_in: 0,
                total_in: 0,
                next_out: std::ptr::null_mut(),
                avail_out: 0,
                total_out: 0,
                msg: std::ptr::null(),
                state: std::ptr::null_mut(),
                zalloc: Some(alloc::c_zalloc),
                zfree: Some(alloc::c_free),
                opaque,
                data_type: 0,
                adler: 0,
                reserved: 0,
            }
        }
    }

    unsafe extern "C" {
        #[link_name = "Cr_z_zlibVersion"]
        pub fn zlibVersion() -> *const c_char;
        #[link_name = "Cr_z_deflateInit2_"]
        pub fn deflateInit2_(
            strm: *mut ZStream,
            level: c_int,
            method: c_int,
            window_bits: c_int,
            mem_level: c_int,
            strategy: c_int,
            version: *const c_char,
            stream_size: c_int,
        ) -> c_int;
        #[link_name = "Cr_z_inflateInit2_"]
        pub fn inflateInit2_(
            strm: *mut ZStream,
            window_bits: c_int,
            version: *const c_char,
            stream_size: c_int,
        ) -> c_int;
        #[link_name = "Cr_z_deflate"]
        pub fn deflate(strm: *mut ZStream, flush: c_int) -> c_int;
        #[link_name = "Cr_z_inflate"]
        pub fn inflate(strm: *mut ZStream, flush: c_int) -> c_int;
        #[link_name = "Cr_z_deflateEnd"]
        pub fn deflateEnd(strm: *mut ZStream) -> c_int;
        #[link_name = "Cr_z_inflateEnd"]
        pub fn inflateEnd(strm: *mut ZStream) -> c_int;
        #[link_name = "Cr_z_deflateReset"]
        pub fn deflateReset(strm: *mut ZStream) -> c_int;
        #[link_name = "Cr_z_inflateReset"]
        pub fn inflateReset(strm: *mut ZStream) -> c_int;
        #[link_name = "Cr_z_deflateSetDictionary"]
        pub fn deflateSetDictionary(
            strm: *mut ZStream,
            dictionary: *const u8,
            dict_length: c_uint,
        ) -> c_int;
        #[link_name = "Cr_z_inflateSetDictionary"]
        pub fn inflateSetDictionary(
            strm: *mut ZStream,
            dictionary: *const u8,
            dict_length: c_uint,
        ) -> c_int;
        #[link_name = "Cr_z_deflateParams"]
        pub fn deflateParams(strm: *mut ZStream, level: c_int, strategy: c_int) -> c_int;
        #[link_name = "Cr_z_crc32"]
        pub fn crc32(crc: c_ulong, buf: *const u8, len: c_uint) -> c_ulong;
    }
}

#[cfg(test)]
#[path = "zlib-test.rs"]
mod tests;
