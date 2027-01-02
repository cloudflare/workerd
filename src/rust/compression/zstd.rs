// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

//! zstd's streaming compression and decompression contexts, from the C library (`@zstd`),
//! allocating through an [`alloc::Allocator`].

#![allow(unsafe_code, reason = "zstd's C API")]

use std::ffi::CStr;
use std::ffi::c_char;
use std::ffi::c_int;
use std::ffi::c_uint;
use std::ffi::c_void;

use crate::alloc;
use crate::alloc::AllocatedHandle;
use crate::output::Output;

pub const ZSTD_E_CONTINUE: c_int = 0;
pub const ZSTD_E_FLUSH: c_int = 1;
pub const ZSTD_E_END: c_int = 2;

pub const ZSTD_CONTENTSIZE_UNKNOWN: u64 = u64::MAX;
pub const ZSTD_MAGICNUMBER: u32 = 0xFD2F_B528;
pub const ZSTD_MAGIC_SKIPPABLE_START: u32 = 0x184D_2A50;
pub const ZSTD_MAGIC_SKIPPABLE_MASK: u32 = 0xFFFF_FFF0;

pub const ZSTD_C_COMPRESSION_LEVEL: c_int = 100;
pub const ZSTD_C_WINDOW_LOG: c_int = 101;
pub const ZSTD_C_HASH_LOG: c_int = 102;
pub const ZSTD_C_CHAIN_LOG: c_int = 103;
pub const ZSTD_C_SEARCH_LOG: c_int = 104;
pub const ZSTD_C_MIN_MATCH: c_int = 105;
pub const ZSTD_C_TARGET_LENGTH: c_int = 106;
pub const ZSTD_C_STRATEGY: c_int = 107;
pub const ZSTD_C_TARGET_CBLOCK_SIZE: c_int = 130;
pub const ZSTD_C_ENABLE_LONG_DISTANCE_MATCHING: c_int = 160;
pub const ZSTD_C_LDM_HASH_LOG: c_int = 161;
pub const ZSTD_C_LDM_MIN_MATCH: c_int = 162;
pub const ZSTD_C_LDM_BUCKET_SIZE_LOG: c_int = 163;
pub const ZSTD_C_LDM_HASH_RATE_LOG: c_int = 164;
pub const ZSTD_C_CONTENT_SIZE_FLAG: c_int = 200;
pub const ZSTD_C_CHECKSUM_FLAG: c_int = 201;
pub const ZSTD_C_DICT_ID_FLAG: c_int = 202;
pub const ZSTD_C_NB_WORKERS: c_int = 400;
pub const ZSTD_C_JOB_SIZE: c_int = 401;
pub const ZSTD_C_OVERLAP_LOG: c_int = 402;
pub const ZSTD_D_WINDOW_LOG_MAX: c_int = 100;

const ZSTD_RESET_SESSION_ONLY: c_int = 1;

#[repr(C)]
struct ZstdCCtx {
    _opaque: [u8; 0],
}

#[repr(C)]
struct ZstdDCtx {
    _opaque: [u8; 0],
}

#[repr(C)]
struct InBuffer {
    src: *const c_void,
    size: usize,
    pos: usize,
}

#[repr(C)]
struct OutBuffer {
    dst: *mut c_void,
    size: usize,
    pos: usize,
}

type AllocFunc = unsafe extern "C" fn(*mut c_void, usize) -> *mut c_void;
type FreeFunc = unsafe extern "C" fn(*mut c_void, *mut c_void);

#[repr(C)]
struct CustomMem {
    custom_alloc: AllocFunc,
    custom_free: FreeFunc,
    opaque: *mut c_void,
}

fn custom_mem(opaque: *mut c_void) -> CustomMem {
    CustomMem {
        custom_alloc: alloc::c_alloc,
        custom_free: alloc::c_free,
        opaque,
    }
}

