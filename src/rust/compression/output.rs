// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

//! The space an engine writes its output into, which may be uninitialized, so that a caller that
//! grows a buffer for the output doesn't have to zero it first.

#![allow(
    unsafe_code,
    reason = "hands the engines a raw pointer to memory that may be uninitialized"
)]

use std::marker::PhantomData;
use std::mem::MaybeUninit;

/// Space for output: borrowed bytes that may be uninitialized. Only the crate's engines write
/// through it, and only initialized bytes, so it can be made from initialized bytes as well.
pub struct Output<'a> {
    ptr: *mut u8,
    len: usize,
    _bytes: PhantomData<&'a mut [MaybeUninit<u8>]>,
}

impl<'a> From<&'a mut [MaybeUninit<u8>]> for Output<'a> {
    fn from(bytes: &'a mut [MaybeUninit<u8>]) -> Self {
        Self {
            ptr: bytes.as_mut_ptr().cast(),
            len: bytes.len(),
            _bytes: PhantomData,
        }
    }
}

impl<'a> From<&'a mut [u8]> for Output<'a> {
    fn from(bytes: &'a mut [u8]) -> Self {
        Self {
            ptr: bytes.as_mut_ptr(),
            len: bytes.len(),
            _bytes: PhantomData,
        }
    }
}

impl Output<'_> {
    #[must_use]
    pub const fn len(&self) -> usize {
        self.len
    }

    #[must_use]
    pub const fn is_empty(&self) -> bool {
        self.len == 0
    }

    /// The space after the first `from` bytes.
    ///
    /// # Panics
    ///
    /// If `from` is past the end.
    #[must_use]
    #[track_caller]
    pub fn tail(&mut self, from: usize) -> Output<'_> {
        assert!(from <= self.len, "output offset past the end");
        Output {
            // SAFETY: `from` is within the space.
            ptr: unsafe { self.ptr.add(from) },
            len: self.len - from,
            _bytes: PhantomData,
        }
    }

    /// The pointer an engine passes to its library, which writes at most `len()` initialized
    /// bytes through it.
    #[expect(
        clippy::needless_pass_by_ref_mut,
        reason = "the library writes through the pointer, so it takes the space mutably"
    )]
    pub(crate) const fn as_mut_ptr(&mut self) -> *mut u8 {
        self.ptr
    }
}

#[cfg(test)]
#[path = "output-test.rs"]
mod tests;
