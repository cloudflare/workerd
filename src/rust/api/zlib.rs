// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

//! `node-internal:zlib`, the native half of `node:zlib`.
//!
//! It has the one-shot functions, `crc32()` and the constants, and follows the C++ `ZlibUtil`
//! in `api/node/zlib-util.c++`, error for error; the compression itself is the `compression`
//! crate's.

use compression::brotli;
use compression::node::ArgumentError;
use compression::node::CompressionError;
use compression::node::Context;
use compression::node::Mode;
use compression::node_brotli::BrotliDecoderContext;
use compression::node_brotli::BrotliEncoderContext;
use compression::node_zlib;
use compression::node_zlib::ZlibContext;
use compression::node_zstd::ZstdDecoderContext;
use compression::node_zstd::ZstdEncoderContext;
use compression::oneshot;
use compression::oneshot::OneShotError;
use compression::oneshot::ZLIB_PERFORMANT_CHUNK_SIZE;
use compression::zlib;
use compression::zstd;
use jsg::ToJS;
use jsg::v8;
use jsg_macros::jsg_method;
use jsg_macros::jsg_resource;
use jsg_macros::jsg_struct;

use crate::zlib_constants::CONSTANTS;
use crate::zlib_stream::BrotliDecoder;
use crate::zlib_stream::BrotliEncoder;
use crate::zlib_stream::ZlibStream;
use crate::zlib_stream::ZstdDecoder;
use crate::zlib_stream::ZstdEncoder;

pub const Z_MIN_CHUNK: u32 = 64;
pub const Z_MAX_CHUNK: u32 = 128 * 1024 * 1024;

/// The input of the one-shot functions and `crc32()`: a string or a buffer source.
///
/// A string's input is its UTF-8, with a lone surrogate kept as WTF-8, as `kj::String` keeps
/// it. This is C++ `kj::OneOf<jsg::NonCoercible<kj::String>, kj::Array<kj::byte>>`, which
/// accepts a `SharedArrayBuffer` too and names the type the same way in errors.
pub enum InputSource<'s> {
    String(jsg::Wtf8String),
    View(v8::Local<'s, v8::ArrayBufferView>),
    Buffer(v8::Local<'s, v8::ArrayBuffer>),
    Shared(v8::Local<'s, v8::SharedArrayBuffer>),
    /// The bytes of a resizable buffer, copied when the argument was converted. A later
    /// argument's getter could resize the buffer before the input is read, and C++ reads the
    /// length it saw at conversion.
    Copied(Vec<u8>),
}

impl<'s> InputSource<'s> {
    const TYPE_NAME: &'static str = "string or ArrayBuffer or ArrayBufferView";

    fn len(&self) -> usize {
        match self {
            Self::String(s) => s.len(),
            Self::View(view) => view.byte_length(),
            Self::Buffer(buffer) => buffer.byte_length(),
            Self::Shared(buffer) => buffer.byte_length(),
            Self::Copied(bytes) => bytes.len(),
        }
    }

    /// Runs `f` on the input's bytes. Shared memory, which another agent may write at any time,
    /// is copied first; other bytes are borrowed.
    ///
    /// # Errors
    ///
    /// C++'s `RangeError` for an input of `Z_MAX_CHUNK` bytes or more.
    fn with_bytes<R>(&self, lock: &jsg::Lock<'s>, f: impl FnOnce(&[u8]) -> R) -> jsg::Result<R> {
        if self.len() >= Z_MAX_CHUNK as usize {
            return Err(jsg::Error::new_range_error("Memory limit exceeded"));
        }
        Ok(match self {
            Self::String(s) => f(s.as_bytes()),
            Self::View(view) if view.as_unshared_raw_slice().is_some() => f(view.as_slice(lock)),
            Self::View(view) => f(&view.try_to_vec()?),
            Self::Buffer(buffer) if !buffer.is_shared() => f(buffer.as_slice(lock)),
            Self::Buffer(buffer) => f(&buffer.try_to_vec()?),
            Self::Shared(buffer) => f(&buffer.try_to_vec()?),
            Self::Copied(bytes) => f(bytes),
        })
    }
}

impl jsg::TypeInfo for InputSource<'_> {
    fn describe(_cx: &mut jsg::rtti::Context) -> jsg::rtti::Type {
        jsg::rtti::Type::OneOf(vec![jsg::rtti::Type::String, jsg::rtti::Type::Bytes])
    }
}

impl<'s> jsg::FromJS<'s> for InputSource<'s> {
    type ResultType = Self;

    fn type_name() -> String {
        Self::TYPE_NAME.to_owned()
    }

    fn from_js(lock: &mut jsg::Lock<'s>, value: v8::Local<'s, v8::Value>) -> jsg::Result<Self> {
        let type_of = value.type_of(lock);
        Self::try_from_js(lock, value)?.ok_or_else(|| {
            jsg::Error::new_type_error(format!("Expected {} but got {type_of}", Self::TYPE_NAME))
        })
    }

    // In C++'s order: a string, then a view, an `ArrayBuffer` and a `SharedArrayBuffer`.
    fn try_from_js(
        lock: &mut jsg::Lock<'s>,
        value: v8::Local<'s, v8::Value>,
    ) -> jsg::Result<Option<Self>> {
        if let Some(s) = jsg::NonCoercible::<jsg::Wtf8String>::try_from_js(lock, value)? {
            return Ok(Some(Self::String(s.into_inner())));
        }
        if let Ok(view) = v8::Local::<v8::ArrayBufferView>::try_from(value) {
            if view.buffer(lock).is_resizable_by_user_javascript() {
                return Ok(Some(Self::Copied(view.try_to_vec()?)));
            }
            return Ok(Some(Self::View(view)));
        }
        if let Ok(buffer) = v8::Local::<v8::ArrayBuffer>::try_from(value) {
            if buffer.is_resizable_by_user_javascript() {
                return Ok(Some(Self::Copied(buffer.try_to_vec()?)));
            }
            return Ok(Some(Self::Buffer(buffer)));
        }
        if let Ok(buffer) = v8::Local::<v8::SharedArrayBuffer>::try_from(value) {
            return Ok(Some(Self::Shared(buffer)));
        }
        Ok(None)
    }
}

