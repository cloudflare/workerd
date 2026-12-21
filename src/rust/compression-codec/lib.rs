// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

//! The `CompressionCodec` that `nativeOps('compression').newCompressionCodec()` returns to the
//! TypeScript `CompressionStream` and `DecompressionStream`, over the `compression` crate's
//! [`CodecStage`].
//!
//! It follows the C++ `CompressionCodec` in `api/compression.h`.

use std::cell::RefCell;
use std::mem::MaybeUninit;

use compression::web::CodecError;
use compression::web::CodecStage;
use compression::web::Format;
use compression::zlib::Direction;
use jsg::BufferSource;
use jsg::v8;
use jsg_macros::jsg_method;
use jsg_macros::jsg_resource;

#[cxx::bridge(namespace = "workerd::rust::compression_codec")]
#[expect(unsafe_code, reason = "the cxx bridge expands to unsafe FFI glue")]
mod ffi {
    #[namespace = "workerd::rust::jsg"]
    unsafe extern "C++" {
        include!("workerd/rust/jsg/ffi.h");
        include!("workerd/rust/jsg/v8.rs.h");

        type Isolate = jsg::v8::ffi::Isolate;
        type MaybeLocal = jsg::v8::ffi::MaybeLocal;
    }
    extern "Rust" {
        /// A new codec, or an empty handle with an exception pending. The caller has checked
        /// `format`; `strict` is the strict_compression_checks flag.
        ///
        /// # Safety
        ///
        /// `isolate` must be locked by this thread, with a context entered and a `HandleScope`
        /// open, and have a Rust `Realm`.
        unsafe fn new_compression_codec(
            isolate: *mut Isolate,
            compress: bool,
            format: &str,
            strict: bool,
        ) -> MaybeLocal;
    }
}

fn codec_error(error: CodecError) -> jsg::Error {
    match error {
        CodecError::TypeError(message) => jsg::Error::new_type_error(message),
        CodecError::Error(message) => jsg::Error::new_error(message),
    }
}

/// One stream's codec. The pair pushes each chunk, ends the codec on close, and pulls the
/// output as its reader wants it.
#[jsg_resource(custom_memory_info, custom_trace)]
pub struct CompressionCodec {
    stage: RefCell<CodecStage>,
    // What the library has allocated, reported to V8 after each operation.
    external_memory: RefCell<jsg::ExternalMemoryAdjustment>,
}

// A codec holds only bytes.
impl jsg::Traced for CompressionCodec {
    fn trace(&self, _visitor: &mut jsg::GcVisitor) {}
}

impl jsg::VisitForMemoryInfo for CompressionCodec {
    fn visit_for_memory_info(&self, tracker: &mut jsg::MemoryTracker<'_>) {
        let stage = self.stage.borrow();
        tracker.track_field_with_size(Some(c"allocations"), stage.live_bytes(), None);
        tracker.track_field_with_size(Some(c"output"), stage.available(), None);
    }
}

impl CompressionCodec {
    /// A codec for `format`, which the caller has checked.
    ///
    /// # Errors
    ///
    /// C++'s errors for a format that isn't the spec's or a library that can't be initialized.
    pub fn new(
        lock: &mut jsg::Lock<'_>,
        direction: Direction,
        format: &str,
        strict: bool,
    ) -> jsg::Result<Self> {
        let format = Format::parse(format)
            .ok_or_else(|| jsg::Error::new_type_error(compression::web::INVALID_FORMAT_MESSAGE))?;
        let stage = CodecStage::new(direction, format, strict).map_err(codec_error)?;
        let external_memory = lock.external_memory_adjustment(stage.live_bytes());
        Ok(Self {
            stage: RefCell::new(stage),
            external_memory: RefCell::new(external_memory),
        })
    }

    fn report(&self, result: Result<(), CodecError>) -> jsg::Result<()> {
        let live = self.stage.borrow().live_bytes();
        self.external_memory.borrow_mut().set(live);
        result.map_err(codec_error)
    }
}

#[jsg_resource]
impl CompressionCodec {
    /// Runs the codec over the whole chunk and buffers the output. The chunk isn't retained.
    ///
    /// # Errors
    ///
    /// The spec's `TypeError` for corrupt input, which rejects the pair's write.
    #[jsg_method]
    pub fn push<'s>(&self, lock: &mut jsg::Lock<'s>, chunk: BufferSource<'s>) -> jsg::Result<()> {
        let result = chunk.with_bytes(lock, |bytes| self.stage.borrow_mut().push(bytes))?;
        self.report(result)
    }

    /// Finishes the codec. Calls after the first do nothing.
    ///
    /// # Errors
    ///
    /// As `push()`, and in strict mode the `TypeError` for incomplete data, which rejects the
    /// pair's close.
    #[jsg_method]
    pub fn end(&self) -> jsg::Result<()> {
        let result = self.stage.borrow_mut().end();
        self.report(result)
    }

    /// Moves up to `max_bytes` buffered bytes into a new `Uint8Array`, or returns `undefined` if
    /// nothing is buffered.
    ///
    /// # Errors
    ///
    /// A `RangeError` if the array can't be allocated.
    #[jsg_method]
    pub fn pull<'s>(
        &self,
        lock: &mut jsg::Lock<'s>,
        max_bytes: u32,
    ) -> jsg::Result<v8::Local<'s, v8::Value>> {
        let mut stage = self.stage.borrow_mut();
        let size = stage.available().min(max_bytes as usize);
        if size == 0 {
            return Ok(lock.undefined());
        }
        let buffer = v8::ArrayBuffer::new_with_mode(
            lock,
            size,
            v8::ffi::BackingStoreInitializationMode::Uninitialized,
        )
        .ok_or_else(|| jsg::Error::new_range_error("Failed to allocate memory for Uint8Array"))?;
        // SAFETY: `buffer` was just created with `size` bytes, and JavaScript can't reach it
        // yet, so no other reference into it exists. Its bytes aren't initialized, so they are
        // viewed as `MaybeUninit`.
        #[expect(unsafe_code, reason = "fills a new ArrayBuffer in place")]
        let dest = unsafe {
            std::slice::from_raw_parts_mut(buffer.data().cast::<MaybeUninit<u8>>(), size)
        };
        if stage.pull_uninit(dest) != size {
            return Err(jsg::Error::new_internal_error(
                "The codec returned less output than it had",
            ));
        }
        Ok(v8::Uint8Array::from_buffer(lock, &buffer, 0, size)?.into())
    }

    /// Drops the buffered output, for the pair's teardown.
    #[jsg_method]
    pub fn clear(&self) {
        self.stage.borrow_mut().clear();
    }
}

/// See the bridge's declaration.
///
/// # Safety
///
/// As there.
#[expect(unsafe_code, reason = "called from C++ with a locked isolate")]
pub unsafe fn new_compression_codec(
    isolate: *mut ffi::Isolate,
    compress: bool,
    format: &str,
    strict: bool,
) -> ffi::MaybeLocal {
    let direction = if compress {
        Direction::Compress
    } else {
        Direction::Decompress
    };
    // SAFETY: forwarded from the caller.
    unsafe {
        v8::run_ffi_callback(isolate, |lock| {
            let codec = CompressionCodec::new(lock, direction, format, strict)?;
            jsg::ToJS::to_js(jsg::Rc::new(lock, codec), lock)
        })
    }
}

#[cfg(test)]
#[path = "lib-test.rs"]
mod tests;
