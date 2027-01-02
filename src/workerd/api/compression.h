// Copyright (c) 2017-2022 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#pragma once

// Shared compression machinery. This is the common home for the compression primitives used
// by the three JavaScript-facing compression surfaces:
//
//   - the web CompressionStream/DecompressionStream pair (api/streams/compression.{h,c++}),
//   - the node:zlib module (api/node/zlib-util.{h,c++}),
//   - the TypeScript streams implementation's pair (src/per_isolate/webstreams/), which
//     drives the synchronous codec through a handle minted by the C++ side.
//
// The consumers keep their own semantics (spec-pinned TypeErrors vs. Node-fidelity error
// codes vs. TS orchestration); what lives here is mechanism. The fetch content-encoding path
// (system-streams.c++) wraps kj's async gzip/brotli streams directly and does not use this.

#include <workerd/jsg/jsg.h>
#include <workerd/util/ring-buffer.h>

#include <brotli/decode.h>
#include <brotli/encode.h>
#include <zlib.h>
#include <zstd.h>
#include <zstd_errors.h>

namespace workerd::api {

// A custom allocator to be used by the zlib, brotli, and zstd libraries.
// The allocator should not and can not safely hold a reference to the jsg::Lock
// instance. Therefore, we lookup the current jsg::Lock instance from the
// isolate pointer and use that to get the external memory adjustment.
class CompressionAllocator final {
 public:
  CompressionAllocator(kj::Arc<const jsg::ExternalMemoryTarget>&& externalMemoryTarget);

  static void* AllocForZlib(void* data, uInt items, uInt size);
  static void* Alloc(void* data, size_t size);
  static void Free(void* data, void* pointer);

  // Returns true if the current thread has an entered V8 isolate whose execution is terminating.
  static bool isIsolateTerminating();

  // Throws jsg::JsExceptionThrown if the current V8 isolate is terminating, so callers that would
  // otherwise surface a catchable JS error after an allocation refusal propagate termination
  // instead.
  static void throwIfIsolateTerminating();

  // Reports the live zlib/brotli/zstd allocations as one field of the owning resource's node.
  void visitForMemoryInfo(jsg::MemoryTracker& tracker) const;

 private:
  struct Allocation {
    kj::Array<kj::byte> data;
    kj::Maybe<jsg::ExternalMemoryAdjustment> memoryAdjustment = kj::none;
  };

  kj::Arc<const jsg::ExternalMemoryTarget> externalMemoryTarget;
  kj::HashMap<void*, Allocation> allocations;
};

// The shared z_stream wrapper: owns the stream structure and its init/reset/end lifecycle,
// the input/output buffer plumbing, and the raw deflate()/inflate() step. Mechanism only --
// consumers interpret the returned zlib codes according to their own policies (the web pair
// translates to its spec-pinned TypeErrors; node:zlib to Node-fidelity CompressionError
// codes), and node-specific zlib features (dictionaries, deflateParams) reach the structure
// through raw() until they grow shared consumers.
class ZlibStream final {
 public:
  enum class Mode { COMPRESS, DECOMPRESS };

  struct Options {
    // Final windowBits, already including any format adjustment (e.g. +16 for gzip,
    // negated for raw); see windowBitsForWebFormat() and the node mode adjustments.
    int windowBits;
    // The remaining options apply to COMPRESS only.
    int level = Z_DEFAULT_COMPRESSION;
    int memLevel = 8;
    int strategy = Z_DEFAULT_STRATEGY;
  };

  // The allocator must outlive this object. Construction only wires the allocation hooks;
  // the underlying stream is not initialized until init() (node initializes lazily).
  explicit ZlibStream(CompressionAllocator& allocator);
  KJ_DISALLOW_COPY_AND_MOVE(ZlibStream);

  // Ends the stream if initialized, ignoring the result; consumers that need an
  // error-checked shutdown (node) call end() explicitly first.
  ~ZlibStream() noexcept(false);

  // deflateInit2/inflateInit2. Returns the zlib error code on failure, kj::none on success.
  // May be called at most once.
  kj::Maybe<int> init(Mode mode, Options options);

  // deflateReset/inflateReset. Precondition: initialized.
  kj::Maybe<int> reset();

  // deflateEnd/inflateEnd. Returns the zlib code (Z_OK if never initialized or already
  // ended). Idempotent.
  int end();

