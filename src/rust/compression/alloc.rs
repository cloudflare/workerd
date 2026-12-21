// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

//! The allocator zlib and brotli allocate their state through, which counts the live bytes so
//! that the owner can report them to V8 as external memory.

#![allow(
    unsafe_code,
    reason = "the C allocation callbacks that zlib and brotli call through their opaque pointer"
)]

use std::alloc::Layout;
use std::ffi::c_uint;
use std::ffi::c_void;

/// Bytes in front of each allocation that hold its total size. 16 keeps the returned pointer
/// aligned as malloc's is; zlib-rs aligns its own state further where it needs to.
const HEADER: usize = 16;

/// Counts the bytes the libraries hold through it. It must not move while a library holds a
/// pointer to it, so engines keep it boxed.
#[derive(Debug, Default)]
pub struct Allocator {
    live: usize,
}

impl Allocator {
    /// The bytes currently allocated through this allocator, headers included.
    #[must_use]
    pub const fn live_bytes(&self) -> usize {
        self.live
    }

    #[expect(
        clippy::cast_ptr_alignment,
        reason = "the allocation is aligned to HEADER, which is a multiple of usize's alignment"
    )]
    fn alloc(&mut self, size: usize) -> *mut c_void {
        let Some(total) = size.checked_add(HEADER) else {
            return std::ptr::null_mut();
        };
        let Ok(layout) = Layout::from_size_align(total, HEADER) else {
            return std::ptr::null_mut();
        };
        // SAFETY: `layout` has a non-zero size.
        let base = unsafe { std::alloc::alloc(layout) };
        if base.is_null() {
            return std::ptr::null_mut();
        }
        // SAFETY: the allocation is at least HEADER bytes and aligned for usize.
        unsafe { base.cast::<usize>().write(total) };
        self.live += total;
        // SAFETY: `total` is `size` + HEADER, so the result points `size` bytes before the end.
        unsafe { base.add(HEADER).cast() }
    }

    /// # Safety
    ///
    /// `ptr` is null or was returned by `alloc()` on this allocator and not freed since.
    #[expect(
        clippy::cast_ptr_alignment,
        reason = "the allocation is aligned to HEADER, which is a multiple of usize's alignment"
    )]
    unsafe fn free(&mut self, ptr: *mut c_void) {
        if ptr.is_null() {
            return;
        }
        // SAFETY: `alloc()` returned `ptr` HEADER bytes into an allocation that starts with its
        // total size.
        let (base, total) = unsafe {
            let base = ptr.cast::<u8>().sub(HEADER);
            (base, base.cast::<usize>().read())
        };
        self.live -= total;
        // SAFETY: `alloc()` allocated `base` with this layout, which it checked then.
        unsafe { std::alloc::dealloc(base, Layout::from_size_align_unchecked(total, HEADER)) };
    }
}

/// zlib's `zalloc`.
///
/// # Safety
///
/// `opaque` points to a live `Allocator` that nothing else accesses during the call.
pub unsafe extern "C" fn zlib_alloc(
    opaque: *mut c_void,
    items: c_uint,
    size: c_uint,
) -> *mut c_void {
    let Some(bytes) = (items as usize).checked_mul(size as usize) else {
        return std::ptr::null_mut();
    };
    // SAFETY: forwarded from the caller.
    unsafe { &mut *opaque.cast::<Allocator>() }.alloc(bytes)
}

/// What brotli's `brotli_alloc_func`, `workerd_compression_brotli_alloc()`, calls.
///
/// # Safety
///
/// As `zlib_alloc()`.
#[unsafe(export_name = "workerd_compression_alloc")]
pub unsafe extern "C" fn sized_alloc(opaque: *mut c_void, size: usize) -> *mut c_void {
    // SAFETY: forwarded from the caller.
    unsafe { &mut *opaque.cast::<Allocator>() }.alloc(size)
}

/// zlib's `zfree`, and what brotli's `brotli_free_func`, `workerd_compression_brotli_free()`,
/// calls.
///
/// # Safety
///
/// As `zlib_alloc()`, and `ptr` is null or was allocated through the same allocator and not freed
/// since.
#[unsafe(export_name = "workerd_compression_free")]
pub unsafe extern "C" fn free(opaque: *mut c_void, ptr: *mut c_void) {
    // SAFETY: forwarded from the caller.
    unsafe { (*opaque.cast::<Allocator>()).free(ptr) }
}

unsafe extern "C" {
    // brotli's allocator callbacks, in brotli-alloc.c++, which call `sized_alloc()` and `free()`.
    // A release build checks brotli's calls through them with cfi-icall, which rejects a call to
    // a Rust function, so brotli is only ever given these.
    #[link_name = "workerd_compression_brotli_alloc"]
    pub fn brotli_alloc(opaque: *mut c_void, size: usize) -> *mut c_void;
    #[link_name = "workerd_compression_brotli_free"]
    pub fn brotli_free(opaque: *mut c_void, ptr: *mut c_void);
}

#[cfg(test)]
#[path = "alloc-test.rs"]
mod tests;