unsafe extern "C" {
    fn ZSTD_createCCtx_advanced(custom_mem: CustomMem) -> *mut ZstdCCtx;
    fn ZSTD_freeCCtx(cctx: *mut ZstdCCtx) -> usize;
    fn ZSTD_CCtx_setPledgedSrcSize(cctx: *mut ZstdCCtx, pledged_src_size: u64) -> usize;
    fn ZSTD_CCtx_setParameter(cctx: *mut ZstdCCtx, param: c_int, value: c_int) -> usize;
    #[cfg(test)]
    fn ZSTD_CCtx_getParameter(cctx: *const ZstdCCtx, param: c_int, value: *mut c_int) -> usize;
    fn ZSTD_CCtx_reset(cctx: *mut ZstdCCtx, reset: c_int) -> usize;
    fn ZSTD_compressStream2(
        cctx: *mut ZstdCCtx,
        output: *mut OutBuffer,
        input: *mut InBuffer,
        end_op: c_int,
    ) -> usize;

    fn ZSTD_createDCtx_advanced(custom_mem: CustomMem) -> *mut ZstdDCtx;
    fn ZSTD_freeDCtx(dctx: *mut ZstdDCtx) -> usize;
    fn ZSTD_DCtx_setParameter(dctx: *mut ZstdDCtx, param: c_int, value: c_int) -> usize;
    fn ZSTD_DCtx_reset(dctx: *mut ZstdDCtx, reset: c_int) -> usize;
    fn ZSTD_decompressStream(
        dctx: *mut ZstdDCtx,
        output: *mut OutBuffer,
        input: *mut InBuffer,
    ) -> usize;

    fn ZSTD_isError(result: usize) -> c_uint;
    fn ZSTD_getErrorCode(result: usize) -> c_int;
    fn ZSTD_getErrorName(result: usize) -> *const c_char;
    fn ZSTD_getErrorString(code: c_int) -> *const c_char;
}

/// A zstd function's result: a size or hint, or an error code.
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct ZstdResult(usize);

impl ZstdResult {
    #[must_use]
    pub fn is_error(self) -> bool {
        // SAFETY: a pure function of its argument.
        unsafe { ZSTD_isError(self.0) != 0 }
    }

    /// The `ZSTD_ErrorCode`: 0 unless `is_error()`.
    #[must_use]
    pub fn error_code(self) -> c_int {
        // SAFETY: a pure function of its argument.
        unsafe { ZSTD_getErrorCode(self.0) }
    }

    /// `ZSTD_getErrorName()`.
    #[must_use]
    pub fn error_name(self) -> &'static str {
        // SAFETY: zstd returns a static NUL-terminated string for every value.
        unsafe { static_str(ZSTD_getErrorName(self.0)) }
    }

    /// The size or hint, for a result that is not an error.
    #[must_use]
    pub const fn value(self) -> usize {
        self.0
    }
}

/// `ZSTD_getErrorString()` for a `ZSTD_ErrorCode`.
#[must_use]
pub fn error_string(code: c_int) -> &'static str {
    // SAFETY: zstd returns a static NUL-terminated string for every code.
    unsafe { static_str(ZSTD_getErrorString(code)) }
}

/// # Safety
///
/// `ptr` is a static NUL-terminated string.
unsafe fn static_str(ptr: *const c_char) -> &'static str {
    // SAFETY: forwarded from the caller.
    unsafe { CStr::from_ptr(ptr) }.to_str().unwrap_or("")
}

/// The outcome of one streaming call.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct Step {
    pub result: ZstdResult,
    pub consumed: usize,
    pub produced: usize,
}

fn stream(
    input: &[u8],
    mut output: Output<'_>,
    call: impl FnOnce(*mut OutBuffer, *mut InBuffer) -> usize,
) -> Step {
    let mut in_buffer = InBuffer {
        src: input.as_ptr().cast(),
        size: input.len(),
        pos: 0,
    };
    let mut out_buffer = OutBuffer {
        dst: output.as_mut_ptr().cast(),
        size: output.len(),
        pos: 0,
    };
    let result = ZstdResult(call(&raw mut out_buffer, &raw mut in_buffer));
    Step {
        result,
        consumed: in_buffer.pos,
        produced: out_buffer.pos,
    }
}

unsafe fn free_cctx(cctx: *mut ZstdCCtx) {
    // SAFETY: `AllocatedHandle::drop` passes the live context once.
    unsafe { ZSTD_freeCCtx(cctx) };
}

unsafe fn free_dctx(dctx: *mut ZstdDCtx) {
    // SAFETY: `AllocatedHandle::drop` passes the live context once.
    unsafe { ZSTD_freeDCtx(dctx) };
}

/// A `ZSTD_CCtx`.
pub struct ZstdCompressor {
    cctx: AllocatedHandle<ZstdCCtx>,
}

// SAFETY: the context is reachable only through this value; zstd keeps no thread-local state for
// it, and with nbWorkers at 0 it starts no threads.
unsafe impl Send for ZstdCompressor {}