  // One deflate()/inflate() step with the given flush mode, over the buffers established by
  // setInput()/setOutput() (tracked in the stream's next/avail fields across calls).
  // Precondition: initialized.
  int run(int flush);

  void setInput(kj::ArrayPtr<const kj::byte> input);
  void setOutput(kj::ArrayPtr<kj::byte> output);
  size_t availIn() const;
  size_t availOut() const;

  // The stream's current error message (stream.msg), or empty if none.
  kj::StringPtr msg() const;

  bool isInitialized() const {
    return initialized;
  }
  Mode getMode() const {
    return mode;
  }

  // Escape hatch for consumer-specific zlib calls that take the z_stream directly
  // (deflateSetDictionary, inflateSetDictionary, deflateParams, ...). Precondition:
  // initialized (except for consumers wiring additional fields pre-init).
  z_stream& raw() {
    return stream;
  }

  // The canonical name for a zlib return code (e.g. "Z_DATA_ERROR"); "Z_UNKNOWN_ERROR" for
  // unrecognized codes.
  static kj::StringPtr errorCodeName(int code);

  // Maps a Compression Streams spec zlib format ("gzip" | "deflate" | "deflate-raw") to its
  // windowBits value; kj::none for anything else.
  static kj::Maybe<int> windowBitsForWebFormat(kj::StringPtr format);

 private:
  z_stream stream = {};
  Mode mode = Mode::COMPRESS;
  bool initialized = false;
  bool ended = false;
};

// The brotli engine behind the web pair's "brotli" format: a brotli encoder or decoder
// instance with the same buffer plumbing as ZlibStream. run() reports progress in zlib's
// return-code vocabulary (Z_OK: progress made; Z_BUF_ERROR: no progress possible without more
// input; Z_STREAM_END: finished; Z_DATA_ERROR: corrupt input or encoder failure), so
// CodecStage drives both engines with one pump loop. The encoder uses kj-brotli's quality and
// window, as the fetch Content-Encoding path does.
class BrotliStream final {
 public:
  using Mode = ZlibStream::Mode;

  // The allocator must outlive this object. Throws if the instance cannot be created.
  BrotliStream(CompressionAllocator& allocator, Mode mode);
  KJ_DISALLOW_COPY_AND_MOVE(BrotliStream);

  // One step with the given zlib flush mode (Z_NO_FLUSH or Z_FINISH).
  int run(int flush);

  void setInput(kj::ArrayPtr<const kj::byte> input) {
    this->input = kj::mv(input);
  }
  void setOutput(kj::ArrayPtr<kj::byte> output) {
    this->output = kj::mv(output);
  }
  size_t availIn() const {
    return input.size();
  }
  size_t availOut() const {
    return output.size();
  }

 private:
  kj::OneOf<kj::Own<BrotliEncoderStateStruct>, kj::Own<BrotliDecoderStateStruct>> state;
  kj::ArrayPtr<const kj::byte> input;
  kj::ArrayPtr<kj::byte> output;
};

// Throws the spec TypeError the web pair's constructors use if `format` is not a Compression
// Streams spec format.
void requireWebCompressionFormat(kj::StringPtr format);

// The synchronous codec stage behind the web Compression Streams pairs (both the legacy C++
// frontend in api/streams/compression.c++ and the TypeScript streams implementation's
// frontend): the Compression Streams spec policy — spec-pinned TypeErrors and the
// strict_compression_checks handling — over the shared ZlibStream core (or BrotliStream for
// "brotli"), plus the stage's own output buffer. Frontends are orchestration shells around one
// of these; ALL asynchrony is frontend-owned.
//
// PACING IS DELIBERATELY EAGER: push() runs the codec over the whole input chunk
// synchronously, accumulating ALL produced output in the stage buffer. The spec runs the
// codec inside the TransformStream transform()/flush() algorithms, so corrupt input MUST
// reject the write (and a strict-mode incomplete stream MUST reject the close) — that error
// timing is observable and WPT-pinned. Demand-paced production (pump only what a reader
// asked for) is therefore NOT valid on any frontend where write settlement is observable; it
// remains a possible future policy for fused native pipelines that own both ends.
class CodecStage final {
 public:
  using Mode = ZlibStream::Mode;

  enum class Flags {
    NONE,
    // The strict_compression_checks compat flag's decompression checks (trailing data after
    // end of stream; close with incomplete data).
    STRICT,
  };

