// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

//! The allocator zlib, brotli and zstd allocate their state through, which counts the live bytes
//! so that the owner can report them to V8 as external memory.

#![allow(
    unsafe_code,
    reason = "the C allocation callbacks that zlib, brotli and zstd call through their opaque pointer"
)]

use std::alloc::Layout;
use std::ffi::c_uint;
use std::ffi::c_void;
use std::ptr::NonNull;

/// Bytes in front of each allocation that hold its total size. 16 keeps the returned pointer
/// aligned as malloc's is, which is what the libraries expect of their allocator.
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

/// A C library handle paired with the [`Allocator`] it allocates through.
///
/// The allocator lives behind a raw pointer for the handle's lifetime so moving the handle never
/// retags the pointer held by C, and `Drop` destroys the handle before reclaiming the allocator.
pub struct AllocatedHandle<T> {
    handle: NonNull<T>,
    allocator: NonNull<Allocator>,
    free: unsafe fn(*mut T),
}

impl<T> AllocatedHandle<T> {
    /// Allocates an [`Allocator`], passes its opaque pointer to `create`, and pairs the resulting
    /// handle with `free`. Returns `None` and reclaims the allocator if `create` returns null.
    ///
    /// # Safety
    ///
    /// - `create` must only allocate through the given `opaque` pointer using this module's
    ///   callbacks, and must not retain or use `opaque` after returning null or after `free`
    ///   returns.
    /// - If `create` returns a non-null pointer `ptr`, `free(ptr)` must be valid to call once on
    ///   drop and must release all allocations made through `opaque` before returning.
    /// - Nothing else may access the `Allocator` concurrently with `live_bytes()` or `Drop`.
    #[must_use]
    pub unsafe fn try_new(
        create: impl FnOnce(*mut c_void) -> *mut T,
        free: unsafe fn(*mut T),
    ) -> Option<Self> {
        struct Guard(NonNull<Allocator>);
        impl Drop for Guard {
            fn drop(&mut self) {
                // SAFETY: `self.0` came from `Box::into_non_null` below and is not aliased once
                // `create` has returned null or unwound.
                unsafe { drop(Box::from_raw(self.0.as_ptr())) };
            }
        }

        let allocator = Box::into_non_null(Box::<Allocator>::default());
        let guard = Guard(allocator);
        let handle = NonNull::new(create(allocator.as_ptr().cast()))?;
        std::mem::forget(guard);
        Some(Self {
            handle,
            allocator,
            free,
        })
    }

    /// The raw handle pointer.
    #[must_use]
    pub const fn as_ptr(&self) -> *mut T {
        self.handle.as_ptr()
    }

    /// The bytes currently allocated through this handle's allocator, headers included.
    #[must_use]
    pub fn live_bytes(&self) -> usize {
        // SAFETY: `self.allocator` stays live until `Drop` and nothing accesses it concurrently.
        // Reading through the raw pointer avoids creating a `&Allocator` reference that would
        // retag the pointer held by C as SharedReadOnly.
        unsafe { (*self.allocator.as_ptr()).live }
    }
}

impl<T> Drop for AllocatedHandle<T> {
    fn drop(&mut self) {
        // SAFETY: `self.handle` is live and not used again; freeing it releases every allocation
        // made through `self.allocator` before we reclaim the allocator itself.
        unsafe { (self.free)(self.handle.as_ptr()) };
        // SAFETY: `self.allocator` came from `Box::into_non_null` in `try_new()` and the C
        // handle has now released its pointer to it.
        unsafe { drop(Box::from_raw(self.allocator.as_ptr())) };
    }
}

/// What zlib's allocation callback, `workerd_compression_c_zalloc()`, calls.
///
/// # Safety
///
/// `opaque` points to a live `Allocator` that nothing else accesses during the call.
#[unsafe(export_name = "workerd_compression_zalloc")]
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

/// What brotli's and zstd's allocation callback, `workerd_compression_c_alloc()`, calls.
///
/// # Safety
///
/// As `zlib_alloc()`.
#[unsafe(export_name = "workerd_compression_alloc")]
pub unsafe extern "C" fn sized_alloc(opaque: *mut c_void, size: usize) -> *mut c_void {
    // SAFETY: forwarded from the caller.
    unsafe { &mut *opaque.cast::<Allocator>() }.alloc(size)
}

/// What the C libraries' free callback, `workerd_compression_c_free()`, calls.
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
    // Allocator callbacks for zlib, brotli and zstd, in c-alloc.c++, which call `zlib_alloc()`,
    // `sized_alloc()` and `free()`. A release build checks indirect calls from those C libraries
    // with cfi-icall, which rejects a call to a Rust function, so they are only ever given these.
    #[link_name = "workerd_compression_c_zalloc"]
    pub fn c_zalloc(opaque: *mut c_void, items: c_uint, size: c_uint) -> *mut c_void;
    #[link_name = "workerd_compression_c_alloc"]
    pub fn c_alloc(opaque: *mut c_void, size: usize) -> *mut c_void;
    #[link_name = "workerd_compression_c_free"]
    pub fn c_free(opaque: *mut c_void, ptr: *mut c_void);
}

#[cfg(test)]
#[path = "alloc-test.rs"]
mod tests;
