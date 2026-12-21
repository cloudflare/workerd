// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

//! brotli's encoder and decoder, from the C library (`@brotli`), allocating through an
//! [`Allocator`].

#![allow(unsafe_code, reason = "brotli's C API")]

use std::ffi::CStr;
use std::ffi::c_char;
use std::ffi::c_int;
use std::ffi::c_void;
use std::ptr::NonNull;

use crate::alloc;
use crate::alloc::Allocator;
use crate::output::Output;

pub const BROTLI_OPERATION_PROCESS: c_int = 0;
pub const BROTLI_OPERATION_FLUSH: c_int = 1;
pub const BROTLI_OPERATION_FINISH: c_int = 2;
pub const BROTLI_OPERATION_EMIT_METADATA: c_int = 3;

pub const BROTLI_PARAM_QUALITY: c_int = 1;
pub const BROTLI_PARAM_LGWIN: c_int = 2;

pub const BROTLI_DECODER_RESULT_ERROR: c_int = 0;
pub const BROTLI_DECODER_RESULT_SUCCESS: c_int = 1;
pub const BROTLI_DECODER_RESULT_NEEDS_MORE_INPUT: c_int = 2;
pub const BROTLI_DECODER_RESULT_NEEDS_MORE_OUTPUT: c_int = 3;

pub const BROTLI_DECODER_NO_ERROR: c_int = 0;

#[repr(C)]
struct BrotliEncoderState {
    _opaque: [u8; 0],
}

#[repr(C)]
struct BrotliDecoderState {
    _opaque: [u8; 0],
}

type AllocFunc = unsafe extern "C" fn(*mut c_void, usize) -> *mut c_void;
type FreeFunc = unsafe extern "C" fn(*mut c_void, *mut c_void);

unsafe extern "C" {
    fn BrotliEncoderCreateInstance(
        alloc_func: Option<AllocFunc>,
        free_func: Option<FreeFunc>,
        opaque: *mut c_void,
    ) -> *mut BrotliEncoderState;
    fn BrotliEncoderDestroyInstance(state: *mut BrotliEncoderState);
    fn BrotliEncoderSetParameter(state: *mut BrotliEncoderState, param: c_int, value: u32)
    -> c_int;
    fn BrotliEncoderCompressStream(
        state: *mut BrotliEncoderState,
        op: c_int,
        available_in: *mut usize,
        next_in: *mut *const u8,
        available_out: *mut usize,
        next_out: *mut *mut u8,
        total_out: *mut usize,
    ) -> c_int;
    fn BrotliEncoderIsFinished(state: *mut BrotliEncoderState) -> c_int;
    fn BrotliEncoderHasMoreOutput(state: *mut BrotliEncoderState) -> c_int;

    fn BrotliDecoderCreateInstance(
        alloc_func: Option<AllocFunc>,
        free_func: Option<FreeFunc>,
        opaque: *mut c_void,
    ) -> *mut BrotliDecoderState;
    fn BrotliDecoderDestroyInstance(state: *mut BrotliDecoderState);
    fn BrotliDecoderSetParameter(state: *mut BrotliDecoderState, param: c_int, value: u32)
    -> c_int;
    fn BrotliDecoderDecompressStream(
        state: *mut BrotliDecoderState,
        available_in: *mut usize,
        next_in: *mut *const u8,
        available_out: *mut usize,
        next_out: *mut *mut u8,
        total_out: *mut usize,
    ) -> c_int;
    fn BrotliDecoderIsFinished(state: *const BrotliDecoderState) -> c_int;
    fn BrotliDecoderGetErrorCode(state: *const BrotliDecoderState) -> c_int;
    fn BrotliDecoderErrorString(code: c_int) -> *const c_char;
}

/// The outcome of one encoder or decoder call.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct Step<R> {
    pub result: R,
    pub consumed: usize,
    pub produced: usize,
}

/// A brotli encoder instance.
pub struct BrotliEncoder {
    state: NonNull<BrotliEncoderState>,
    // Boxed because brotli reaches it through its opaque pointer. Declared after `state`, and
    // `Drop` destroys the state first in any case.
    allocator: Box<Allocator>,
}

// SAFETY: the encoder's state is reachable only through this value, and brotli keeps no
// thread-local state for it.
unsafe impl Send for BrotliEncoder {}

impl BrotliEncoder {
    /// A new encoder, or `None` if brotli could not allocate it.
    #[must_use]
    pub fn new() -> Option<Self> {
        let mut allocator = Box::<Allocator>::default();
        // SAFETY: the allocator is boxed and moves into the encoder, which destroys the state
        // before dropping it.
        let state = unsafe {
            BrotliEncoderCreateInstance(
                Some(alloc::brotli_alloc),
                Some(alloc::brotli_free),
                (&raw mut *allocator).cast(),
            )
        };
        Some(Self {
            state: NonNull::new(state)?,
            allocator,
        })
    }

    /// `BrotliEncoderSetParameter()`: whether brotli accepted the parameter.
    pub fn set_parameter(&mut self, param: c_int, value: u32) -> bool {
        // SAFETY: the state is live.
        unsafe { BrotliEncoderSetParameter(self.state.as_ptr(), param, value) != 0 }
    }