/// The options of `zlibSync()` and `zlib()`: C++ `ZlibContext::Options`.
#[jsg_struct(name = "Options", rename_all = "camelCase")]
pub struct ZlibOptions {
    pub flush: Option<i32>,
    pub finish_flush: Option<i32>,
    pub chunk_size: Option<u32>,
    pub window_bits: Option<u32>,
    pub level: Option<i32>,
    pub mem_level: Option<u32>,
    pub strategy: Option<u32>,
    pub dictionary: Option<jsg::Bytes>,
    pub max_output_length: Option<u32>,
}

/// The options of the brotli one-shot functions: C++ `BrotliContext::Options`.
#[jsg_struct(name = "Options", rename_all = "camelCase")]
pub struct BrotliOptions {
    pub flush: Option<i32>,
    pub finish_flush: Option<i32>,
    pub chunk_size: Option<u32>,
    pub params: Option<jsg::Dict<i32>>,
    pub max_output_length: Option<u32>,
}

/// The options of the zstd one-shot functions: C++ `ZstdContext::Options`.
#[jsg_struct(name = "Options", rename_all = "camelCase")]
pub struct ZstdOptions {
    pub flush: Option<i32>,
    pub finish_flush: Option<i32>,
    pub chunk_size: Option<u32>,
    pub params: Option<jsg::Dict<i32>>,
    pub max_output_length: Option<u32>,
    pub pledged_src_size: Option<u64>,
}

/// Throws `error` with a Node.js-style string `code` property.
pub fn throw_with_code<'s>(
    lock: &mut jsg::Lock<'s>,
    error: v8::Local<'s, v8::Object>,
    code: &str,
) -> jsg::Error {
    let code = match code.to_owned().to_js(lock) {
        Ok(code) => code,
        Err(e) => return e,
    };
    match error.set(lock, "code", code) {
        Ok(()) => lock.throw_value(error.into()),
        Err(e) => e,
    }
}

/// The error Node.js reports for a failed one-shot call: an `Error` with `errno` and `code`.
fn compression_error(lock: &mut jsg::Lock<'_>, error: &CompressionError) -> jsg::Error {
    let object = lock.error(&error.message);
    let errno = match f64::from(error.errno).to_js(lock) {
        Ok(errno) => errno,
        Err(e) => return e,
    };
    if let Err(e) = object.set(lock, "errno", errno) {
        return e;
    }
    throw_with_code(lock, object, &error.code)
}

