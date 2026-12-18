// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

//! The stream handles of `node-internal:zlib`, which back `node:zlib`'s stream classes.
//!
//! `ZlibStream`, `BrotliEncoder`, `BrotliDecoder`, `ZstdEncoder` and `ZstdDecoder` follow the C++
//! `ZlibUtil::CompressionStream` and its subclasses in `api/node/zlib-util.c++`. Rust JSG has no
//! resource inheritance, so the handles share a [`StreamCore`] and get the common methods from
//! [`stream_handle!`].

use std::cell::Cell;
use std::cell::RefCell;

use compression::node::CompressionError;
use compression::node::Context;
use compression::node::Mode;
use compression::node_brotli::BrotliDecoderContext;
use compression::node_brotli::BrotliEncoderContext;
use compression::node_zlib::ZlibContext;
use compression::node_zstd::ZstdDecoderContext;
use compression::node_zstd::ZstdEncoderContext;
use compression::output::Output;
use compression::zlib;
use compression::zstd;
use jsg::BufferSource;
use jsg::v8;
use jsg_macros::jsg_constructor;
use jsg_macros::jsg_method;
use jsg_macros::jsg_resource;

use crate::zlib::argument_error;
use crate::zlib::out_of_memory;

/// The region `[offset, offset + length)` of a write's buffer.
struct Region {
    start: *mut u8,
    length: usize,
    shared: bool,
}

impl Region {
    /// The region of `source` from `offset` to `end`, or C++'s error if it is not within the
    /// buffer.
    fn new(
        source: Option<&BufferSource<'_>>,
        offset: u32,
        end: u32,
        out_of_bounds: &'static str,
    ) -> jsg::Result<Self> {
        let (bytes, shared) = source.map_or(
            (
                std::ptr::slice_from_raw_parts_mut(std::ptr::NonNull::dangling().as_ptr(), 0),
                false,
            ),
            |source| (source.as_raw_slice(), source.is_shared()),
        );
        if end as usize > bytes.len() {
            return Err(jsg::Error::new_error(out_of_bounds));
        }
        Ok(Self {
            start: bytes.cast::<u8>().wrapping_add(offset as usize),
            length: (end - offset) as usize,
            shared,
        })
    }

    fn overlaps(&self, other: &Self) -> bool {
        let (a, b) = (self.start as usize, other.start as usize);
        self.length != 0 && other.length != 0 && a < b + other.length && b < a + self.length
    }
}

const INPUT_OUT_OF_BOUNDS: &str = "Input access is not within bounds";
const OUTPUT_OUT_OF_BOUNDS: &str = "Output access is not within bounds";

type ErrorHandler = jsg::Function<fn(i32, String, String)>;
type WriteCallback = jsg::Function<fn()>;

