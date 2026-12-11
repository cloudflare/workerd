// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

//! Messages crossing between Rust and C++.
//!
//! [`RustMessage`] is a message Rust built, which C++ copies from. [`CxxMessageReader`] reads a
//! message C++ copied, in place.

use capnp::any_pointer;
use capnp::message;
use capnp::private::capability::ClientHook;
use capnp::traits::Imbue;
use capnp::traits::ImbueMut;
use kj_rs::KjMaybe;
use kj_rs::KjOwn;
use kj_rs::KjRc;

use crate::client::KjClient;
use crate::ffi::bridge;

/// capnp-rust's capability table: the capabilities a message refers to, by index.
pub type CapTable = Vec<Option<Box<dyn ClientHook>>>;

/// Default initial segment size for [`RustMessage`], in 8-byte words (2 KiB).
///
/// Most RPC params and results fit within 2 KiB; starting at 256 words avoids allocating and
/// zeroing capnp's 1024-word (8 KiB) default on every call while keeping mid-size messages (such
/// as 1 KiB payloads) on the single-segment fast path, and `HeapAllocator`'s default
/// `GrowHeuristically` strategy grows subsequent segments for larger messages.
const DEFAULT_FIRST_SEGMENT_WORDS: u32 = 256;

/// Maximum first segment size accepted by `capnp::message::HeapAllocator::first_segment_words`.
const MAX_FIRST_SEGMENT_WORDS: u32 = 1 << 29;

fn first_segment_words_for_hint(size_hint: Option<capnp::MessageSize>) -> u32 {
    match size_hint {
        // Reserve one extra word for the root pointer, clamped to HeapAllocator's limit.
        Some(hint) => u32::try_from(hint.word_count.saturating_add(1))
            .unwrap_or(MAX_FIRST_SEGMENT_WORDS)
            .clamp(1, MAX_FIRST_SEGMENT_WORDS),
        None => DEFAULT_FIRST_SEGMENT_WORDS,
    }
}

/// A message built in Rust, with its capability table.
pub struct RustMessage {
    builder: message::Builder<message::HeapAllocator>,
    caps: CapTable,
}

impl RustMessage {
    pub fn new(size_hint: Option<capnp::MessageSize>) -> Self {
        let first_segment_words = first_segment_words_for_hint(size_hint);
        let mut builder = message::Builder::new(
            message::HeapAllocator::new().first_segment_words(first_segment_words),
        );
        // Allocates the root pointer, so that the message has a segment for C++ to read even
        // when nothing is written to it.
        builder.init_root::<any_pointer::Builder<'_>>();
        Self {
            builder,
            caps: Vec::new(),
        }
    }

    /// The root of the message, imbued with its capability table.
    pub fn root(&mut self) -> capnp::Result<any_pointer::Builder<'_>> {
        let mut root: any_pointer::Builder<'_> = self.builder.get_root()?;
        root.imbue_mut(&mut self.caps);
        Ok(root)
    }

    pub fn segments(&self) -> bridge::RustSegments<'_> {
        let segments = self.builder.get_segments_for_output();
        match segments.as_ref() {
            [only] => bridge::RustSegments {
                first: only,
                all: Vec::new(),
            },
            many => bridge::RustSegments {
                first: &[],
                all: many
                    .iter()
                    .map(|&bytes| bridge::RustSegment { bytes })
                    .collect(),
            },
        }
    }

    pub fn cap_count(&self) -> usize {
        self.caps.len()
    }

    /// Returns a new reference to capability `index`, as a C++ capability. Every capability in a
    /// Rust message came from C++ (see [`KjClient`]), so this unwraps it rather than wrapping it.
    pub fn get_cap(&self, index: usize) -> KjMaybe<KjRc<bridge::ClientHook>> {
        match self.caps.get(index) {
            Some(Some(hook)) => KjMaybe::Some(KjClient::into_kj(hook.add_ref())),
            _ => KjMaybe::None,
        }
    }
}

impl Default for RustMessage {
    fn default() -> Self {
        Self::new(None)
    }
}

/// The single segment of a C++ message, read in place.
///
/// `CxxMessage` copies into a `FlatMessageBuilder`, which always produces one segment. Looking it
/// up once when the message arrives avoids an FFI call on every pointer capnp-rust follows.
pub struct CxxSegments {
    segment: *const [u8],
    // Never read: kept only to keep the segment alive while `self` lives.
    #[expect(dead_code, reason = "owns the memory `segment` points into")]
    message: KjOwn<bridge::CxxMessage>,
}

impl CxxSegments {
    fn new(message: KjOwn<bridge::CxxMessage>) -> Self {
        let segment = std::ptr::from_ref(bridge::message_segment(&message));
        Self { segment, message }
    }
}

impl message::ReaderSegments for CxxSegments {
    fn get_segment(&self, index: u32) -> Option<&[u8]> {
        if index != 0 {
            return None;
        }
        #[expect(
            unsafe_code,
            reason = "reads the segment of the C++ message that `self` owns"
        )]
        // Safety: the segment belongs to `self.message`, which lives as long as `self`, on the
        // heap. It is a copy, which nothing writes to once Rust has it.
        Some(unsafe { &*self.segment })
    }

    fn len(&self) -> usize {
        1
    }
}

/// A message built in C++, read in place, with new references to its capabilities in a capnp-rust
/// table.
pub struct CxxMessageReader {
    reader: message::Reader<CxxSegments>,
    caps: CapTable,
}

impl CxxMessageReader {
    pub fn new(mut message: KjOwn<bridge::CxxMessage>) -> Self {
        let cap_count = bridge::message_cap_count(&message);
        let caps = (0..cap_count)
            .map(|index| {
                Option::<KjRc<bridge::ClientHook>>::from(bridge::message_get_cap(
                    message.pin_mut(),
                    index,
                ))
                .map(|hook| Box::new(KjClient::new(hook)) as Box<dyn ClientHook>)
            })
            .collect();
        let mut options = message::ReaderOptions::new();
        // The message needs no limits: it is a copy of a message C++ already read under its own
        // limits, or built in this process.
        options.traversal_limit_in_words(None);
        options.nesting_limit(i32::MAX);
        Self {
            reader: message::Reader::new(CxxSegments::new(message), options),
            caps,
        }
    }

    pub fn root(&self) -> capnp::Result<any_pointer::Reader<'_>> {
        let mut root: any_pointer::Reader<'_> = self.reader.get_root()?;
        root.imbue(&self.caps);
        Ok(root)
    }
}

#[cfg(test)]
#[path = "message-test.rs"]
mod tests;