    /// `BrotliEncoderCompressStream()`: the result is whether brotli succeeded.
    pub fn compress(&mut self, op: c_int, input: &[u8], mut output: Output<'_>) -> Step<bool> {
        let (mut avail_in, mut next_in) = (input.len(), input.as_ptr());
        let (mut avail_out, mut next_out) = (output.len(), output.as_mut_ptr());
        // SAFETY: the state is live, and the buffers are the caller's.
        let ok = unsafe {
            BrotliEncoderCompressStream(
                self.state.as_ptr(),
                op,
                &raw mut avail_in,
                &raw mut next_in,
                &raw mut avail_out,
                &raw mut next_out,
                std::ptr::null_mut(),
            )
        };
        Step {
            result: ok != 0,
            consumed: input.len() - avail_in,
            produced: output.len() - avail_out,
        }
    }

    #[must_use]
    pub fn is_finished(&self) -> bool {
        // SAFETY: the state is live.
        unsafe { BrotliEncoderIsFinished(self.state.as_ptr()) != 0 }
    }

    #[must_use]
    pub fn has_more_output(&self) -> bool {
        // SAFETY: the state is live.
        unsafe { BrotliEncoderHasMoreOutput(self.state.as_ptr()) != 0 }
    }

    #[must_use]
    pub fn live_bytes(&self) -> usize {
        self.allocator.live_bytes()
    }
}

impl Drop for BrotliEncoder {
    fn drop(&mut self) {
        // SAFETY: the state is live, and is not used again.
        unsafe { BrotliEncoderDestroyInstance(self.state.as_ptr()) };
    }
}

/// A brotli decoder instance.
pub struct BrotliDecoder {
    state: NonNull<BrotliDecoderState>,
    // As in BrotliEncoder.
    allocator: Box<Allocator>,
}

// SAFETY: as for BrotliEncoder.
unsafe impl Send for BrotliDecoder {}

impl BrotliDecoder {
    /// A new decoder, or `None` if brotli could not allocate it.
    #[must_use]
    pub fn new() -> Option<Self> {
        let mut allocator = Box::<Allocator>::default();
        // SAFETY: as in BrotliEncoder::new().
        let state = unsafe {
            BrotliDecoderCreateInstance(
                Some(alloc::brotli_alloc),
                Some(alloc::brotli_free),
                (&raw mut *allocator).cast(),
            )
        };
        Some(Self {
            state: NonNull::new(state)?,
            allocator,
        })
    }

    /// `BrotliDecoderSetParameter()`: whether brotli accepted the parameter.
    pub fn set_parameter(&mut self, param: c_int, value: u32) -> bool {
        // SAFETY: the state is live.
        unsafe { BrotliDecoderSetParameter(self.state.as_ptr(), param, value) != 0 }
    }

    /// `BrotliDecoderDecompressStream()`: the result is a `BROTLI_DECODER_RESULT_*` value.
    pub fn decompress(&mut self, input: &[u8], mut output: Output<'_>) -> Step<c_int> {
        let (mut avail_in, mut next_in) = (input.len(), input.as_ptr());
        let (mut avail_out, mut next_out) = (output.len(), output.as_mut_ptr());
        // SAFETY: as in BrotliEncoder::compress().
        let result = unsafe {
            BrotliDecoderDecompressStream(
                self.state.as_ptr(),
                &raw mut avail_in,
                &raw mut next_in,
                &raw mut avail_out,
                &raw mut next_out,
                std::ptr::null_mut(),
            )
        };
        Step {
            result,
            consumed: input.len() - avail_in,
            produced: output.len() - avail_out,
        }
    }

    #[must_use]
    pub fn is_finished(&self) -> bool {
        // SAFETY: the state is live.
        unsafe { BrotliDecoderIsFinished(self.state.as_ptr()) != 0 }
    }

    /// `BrotliDecoderGetErrorCode()`: a `BROTLI_DECODER_*` code, negative for errors.
    #[must_use]
    pub fn error_code(&self) -> c_int {
        // SAFETY: the state is live.
        unsafe { BrotliDecoderGetErrorCode(self.state.as_ptr()) }
    }

    #[must_use]
    pub fn live_bytes(&self) -> usize {
        self.allocator.live_bytes()
    }
}

impl Drop for BrotliDecoder {
    fn drop(&mut self) {
        // SAFETY: the state is live, and is not used again.
        unsafe { BrotliDecoderDestroyInstance(self.state.as_ptr()) };
    }
}

/// `BrotliDecoderErrorString()`, such as `"_ERROR_FORMAT_PADDING_1"`.
#[must_use]
pub fn decoder_error_string(code: c_int) -> &'static str {
    // SAFETY: brotli returns a static NUL-terminated ASCII string for every code.
    unsafe { CStr::from_ptr(BrotliDecoderErrorString(code)) }
        .to_str()
        .unwrap_or("_ERROR_UNREACHABLE")
}

#[cfg(test)]
#[path = "brotli-test.rs"]
mod tests;