/// How a context reports its memory in heap snapshots.
pub trait StreamContext: Context {
    fn track_memory(&self, tracker: &mut jsg::MemoryTracker<'_>);
}

impl StreamContext for ZlibContext {
    fn track_memory(&self, tracker: &mut jsg::MemoryTracker<'_>) {
        tracker.track_field_with_size(Some(c"allocations"), self.live_bytes(), None);
        tracker.track_field_with_size(Some(c"dictionary"), self.dictionary_len(), None);
    }
}

impl StreamContext for BrotliEncoderContext {
    fn track_memory(&self, tracker: &mut jsg::MemoryTracker<'_>) {
        tracker.track_field_with_size(Some(c"allocations"), self.live_bytes(), None);
    }
}

impl StreamContext for BrotliDecoderContext {
    fn track_memory(&self, tracker: &mut jsg::MemoryTracker<'_>) {
        tracker.track_field_with_size(Some(c"allocations"), self.live_bytes(), None);
    }
}

// zstd allocates with malloc, so V8 is not told about its memory; heap snapshots still see it.
impl StreamContext for ZstdEncoderContext {
    fn track_memory(&self, tracker: &mut jsg::MemoryTracker<'_>) {
        tracker.track_field_with_size(Some(c"cctx"), self.context_size(), None);
    }
}

impl StreamContext for ZstdDecoderContext {
    fn track_memory(&self, tracker: &mut jsg::MemoryTracker<'_>) {
        tracker.track_field_with_size(Some(c"dctx"), self.context_size(), None);
    }
}

/// The state every handle has: C++ `ZlibUtil::CompressionStream`.
pub struct StreamCore<C> {
    context: RefCell<C>,
    // What the context has allocated, reported to V8 after each operation.
    external_memory: RefCell<jsg::ExternalMemoryAdjustment>,
    // C++ also tracks `writing` and `pending_close`, for a close() during a write. A write runs
    // no JavaScript while the context works, so neither can be observed, and they're left out.
    initialized: Cell<bool>,
    closed: Cell<bool>,
    // Equivalent to `write_js_callback` in Node.js.
    write_callback: jsg::RefCell<Option<WriteCallback>>,
    write_result: jsg::RefCell<Option<v8::TracedGlobal<v8::ArrayBufferView>>>,
    error_handler: jsg::RefCell<Option<ErrorHandler>>,
}

// The callbacks typically capture the handle's own wrapper (see internal_zlib_base.ts), so they
// are traced to let V8 collect the cycle.
impl<C: Send> jsg::Traced for StreamCore<C> {
    fn trace(&self, visitor: &mut jsg::GcVisitor) {
        self.write_callback.trace(visitor);
        self.write_result.trace(visitor);
        self.error_handler.trace(visitor);
    }
}

impl<C: StreamContext> StreamCore<C> {
    fn new(lock: &mut jsg::Lock<'_>, context: C) -> Self {
        // A brotli context has already allocated its instance.
        let external_memory = lock.external_memory_adjustment(context.live_bytes());
        Self {
            context: RefCell::new(context),
            external_memory: RefCell::new(external_memory),
            initialized: Cell::new(false),
            closed: Cell::new(false),
            write_callback: jsg::RefCell::new(None),
            write_result: jsg::RefCell::new(None),
            error_handler: jsg::RefCell::new(None),
        }
    }

    fn visit_for_memory_info(&self, tracker: &mut jsg::MemoryTracker<'_>) {
        self.context.borrow().track_memory(tracker);
        tracker.track_field(c"writeCallback", &self.write_callback);
        tracker.track_field(c"writeResult", &self.write_result);
        tracker.track_field(c"errorHandler", &self.error_handler);
    }

    fn sync_external_memory(&self) {
        let live = self.context.borrow().live_bytes();
        self.external_memory.borrow_mut().set(live);
    }

    fn initialize_stream<'s>(
        &self,
        lock: &mut jsg::Lock<'s>,
        write_result: v8::Local<'s, v8::ArrayBufferView>,
        write_callback: jsg::Function<fn()>,
    ) {
        *self.write_result.borrow_mut(lock) = Some(v8::TracedGlobal::new(lock, write_result));
        *self.write_callback.borrow_mut(lock) = Some(write_callback);
        self.initialized.set(true);
    }

    fn emit_error(&self, lock: &mut jsg::Lock<'_>, error: CompressionError) -> jsg::Result<()> {
        let handler = self.error_handler.borrow().as_ref().map(|h| h.clone(lock));
        if let Some(handler) = handler {
            handler.call(
                lock,
                (
                    error.errno,
                    error.code.into_owned(),
                    error.message.into_owned(),
                ),
            )?;
        }
        Ok(())
    }

    /// Reports a context operation's result, as C++ does: an error goes to the error handler.
    fn report(
        &self,
        lock: &mut jsg::Lock<'_>,
        result: Result<(), CompressionError>,
    ) -> jsg::Result<()> {
        self.sync_external_memory();
        match result {
            Ok(()) => Ok(()),
            Err(error) => self.emit_error(lock, error),
        }
    }

    fn close(&self, lock: &mut jsg::Lock<'_>) {
        self.closed.set(true);
        // A handle that was never initialized has nothing to drop.
        if !self.initialized.get() {
            return;
        }
        // Drop the JavaScript references now rather than waiting for the cycle collector.
        drop(self.write_callback.borrow_mut(lock).take());
        drop(self.write_result.borrow_mut(lock).take());
        drop(self.error_handler.borrow_mut(lock).take());
    }