  // `format` must be a valid web format; the JS-visible format validation
  // (requireWebCompressionFormat()) belongs to the frontends.
  explicit CodecStage(Mode mode,
      kj::StringPtr format,
      Flags flags,
      kj::Arc<const jsg::ExternalMemoryTarget>&& externalMemoryTarget);
  KJ_DISALLOW_COPY_AND_MOVE(CodecStage);

  // Runs the codec over one input chunk to exhaustion, synchronously. The input is fully
  // consumed before this returns (zlib copies what it needs into its own window), so the
  // caller's buffer is not retained. Produced output accumulates in the stage buffer.
  // Throws on codec error — the caller owns its own state/teardown response.
  void push(kj::ArrayPtr<const kj::byte> input);

  // Finishes the codec (Z_FINISH), which also runs the strict-mode end checks for
  // decompression (trailing data / incomplete stream). Idempotent: repeat calls are no-ops,
  // preserving the historical allowance for multiple end() calls.
  void end();

  // Copies up to dest.size() buffered output bytes into dest, returning the count copied.
  size_t pull(kj::ArrayPtr<kj::byte> dest);

  size_t available();
  bool empty();

  // Teardown (frontend cancel/abort path): drops all buffered output.
  void clear();

  void visitForMemoryInfo(jsg::MemoryTracker& tracker) const;

 private:
  // The per-pump policy layer: one deflate()/inflate() step into the scratch buffer, with
  // the spec's TypeErrors applied to the result. The strict-mode checks are a separate step
  // (enforceStrictChecks) so the stage can buffer an erroring iteration's output BEFORE the
  // strict error throws — the final valid bytes are still deliverable, per the WPT-pinned
  // output-then-error order.
  class Context {
   public:
    struct Result {
      bool success = false;
      int result = Z_OK;
      kj::ArrayPtr<const kj::byte> buffer;
    };

    explicit Context(Mode mode,
        kj::StringPtr format,
        Flags flags,
        kj::Arc<const jsg::ExternalMemoryTarget>&& externalMemoryTarget);
    KJ_DISALLOW_COPY_AND_MOVE(Context);

    void setInput(const void* in, size_t size);
    Result pumpOnce(int flush);
    void enforceStrictChecks(int flush, const Result& result);

    void visitForMemoryInfo(jsg::MemoryTracker& tracker) const {
      allocator.visitForMemoryInfo(tracker);
    }

   private:
    template <typename Func>
    auto withEngine(Func&& func) {
      KJ_SWITCH_ONEOF(engine) {
        KJ_CASE_ONEOF(zlib, ZlibStream) {
          return func(zlib);
        }
        KJ_CASE_ONEOF(brotli, BrotliStream) {
          return func(brotli);
        }
      }
      KJ_UNREACHABLE;
    }

    CompressionAllocator allocator;
    kj::OneOf<ZlibStream, BrotliStream> engine;
    Mode mode;
    kj::byte buffer[16384];

    // For the eponymous compatibility flag; brotli always gets the strict checks, as it has no
    // legacy behavior to preserve.
    Flags strictCompression;
  };

  // The buffered output, in production order: one block per pump iteration, released as it is
  // pulled. A burst of output costs its own size (there is no growth copy) and is given back
  // block by block as it is consumed.
  class OutputBuffer {
   public:
    explicit OutputBuffer(kj::Maybe<jsg::ExternalMemoryAdjustment> memoryAdjustment)
        : memoryAdjustment(kj::mv(memoryAdjustment)) {}

    void write(kj::ArrayPtr<const kj::byte> chunk);

    // Copies up to dest.size() bytes into dest, returning the count copied.
    size_t pull(kj::ArrayPtr<kj::byte> dest);

    void clear();

    size_t size() const {
      return total;
    }
    bool empty() const {
      return total == 0;
    }

   private:
    // The block ring gives back any storage it grew into once it is empty.
    RingBuffer<kj::Array<const kj::byte>, 16> blocks;
    // Bytes of blocks.front() already pulled.
    size_t headOffset = 0;
    size_t total = 0;
    // Accounts the buffered output bytes against V8 external memory so large
    // unconsumed codec bursts are visible to isolate memory limits.
    // Present when the COMPRESSION_OUTPUT_EXTERNAL_MEMORY autogate is enabled at construction.
    kj::Maybe<jsg::ExternalMemoryAdjustment> memoryAdjustment;
  };

