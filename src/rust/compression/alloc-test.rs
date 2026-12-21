// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

use super::*;

#[test]
fn counts_live_bytes() {
    let mut allocator = Box::new(Allocator::default());
    let opaque = (&raw mut *allocator).cast::<c_void>();
    // SAFETY: `opaque` points to the live allocator.
    let (a, b) = unsafe { (zlib_alloc(opaque, 3, 10), c_alloc(opaque, 100)) };
    assert!(!a.is_null() && !b.is_null());
    assert_eq!(a as usize % HEADER, 0);
    assert_eq!(allocator.live_bytes(), 30 + 100 + 2 * HEADER);
    // SAFETY: both came from this allocator.
    unsafe {
        free(opaque, a);
        c_free(opaque, std::ptr::null_mut());
    }
    assert_eq!(allocator.live_bytes(), 100 + HEADER);
    // SAFETY: as above.
    unsafe { c_free(opaque, b) };
    assert_eq!(allocator.live_bytes(), 0);
}

#[test]
fn overflowing_request_fails() {
    let mut allocator = Box::new(Allocator::default());
    let opaque = (&raw mut *allocator).cast::<c_void>();
    // SAFETY: `opaque` points to the live allocator.
    let ptr = unsafe { c_alloc(opaque, usize::MAX) };
    assert!(ptr.is_null());
    assert_eq!(allocator.live_bytes(), 0);
}

#[test]
fn allocated_handle_tracks_and_frees_before_allocator() {
    struct FakeHandle {
        opaque: *mut c_void,
        buf: *mut c_void,
        freed_live: *mut Option<usize>,
    }

    unsafe fn free_fake(ptr: *mut FakeHandle) {
        // SAFETY: `AllocatedHandle::drop` passes the live handle before reclaiming `opaque`.
        unsafe {
            let FakeHandle {
                opaque,
                buf,
                freed_live,
            } = ptr.read();
            c_free(opaque, buf);
            c_free(opaque, ptr.cast());
            *freed_live = Some((*opaque.cast::<Allocator>()).live_bytes());
        }
    }

    const { assert!(align_of::<FakeHandle>() <= HEADER) };

    let mut freed_live = None;
    let freed_live_ptr = &raw mut freed_live;
    // SAFETY: `FakeHandle` allocates through `opaque` and `free_fake` releases those allocations
    // before returning.
    let handle = unsafe {
        AllocatedHandle::try_new(
            |opaque| {
                let ptr = c_alloc(opaque, size_of::<FakeHandle>()).cast::<FakeHandle>();
                let buf = c_alloc(opaque, 64);
                assert!(!ptr.is_null() && !buf.is_null());
                ptr.write(FakeHandle {
                    opaque,
                    buf,
                    freed_live: freed_live_ptr,
                });
                ptr
            },
            free_fake,
        )
    }
    .expect("fake handle allocation failed");

    // Move the handle after creation to exercise raw-pointer provenance across moves.
    let moved = handle;
    assert!(!moved.as_ptr().is_null());
    assert_eq!(
        moved.live_bytes(),
        size_of::<FakeHandle>() + 64 + 2 * HEADER
    );
    drop(moved);
    assert_eq!(freed_live, Some(0));
}

#[test]
fn allocated_handle_returns_none_on_null() {
    // SAFETY: `create` returns null without retaining `opaque`, so `free` is never called.
    let handle: Option<AllocatedHandle<u8>> = unsafe {
        AllocatedHandle::try_new(
            |opaque| {
                let buf = c_alloc(opaque, 32);
                assert!(!buf.is_null());
                c_free(opaque, buf);
                std::ptr::null_mut()
            },
            |_| panic!("free must not be called when create returns null"),
        )
    };
    assert!(handle.is_none());
}