    fn update_write_result(
        &self,
        lock: &mut jsg::Lock<'_>,
        avail_in: u32,
        avail_out: u32,
    ) -> jsg::Result<()> {
        let Some(result) = self
            .write_result
            .borrow()
            .as_ref()
            .map(|r| r.as_local(lock))
        else {
            return Ok(());
        };
        // As C++ `asArrayPtr<uint32_t>()`: the view's bytes as whole 32-bit slots, refused if
        // the view is immutable.
        if result.buffer(lock).is_immutable() {
            return Err(jsg::Error::new_type_error("ArrayBufferView is immutable"));
        }
        let bytes = result.as_raw_slice();
        if bytes.len() / 4 < 2 {
            return Err(jsg::Error::new_error("Invalid write result buffer"));
        }
        #[expect(clippy::cast_ptr_alignment, reason = "the slots are written unaligned")]
        let slots = bytes.cast::<u8>().cast::<u32>();
        // SAFETY: the view has at least 8 bytes, and no JavaScript runs while they are written.
        // A view need not be aligned to 4 bytes, so the writes are unaligned.
        #[expect(unsafe_code, reason = "writes the two slots of the write result")]
        unsafe {
            slots.write_unaligned(avail_out);
            slots.add(1).write_unaligned(avail_in);
        }
        Ok(())
    }

    /// Runs the context over the regions, and returns what it left of each and its error.
    ///
    /// Shared memory is copied in and out, so that Rust never borrows bytes another agent may
    /// write; other bytes are borrowed.
    #[expect(unsafe_code, reason = "borrows the regions of the write's buffers")]
    fn work(
        &self,
        flush: i32,
        input: &Region,
        output: &Region,
    ) -> jsg::Result<(u32, u32, Option<CompressionError>)> {
        // Each region lies within its buffer, which no JavaScript can detach, resize or write
        // while this runs, and the regions do not overlap.
        let mut input_copy = Vec::new();
        let input_bytes: &[u8] = if input.shared {
            input_copy
                .try_reserve_exact(input.length)
                .map_err(|_| out_of_memory())?;
            // SAFETY: the copy has room for the region, which lies within its buffer.
            unsafe {
                std::ptr::copy_nonoverlapping(input.start, input_copy.as_mut_ptr(), input.length);
                input_copy.set_len(input.length);
            }
            &input_copy
        } else {
            // SAFETY: the region lies within an unshared buffer nothing writes during the call.
            unsafe { std::slice::from_raw_parts(input.start, input.length) }
        };
        // Shared output goes to a copy, uninitialized until the context writes it.
        let mut output_copy = Vec::new();
        let output_space: Output<'_> = if output.shared {
            output_copy
                .try_reserve_exact(output.length)
                .map_err(|_| out_of_memory())?;
            (&mut output_copy.spare_capacity_mut()[..output.length]).into()
        } else {
            // SAFETY: the region lies within an unshared buffer, disjoint from the input, that
            // nothing else accesses during the call.
            unsafe { std::slice::from_raw_parts_mut(output.start, output.length) }.into()
        };

        let mut ctx = self.context.borrow_mut();
        ctx.set_flush(flush);
        let result = ctx.work(input_bytes, output_space);
        // Counted in 32 bits, as the write result is: a write takes at most 4 GiB.
        #[expect(clippy::cast_possible_truncation, reason = "regions are u32-sized")]
        let (avail_in, avail_out) = (ctx.avail_in() as u32, ctx.avail_out() as u32);
        let error = ctx.error();
        ctx.clear_buffers();
        drop(ctx);
        result.map_err(jsg::Error::new_error)?;