impl ZstdCompressor {
    /// A new context, or `None` if zstd could not allocate it.
    #[must_use]
    pub fn new() -> Option<Self> {
        // SAFETY: `ZSTD_createCCtx_advanced` allocates through `opaque`, and `free_cctx` releases
        // all of those allocations before returning.
        let cctx = unsafe {
            AllocatedHandle::try_new(
                |opaque| ZSTD_createCCtx_advanced(custom_mem(opaque)),
                free_cctx,
            )?
        };
        Some(Self { cctx })
    }

    pub fn set_pledged_src_size(&mut self, size: u64) -> ZstdResult {
        // SAFETY: the context is live.
        ZstdResult(unsafe { ZSTD_CCtx_setPledgedSrcSize(self.cctx.as_ptr(), size) })
    }

    pub fn set_parameter(&mut self, param: c_int, value: c_int) -> ZstdResult {
        // SAFETY: the context is live.
        ZstdResult(unsafe { ZSTD_CCtx_setParameter(self.cctx.as_ptr(), param, value) })
    }

    /// The parameter's current value, for tests.
    ///
    /// # Panics
    ///
    /// If zstd doesn't know the parameter.
    #[cfg(test)]
    pub fn parameter(&self, param: c_int) -> c_int {
        let mut value = 0;
        // SAFETY: the context is live and `value` is a valid out-pointer.
        let result = ZstdResult(unsafe {
            ZSTD_CCtx_getParameter(self.cctx.as_ptr(), param, &raw mut value)
        });
        assert!(!result.is_error(), "ZSTD_CCtx_getParameter({param}) failed");
        value
    }

    /// `ZSTD_CCtx_reset(ZSTD_reset_session_only)`.
    pub fn reset_session(&mut self) -> ZstdResult {
        // SAFETY: the context is live.
        ZstdResult(unsafe { ZSTD_CCtx_reset(self.cctx.as_ptr(), ZSTD_RESET_SESSION_ONLY) })
    }

    /// `ZSTD_compressStream2()`.
    pub fn compress(&mut self, input: &[u8], output: Output<'_>, end_op: c_int) -> Step {
        let cctx = self.cctx.as_ptr();
        // SAFETY: the context is live, and the buffers describe the caller's.
        stream(input, output, |out, inp| unsafe {
            ZSTD_compressStream2(cctx, out, inp, end_op)
        })
    }

    #[must_use]
    pub fn live_bytes(&self) -> usize {
        self.cctx.live_bytes()
    }
}

/// A `ZSTD_DCtx`.
pub struct ZstdDecompressor {
    dctx: AllocatedHandle<ZstdDCtx>,
}

// SAFETY: as for ZstdCompressor.
unsafe impl Send for ZstdDecompressor {}

impl ZstdDecompressor {
    /// A new context, or `None` if zstd could not allocate it.
    #[must_use]
    pub fn new() -> Option<Self> {
        // SAFETY: `ZSTD_createDCtx_advanced` allocates through `opaque`, and `free_dctx` releases
        // all of those allocations before returning.
        let dctx = unsafe {
            AllocatedHandle::try_new(
                |opaque| ZSTD_createDCtx_advanced(custom_mem(opaque)),
                free_dctx,
            )?
        };
        Some(Self { dctx })
    }

    pub fn set_parameter(&mut self, param: c_int, value: c_int) -> ZstdResult {
        // SAFETY: the context is live.
        ZstdResult(unsafe { ZSTD_DCtx_setParameter(self.dctx.as_ptr(), param, value) })
    }

    /// `ZSTD_DCtx_reset(ZSTD_reset_session_only)`.
    pub fn reset_session(&mut self) -> ZstdResult {
        // SAFETY: the context is live.
        ZstdResult(unsafe { ZSTD_DCtx_reset(self.dctx.as_ptr(), ZSTD_RESET_SESSION_ONLY) })
    }

    /// `ZSTD_decompressStream()`.
    pub fn decompress(&mut self, input: &[u8], output: Output<'_>) -> Step {
        let dctx = self.dctx.as_ptr();
        // SAFETY: as in ZstdCompressor::compress().
        stream(input, output, |out, inp| unsafe {
            ZSTD_decompressStream(dctx, out, inp)
        })
    }

    #[must_use]
    pub fn live_bytes(&self) -> usize {
        self.dctx.live_bytes()
    }
}

#[cfg(test)]
#[path = "zstd-test.rs"]
mod tests;
