// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

use super::*;

#[test]
fn counts_live_bytes() {
    let mut allocator = Box::new(Allocator::default());
    let opaque = (&raw mut *allocator).cast::<c_void>();
    // SAFETY: `opaque` points to the live allocator.
    let (a, b) = unsafe { (zlib_alloc(opaque, 3, 10), brotli_alloc(opaque, 100)) };
    assert!(!a.is_null() && !b.is_null());
    assert_eq!(a as usize % HEADER, 0);
    assert_eq!(allocator.live_bytes(), 30 + 100 + 2 * HEADER);
    // SAFETY: both came from this allocator.
    unsafe {
        free(opaque, a);
        free(opaque, std::ptr::null_mut());
    }
    assert_eq!(allocator.live_bytes(), 100 + HEADER);
    // SAFETY: as above.
    unsafe { free(opaque, b) };
    assert_eq!(allocator.live_bytes(), 0);
}

#[test]
fn overflowing_request_fails() {
    let mut allocator = Box::new(Allocator::default());
    let opaque = (&raw mut *allocator).cast::<c_void>();
    // SAFETY: `opaque` points to the live allocator.
    let ptr = unsafe { brotli_alloc(opaque, usize::MAX) };
    assert!(ptr.is_null());
    assert_eq!(allocator.live_bytes(), 0);
}