        if output.shared {
            let produced = output.length - avail_out as usize;
            // SAFETY: the context wrote `produced` bytes at the start of the copy, and they fit
            // in the region.
            unsafe {
                std::ptr::copy_nonoverlapping(output_copy.as_ptr(), output.start, produced);
            }
        }
        Ok((avail_in, avail_out, error))
    }

    #[expect(clippy::too_many_arguments, reason = "the Node.js handle's signature")]
    fn write<'s>(
        &self,
        lock: &mut jsg::Lock<'s>,
        is_async: bool,
        flush: i32,
        input: Option<&BufferSource<'s>>,
        in_off: u32,
        in_len: u32,
        output: &BufferSource<'s>,
        out_off: u32,
        out_len: u32,
    ) -> jsg::Result<()> {
        if !(zlib::Z_NO_FLUSH..=zlib::Z_BLOCK).contains(&flush) {
            return Err(jsg::Error::new_error("Invalid flush value"));
        }
        // Without input, the offset and length are ignored.
        let (in_off, in_len) = if input.is_some() {
            (in_off, in_len)
        } else {
            (0, 0)
        };
        // In C++'s order: immutable output or input, then both ends for overflow, then both
        // regions against their buffers.
        if output.is_immutable(lock) || input.is_some_and(|input| input.is_immutable(lock)) {
            return Err(jsg::Error::new_type_error("BufferSource is immutable"));
        }
        let in_end = in_off
            .checked_add(in_len)
            .ok_or_else(|| jsg::Error::new_error(INPUT_OUT_OF_BOUNDS))?;
        let out_end = out_off
            .checked_add(out_len)
            .ok_or_else(|| jsg::Error::new_error(OUTPUT_OUT_OF_BOUNDS))?;
        let input = Region::new(input, in_off, in_end, INPUT_OUT_OF_BOUNDS)?;
        let output = Region::new(Some(output), out_off, out_end, OUTPUT_OUT_OF_BOUNDS)?;
        // The libraries assume the regions are disjoint; a guest could alias them.
        if input.overlaps(&output) {
            return Err(jsg::Error::new_error(
                "Input and output buffers must not overlap",
            ));
        }
        if !self.initialized.get() {
            return Err(jsg::Error::new_error("Writing before initializing"));
        }
        if self.closed.get() {
            return Err(jsg::Error::new_error("Already finalized"));
        }

        let result = self.work(flush, &input, &output);
        self.sync_external_memory();
        let (avail_in, avail_out, error) = result?;

        if let Some(error) = error {
            return self.emit_error(lock, error);
        }
        self.update_write_result(lock, avail_in, avail_out)?;
        if is_async {
            let callback = self
                .write_callback
                .borrow()
                .as_ref()
                .map(|cb| cb.clone(lock));
            if let Some(callback) = callback {
                callback.call(lock, ())?;
            }
        }
        Ok(())
    }

    fn reset(&self, lock: &mut jsg::Lock<'_>) -> jsg::Result<()> {
        let result = self.context.borrow_mut().reset_stream();
        self.report(lock, result)
    }

    fn set_error_handler(&self, lock: &mut jsg::Lock<'_>, handler: ErrorHandler) {
        *self.error_handler.borrow_mut(lock) = Some(handler);
    }
}

/// Reads the parameters a brotli or zstd handle is initialized with: one 32-bit slot per
/// parameter number, as C++ `asArrayPtr<T>()` reads them, which refuses an immutable view.
/// The bytes are copied once, fallibly, since Rust must not borrow shared memory; take the
/// slots with `as_chunks::<4>()`.
fn read_params<'s>(
    lock: &mut jsg::Lock<'s>,
    params: v8::Local<'s, v8::ArrayBufferView>,
) -> jsg::Result<Vec<u8>> {
    if params.buffer(lock).is_immutable() {
        return Err(jsg::Error::new_type_error("ArrayBufferView is immutable"));
    }
    params.try_to_vec()
}