  void pump(int flush);

  Context context;
  OutputBuffer output;
  bool finished = false;
};

// The synchronous codec handle for the TypeScript streams implementation's
// CompressionStream/DecompressionStream pair (webstreams/compression.ts): a thin internal
// JSG resource over CodecStage. Minted exclusively by the bootstrap's
// nativeOps('compression').newCompressionCodec() (see newCompressionCodecCallback below and
// per-isolate-native-ops.c++); never registered as a global or nested type, so instances are
// reachable only by the bootstrap module that created them — user code cannot obtain one,
// and the type is kept out of the generated TypeScript types.
//
// All methods are synchronous and IoContext-free: compression is pure CPU, so the
// TypeScript pair's waiting is entirely V8 promise machinery, and global-scope construction
// is legal. External-memory accounting rides the stage's CompressionAllocator.
class CompressionCodec final: public jsg::Object {
 public:
  CompressionCodec(CodecStage::Mode mode,
      kj::StringPtr format,
      CodecStage::Flags flags,
      kj::Arc<const jsg::ExternalMemoryTarget>&& externalMemoryTarget);

  // Runs the codec over the chunk to exhaustion, synchronously and eagerly; the chunk is
  // fully consumed and not retained. Throws on codec error (rejecting the TS pair's write —
  // the spec's transform-time error timing).
  void push(jsg::JsBufferSource chunk);

  // Z_FINISH plus the strict-mode end checks; throws reject the TS pair's close. Idempotent.
  void end();

  // Moves up to maxBytes buffered output bytes into a new Uint8Array, which is undefined if
  // no output is buffered. The array's memory is not zeroed first, as the output fills it.
  jsg::JsValue pull(jsg::Lock& js, uint32_t maxBytes);

  // Drops the buffered output: the TS pair's teardown paths, for output a drain cut short by
  // a reader cancel or an error has left in the stage.
  void clear();

  JSG_RESOURCE_TYPE(CompressionCodec) {
    JSG_METHOD(push);
    JSG_METHOD(end);
    JSG_METHOD(pull);
    JSG_METHOD(clear);

    // Internal plumbing type: keep it out of the generated TypeScript types.
    JSG_TS_OVERRIDE(type CompressionCodec = never);
  }

  void visitForMemoryInfo(jsg::MemoryTracker& tracker) const {
    stage.visitForMemoryInfo(tracker);
  }

 private:
  CodecStage stage;
};

// The raw v8 callback behind the bootstrap's
// nativeOps('compression').newCompressionCodec(mode, format): validates the mode and format
// (with the spec TypeErrors the legacy constructors use), applies the
// strict_compression_checks compat flag for decompression, and allocates a CompressionCodec.
// Defined here (rather than in per-isolate-native-ops.c++) so the compression knowledge stays
// with the machinery; the bootstrap only wires the op's name to this callback.
void newCompressionCodecCallback(const v8::FunctionCallbackInfo<v8::Value>& info);

// =======================================================================================
// Codec mode plumbing and the brotli/zstd context families.
//
// These follow Node.js' structure (node:zlib is their consumer today) but live here
// because they are compression machinery, not Node bindings. The web pair's "brotli" format
// uses BrotliStream above rather than these contexts, which carry node's parameter and error
// plumbing.

using ZlibModeValue = uint8_t;
enum class ZlibMode : ZlibModeValue {
  NONE,
  DEFLATE,
  INFLATE,
  GZIP,
  GUNZIP,
  DEFLATERAW,
  INFLATERAW,
  UNZIP,
  BROTLI_DECODE,
  BROTLI_ENCODE,
  ZSTD_ENCODE,
  ZSTD_DECODE
};

struct CompressionError {
  CompressionError(kj::StringPtr _message, kj::StringPtr _code, int _err)
      : message(kj::str(_message)),
        code(kj::str(_code)),
        err(_err) {
    JSG_REQUIRE(message.size() != 0, Error, "Compression error message should not be null");
  }