/// The error the binding throws when the allocator refuses memory for a copy or an output, as
/// the buffers' `try_to_vec()` does, rather than aborting the process.
#[must_use]
pub fn out_of_memory() -> jsg::Error {
    jsg::Error::new_range_error("Failed to allocate memory")
}

/// The error the binding throws for an argument a context rejected.
pub fn argument_error(error: ArgumentError) -> jsg::Error {
    match error {
        ArgumentError::RangeError(message) => jsg::Error::new_range_error(message),
        ArgumentError::Error(message) => jsg::Error::new_error(message),
    }
}

/// Node.js' `validateInteger()` range check, which throws `ERR_OUT_OF_RANGE`.
pub fn check_range(
    lock: &mut jsg::Lock<'_>,
    name: &str,
    value: i64,
    min: i64,
    max: i64,
) -> jsg::Result<()> {
    if value < min || value > max {
        let error = lock.range_error(&format!(
            "The value of \"{name}\" is out of range. It must be >= {min} and <= {max}. \
             Received {value}"
        ));
        return Err(throw_with_code(lock, error, "ERR_OUT_OF_RANGE"));
    }
    Ok(())
}

/// Checks the options every one-shot call has, and returns the most it may produce.
fn check_chunk_options(
    lock: &mut jsg::Lock<'_>,
    chunk_size: Option<u32>,
    max_output_length: Option<u32>,
) -> jsg::Result<usize> {
    let chunk_size = chunk_size.unwrap_or(ZLIB_PERFORMANT_CHUNK_SIZE as u32);
    let max_output_length = max_output_length.unwrap_or(Z_MAX_CHUNK);
    check_range(
        lock,
        "options.chunkSize",
        chunk_size.into(),
        Z_MIN_CHUNK.into(),
        Z_MAX_CHUNK.into(),
    )?;
    check_range(
        lock,
        "options.maxOutputLength",
        max_output_length.into(),
        1,
        Z_MAX_CHUNK.into(),
    )?;
    Ok(max_output_length as usize)
}

/// Checks the `flush` and `finishFlush` options against `[min, max]`, and sets the context's
/// flush mode to `finishFlush`, or `default_finish`. `flush` is only checked, as in Node.js.
fn set_finish_flush(
    lock: &mut jsg::Lock<'_>,
    ctx: &mut impl Context,
    (flush, default_flush): (Option<i32>, i32),
    (finish_flush, default_finish): (Option<i32>, i32),
    max: i32,
) -> jsg::Result<()> {
    let flush = flush.unwrap_or(default_flush);
    check_range(lock, "options.flush", flush.into(), 0, max.into())?;
    let finish_flush = finish_flush.unwrap_or(default_finish);
    check_range(
        lock,
        "options.finishFlush",
        finish_flush.into(),
        0,
        max.into(),
    )?;
    ctx.set_flush(finish_flush);
    Ok(())
}

/// Runs `ctx` over `data` to the end, as the C++ `syncProcessBuffer()`.
fn process<'s>(
    lock: &mut jsg::Lock<'s>,
    ctx: impl Context,
    data: &InputSource<'s>,
    max_output: usize,
) -> jsg::Result<Vec<u8>> {
    let mut external_memory = lock.external_memory_adjustment(ctx.live_bytes());
    // Rebind after `external_memory` so `ctx` drops first even on early `?` return.
    let mut ctx = ctx;
    let result = data.with_bytes(lock, |input| oneshot::process(&mut ctx, input, max_output))?;
    external_memory.set(ctx.live_bytes());
    drop(ctx);
    drop(external_memory);
    result.map_err(|error| match error {
        OneShotError::Compression(error) => compression_error(lock, &error),
        OneShotError::TooLarge(max) => {
            let error =
                lock.range_error(&format!("Cannot create a Buffer larger than {max} bytes"));
            throw_with_code(lock, error, "ERR_BUFFER_TOO_LARGE")
        }
        OneShotError::Refused(message) => jsg::Error::new_error(message),
        OneShotError::OutOfMemory => out_of_memory(),
    })
}

/// Applies the `params` option of a brotli or zstd call. Each key is a parameter's number.
fn set_params(
    lock: &mut jsg::Lock<'_>,
    params: Option<&jsg::Dict<i32>>,
    mut set: impl FnMut(i32, i32) -> Result<(), CompressionError>,
) -> jsg::Result<()> {
    for (key, value) in params.into_iter().flat_map(jsg::Dict::<i32>::iter) {
        // C++ parses the key with `kj::StringPtr::parseAs<int>()`, which fails the same way.
        let key = key
            .parse()
            .map_err(|_| jsg::Error::new_internal_error(format!("Couldn't parse {key:?}")))?;
        set(key, *value).map_err(|error| compression_error(lock, &error))?;
    }
    Ok(())
}