/// The resource impl of a handle whose state is in a `core` field: the common methods, then
/// the handle's own.
macro_rules! stream_handle {
    ($handle:ident { $($methods:tt)* }) => {
        impl jsg::VisitForMemoryInfo for $handle {
            fn visit_for_memory_info(&self, tracker: &mut jsg::MemoryTracker<'_>) {
                self.core.visit_for_memory_info(tracker);
            }
        }

        #[jsg_resource]
        impl $handle {
            #[jsg_method]
            pub fn close(&self, lock: &mut jsg::Lock<'_>) {
                self.core.close(lock);
            }

            #[jsg_method]
            #[expect(clippy::too_many_arguments, reason = "the Node.js handle's signature")]
            pub fn write<'s>(
                &self,
                lock: &mut jsg::Lock<'s>,
                flush: i32,
                input: Option<BufferSource<'s>>,
                in_off: u32,
                in_len: u32,
                output: BufferSource<'s>,
                out_off: u32,
                out_len: u32,
            ) -> jsg::Result<()> {
                self.core.write(
                    lock,
                    true,
                    flush,
                    input.as_ref(),
                    in_off,
                    in_len,
                    &output,
                    out_off,
                    out_len,
                )
            }

            #[jsg_method]
            #[expect(clippy::too_many_arguments, reason = "the Node.js handle's signature")]
            pub fn write_sync<'s>(
                &self,
                lock: &mut jsg::Lock<'s>,
                flush: i32,
                input: Option<BufferSource<'s>>,
                in_off: u32,
                in_len: u32,
                output: BufferSource<'s>,
                out_off: u32,
                out_len: u32,
            ) -> jsg::Result<()> {
                self.core.write(
                    lock,
                    false,
                    flush,
                    input.as_ref(),
                    in_off,
                    in_len,
                    &output,
                    out_off,
                    out_len,
                )
            }

            #[jsg_method]
            pub fn reset(&self, lock: &mut jsg::Lock<'_>) -> jsg::Result<()> {
                self.core.reset(lock)
            }

            #[jsg_method]
            pub fn set_error_handler(&self, lock: &mut jsg::Lock<'_>, handler: ErrorHandler) {
                self.core.set_error_handler(lock, handler);
            }

            $($methods)*
        }
    };
}

/// `new ZlibStream(mode)`, the handle of node:zlib's `Deflate`, `Inflate`, `Gzip`, `Gunzip`,
/// `DeflateRaw`, `InflateRaw` and `Unzip`.
#[jsg_resource(custom_memory_info)]
pub struct ZlibStream {
    core: StreamCore<ZlibContext>,
}

stream_handle!(ZlibStream {
    #[jsg_constructor]
    fn constructor(lock: &mut jsg::Lock<'_>, mode: u8) -> jsg::Result<Self> {
        let mode = Mode::zlib_from_u8(mode)
            .ok_or_else(|| jsg::Error::new_type_error("Invalid zlib mode"))?;
        Ok(Self {
            core: StreamCore::new(lock, ZlibContext::new(mode)),
        })
    }

    #[jsg_method]
    #[expect(clippy::too_many_arguments, reason = "the Node.js handle's signature")]
    pub fn initialize<'s>(
        &self,
        lock: &mut jsg::Lock<'s>,
        window_bits: i32,
        level: i32,
        mem_level: i32,
        strategy: i32,
        write_state: v8::Local<'s, v8::ArrayBufferView>,
        write_callback: jsg::Function<fn()>,
        dictionary: Option<jsg::Bytes>,
    ) -> jsg::Result<()> {
        self.core.initialize_stream(lock, write_state, write_callback);
        let dictionary = dictionary.map(|d| d.try_into_vec(lock)).transpose()?;
        self.core
            .context
            .borrow_mut()
            .initialize(level, window_bits, mem_level, strategy, dictionary)
            .map_err(argument_error)
    }

    #[jsg_method]
    pub fn params(&self, lock: &mut jsg::Lock<'_>, level: i32, strategy: i32) -> jsg::Result<()> {
        // C++ ignores the result and reports the context's error instead.
        let error = {
            let mut ctx = self.core.context.borrow_mut();
            let _ = ctx.set_params(level, strategy);
            ctx.error()
        };
        self.core.report(lock, error.map_or(Ok(()), Err))
    }
});