  kj::String message;
  kj::String code;
  int err;
};

class BrotliContext {
 public:
  explicit BrotliContext(CompressionAllocator& allocator, ZlibMode _mode)
      : allocator(allocator),
        mode(_mode) {}
  KJ_DISALLOW_COPY(BrotliContext);
  void setBuffers(kj::ArrayPtr<kj::byte> input, kj::ArrayPtr<kj::byte> output);
  void setInputBuffer(kj::ArrayPtr<const kj::byte> input);
  void setOutputBuffer(kj::ArrayPtr<kj::byte> output);
  void setFlush(int flush);
  kj::uint getAvailOut() const;
  void getAfterWriteResult(uint32_t* availIn, uint32_t* availOut) const;
  void setMode(ZlibMode _mode) {
    mode = _mode;
  }

  void clearBuffers() {
    nextIn = nullptr;
    nextOut = nullptr;
    availIn = 0;
    availOut = 0;
  }

  struct Options {
    jsg::Optional<int> flush;
    jsg::Optional<int> finishFlush;
    jsg::Optional<kj::uint> chunkSize;
    jsg::Optional<jsg::Dict<int>> params;
    jsg::Optional<kj::uint> maxOutputLength;
    JSG_STRUCT(flush, finishFlush, chunkSize, params, maxOutputLength);
  };

  // Brotli allocates through the CompressionAllocator, which its owner reports.
  void visitForMemoryInfo(jsg::MemoryTracker& tracker) const {}

 protected:
  CompressionAllocator& allocator;
  ZlibMode mode;
  const uint8_t* nextIn = nullptr;
  uint8_t* nextOut = nullptr;
  size_t availIn = 0;
  size_t availOut = 0;
  BrotliEncoderOperation flush = BROTLI_OPERATION_PROCESS;
};

class BrotliEncoderContext final: public BrotliContext {
 public:
  static const ZlibMode Mode = ZlibMode::BROTLI_ENCODE;
  explicit BrotliEncoderContext(CompressionAllocator& allocator, ZlibMode _mode);

  KJ_DISALLOW_COPY_AND_MOVE(BrotliEncoderContext);

  // Equivalent to Node.js' `DoThreadPoolWork` implementation.
  void work();
  kj::Maybe<CompressionError> initialize();
  kj::Maybe<CompressionError> resetStream();
  kj::Maybe<CompressionError> setParams(int key, uint32_t value);
  kj::Maybe<CompressionError> getError() const;
  bool isStreamEnd() const;

 private:
  bool lastResult = false;
  bool streamEnd = false;
  kj::Own<BrotliEncoderStateStruct> state;
};

class BrotliDecoderContext final: public BrotliContext {
 public:
  static const ZlibMode Mode = ZlibMode::BROTLI_DECODE;
  explicit BrotliDecoderContext(CompressionAllocator& allocator, ZlibMode _mode);

  KJ_DISALLOW_COPY_AND_MOVE(BrotliDecoderContext);

  // Equivalent to Node.js' `DoThreadPoolWork` implementation.
  void work();
  kj::Maybe<CompressionError> initialize();
  kj::Maybe<CompressionError> resetStream();
  kj::Maybe<CompressionError> setParams(int key, uint32_t value);
  kj::Maybe<CompressionError> getError() const;
  bool isStreamEnd() const;

 private:
  BrotliDecoderResult lastResult = BROTLI_DECODER_RESULT_SUCCESS;
  BrotliDecoderErrorCode error = BROTLI_DECODER_NO_ERROR;
  kj::String errorString;
  kj::Own<BrotliDecoderStateStruct> state;
};

class ZstdContext {
 public:
  explicit ZstdContext(ZlibMode _mode): mode(_mode) {}
  KJ_DISALLOW_COPY(ZstdContext);

  void setBuffers(kj::ArrayPtr<kj::byte> input, kj::ArrayPtr<kj::byte> output);
  void setInputBuffer(kj::ArrayPtr<const kj::byte> input);
  void setOutputBuffer(kj::ArrayPtr<kj::byte> output);
  void setFlush(int flush);
  kj::uint getAvailOut() const;
  void getAfterWriteResult(uint32_t* availIn, uint32_t* availOut) const;
  void setMode(ZlibMode _mode) {
    mode = _mode;
  }

  void clearBuffers() {
    input_ = {nullptr, 0, 0};
    output_ = {nullptr, 0, 0};
  }

  struct Options {
    jsg::Optional<int> flush;
    jsg::Optional<int> finishFlush;
    jsg::Optional<kj::uint> chunkSize;
    jsg::Optional<jsg::Dict<int>> params;
    jsg::Optional<kj::uint> maxOutputLength;
    jsg::Optional<uint64_t> pledgedSrcSize;
    JSG_STRUCT(flush, finishFlush, chunkSize, params, maxOutputLength, pledgedSrcSize);
  };