fn zlib_sync<'s>(
    lock: &mut jsg::Lock<'s>,
    data: &InputSource<'s>,
    options: &ZlibOptions,
    mode: u8,
) -> jsg::Result<Vec<u8>> {
    // C++ casts the number unchecked; a number that names no zlib mode fails in the context.
    let mut ctx = ZlibContext::new(Mode::from_u8(mode).unwrap_or(Mode::None));
    let max_output = check_chunk_options(lock, options.chunk_size, options.max_output_length)?;
    let dictionary = options
        .dictionary
        .as_ref()
        .map(|d| d.try_to_vec(lock))
        .transpose()?;
    // C++ converts the unsigned options to `int` as it passes them.
    #[expect(clippy::cast_possible_wrap, reason = "as C++ converts them")]
    ctx.initialize(
        options.level.unwrap_or(zlib::Z_DEFAULT_COMPRESSION),
        options
            .window_bits
            .map_or(node_zlib::Z_DEFAULT_WINDOWBITS, |v| v as i32),
        options
            .mem_level
            .map_or(node_zlib::Z_DEFAULT_MEMLEVEL, |v| v as i32),
        options
            .strategy
            .map_or(zlib::Z_DEFAULT_STRATEGY, |v| v as i32),
        dictionary,
    )
    .map_err(argument_error)?;
    set_finish_flush(
        lock,
        &mut ctx,
        (options.flush, zlib::Z_NO_FLUSH),
        (options.finish_flush, zlib::Z_FINISH),
        zlib::Z_TREES,
    )?;
    process(lock, ctx, data, max_output)
}

/// A brotli context of either direction, for the one-shot functions.
trait BrotliOneShot: Context {
    const MODE: Mode;
    fn new(mode: Mode) -> Self;
    fn initialize(&mut self) -> Result<(), CompressionError>;
    fn set_params(&mut self, key: i32, value: u32) -> Result<(), CompressionError>;
}

macro_rules! brotli_one_shot {
    ($context:ty, $mode:expr) => {
        impl BrotliOneShot for $context {
            const MODE: Mode = $mode;
            // brotli_sync() initializes it, so it isn't allocated twice.
            fn new(mode: Mode) -> Self {
                Self::new_uninitialized(mode)
            }
            fn initialize(&mut self) -> Result<(), CompressionError> {
                Self::initialize(self)
            }
            fn set_params(&mut self, key: i32, value: u32) -> Result<(), CompressionError> {
                Self::set_params(self, key, value)
            }
        }
    };
}

brotli_one_shot!(BrotliEncoderContext, Mode::BrotliEncode);
brotli_one_shot!(BrotliDecoderContext, Mode::BrotliDecode);

fn brotli_sync<'s, C: BrotliOneShot>(
    lock: &mut jsg::Lock<'s>,
    data: &InputSource<'s>,
    options: &BrotliOptions,
) -> jsg::Result<Vec<u8>> {
    let mut ctx = C::new(C::MODE);
    let max_output = check_chunk_options(lock, options.chunk_size, options.max_output_length)?;
    ctx.initialize()
        .map_err(|error| compression_error(lock, &error))?;
    // C++ passes each `int` value on as `uint32_t`.
    #[expect(clippy::cast_sign_loss, reason = "as C++ converts them")]
    set_params(lock, options.params.as_ref(), |key, value| {
        ctx.set_params(key, value as u32)
    })?;
    set_finish_flush(
        lock,
        &mut ctx,
        (options.flush, brotli::BROTLI_OPERATION_PROCESS),
        (options.finish_flush, brotli::BROTLI_OPERATION_FINISH),
        brotli::BROTLI_OPERATION_EMIT_METADATA,
    )?;
    process(lock, ctx, data, max_output)
}

/// A zstd context of either direction, for the one-shot functions.
trait ZstdOneShot: Context {
    const MODE: Mode;
    fn new(mode: Mode) -> Self;
    /// Initializes the context; a decoder ignores `pledged_src_size`.
    fn initialize(&mut self, pledged_src_size: u64) -> Result<(), CompressionError>;
    fn set_params(&mut self, key: i32, value: i32) -> Result<(), CompressionError>;
}