/// A brotli handle over `$context`.
macro_rules! brotli_handle {
    ($handle:ident, $context:ty) => {
        #[jsg_resource(custom_memory_info)]
        pub struct $handle {
            core: StreamCore<$context>,
        }

        stream_handle!($handle {
            /// Any mode is accepted; a handle of another family's mode fails on its first write.
            #[jsg_constructor]
            fn constructor(lock: &mut jsg::Lock<'_>, mode: u8) -> Self {
                let mode = Mode::from_u8(mode).unwrap_or(Mode::None);
                Self {
                    core: StreamCore::new(lock, <$context>::new(mode)),
                }
            }

            #[jsg_method]
            pub fn initialize<'s>(
                &self,
                lock: &mut jsg::Lock<'s>,
                params: v8::Local<'s, v8::ArrayBufferView>,
                write_result: v8::Local<'s, v8::ArrayBufferView>,
                write_callback: jsg::Function<fn()>,
            ) -> jsg::Result<bool> {
                self.core.initialize_stream(lock, write_result, write_callback);
                let result = self.core.context.borrow_mut().initialize();
                // Before read_params(), which can throw.
                self.core.sync_external_memory();
                if let Err(error) = result {
                    self.core.report(lock, Err(error))?;
                    return Ok(false);
                }
                for (key, slot) in (0..).zip(read_params(lock, params)?.as_chunks::<4>().0) {
                    let value = u32::from_ne_bytes(*slot);
                    if value == u32::MAX {
                        continue;
                    }
                    let result = self.core.context.borrow_mut().set_params(key, value);
                    if let Err(error) = result {
                        self.core.report(lock, Err(error))?;
                        return Ok(false);
                    }
                }
                self.core.sync_external_memory();
                Ok(true)
            }

            /// Brotli's parameters can't change after initialization; as in C++, a no-op.
            #[jsg_method]
            pub fn params(&self) {}
        });
    };
}

brotli_handle!(BrotliEncoder, BrotliEncoderContext);
brotli_handle!(BrotliDecoder, BrotliDecoderContext);

/// A zstd handle. `$init` initializes the context from the pledged source size.
macro_rules! zstd_handle {
    ($handle:ident, $context:ty, |$ctx:ident, $pledged:ident| $init:expr) => {
        #[jsg_resource(custom_memory_info)]
        pub struct $handle {
            core: StreamCore<$context>,
        }

        stream_handle!($handle {
            /// Any mode is accepted; a handle of another family's mode fails on its first write.
            #[jsg_constructor]
            fn constructor(lock: &mut jsg::Lock<'_>, mode: u8) -> Self {
                let mode = Mode::from_u8(mode).unwrap_or(Mode::None);
                Self {
                    core: StreamCore::new(lock, <$context>::new(mode)),
                }
            }

            #[jsg_method]
            pub fn initialize<'s>(
                &self,
                lock: &mut jsg::Lock<'s>,
                params: v8::Local<'s, v8::ArrayBufferView>,
                write_result: v8::Local<'s, v8::ArrayBufferView>,
                write_callback: jsg::Function<fn()>,
                pledged_src_size: Option<u64>,
            ) -> jsg::Result<bool> {
                self.core.initialize_stream(lock, write_result, write_callback);
                let $pledged = pledged_src_size.unwrap_or(zstd::ZSTD_CONTENTSIZE_UNKNOWN);
                let result = {
                    let $ctx = &mut *self.core.context.borrow_mut();
                    $init
                };
                if let Err(error) = result {
                    self.core.report(lock, Err(error))?;
                    return Ok(false);
                }
                for (key, slot) in (0..).zip(read_params(lock, params)?.as_chunks::<4>().0) {
                    let value = i32::from_ne_bytes(*slot);
                    if value == -1 {
                        continue;
                    }
                    let result = self.core.context.borrow_mut().set_params(key, value);
                    if let Err(error) = result {
                        self.core.report(lock, Err(error))?;
                        return Ok(false);
                    }
                }
                Ok(true)
            }

            /// zstd's parameters can't change after initialization; as in C++, a no-op.
            #[jsg_method]
            pub fn params(&self) {}
        });
    };
}

zstd_handle!(ZstdEncoder, ZstdEncoderContext, |ctx, pledged| ctx
    .initialize(pledged));
zstd_handle!(ZstdDecoder, ZstdDecoderContext, |ctx, _pledged| ctx
    .initialize());

#[cfg(test)]
#[path = "zlib_stream-test.rs"]
mod tests;
