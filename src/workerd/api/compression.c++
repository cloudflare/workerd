// Copyright (c) 2017-2022 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#include "compression.h"

#include <workerd/io/features.h>
#include <workerd/jsg/util.h>
#include <workerd/rust/compression-codec/lib.rs.h>
#include <workerd/rust/jsg/ffi-inl.h>
#include <workerd/util/autogate.h>

#include <nbytes.h>
// Needed for ZSTD_customMem and ZSTD_create{C,D}Ctx_advanced().
#define ZSTD_STATIC_LINKING_ONLY
#include <zstd.h>

#include <kj/compat/brotli.h>

namespace workerd::api {

CompressionAllocator::CompressionAllocator(
    kj::Arc<const jsg::ExternalMemoryTarget>&& externalMemoryTarget)
    : externalMemoryTarget(kj::mv(externalMemoryTarget)) {}

bool CompressionAllocator::isIsolateTerminating() {
  auto* current = v8::Isolate::TryGetCurrent();
  return KJ_UNLIKELY(current != nullptr && current->IsExecutionTerminating());
}

void CompressionAllocator::throwIfIsolateTerminating() {
  if (KJ_UNLIKELY(isIsolateTerminating())) {
    throw jsg::JsExceptionThrown();
  }
}

void CompressionAllocator::visitForMemoryInfo(jsg::MemoryTracker& tracker) const {
  size_t total = 0;
  for (auto& entry: allocations) {
    total += entry.value.data.size();
  }
  tracker.trackFieldWithSize("allocations", total);
}

void* CompressionAllocator::AllocForZlib(void* data, uInt items, uInt size) {
  size_t real_size =
      nbytes::MultiplyWithOverflowCheck(static_cast<size_t>(items), static_cast<size_t>(size));
  return Alloc(data, real_size);
}

void* CompressionAllocator::Alloc(void* opaque, size_t size) {
  if (KJ_UNLIKELY(size == 0)) return nullptr;
  auto* allocator = static_cast<CompressionAllocator*>(opaque);
  // Account the allocation against V8's external memory before committing host memory so V8 can
  // collect garbage first and the adjustment rolls back automatically if allocation fails or
  // execution is already terminating.
  auto memoryAdjustment = allocator->externalMemoryTarget->getAdjustment(size);
  if (KJ_UNLIKELY(isIsolateTerminating())) {
    return nullptr;
  }
  auto data = kj::heapArray<kj::byte>(size);
  auto begin = data.begin();

  allocator->allocations.insert(
      begin, {.data = kj::mv(data), .memoryAdjustment = kj::mv(memoryAdjustment)});
  return begin;
}

void CompressionAllocator::Free(void* opaque, void* pointer) {
  if (KJ_UNLIKELY(pointer == nullptr)) return;
  auto* allocator = static_cast<CompressionAllocator*>(opaque);
  // No need to destroy memoryAdjustment here.
  // Dropping the allocation from the hashmap will defer the adjustment
  // until the isolate lock is held.
  JSG_REQUIRE(
      allocator->allocations.erase(pointer), Error, "Compression allocation should exist"_kj);
}

// =======================================================================================
// ZlibStream

ZlibStream::ZlibStream(CompressionAllocator& allocator) {
  stream.zalloc = CompressionAllocator::AllocForZlib;
  stream.zfree = CompressionAllocator::Free;
  stream.opaque = &allocator;
}

ZlibStream::~ZlibStream() noexcept(false) {
  end();
}

kj::Maybe<int> ZlibStream::init(Mode mode, Options options) {
  KJ_ASSERT(!initialized, "ZlibStream::init() may only be called once");
  this->mode = mode;
  int result = [&]() {
    switch (mode) {
      case Mode::COMPRESS:
        return deflateInit2(&stream, options.level, Z_DEFLATED, options.windowBits,
            options.memLevel, options.strategy);
      case Mode::DECOMPRESS:
        return inflateInit2(&stream, options.windowBits);
    }
    KJ_UNREACHABLE;
  }();
  if (result != Z_OK) {
    return result;
  }
  initialized = true;
  return kj::none;
}

kj::Maybe<int> ZlibStream::reset() {
  KJ_ASSERT(initialized, "ZlibStream::reset() requires an initialized stream");
  int result = [&]() {
    switch (mode) {
      case Mode::COMPRESS:
        return deflateReset(&stream);
      case Mode::DECOMPRESS:
        return inflateReset(&stream);
    }
    KJ_UNREACHABLE;
  }();
  if (result != Z_OK) {
    return result;
  }
  return kj::none;
}

int ZlibStream::end() {
  if (!initialized || ended) {
    return Z_OK;
  }
  ended = true;
  switch (mode) {
    case Mode::COMPRESS:
      return deflateEnd(&stream);
    case Mode::DECOMPRESS:
      return inflateEnd(&stream);
  }
  KJ_UNREACHABLE;
}

int ZlibStream::run(int flush) {
  KJ_ASSERT(initialized && !ended, "ZlibStream::run() requires a live stream");
  switch (mode) {
    case Mode::COMPRESS:
      return deflate(&stream, flush);
    case Mode::DECOMPRESS:
      return inflate(&stream, flush);
  }
  KJ_UNREACHABLE;
}

void ZlibStream::setInput(kj::ArrayPtr<const kj::byte> input) {
  // zlib's next_in is non-const for historical reasons; deflate/inflate do not write
  // through it.
  stream.next_in = const_cast<kj::byte*>(input.begin());
  stream.avail_in = input.size();
}

void ZlibStream::setOutput(kj::ArrayPtr<kj::byte> output) {
  stream.next_out = output.begin();
  stream.avail_out = output.size();
}

size_t ZlibStream::availIn() const {
  return stream.avail_in;
}

size_t ZlibStream::availOut() const {
  return stream.avail_out;
}

kj::StringPtr ZlibStream::msg() const {
  if (stream.msg == nullptr) return nullptr;
  return kj::StringPtr(stream.msg);
}

kj::StringPtr ZlibStream::errorCodeName(int code) {
  switch (code) {
    case Z_OK:
      return "Z_OK"_kj;
    case Z_STREAM_END:
      return "Z_STREAM_END"_kj;
    case Z_NEED_DICT:
      return "Z_NEED_DICT"_kj;
    case Z_ERRNO:
      return "Z_ERRNO"_kj;
    case Z_STREAM_ERROR:
      return "Z_STREAM_ERROR"_kj;
    case Z_DATA_ERROR:
      return "Z_DATA_ERROR"_kj;
    case Z_MEM_ERROR:
      return "Z_MEM_ERROR"_kj;
    case Z_BUF_ERROR:
      return "Z_BUF_ERROR"_kj;
    case Z_VERSION_ERROR:
      return "Z_VERSION_ERROR"_kj;
    default:
      return "Z_UNKNOWN_ERROR"_kj;
  }
}

kj::Maybe<int> ZlibStream::windowBitsForWebFormat(kj::StringPtr format) {
  // 15 is the default value of the windowBits parameter for zlib; adding 16 selects the
  // gzip wrapper, and negating selects a raw (headerless) stream.
  if (format == "gzip"_kj) return 15 + 16;
  if (format == "deflate"_kj) return 15;
  if (format == "deflate-raw"_kj) return -15;
  return kj::none;
}

// =======================================================================================
// BrotliStream

BrotliStream::BrotliStream(CompressionAllocator& allocator, Mode mode) {
  switch (mode) {
    case Mode::COMPRESS: {
      auto instance = BrotliEncoderCreateInstance(
          CompressionAllocator::Alloc, CompressionAllocator::Free, &allocator);
      if (KJ_UNLIKELY(instance == nullptr)) {
        CompressionAllocator::throwIfIsolateTerminating();
        JSG_FAIL_REQUIRE(Error, "Failed to initialize compression context."_kj);
      }
      auto encoder = kj::disposeWith<BrotliEncoderDestroyInstance>(instance);
      KJ_ASSERT(BrotliEncoderSetParameter(
          encoder.get(), BROTLI_PARAM_QUALITY, kj::KJ_BROTLI_DEFAULT_QUALITY));
      KJ_ASSERT(BrotliEncoderSetParameter(
          encoder.get(), BROTLI_PARAM_LGWIN, kj::_::KJ_BROTLI_DEFAULT_WBITS));
      state = kj::mv(encoder);
      break;
    }
    case Mode::DECOMPRESS: {
      auto instance = BrotliDecoderCreateInstance(
          CompressionAllocator::Alloc, CompressionAllocator::Free, &allocator);
      if (KJ_UNLIKELY(instance == nullptr)) {
        CompressionAllocator::throwIfIsolateTerminating();
        JSG_FAIL_REQUIRE(Error, "Failed to initialize compression context."_kj);
      }
      state = kj::disposeWith<BrotliDecoderDestroyInstance>(instance);
      break;
    }
  }
}

int BrotliStream::run(int flush) {
  size_t inSize = input.size();
  const uint8_t* nextIn = input.begin();
  size_t outSize = output.size();
  uint8_t* nextOut = output.begin();
  KJ_DEFER({
    input = kj::arrayPtr(nextIn, inSize);
    output = kj::arrayPtr(nextOut, outSize);
  });

  KJ_SWITCH_ONEOF(state) {
    KJ_CASE_ONEOF(encoder, kj::Own<BrotliEncoderStateStruct>) {
      if (BrotliEncoderIsFinished(encoder.get())) return Z_STREAM_END;
      auto op = flush == Z_FINISH ? BROTLI_OPERATION_FINISH : BROTLI_OPERATION_PROCESS;
      if (!BrotliEncoderCompressStream(
              encoder.get(), op, &inSize, &nextIn, &outSize, &nextOut, nullptr)) {
        return Z_DATA_ERROR;
      }
      if (BrotliEncoderIsFinished(encoder.get())) return Z_STREAM_END;
      // Without FINISH the encoder may hold input back in its window; once all input is
      // consumed and no output is pending, nothing more happens until the next push.
      if (op == BROTLI_OPERATION_PROCESS && inSize == 0 &&
          !BrotliEncoderHasMoreOutput(encoder.get())) {
        return Z_BUF_ERROR;
      }
      return Z_OK;
    }
    KJ_CASE_ONEOF(decoder, kj::Own<BrotliDecoderStateStruct>) {
      if (BrotliDecoderIsFinished(decoder.get())) return Z_STREAM_END;
      switch (BrotliDecoderDecompressStream(
          decoder.get(), &inSize, &nextIn, &outSize, &nextOut, nullptr)) {
        case BROTLI_DECODER_RESULT_SUCCESS:
          return Z_STREAM_END;
        case BROTLI_DECODER_RESULT_NEEDS_MORE_OUTPUT:
          return Z_OK;
        case BROTLI_DECODER_RESULT_NEEDS_MORE_INPUT:
          return Z_BUF_ERROR;
        case BROTLI_DECODER_RESULT_ERROR:
          return Z_DATA_ERROR;
      }
    }
  }
  KJ_UNREACHABLE;
}

// =======================================================================================
// Web format validation

void requireWebCompressionFormat(kj::StringPtr format) {
  JSG_REQUIRE(format == "brotli"_kj || ZlibStream::windowBitsForWebFormat(format) != kj::none,
      TypeError,
      "The compression format must be either 'deflate', 'deflate-raw', 'gzip' or 'brotli'.");
}

// =======================================================================================
// CodecStage

CodecStage::Context::Context(Mode mode,
    kj::StringPtr format,
    Flags flags,
    kj::Arc<const jsg::ExternalMemoryTarget>&& externalMemoryTarget)
    : allocator(kj::mv(externalMemoryTarget)),
      mode(mode),
      strictCompression(format == "brotli"_kj ? Flags::STRICT : flags) {
  if (format == "brotli"_kj) {
    engine.init<BrotliStream>(allocator, mode);
  } else {
    auto windowBits = KJ_ASSERT_NONNULL(ZlibStream::windowBitsForWebFormat(format));
    auto& zlib = engine.init<ZlibStream>(allocator);
    if (KJ_UNLIKELY(zlib.init(mode, ZlibStream::Options{.windowBits = windowBits}) != kj::none)) {
      CompressionAllocator::throwIfIsolateTerminating();
      JSG_FAIL_REQUIRE(Error, "Failed to initialize compression context."_kj);
    }
  }
}

void CodecStage::Context::setInput(const void* in, size_t size) {
  withEngine([&](auto& stream) {
    stream.setInput(kj::arrayPtr(reinterpret_cast<const kj::byte*>(in), size));
  });
}

CodecStage::Context::Result CodecStage::Context::pumpOnce(int flush) {
  struct Step {
    int result;
    size_t availOut;
  };
  auto [result, availOut] = withEngine([&](auto& stream) {
    stream.setOutput(kj::arrayPtr(buffer, sizeof(buffer)));
    int result = stream.run(flush);
    return Step{result, stream.availOut()};
  });

  if (KJ_UNLIKELY(result != Z_OK && result != Z_BUF_ERROR && result != Z_STREAM_END)) {
    CompressionAllocator::throwIfIsolateTerminating();
    switch (mode) {
      case Mode::COMPRESS:
        JSG_FAIL_REQUIRE(TypeError, "Compression failed.");
      case Mode::DECOMPRESS:
        JSG_FAIL_REQUIRE(TypeError, "Decompression failed.");
    }
  }

  return Result{
    .success = result == Z_OK,
    .result = result,
    .buffer = kj::arrayPtr(buffer, sizeof(buffer) - availOut),
  };
}

void CodecStage::Context::enforceStrictChecks(int flush, const Result& result) {
  if (mode != Mode::DECOMPRESS || strictCompression != Flags::STRICT) {
    return;
  }
  auto availIn = withEngine([](auto& stream) { return stream.availIn(); });
  // The spec requires that a TypeError is produced if there is trailing data after the end
  // of the compression stream. Called AFTER the caller has buffered the iteration's output:
  // the final valid bytes (produced by the very pump step that observed the trailing junk)
  // are still delivered to any read that consumes them before the error lands, which is the
  // WPT-pinned observable order.
  JSG_REQUIRE(!(result.result == Z_STREAM_END && availIn > 0), TypeError,
      "Trailing bytes after end of compressed data");
  // Same applies to closing a stream before the complete decompressed data is available.
  JSG_REQUIRE(!(flush == Z_FINISH && result.result == Z_BUF_ERROR && result.buffer.size() == 0),
      TypeError, "Called close() on a decompression stream with incomplete data");
}

void CodecStage::OutputBuffer::write(kj::ArrayPtr<const kj::byte> chunk) {
  if (chunk.size() == 0) return;
  KJ_IF_SOME(adjustment, memoryAdjustment) {
    // Account against V8 external memory before committing host memory so V8 can
    // collect garbage or terminate the isolate if an expansion exceeds its limit.
    auto delta = static_cast<ssize_t>(chunk.size());
    adjustment.adjust(delta);
    KJ_ON_SCOPE_FAILURE(adjustment.adjust(-delta));
    CompressionAllocator::throwIfIsolateTerminating();
    blocks.push_back(kj::heapArray(chunk));
  } else {
    blocks.push_back(kj::heapArray(chunk));
  }
  total += chunk.size();
}

size_t CodecStage::OutputBuffer::pull(kj::ArrayPtr<kj::byte> dest) {
  const size_t copied = kj::min(dest.size(), total);
  for (; dest.size() > 0 && !blocks.empty(); blocks.pop_front()) {
    auto unread = blocks.front().slice(headOffset);
    if (dest.size() < unread.size()) {
      dest.copyFrom(unread.first(dest.size()));
      headOffset += dest.size();
      break;  // Leave the rest of this block for the next pull.
    }
    dest.write(unread);
    headOffset = 0;
  }
  total -= copied;
  KJ_IF_SOME(adjustment, memoryAdjustment) {
    // Report the total allocated bytes across live blocks (including any
    // already-read prefix of blocks.front() that is still allocated).
    adjustment.set(total + headOffset);
  }
  if (blocks.empty()) blocks.shrinkToInitial();
  return copied;
}

void CodecStage::OutputBuffer::clear() {
  blocks.clear();
  blocks.shrinkToInitial();
  headOffset = 0;
  total = 0;
  KJ_IF_SOME(adjustment, memoryAdjustment) {
    adjustment.set(0);
  }
}

CodecStage::CodecStage(Mode mode,
    kj::StringPtr format,
    Flags flags,
    kj::Arc<const jsg::ExternalMemoryTarget>&& externalMemoryTarget)
    : context(mode, format, flags, externalMemoryTarget.addRef()),
      output(util::Autogate::isEnabled(util::AutogateKey::COMPRESSION_OUTPUT_EXTERNAL_MEMORY)
              ? kj::Maybe<jsg::ExternalMemoryAdjustment>(externalMemoryTarget->getAdjustment(0))
              : kj::none) {}

void CodecStage::push(kj::ArrayPtr<const kj::byte> input) {
  context.setInput(input.begin(), input.size());
  pump(Z_NO_FLUSH);
}

void CodecStage::end() {
  if (finished) return;
  finished = true;
  pump(Z_FINISH);
}

size_t CodecStage::pull(kj::ArrayPtr<kj::byte> dest) {
  return output.pull(dest);
}

size_t CodecStage::available() {
  return output.size();
}

bool CodecStage::empty() {
  return output.empty();
}

void CodecStage::clear() {
  output.clear();
}

void CodecStage::visitForMemoryInfo(jsg::MemoryTracker& tracker) const {
  context.visitForMemoryInfo(tracker);
  tracker.trackFieldWithSize("output", output.size());
}

void CodecStage::pump(int flush) {
  while (true) {
    auto result = context.pumpOnce(flush);
    // Buffer any produced output BEFORE the strict checks run: an iteration can both produce
    // the stream's final bytes and observe the strict-mode error condition (e.g. trailing
    // junk after the end of the compressed data), and the bytes must remain deliverable.
    if (result.buffer.size() > 0) {
      output.write(result.buffer);
    }
    context.enforceStrictChecks(flush, result);
    if (result.buffer.size() == 0) {
      if (result.success) {
        // No output produced but input data has been processed based on the zlib return
        // code; call pumpOnce again.
        continue;
      }
      return;
    }
  }
  KJ_UNREACHABLE;
}

// =======================================================================================
// CompressionCodec

CompressionCodec::CompressionCodec(CodecStage::Mode mode,
    kj::StringPtr format,
    CodecStage::Flags flags,
    kj::Arc<const jsg::ExternalMemoryTarget>&& externalMemoryTarget)
    : stage(mode, format, flags, kj::mv(externalMemoryTarget)) {}

void CompressionCodec::push(jsg::JsBufferSource chunk) {
  stage.push(chunk.asArrayPtr());
}

void CompressionCodec::end() {
  stage.end();
}

jsg::JsValue CompressionCodec::pull(jsg::Lock& js, uint32_t maxBytes) {
  auto size = kj::min(stage.available(), static_cast<size_t>(maxBytes));
  if (size == 0) return js.undefined();
  auto backingStore = js.allocBackingStore(size, jsg::Lock::AllocOption::UNINITIALIZED);
  auto pulled = stage.pull(kj::arrayPtr(static_cast<kj::byte*>(backingStore->Data()), size));
  KJ_ASSERT(pulled == size);
  return jsg::JsUint8Array::create(js, kj::mv(backingStore), 0, size);
}

void CompressionCodec::clear() {
  stage.clear();
}

void newCompressionCodecCallback(const v8::FunctionCallbackInfo<v8::Value>& info) {
  // liftKj converts thrown kj/jsg exceptions (e.g. the validation TypeErrors below) into JS
  // exceptions (without it they would escape the raw callback and take down the process) and
  // sets the returned value as the callback's return value.
  jsg::liftKj(info, [&]() -> v8::Local<v8::Value> {
    auto& js = jsg::Lock::from(info.GetIsolate());

    auto modeStr = JSG_REQUIRE_NONNULL(jsg::JsValue(info[0]).tryCast<jsg::JsString>(), TypeError,
        "newCompressionCodec() expects a string mode argument");
    auto formatStr = JSG_REQUIRE_NONNULL(jsg::JsValue(info[1]).tryCast<jsg::JsString>(), TypeError,
        "newCompressionCodec() expects a string format argument");
    auto mode = modeStr.toString(js);
    auto format = formatStr.toString(js);

    requireWebCompressionFormat(format);
    CodecStage::Mode codecMode;
    CodecStage::Flags codecFlags = CodecStage::Flags::NONE;
    if (mode == "compress") {
      codecMode = CodecStage::Mode::COMPRESS;
    } else if (mode == "decompress") {
      codecMode = CodecStage::Mode::DECOMPRESS;
      if (FeatureFlags::get(js).getStrictCompression()) {
        codecFlags = CodecStage::Flags::STRICT;
      }
    } else {
      JSG_FAIL_REQUIRE(TypeError, "The codec mode must be either 'compress' or 'decompress'.");
    }

    if (util::Autogate::isEnabled(util::AutogateKey::COMPRESSION_CODEC_RUST)) {
      v8::Local<v8::Value> codec;
      if (!::workerd::rust::jsg::maybe_local_from_ffi<v8::Value>(
              ::workerd::rust::compression_codec::new_compression_codec(js.v8Isolate,
                  codecMode == CodecStage::Mode::COMPRESS,
                  ::rust::Str(format.begin(), format.size()),
                  codecFlags == CodecStage::Flags::STRICT))
               .ToLocal(&codec)) {
        throw jsg::JsExceptionThrown();
      }
      return codec;
    }

    auto& handler = KJ_ASSERT_NONNULL(js.tryGetTypeHandler<jsg::Ref<CompressionCodec>>());
    return handler.wrap(js,
        js.alloc<CompressionCodec>(codecMode, format, codecFlags, js.getExternalMemoryTarget()));
  });
}

// =======================================================================================
// Brotli / Zstd contexts

void BrotliContext::setBuffers(kj::ArrayPtr<kj::byte> input, kj::ArrayPtr<kj::byte> output) {
  nextIn = reinterpret_cast<const uint8_t*>(input.begin());
  nextOut = output.begin();
  availIn = input.size();
  availOut = output.size();
}

void BrotliContext::setInputBuffer(kj::ArrayPtr<const kj::byte> input) {
  nextIn = input.begin();
  availIn = input.size();
}

void BrotliContext::setOutputBuffer(kj::ArrayPtr<kj::byte> output) {
  nextOut = output.begin();
  availOut = output.size();
}

uint BrotliContext::getAvailOut() const {
  return availOut;
}

void BrotliContext::setFlush(int _flush) {
  flush = static_cast<BrotliEncoderOperation>(_flush);
}

void BrotliContext::getAfterWriteResult(uint32_t* _availIn, uint32_t* _availOut) const {
  *_availIn = availIn;
  *_availOut = availOut;
}

BrotliEncoderContext::BrotliEncoderContext(CompressionAllocator& allocator, ZlibMode _mode)
    : BrotliContext(allocator, _mode) {
  // NOTE: Ignores any returned errors.
  // TODO(soon): It's possible that initialization doesn't need to happen until `initialize` is
  //   called elsewhere. I'm keeping it like this to avoid changing the existing behaviour.
  auto _ = initialize();
}

void BrotliEncoderContext::work() {
  JSG_REQUIRE(mode == ZlibMode::BROTLI_ENCODE, Error, "Mode should be BROTLI_ENCODE"_kj);
  JSG_REQUIRE_NONNULL(state.get(), Error, "State should not be empty"_kj);

  const uint8_t* internalNext = nextIn;
  lastResult = BrotliEncoderCompressStream(
      state.get(), flush, &availIn, &internalNext, &availOut, &nextOut, nullptr);
  nextIn += internalNext - nextIn;

  streamEnd = lastResult && BrotliEncoderIsFinished(state.get());
}

kj::Maybe<CompressionError> BrotliEncoderContext::initialize() {
  auto instance = BrotliEncoderCreateInstance(
      CompressionAllocator::Alloc, CompressionAllocator::Free, &allocator);
  state = kj::disposeWith<BrotliEncoderDestroyInstance>(kj::mv(instance));

  if (state.get() == nullptr) {
    return CompressionError(
        "Could not initialize Brotli instance"_kj, "ERR_ZLIB_INITIALIZATION_FAILED"_kj, -1);
  }

  return kj::none;
}

kj::Maybe<CompressionError> BrotliEncoderContext::resetStream() {
  return initialize();
}

kj::Maybe<CompressionError> BrotliEncoderContext::setParams(int key, uint32_t value) {
  if (!BrotliEncoderSetParameter(state.get(), static_cast<BrotliEncoderParameter>(key), value)) {
    return CompressionError("Setting parameter failed", "ERR_BROTLI_PARAM_SET_FAILED", -1);
  }

  return kj::none;
}

kj::Maybe<CompressionError> BrotliEncoderContext::getError() const {
  if (!lastResult) {
    return CompressionError("Compression failed", "ERR_BROTLI_COMPRESSION_FAILED", -1);
  }

  return kj::none;
}

bool BrotliEncoderContext::isStreamEnd() const {
  return streamEnd;
}

BrotliDecoderContext::BrotliDecoderContext(CompressionAllocator& allocator, ZlibMode _mode)
    : BrotliContext(allocator, _mode) {
  // NOTE: Ignores any returned errors.
  // TODO(soon): It's possible that initialization doesn't need to happen until `initialize` is
  //   called elsewhere. I'm keeping it like this to avoid changing the existing behaviour.
  auto _ = initialize();
}

kj::Maybe<CompressionError> BrotliDecoderContext::initialize() {
  auto instance = BrotliDecoderCreateInstance(
      CompressionAllocator::Alloc, CompressionAllocator::Free, &allocator);
  state = kj::disposeWith<BrotliDecoderDestroyInstance>(kj::mv(instance));

  if (state.get() == nullptr) {
    return CompressionError(
        "Could not initialize Brotli instance", "ERR_ZLIB_INITIALIZATION_FAILED", -1);
  }

  return kj::none;
}

void BrotliDecoderContext::work() {
  JSG_REQUIRE(mode == ZlibMode::BROTLI_DECODE, Error, "Mode should have been BROTLI_DECODE"_kj);
  JSG_REQUIRE_NONNULL(state.get(), Error, "State should not be empty"_kj);
  const uint8_t* internalNext = nextIn;
  lastResult = BrotliDecoderDecompressStream(
      state.get(), &availIn, &internalNext, &availOut, &nextOut, nullptr);
  nextIn += internalNext - nextIn;

  if (lastResult == BROTLI_DECODER_RESULT_ERROR) {
    error = BrotliDecoderGetErrorCode(state.get());
    errorString = kj::str("ERR_", BrotliDecoderErrorString(error));
  }
}

kj::Maybe<CompressionError> BrotliDecoderContext::resetStream() {
  return initialize();
}

kj::Maybe<CompressionError> BrotliDecoderContext::setParams(int key, uint32_t value) {
  if (!BrotliDecoderSetParameter(state.get(), static_cast<BrotliDecoderParameter>(key), value)) {
    return CompressionError("Setting parameter failed", "ERR_BROTLI_PARAM_SET_FAILED", -1);
  }

  return kj::none;
}

kj::Maybe<CompressionError> BrotliDecoderContext::getError() const {
  if (error != BROTLI_DECODER_NO_ERROR) {
    return CompressionError("Compression failed", errorString, -1);
  }

  if (flush == BROTLI_OPERATION_FINISH && lastResult == BROTLI_DECODER_RESULT_NEEDS_MORE_INPUT) {
    // Match zlib behavior, as brotli doesn't have its own code for this.
    return CompressionError("Unexpected end of file", "Z_BUF_ERROR", Z_BUF_ERROR);
  }

  return kj::none;
}

bool BrotliDecoderContext::isStreamEnd() const {
  return lastResult == BROTLI_DECODER_RESULT_SUCCESS;
}

// =======================================================================================
// Zstd Implementation

void ZstdContext::setBuffers(kj::ArrayPtr<kj::byte> input, kj::ArrayPtr<kj::byte> output) {
  setInputBuffer(input);
  setOutputBuffer(output);
}

void ZstdContext::setInputBuffer(kj::ArrayPtr<const kj::byte> input) {
  input_.src = input.begin();
  input_.size = input.size();
  input_.pos = 0;
}

void ZstdContext::setOutputBuffer(kj::ArrayPtr<kj::byte> output) {
  output_.dst = output.begin();
  output_.size = output.size();
  output_.pos = 0;
}

void ZstdContext::setFlush(int flush) {
  KJ_DASSERT(flush >= ZSTD_e_continue && flush <= ZSTD_e_end,
      "flush must be a valid ZSTD_EndDirective value");
  flush_ = static_cast<ZSTD_EndDirective>(flush);
}

kj::uint ZstdContext::getAvailOut() const {
  return output_.size - output_.pos;
}

void ZstdContext::getAfterWriteResult(uint32_t* availIn, uint32_t* availOut) const {
  *availIn = input_.size - input_.pos;
  *availOut = output_.size - output_.pos;
}

namespace {
// Helper to check ZSTD errors and return a CompressionError if present.
// Also sets the error code in the provided reference for later retrieval.
kj::Maybe<CompressionError> zstdCheckError(
    size_t result, ZSTD_ErrorCode& error, kj::StringPtr errorCode) {
  if (ZSTD_isError(result)) {
    error = ZSTD_getErrorCode(result);
    return CompressionError(ZSTD_getErrorName(result), errorCode, -1);
  }
  return kj::none;
}

// Wrappers for ZSTD free functions that return void (for use with kj::disposeWith).
void zstdFreeCCtx(ZSTD_CCtx* cctx) {
  ZSTD_freeCCtx(cctx);
}
void zstdFreeDCtx(ZSTD_DCtx* dctx) {
  ZSTD_freeDCtx(dctx);
}

ZSTD_customMem makeZstdCustomMem(CompressionAllocator& allocator) {
  return {
    .customAlloc = CompressionAllocator::Alloc,
    .customFree = CompressionAllocator::Free,
    .opaque = &allocator,
  };
}
}  // namespace

ZstdEncoderContext::ZstdEncoderContext(CompressionAllocator& allocator, ZlibMode _mode)
    : ZstdContext(_mode),
      cctx_(kj::disposeWith<zstdFreeCCtx>(ZSTD_createCCtx_advanced(makeZstdCustomMem(allocator)))) {
}

kj::Maybe<CompressionError> ZstdEncoderContext::initialize(uint64_t pledgedSrcSize) {
  if (cctx_.get() == nullptr) {
    return CompressionError(
        "Could not initialize Zstd instance"_kj, "ERR_ZLIB_INITIALIZATION_FAILED"_kj, -1);
  }

  if (pledgedSrcSize != ZSTD_CONTENTSIZE_UNKNOWN) {
    size_t result = ZSTD_CCtx_setPledgedSrcSize(cctx_.get(), pledgedSrcSize);
    KJ_IF_SOME(err, zstdCheckError(result, error_, "ERR_ZSTD_COMPRESSION_FAILED"_kj)) {
      return kj::mv(err);
    }
    // Start counting, so that work() can enforce the pledge even when zstd replaces it.
    pledgedSrcSize_ = pledgedSrcSize;
    consumedSrcSize_ = uint64_t(0);
  }

  return kj::none;
}

void ZstdEncoderContext::work() {
  JSG_REQUIRE(mode == ZlibMode::ZSTD_ENCODE, Error, "Mode should be ZSTD_ENCODE"_kj);
  JSG_REQUIRE(cctx_.get() != nullptr, Error, "Zstd context should not be null"_kj);

  // When a frame ends exactly at the end of the output buffer, the sync loop and the stream's
  // JavaScript loop call again with no new input in case more output is pending. With ZSTD_e_end,
  // that call would begin a new frame and end it at once, appending an empty frame to the output.
  if (frameEndedAtOutputEnd_ && flush_ == ZSTD_e_end && input_.pos == input_.size) {
    frameEndedAtOutputEnd_ = false;
    return;
  }

  size_t inputPos = input_.pos;
  lastResult = ZSTD_compressStream2(cctx_.get(), &output_, &input_, flush_);
  KJ_IF_SOME(consumed, consumedSrcSize_) {
    consumed += input_.pos - inputPos;
  }

  if (ZSTD_isError(lastResult)) {
    error_ = ZSTD_getErrorCode(lastResult);
  } else if (lastResult == 0 && flush_ == ZSTD_e_end) {
    // The frame is complete. If a size was pledged, compare it with what the frame actually
    // consumed, since zstd may have replaced the pledge (see consumedSrcSize_ in the header).
    // A frame that spanned several calls was already checked by zstd, which then fails in
    // the branch above, so this only adds the check zstd skipped.
    KJ_IF_SOME(consumed, consumedSrcSize_) {
      if (consumed != pledgedSrcSize_) {
        error_ = ZSTD_error_srcSize_wrong;
      }
    }
    // Check once per frame. resetStream() starts the count again for the next one.
    consumedSrcSize_ = kj::none;
  }
  frameEndedAtOutputEnd_ = lastResult == 0 && flush_ == ZSTD_e_end && output_.pos == output_.size;
}

kj::Maybe<CompressionError> ZstdEncoderContext::resetStream() {
  if (cctx_.get() != nullptr) {
    size_t result = ZSTD_CCtx_reset(cctx_.get(), ZSTD_reset_session_only);
    KJ_IF_SOME(err, zstdCheckError(result, error_, "ERR_ZSTD_COMPRESSION_FAILED"_kj)) {
      return kj::mv(err);
    }

    // A session reset also sets the pledged size back to unknown, so pledge it again for the
    // next frame and restart the count that enforces it.
    if (pledgedSrcSize_ != ZSTD_CONTENTSIZE_UNKNOWN) {
      result = ZSTD_CCtx_setPledgedSrcSize(cctx_.get(), pledgedSrcSize_);
      KJ_IF_SOME(err, zstdCheckError(result, error_, "ERR_ZSTD_COMPRESSION_FAILED"_kj)) {
        return kj::mv(err);
      }
      consumedSrcSize_ = uint64_t(0);
    }
  }
  frameEndedAtOutputEnd_ = false;
  return kj::none;
}

kj::Maybe<CompressionError> ZstdEncoderContext::setParams(int key, int value) {
  if (cctx_.get() == nullptr) {
    return CompressionError(
        "Could not initialize Zstd instance"_kj, "ERR_ZLIB_INITIALIZATION_FAILED"_kj, -1);
  }
  // Experimental parameters can require stable input/output buffers across writes or change
  // the frame format. Only permit parameters supported by this streaming interface.
  switch (key) {
    case ZSTD_c_compressionLevel:
    case ZSTD_c_windowLog:
    case ZSTD_c_hashLog:
    case ZSTD_c_chainLog:
    case ZSTD_c_searchLog:
    case ZSTD_c_minMatch:
    case ZSTD_c_targetLength:
    case ZSTD_c_strategy:
    case ZSTD_c_targetCBlockSize:
    case ZSTD_c_enableLongDistanceMatching:
    case ZSTD_c_ldmHashLog:
    case ZSTD_c_ldmMinMatch:
    case ZSTD_c_ldmBucketSizeLog:
    case ZSTD_c_ldmHashRateLog:
    case ZSTD_c_contentSizeFlag:
    case ZSTD_c_checksumFlag:
    case ZSTD_c_dictIDFlag:
    case ZSTD_c_jobSize:
    case ZSTD_c_overlapLog:
      break;
    case ZSTD_c_nbWorkers:
      // Multithreaded compression starts up to `value` OS threads per context. Accept the
      // parameter for Node.js compatibility, but always compress on the calling thread. jobSize
      // and overlapLog only affect multithreaded compression.
      return kj::none;
    default:
      return CompressionError(kj::str("Unsupported Zstd compression parameter: ", key),
          "ERR_ZSTD_PARAM_SET_FAILED"_kj, -1);
  }
  size_t result = ZSTD_CCtx_setParameter(cctx_.get(), static_cast<ZSTD_cParameter>(key), value);
  if (ZSTD_isError(result)) {
    return CompressionError(kj::str("Setting parameter failed: ", ZSTD_getErrorName(result)),
        "ERR_ZSTD_PARAM_SET_FAILED"_kj, -1);
  }
  return kj::none;
}

kj::Maybe<CompressionError> ZstdEncoderContext::getError() const {
  if (error_ != ZSTD_error_no_error) {
    return CompressionError(kj::str("Zstd compression failed: ", ZSTD_getErrorString(error_)),
        kj::str("ERR_ZSTD_COMPRESSION_FAILED"), -1);
  }

  return kj::none;
}

bool ZstdEncoderContext::isStreamEnd() const {
  // ZSTD_compressStream2 returns 0 when flush_ == ZSTD_e_end and the frame is fully flushed.
  return !ZSTD_isError(lastResult) && lastResult == 0;
}

ZstdDecoderContext::ZstdDecoderContext(CompressionAllocator& allocator, ZlibMode _mode)
    : ZstdContext(_mode),
      dctx_(kj::disposeWith<zstdFreeDCtx>(ZSTD_createDCtx_advanced(makeZstdCustomMem(allocator)))) {
}

kj::Maybe<CompressionError> ZstdDecoderContext::initialize() {
  // dctx_ is created in the constructor. It can only be nullptr if ZSTD_createDCtx_advanced()
  // failed due to memory allocation failure.
  if (dctx_.get() == nullptr) {
    return CompressionError(
        "Could not initialize Zstd instance"_kj, "ERR_ZLIB_INITIALIZATION_FAILED"_kj, -1);
  }

  return kj::none;
}

namespace {
// The n-th byte of a little-endian 32-bit magic number.
constexpr kj::byte magicByte(uint32_t magic, uint i) {
  return static_cast<kj::byte>(magic >> (8 * i));
}
}  // namespace

void ZstdDecoderContext::work() {
  JSG_REQUIRE(mode == ZlibMode::ZSTD_DECODE, Error, "Mode should be ZSTD_DECODE"_kj);
  JSG_REQUIRE(dctx_.get() != nullptr, Error, "Zstd context should not be null"_kj);

  // Like Node, keep decoding while a frame has just ended and input is left, so concatenated and
  // skippable frames are all decoded. This continues even when the output is full: classifying
  // trailing junk and skipping a skippable frame need no output space, and isStreamEnd() relies
  // on them having happened when the output exactly fills maxOutputLength.
  while (true) {
    // The sync and stream loops call again after filling the output buffer. Between frames with
    // no input left there is nothing to decode, and zstd would return the next frame's header
    // size as if one had started.
    if (frameState_ == FrameState::TRAILING_INPUT ||
        (frameState_ == FrameState::BETWEEN_FRAMES && input_.pos == input_.size)) {
      return;
    }

    if (frameState_ == FrameState::BETWEEN_FRAMES) {
      nextFramePrefixSize_ = 0;
      mayBeZstdFrame_ = true;
      mayBeSkippableFrame_ = true;
    }

    if (nextFramePrefixSize_ < 4) {
      auto input =
          kj::arrayPtr(static_cast<const kj::byte*>(input_.src), input_.size).slice(input_.pos);
      for (auto byte: input.first(kj::min(input.size(), 4 - nextFramePrefixSize_))) {
        auto i = nextFramePrefixSize_++;
        if (byte != magicByte(ZSTD_MAGICNUMBER, i)) mayBeZstdFrame_ = false;
        // The low 4 bits of a skippable frame's magic number vary.
        auto skippableByte = i == 0 ? byte & ZSTD_MAGIC_SKIPPABLE_MASK : byte;
        if (skippableByte != magicByte(ZSTD_MAGIC_SKIPPABLE_START, i)) {
          mayBeSkippableFrame_ = false;
        }
      }

      if (!mayBeZstdFrame_ && !mayBeSkippableFrame_) {
        frameState_ = FrameState::TRAILING_INPUT;
        return;
      }
    }

    auto inputPosBefore = input_.pos;
    size_t result = ZSTD_decompressStream(dctx_.get(), &output_, &input_);
    if (ZSTD_isError(result)) {
      error_ = ZSTD_getErrorCode(result);
      return;
    }

    if (result == 0) {
      frameState_ = FrameState::BETWEEN_FRAMES;
    } else {
      // A call that consumes no input only drains buffered output, so it doesn't start a frame.
      if (input_.pos > inputPosBefore) frameState_ = FrameState::IN_FRAME;
      return;
    }
  }
}

kj::Maybe<CompressionError> ZstdDecoderContext::resetStream() {
  if (dctx_.get() != nullptr) {
    size_t result = ZSTD_DCtx_reset(dctx_.get(), ZSTD_reset_session_only);
    KJ_IF_SOME(err, zstdCheckError(result, error_, "ERR_ZSTD_DECOMPRESSION_FAILED"_kj)) {
      return kj::mv(err);
    }
  }
  frameState_ = FrameState::BEFORE_FIRST_FRAME;
  nextFramePrefixSize_ = 4;
  return kj::none;
}

kj::Maybe<CompressionError> ZstdDecoderContext::setParams(int key, int value) {
  if (dctx_.get() == nullptr) {
    return CompressionError(
        "Could not initialize Zstd instance"_kj, "ERR_ZLIB_INITIALIZATION_FAILED"_kj, -1);
  }
  if (key != ZSTD_d_windowLogMax) {
    return CompressionError(kj::str("Unsupported Zstd decompression parameter: ", key),
        "ERR_ZSTD_PARAM_SET_FAILED"_kj, -1);
  }
  size_t result = ZSTD_DCtx_setParameter(dctx_.get(), static_cast<ZSTD_dParameter>(key), value);
  if (ZSTD_isError(result)) {
    return CompressionError(kj::str("Setting parameter failed: ", ZSTD_getErrorName(result)),
        "ERR_ZSTD_PARAM_SET_FAILED"_kj, -1);
  }
  return kj::none;
}

kj::Maybe<CompressionError> ZstdDecoderContext::getError() const {
  if (error_ != ZSTD_error_no_error) {
    return CompressionError(kj::str("Zstd decompression failed: ", ZSTD_getErrorString(error_)),
        kj::str("ERR_ZSTD_DECOMPRESSION_FAILED"), -1);
  }

  // On the final flush, a frame that was started but not finished, with all input read and
  // output space left, means the input was truncated. Fewer than 4 bytes after the last frame
  // can't be told apart from trailing junk, so like Node they're ignored.
  if (flush_ == ZSTD_e_end && frameState_ == FrameState::IN_FRAME && input_.pos == input_.size &&
      output_.pos < output_.size && nextFramePrefixSize_ == 4) {
    return CompressionError("unexpected end of file"_kj, "ERR_ZSTD_DECOMPRESSION_FAILED"_kj, -1);
  }

  return kj::none;
}

bool ZstdDecoderContext::isStreamEnd() const {
  // The last frame is fully decoded and flushed, and nothing follows it but input that is ignored:
  // trailing junk, or fewer than 4 bytes, as in getError().
  if (frameState_ == FrameState::TRAILING_INPUT) return true;
  if (input_.pos != input_.size) return false;
  return frameState_ == FrameState::BETWEEN_FRAMES ||
      (frameState_ == FrameState::IN_FRAME && nextFramePrefixSize_ < 4);
}

}  // namespace workerd::api