impl ZstdOneShot for ZstdEncoderContext {
    const MODE: Mode = Mode::ZstdEncode;
    fn new(mode: Mode) -> Self {
        Self::new(mode)
    }
    fn initialize(&mut self, pledged_src_size: u64) -> Result<(), CompressionError> {
        Self::initialize(self, pledged_src_size)
    }
    fn set_params(&mut self, key: i32, value: i32) -> Result<(), CompressionError> {
        Self::set_params(self, key, value)
    }
}

impl ZstdOneShot for ZstdDecoderContext {
    const MODE: Mode = Mode::ZstdDecode;
    fn new(mode: Mode) -> Self {
        Self::new(mode)
    }
    fn initialize(&mut self, _pledged_src_size: u64) -> Result<(), CompressionError> {
        Self::initialize(self)
    }
    fn set_params(&mut self, key: i32, value: i32) -> Result<(), CompressionError> {
        Self::set_params(self, key, value)
    }
}

fn zstd_sync<'s, C: ZstdOneShot>(
    lock: &mut jsg::Lock<'s>,
    data: &InputSource<'s>,
    options: &ZstdOptions,
) -> jsg::Result<Vec<u8>> {
    let mut ctx = C::new(C::MODE);
    let max_output = check_chunk_options(lock, options.chunk_size, options.max_output_length)?;
    let pledged_src_size = options
        .pledged_src_size
        .unwrap_or(zstd::ZSTD_CONTENTSIZE_UNKNOWN);
    ctx.initialize(pledged_src_size)
        .map_err(|error| compression_error(lock, &error))?;
    set_params(lock, options.params.as_ref(), |key, value| {
        ctx.set_params(key, value)
    })?;
    set_finish_flush(
        lock,
        &mut ctx,
        (options.flush, zstd::ZSTD_E_CONTINUE),
        (options.finish_flush, zstd::ZSTD_E_END),
        zstd::ZSTD_E_END,
    )?;
    process(lock, ctx, data, max_output)
}

/// Calls `callback` once, with the result of `f` or what it threw, as the C++ `*WithCallback()`
/// methods do.
fn call_back<'s>(
    lock: &mut jsg::Lock<'s>,
    callback: &jsg::Function<fn(v8::Value)>,
    f: impl FnOnce(&mut jsg::Lock<'s>) -> jsg::Result<Vec<u8>>,
) -> jsg::Result<()> {
    let result = lock.try_catch(|lock| {
        let bytes = f(lock)?;
        v8::ArrayBuffer::try_new(lock, &bytes)
    })?;
    let value: v8::Local<'s, v8::Value> = match result {
        Ok(buffer) => buffer.into(),
        Err(exception) => exception,
    };
    callback.call(lock, (value,))?;
    Ok(())
}

/// The `node-internal:zlib` module object.
#[jsg_resource(snapshot_stateless)]
#[derive(Default)]
pub struct ZlibUtil;

#[jsg_resource(nested_types(ZlibStream, BrotliEncoder, BrotliDecoder, ZstdEncoder, ZstdDecoder))]
impl ZlibUtil {
    pub fn new(lock: &mut jsg::Lock<'_>) -> jsg::Rc<Self> {
        jsg::Rc::new(lock, Self)
    }