  // Zstd allocates through the CompressionAllocator, which its owner reports.
  void visitForMemoryInfo(jsg::MemoryTracker& tracker) const {}

 protected:
  ZlibMode mode;
  ZSTD_inBuffer input_{nullptr, 0, 0};
  ZSTD_outBuffer output_{nullptr, 0, 0};
  ZSTD_EndDirective flush_ = ZSTD_e_continue;
};

class ZstdEncoderContext final: public ZstdContext {
 public:
  static const ZlibMode Mode = ZlibMode::ZSTD_ENCODE;
  // The allocator must outlive this object.
  explicit ZstdEncoderContext(CompressionAllocator& allocator, ZlibMode _mode);
  KJ_DISALLOW_COPY_AND_MOVE(ZstdEncoderContext);

  void work();
  // Pledging a size other than ZSTD_CONTENTSIZE_UNKNOWN makes work() reject a frame whose
  // input turns out to be a different length, and resetStream() carries the pledge over to
  // the next frame.
  kj::Maybe<CompressionError> initialize(uint64_t pledgedSrcSize);
  kj::Maybe<CompressionError> resetStream();
  kj::Maybe<CompressionError> setParams(int key, int value);
  kj::Maybe<CompressionError> getError() const;
  bool isStreamEnd() const;

 private:
  size_t lastResult = 0;
  kj::Own<ZSTD_CCtx> cctx_;
  ZSTD_ErrorCode error_ = ZSTD_error_no_error;
  // The last call ended a frame and filled the output buffer exactly, so the caller will call
  // again with no new input to look for more output.
  bool frameEndedAtOutputEnd_ = false;

  // The size passed to initialize(), kept so that resetStream() can pledge it again, since a
  // session reset makes zstd forget it.
  uint64_t pledgedSrcSize_ = ZSTD_CONTENTSIZE_UNKNOWN;

  // Input consumed by the current frame, counted only while a size is pledged. zstd enforces
  // a pledge by itself only when a frame spans more than one call: when the first call is
  // also the last (ZSTD_e_end), it replaces the pledge with the real input size, so a wrong
  // pledge would produce a valid frame and no error. The one-shot node:zlib functions always
  // compress that way. work() compares this count with the pledge when the frame ends, which
  // is what Node does too.
  kj::Maybe<uint64_t> consumedSrcSize_;
};

class ZstdDecoderContext final: public ZstdContext {
 public:
  static const ZlibMode Mode = ZlibMode::ZSTD_DECODE;
  // The allocator must outlive this object.
  explicit ZstdDecoderContext(CompressionAllocator& allocator, ZlibMode _mode);
  KJ_DISALLOW_COPY_AND_MOVE(ZstdDecoderContext);

  void work();
  kj::Maybe<CompressionError> initialize();
  kj::Maybe<CompressionError> resetStream();
  kj::Maybe<CompressionError> setParams(int key, int value);
  kj::Maybe<CompressionError> getError() const;
  bool isStreamEnd() const;

 private:
  enum class FrameState {
    BEFORE_FIRST_FRAME,
    IN_FRAME,
    BETWEEN_FRAMES,
    // Input after the last frame that doesn't start another frame. It is ignored, as in Node.
    TRAILING_INPUT,
  };

  kj::Own<ZSTD_DCtx> dctx_;
  ZSTD_ErrorCode error_ = ZSTD_error_no_error;
  FrameState frameState_ = FrameState::BEFORE_FIRST_FRAME;

  // After a frame ends, the first 4 bytes of what follows are checked against the zstd and
  // skippable frame magic numbers, possibly across several writes. 4 means no check is pending.
  uint nextFramePrefixSize_ = 4;
  bool mayBeZstdFrame_ = false;
  bool mayBeSkippableFrame_ = false;
};

}  // namespace workerd::api

KJ_DECLARE_NON_POLYMORPHIC(BrotliEncoderStateStruct)
KJ_DECLARE_NON_POLYMORPHIC(BrotliDecoderStateStruct)
KJ_DECLARE_NON_POLYMORPHIC(ZSTD_CCtx)
KJ_DECLARE_NON_POLYMORPHIC(ZSTD_DCtx)