    #[jsg_method(name = "crc32")]
    pub fn crc32<'s>(
        &self,
        lock: &mut jsg::Lock<'s>,
        data: InputSource<'s>,
        value: u32,
    ) -> jsg::Result<u32> {
        data.with_bytes(lock, |bytes| zlib::crc32(value, bytes))
    }

    /// The constants of `zlib.constants`, as read-only properties in Node.js' order.
    #[jsg_method]
    pub fn get_constants<'s>(
        &self,
        lock: &mut jsg::Lock<'s>,
    ) -> jsg::Result<v8::Local<'s, v8::Object>> {
        let constants = lock.new_object();
        for (name, value) in CONSTANTS {
            let value = value.to_js(lock)?;
            constants.set_read_only(lock, name, value)?;
        }
        Ok(constants)
    }

    #[jsg_method]
    pub fn zlib_sync<'s>(
        &self,
        lock: &mut jsg::Lock<'s>,
        data: InputSource<'s>,
        options: ZlibOptions,
        mode: u8,
    ) -> jsg::Result<v8::Local<'s, v8::ArrayBuffer>> {
        let bytes = zlib_sync(lock, &data, &options, mode)?;
        v8::ArrayBuffer::try_new(lock, &bytes)
    }

    #[jsg_method(name = "zlib")]
    pub fn zlib_with_callback<'s>(
        &self,
        lock: &mut jsg::Lock<'s>,
        data: InputSource<'s>,
        options: ZlibOptions,
        mode: u8,
        callback: jsg::Function<fn(v8::Value)>,
    ) -> jsg::Result<()> {
        call_back(lock, &callback, |lock| {
            zlib_sync(lock, &data, &options, mode)
        })
    }

    #[jsg_method]
    pub fn brotli_compress_sync<'s>(
        &self,
        lock: &mut jsg::Lock<'s>,
        data: InputSource<'s>,
        options: BrotliOptions,
    ) -> jsg::Result<v8::Local<'s, v8::ArrayBuffer>> {
        let bytes = brotli_sync::<BrotliEncoderContext>(lock, &data, &options)?;
        v8::ArrayBuffer::try_new(lock, &bytes)
    }

    #[jsg_method]
    pub fn brotli_decompress_sync<'s>(
        &self,
        lock: &mut jsg::Lock<'s>,
        data: InputSource<'s>,
        options: BrotliOptions,
    ) -> jsg::Result<v8::Local<'s, v8::ArrayBuffer>> {
        let bytes = brotli_sync::<BrotliDecoderContext>(lock, &data, &options)?;
        v8::ArrayBuffer::try_new(lock, &bytes)
    }

    #[jsg_method]
    pub fn brotli_compress<'s>(
        &self,
        lock: &mut jsg::Lock<'s>,
        data: InputSource<'s>,
        options: BrotliOptions,
        callback: jsg::Function<fn(v8::Value)>,
    ) -> jsg::Result<()> {
        call_back(lock, &callback, |lock| {
            brotli_sync::<BrotliEncoderContext>(lock, &data, &options)
        })
    }

    #[jsg_method]
    pub fn brotli_decompress<'s>(
        &self,
        lock: &mut jsg::Lock<'s>,
        data: InputSource<'s>,
        options: BrotliOptions,
        callback: jsg::Function<fn(v8::Value)>,
    ) -> jsg::Result<()> {
        call_back(lock, &callback, |lock| {
            brotli_sync::<BrotliDecoderContext>(lock, &data, &options)
        })
    }

    #[jsg_method]
    pub fn zstd_compress_sync<'s>(
        &self,
        lock: &mut jsg::Lock<'s>,
        data: InputSource<'s>,
        options: ZstdOptions,
    ) -> jsg::Result<v8::Local<'s, v8::ArrayBuffer>> {
        let bytes = zstd_sync::<ZstdEncoderContext>(lock, &data, &options)?;
        v8::ArrayBuffer::try_new(lock, &bytes)
    }

    #[jsg_method]
    pub fn zstd_decompress_sync<'s>(
        &self,
        lock: &mut jsg::Lock<'s>,
        data: InputSource<'s>,
        options: ZstdOptions,
    ) -> jsg::Result<v8::Local<'s, v8::ArrayBuffer>> {
        let bytes = zstd_sync::<ZstdDecoderContext>(lock, &data, &options)?;
        v8::ArrayBuffer::try_new(lock, &bytes)
    }

    #[jsg_method]
    pub fn zstd_compress<'s>(
        &self,
        lock: &mut jsg::Lock<'s>,
        data: InputSource<'s>,
        options: ZstdOptions,
        callback: jsg::Function<fn(v8::Value)>,
    ) -> jsg::Result<()> {
        call_back(lock, &callback, |lock| {
            zstd_sync::<ZstdEncoderContext>(lock, &data, &options)
        })
    }

    #[jsg_method]
    pub fn zstd_decompress<'s>(
        &self,
        lock: &mut jsg::Lock<'s>,
        data: InputSource<'s>,
        options: ZstdOptions,
        callback: jsg::Function<fn(v8::Value)>,
    ) -> jsg::Result<()> {
        call_back(lock, &callback, |lock| {
            zstd_sync::<ZstdDecoderContext>(lock, &data, &options)
        })
    }
}

#[cfg(test)]
#[path = "zlib-test.rs"]
mod tests;
