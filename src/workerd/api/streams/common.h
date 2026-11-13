// Copyright (c) 2017-2022 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#pragma once

#include "../js-abort-signal.h"

#include <workerd/io/io-context.h>
#include <workerd/io/worker-interface.capnp.h>
#include <workerd/jsg/jsg.h>

#include <utility>

#if _MSC_VER
using ssize_t = long long;
#endif

namespace workerd::api {

class ReadableStream;
class ReadableStreamController;
class ReadableStreamSource;
class ReadableStreamDefaultController;
class ReadableByteStreamController;

class WritableStream;
class WritableStreamController;
class WritableStreamSink;
class WritableStreamDefaultController;

class TransformStreamDefaultController;

using rpc::StreamEncoding;

// Whether the TypeScript streams implementation replaces the C++ one: for the whole process
// under the TS_WEB_STREAMS autogate, otherwise for a worker whose flags enable
// typescript_implemented_streams. The second form reads the current worker's flags.
bool isTypeScriptStreamsEnabled(CompatibilityFlags::Reader flags);
bool isTypeScriptStreamsEnabled(jsg::Lock& js);

enum class ReadAllTextOption : uint8_t {
  NONE = 0,
  NULL_TERMINATE = 1 << 0,
  STRIP_BOM = 1 << 1,
};

inline ReadAllTextOption operator|(ReadAllTextOption a, ReadAllTextOption b) {
  return static_cast<ReadAllTextOption>(static_cast<uint8_t>(a) | static_cast<uint8_t>(b));
}

inline ReadAllTextOption& operator|=(ReadAllTextOption& a, ReadAllTextOption b) {
  return a = a | b;
}

inline bool operator&(ReadAllTextOption a, ReadAllTextOption b) {
  return (static_cast<uint8_t>(a) & static_cast<uint8_t>(b)) != 0;
}

static constexpr kj::byte UTF8_BOM[] = {0xEF, 0xBB, 0xBF};
static constexpr size_t UTF8_BOM_SIZE = sizeof(UTF8_BOM);

inline bool hasUtf8Bom(kj::ArrayPtr<const kj::byte> data) {
  return data.startsWith(kj::arrayPtr(UTF8_BOM));
}

struct ReadResult {
  jsg::Optional<jsg::JsRef<jsg::JsValue>> value;
  bool done;

  JSG_STRUCT(value, done);
  JSG_STRUCT_TS_OVERRIDE(type ReadableStreamReadResult<R = any> =
    | { done: false, value: R; }
    | { done: true; value?: undefined; }
  );

  void visitForGc(jsg::GcVisitor& visitor) {
    visitor.visit(value);
  }
};

// Result type for draining read operations. Always returns bytes, even for value streams.
// Used by DrainingReader for optimized pipe-to operations with vectored writes.
// This is a C++ only type - not exposed to JavaScript.
struct DrainingReadResult {
  kj::Array<kj::Array<kj::byte>> chunks;  // Multiple byte arrays for vectored writes
  bool done = false;                      // True if stream is closed/closing
};

struct StreamQueuingStrategy {
  using SizeAlgorithm = uint64_t(jsg::JsValue);

  jsg::Optional<uint64_t> highWaterMark;
  jsg::Optional<jsg::Function<SizeAlgorithm>> size;

  JSG_STRUCT(highWaterMark, size);
  JSG_STRUCT_TS_OVERRIDE(QueuingStrategy<T = any> {
    size?: (chunk: T) => number | bigint;
  });
};

struct UnderlyingSource {
  using Controller =
      kj::OneOf<jsg::Ref<ReadableStreamDefaultController>, jsg::Ref<ReadableByteStreamController>>;
  using StartAlgorithm = jsg::Promise<void>(Controller);
  using PullAlgorithm = jsg::Promise<void>(Controller);
  using CancelAlgorithm = jsg::Promise<void>(jsg::JsValue reason);

  // The autoAllocateChunkSize mechanism allows byte streams to operate as if a BYOB
  // reader is being used even if it is just a default reader. Support is optional
  // per the streams spec but our implementation will always enable it. Specifically,
  // if user code does not provide an explicit autoAllocateChunkSize, we'll assume
  // this default.
  static constexpr int DEFAULT_AUTO_ALLOCATE_CHUNK_SIZE = 4096;

  // Per the spec, the type property for the UnderlyingSource should be either
  // undefined, the empty string, or "bytes". When undefined, the empty string is
  // used as the default. When type is the empty string, the stream is considered
  // to be value-oriented rather than byte-oriented.
  jsg::Optional<kj::String> type;

  // Used only when type is equal to "bytes", the autoAllocateChunkSize defines
  // the size of automatically allocated buffer that is created when a default
  // mode read is performed on a byte-oriented ReadableStream that supports
  // BYOB reads. The stream standard makes this optional to support and defines
  // no default value. We've chosen to use a default value of 4096. If given,
  // the value must be greater than zero.
  jsg::Optional<int> autoAllocateChunkSize;

  jsg::Optional<jsg::Function<StartAlgorithm>> start;
  jsg::Optional<jsg::Function<PullAlgorithm>> pull;
  jsg::Optional<jsg::Function<CancelAlgorithm>> cancel;

  // The expectedLength is a non-standard extension used to support specifying the
  // content-length when using a ReadableStream as the body of a request or response.
  jsg::Optional<uint64_t> expectedLength;

  JSG_STRUCT(type, autoAllocateChunkSize, start, pull, cancel, expectedLength);
  JSG_STRUCT_TS_DEFINE(interface UnderlyingByteSource {
    type: "bytes";
    autoAllocateChunkSize?: number;
    start?: (controller: ReadableByteStreamController) => void | Promise<void>;
    pull?: (controller: ReadableByteStreamController) => void | Promise<void>;
    cancel?: (reason: any) => void | Promise<void>;
  });
  JSG_STRUCT_TS_OVERRIDE(<R = any> {
    type?: "" | undefined;
    autoAllocateChunkSize: never;
    start?: (controller: ReadableStreamDefaultController<R>) => void | Promise<void>;
    pull?: (controller: ReadableStreamDefaultController<R>) => void | Promise<void>;
    cancel?: (reason: any) => void | Promise<void>;
  });
};

struct UnderlyingSink {
  using Controller = jsg::Ref<WritableStreamDefaultController>;
  using StartAlgorithm = jsg::Promise<void>(Controller);
  using WriteAlgorithm = jsg::Promise<void>(jsg::JsValue, Controller);
  using AbortAlgorithm = jsg::Promise<void>(jsg::JsValue reason);
  using CloseAlgorithm = jsg::Promise<void>();

  // Per the spec, the type property for the UnderlyingSink should always be either
  // undefined or the empty string. Any other value will trigger a TypeError.
  jsg::Optional<kj::String> type;

  jsg::Optional<jsg::Function<StartAlgorithm>> start;
  jsg::Optional<jsg::Function<WriteAlgorithm>> write;
  jsg::Optional<jsg::Function<AbortAlgorithm>> abort;
  jsg::Optional<jsg::Function<CloseAlgorithm>> close;

  JSG_STRUCT(type, start, write, abort, close);

  // TODO(cleanup): Get rid of this override and parse the type directly in param-extractor.rs
  JSG_STRUCT_TS_OVERRIDE(<W = any> {
    write?: (chunk: W, controller: WritableStreamDefaultController) => void | Promise<void>;
    start?: (controller: WritableStreamDefaultController) => void | Promise<void>;
    abort?: (reason: any) => void | Promise<void>;
    close?: () => void | Promise<void>;
  });
};

struct Transformer {
  using Controller = jsg::Ref<TransformStreamDefaultController>;
  using StartAlgorithm = jsg::Promise<void>(Controller);
  using TransformAlgorithm = jsg::Promise<void>(jsg::JsValue, Controller);
  using FlushAlgorithm = jsg::Promise<void>(Controller);
  using CancelAlgorithm = jsg::Promise<void>(jsg::JsValue reason);

  jsg::Optional<kj::String> readableType;
  jsg::Optional<kj::String> writableType;

  jsg::Optional<jsg::Function<StartAlgorithm>> start;
  jsg::Optional<jsg::Function<TransformAlgorithm>> transform;
  jsg::Optional<jsg::Function<FlushAlgorithm>> flush;
  jsg::Optional<jsg::Function<CancelAlgorithm>> cancel;

  // The expectedLength is a non-standard extension used to support specifying the
  // content-length when using a TransformStream readable side as the body of a
  // request or response.
  jsg::Optional<uint64_t> expectedLength;

  JSG_STRUCT(readableType, writableType, start, transform, flush, cancel, expectedLength);
  JSG_STRUCT_TS_OVERRIDE(<I = any, O = any> {
    start?: (controller: TransformStreamDefaultController<O>) => void | Promise<void>;
    transform?: (chunk: I, controller: TransformStreamDefaultController<O>) => void | Promise<void>;
    flush?: (controller: TransformStreamDefaultController<O>) => void | Promise<void>;
    cancel?: (reason: any) => void | Promise<void>;
    expectedLength?: number;
  });
};

// ReadableStreamSource and WritableStreamSink
//
// These are implementation interfaces for ReadableStream and WritableStream. If you just need to
// use a ReadableStream or WritableStream, you can safely skip reading this. If you need to
// implement a new kind of stream, read on.

// In the original Workers streams implementation, a ReadableStream would have a
// ReadableStreamSource backing it. Likewise, a WritableStream would have a WritableStreamSink.
// The ReadableStreamSource and WritableStreamSink are kj heap objects that provide a thin
// wrapper on internal native stream sources originating from within the Workers runtime.
//
// With implementation of full streams standard support, we introduce the new abstraction APIs
// ReadableStreamController and WritableStreamController, which will provide the underlying
// implementation for both ReadableStream and WritableStream, respectively.
//
// When creating a new kind of *internal* ReadableStream, where the data is originating internally
// from a kj stream, you will still implement the ReadableStreamSource API, just as before.
// Likewise, when creating a new kind of *internal* WritableStream, where the data destination is
// a kj stream, you will implement the WritableStreamSink API.

class WritableStreamSink: public kj::PtrTarget {
 public:
  // Obtain a strong pointer to this sink. Callers must ensure the sink outlives the returned
  // kj::Ptr (see docs/hardening.md).
  kj::Ptr<WritableStreamSink> getPtr() {
    return addPtrToThis();
  }

  kj::Weak<WritableStreamSink> addWeak() {
    return addWeakToThis();
  }

  // As with kj::AsyncOutputStream, the caller keeps `buffer` / `pieces` alive until the returned
  // promise resolves.
  virtual kj::Promise<void> write(kj::ArrayPtr<const byte> buffer) KJ_WARN_UNUSED_RESULT = 0;
  virtual kj::Promise<void> write(
      kj::ArrayPtr<const kj::ArrayPtr<const byte>> pieces) KJ_WARN_UNUSED_RESULT = 0;

  // Attempt to perform a synchronous write, as an optimization to avoid promise overhead when
  // the sink can accept the bytes immediately. This follows the same contract as
  // kj::AsyncOutputStream::tryWriteSync():
  //
  // - All-or-nothing: either the entire buffer (or every piece) is written synchronously
  //   (returns true), or nothing is written at all (returns false).
  // - Returns false -- and MUST NOT throw -- when the write cannot complete synchronously,
  //   including when an asynchronous write or pump is already in progress, or when the sink is
  //   in an errored or ended state (the caller's subsequent write() will surface the
  //   appropriate exception).
  // - MUST NOT have side effects when returning false: the caller may immediately invoke
  //   write() with the same arguments and must observe the same result as if tryWriteSync()
  //   had never been called.
  // - May throw only if a synchronous write is possible but the write itself fails, exactly as
  //   write() would have reported it.
  // - May be invoked with or without the isolate lock held; implementations must not acquire
  //   the isolate lock and must not enter JavaScript.
  //
  // The default implementations always return false.
  virtual bool tryWriteSync(kj::ArrayPtr<const byte> buffer) KJ_WARN_UNUSED_RESULT;
  virtual bool tryWriteSync(
      kj::ArrayPtr<const kj::ArrayPtr<const byte>> pieces) KJ_WARN_UNUSED_RESULT;

  virtual kj::Promise<void> end() KJ_WARN_UNUSED_RESULT = 0;
  // Must call to flush and finish the stream.

  virtual kj::Maybe<kj::Promise<DeferredProxy<void>>> tryPumpFrom(
      kj::Ptr<ReadableStreamSource> input, bool end);

  virtual void abort(kj::Exception reason) = 0;
  // TODO(conform): abort() should return a promise after which closed fulfillers should be
  //   rejected. This may necessitate an "erroring" state.

  // Returns a promise that resolves once the sink has learned that further write()s are certain to
  // fail -- for example, the remote end of an RPC-transferred stream canceled it -- with the
  // exception that such a write would fail with. A pump that is parked waiting for its source can
  // race this against the read (see rejectWhenWriteDisconnected()) and cancel the source right
  // away, instead of leaving the source open until it next produces data. Most sinks cannot detect
  // this condition without attempting a write; the default implementation never resolves.
  //
  // Like kj::AsyncOutputStream::whenWriteDisconnected(), this may be called repeatedly, and the
  // returned promise must not outlive the sink. It should not reject: pumps treat a rejection
  // exactly like a disconnection (see rejectWhenWriteDisconnected()) and abort, whatever its cause.
  virtual kj::Promise<kj::Exception> whenWriteDisconnected();

  // Tells the sink that it is no longer to be responsible for encoding in the correct format.
  // Instead, the caller takes responsibility. The expected encoding is returned; the caller
  // promises that all future writes will use this encoding. The default implementation returns
  // IDENTITY, which is always correct since that's the encoding write()s should have used if
  // this weren't called at all.
  virtual StreamEncoding disownEncodingResponsibility() {
    return StreamEncoding::IDENTITY;
  }
};

// Bound the work a stream can do before yielding to the event loop.
inline constexpr size_t kMaxSyncBytes = 256 * 1024;

class ReadableStreamSource: public kj::PtrTarget {
 public:
  virtual kj::Promise<size_t> tryRead(void* buffer, size_t minBytes, size_t maxBytes) = 0;

  // Attempt to perform a synchronous read, as an optimization to avoid promise overhead when
  // data is already available. This follows the same contract as
  // kj::AsyncInputStream::tryReadSync():
  //
  // - Semantics match tryRead(): at least `minBytes` are read, `buffer.size()` acts as the
  //   maximum, and a return value less than `minBytes` indicates EOF.
  // - Returns kj::none -- and MUST NOT throw -- when the read cannot complete synchronously,
  //   including when an asynchronous read or pump is already in progress.
  // - MUST NOT have side effects when returning kj::none: the caller may immediately invoke
  //   tryRead() with the same arguments and must observe the same result as if tryReadSync()
  //   had never been called.
  // - May throw only if a synchronous read is possible but the read itself fails, exactly as
  //   tryRead() would have reported it.
  // - May be invoked with or without the isolate lock held; implementations must not acquire
  //   the isolate lock and must not enter JavaScript.
  //
  // The default implementation always returns kj::none.
  virtual kj::Maybe<size_t> tryReadSync(
      kj::ArrayPtr<kj::byte> buffer, size_t minBytes) KJ_WARN_UNUSED_RESULT;

  // For a consumer that has taken exclusive ownership of the source. Returns the entire
  // remaining body, including the certainty of EOF, when already in memory. The view is
  // borrowed from the source: copy before dropping the source or entering JavaScript.
  // A length hint alone is not sufficient, since a stream can fail on the final read.
  virtual kj::Maybe<kj::ArrayPtr<const kj::byte>> tryGetBufferedBody() const {
    return kj::none;
  }

  // The ReadableStreamSource version of pumpTo() has no `amount` parameter, since the Streams spec
  // only defines pumping everything.
  //
  // If `end` is true, then `output.end()` will be called after pumping. Note that it's especially
  // important to take advantage of this when using deferred proxying since calling `end()`
  // directly might attempt to use the `IoContext` to call `registerPendingEvent()`.
  virtual kj::Promise<DeferredProxy<void>> pumpTo(kj::Ptr<WritableStreamSink> output, bool end);

  // If pumpTo() pumps to a system stream, what is the best encoding for that system stream to
  // use? This is just a hint.
  virtual StreamEncoding getPreferredEncoding() {
    return StreamEncoding::IDENTITY;
  };

  virtual kj::Maybe<uint64_t> tryGetLength(StreamEncoding encoding);

  // Chain-aware variant of tryGetLength(): `encodings` is the coding chain a sink will apply,
  // in applied order, with an empty chain meaning identity. The default implementation answers
  // via the single-encoding overload for chains of at most one coding and kj::none otherwise;
  // only sources that can recognize a whole chain as their own (the encoded system streams)
  // override it.
  virtual kj::Maybe<uint64_t> tryGetLength(kj::ArrayPtr<const StreamEncoding> encodings);

  kj::Promise<kj::Array<byte>> readAllBytes(uint64_t limit);
  kj::Promise<kj::String> readAllText(
      uint64_t limit, ReadAllTextOption option = ReadAllTextOption::NULL_TERMINATE);

  // Hook to inform this ReadableStreamSource that the ReadableStream has been canceled. This only
  // really means anything to TransformStreams, which are supposed to propagate the error to the
  // writable side, and custom ReadableStreams, which we don't implement yet.
  //
  // NOTE: By "propagate the error back to the writable stream", I mean: if the WritableStream is in
  //   the Writable state, set it to the Errored state and reject its closed fulfiller with
  //   `reason`. I'm not sure how I'm going to do this yet.
  virtual void cancel(kj::Exception reason);
  // TODO(conform): Should return promise.
  //
  // TODO(conform): `reason` should be allowed to be any JS value, and not just an exception.
  //   That is, something silly like `stream.cancel(42)` should be allowed and trigger a
  //   rejection with the integer `42`.

  struct Tee {
    kj::Own<ReadableStreamSource> branches[2];
  };

  // Implement this if your ReadableStreamSource has a better way to tee a stream than the naive
  // method, which relies upon `tryRead()`. The default implementation returns nullptr.
  virtual kj::Maybe<Tee> tryTee(uint64_t limit);
};

// Pumps `source` into `sink`, ending the sink afterwards if `end` is set, and keeps both alive for
// the duration -- including the deferred-proxy phase. If the pump fails, or the sink reports
// disconnection (WritableStreamSink::whenWriteDisconnected()) before the pump finishes, the sink
// is aborted and the source canceled with the failure. Dropping the returned promise while the
// pump is in its first phase cancels the source.
kj::Promise<DeferredProxy<void>> pumpOwnedSourceToSink(
    kj::Own<ReadableStreamSource> source, kj::Own<WritableStreamSink> sink, bool end);

// Returns a promise that never resolves and rejects with the sink's disconnection exception once
// WritableStreamSink::whenWriteDisconnected() reports it. Intended for racing against an
// operation with kj::Promise<T>::exclusiveJoin(): `co_await read.exclusiveJoin(
// rejectWhenWriteDisconnected<T>(sink))`. A rejection of the underlying promise is treated the
// same way. No sink rejects it deliberately; it happens if the sink is destroyed while the promise
// is still pending (which the promise-must-not-outlive-the-sink contract rules out), and then too
// the sink is not going to accept further writes.
template <typename T>
kj::Promise<T> rejectWhenWriteDisconnected(WritableStreamSink& sink) {
  return sink.whenWriteDisconnected().then([](kj::Exception&& exception) -> T {
    kj::throwException(kj::mv(exception));
  }, [](kj::Exception&& exception) -> T { kj::throwException(kj::mv(exception)); });
}

// A cancellation exception may carry, as this detail, the v8-serialized JavaScript value that the
// far end of an RPC-transferred stream passed to cancel(). exceptionToCancelReason() unpacks it.
constexpr kj::Exception::DetailTypeId SERIALIZED_CANCEL_REASON_DETAIL_ID = 0xb7e3a1c95d2f6480ull;

// Converts an exception that is canceling a stream into the reason to hand to the stream's cancel
// algorithm: the JavaScript value carried in the exception's SERIALIZED_CANCEL_REASON detail when
// present, otherwise the exception itself as a JavaScript error.
jsg::JsValue exceptionToCancelReason(jsg::Lock& js, kj::Exception exception);

struct PipeToOptions {
  jsg::Optional<bool> preventAbort;
  jsg::Optional<bool> preventCancel;
  jsg::Optional<bool> preventClose;
  jsg::Optional<JsAbortSignal> signal;

  JSG_STRUCT(preventAbort, preventCancel, preventClose, signal);
  JSG_STRUCT_TS_OVERRIDE(StreamPipeOptions);

  // An additional, internal only property that is used to indicate
  // when the pipe operation is used for a pipeThrough rather than
  // a pipeTo. We use this information, for instance, to identify
  // when we should mark returned rejected promises as handled.
  bool pipeThrough = false;
};

namespace StreamStates {
struct Closed {
  static constexpr kj::StringPtr NAME KJ_UNUSED = "closed"_kj;
};
using Errored = jsg::JsRef<jsg::JsValue>;
struct Erroring {
  static constexpr kj::StringPtr NAME KJ_UNUSED = "erroring"_kj;
  jsg::JsRef<jsg::JsValue> reason;

  Erroring(jsg::JsRef<jsg::JsValue> reason): reason(kj::mv(reason)) {}

  void visitForGc(jsg::GcVisitor& visitor) {
    visitor.visit(reason);
  }
};
}  // namespace StreamStates

// A ReadableStreamController provides the underlying implementation for a ReadableStream.
// We will generally have three implementations:
//  * ReadableStreamDefaultController
//  * ReadableByteStreamController
//  * ReadableStreamInternalController
//
// The ReadableStreamDefaultController and ReadableByteStreamController are defined by the
// streams standard and source all of the stream data from JavaScript functions provided by
// user code.
//
// The ReadableStreamInternalController is Workers runtime specific and provides a bridge
// to the existing ReadableStreamSource API. At the API contract layer, the
// ReadableByteStreamController and ReadableStreamInternalController will appear to be
// identical. Internally, however, they will be very different from one another.
//
// The ReadableStreamController instance is meant to be a private member of the ReadableStream,
// e.g.
//    class ReadableStream {
//    public:
//      // ...
//    private:
//      ReadableStreamController controller;
//      // ...
//    }
//
// As such, it exists within the V8 heap (it's allocated directly as a member of the
// ReadableStream) and will always execute within the V8 isolate lock.
//
// The methods here return jsg::Promise rather than kj::Promise because the controller
// operations here do not always require passing through the kj mechanisms or kj event loop.
// Likewise, we do not make use of kj::Exception in these interfaces because the stream
// standard dictates that streams can be canceled/aborted/errored using any arbitrary JavaScript
// value, not just Errors.
class ReadableStreamController {
 public:
  // The ReadableStreamController::Reader interface is a base for all ReadableStream reader
  // implementations and is used solely as a means of attaching a Reader implementation to
  // the internal state of the controller. See the ReadableStream::*Reader classes for the
  // full Reader API.
  class Reader: public virtual kj::PtrTarget {
   public:
    // True if the reader is a BYOB reader.
    virtual bool isByteOriented() const = 0;

    // When a Reader is locked to a controller, the controller will attach itself to the reader,
    // passing along the closed promise that will be used to communicate state to the
    // user code.
    //
    // The Reader will hold a reference to the controller that will be cleared when the reader
    // is released or destroyed.
    virtual void attach(jsg::Ref<ReadableStream> stream, jsg::Promise<void> closedPromise) = 0;

    // When a Reader lock is released, the controller will signal to the reader that it has been
    // detached.
    virtual void detach() = 0;

    // Publish an explicit release after its preconditions pass, before promise callbacks.
    virtual void release() = 0;
  };

  struct ByobOptions {
    static constexpr size_t DEFAULT_AT_LEAST = 1;

    jsg::JsRef<jsg::JsArrayBufferView> bufferView;

    // The minimum number of elements that should be read. When not specified, the default
    // is DEFAULT_AT_LEAST. This is a non-standard, Workers-specific extension to
    // support the readAtLeast method on the ReadableStreamBYOBReader object.
    // ReaderImpl::read() converts this to bytes by multiplying by element size.
    kj::Maybe<size_t> atLeast = DEFAULT_AT_LEAST;

    // True if the given buffer should be detached. Per the spec, we should always be
    // detaching a BYOB buffer but the original Workers implementation did not.
    // To avoid breaking backwards compatibility, a compatibility flag is provided to turn
    // detach on/off as appropriate.
    bool detachBuffer = true;
  };

  struct Tee {
    jsg::Ref<ReadableStream> branch1;
    jsg::Ref<ReadableStream> branch2;
  };

  // Abstract API for ReadableStreamController implementations that provide their own
  // tee implementations that are not backed by kj's tee. Each branch of the tee uses
  // the TeeController to interface with the shared underlying source, and the
  // TeeController ensures that each Branch receives the data that is read.
  class TeeController {
   public:
    // Represents an individual ReadableStreamController tee branch registered with
    // a TeeController. One or more branches is registered with the TeeController.
    class Branch {
     public:
      virtual ~Branch() noexcept(false) {}

      virtual void doClose(jsg::Lock& js) = 0;
      virtual void doError(jsg::Lock& js, jsg::JsValue reason) = 0;
      virtual void handleData(jsg::Lock& js, ReadResult result) = 0;
    };

    class BranchPtr {
     public:
      inline BranchPtr(Branch* branch): inner(branch) {
        KJ_ASSERT(inner != nullptr);
      }
      BranchPtr(BranchPtr&& other) = default;
      BranchPtr& operator=(BranchPtr&&) = default;
      BranchPtr(BranchPtr& other) = default;

      inline void doClose(jsg::Lock& js) {
        inner->doClose(js);
      }

      inline void doError(jsg::Lock& js, jsg::JsValue reason) {
        inner->doError(js, reason);
      }

      inline void handleData(jsg::Lock& js, ReadResult result) {
        inner->handleData(js, kj::mv(result));
      }

      inline uint hashCode() {
        return kj::hashCode(inner);
      }
      inline bool operator==(const BranchPtr& other) const {
        return inner == other.inner;
      }

     private:
      Branch* inner;
    };

    virtual ~TeeController() noexcept(false) {}

    virtual void addBranch(Branch* branch) = 0;

    virtual void close(jsg::Lock& js) = 0;

    virtual void error(jsg::Lock& js, jsg::JsValue reason) = 0;

    virtual void ensurePulling(jsg::Lock& js) = 0;

    // maybeJs will be nullptr when the isolate lock is not available.
    // If maybeJs is set, any operations pending for the branch will be canceled.
    virtual void removeBranch(Branch* branch, kj::Maybe<jsg::Lock&> maybeJs) = 0;
  };

  // The PipeController simplifies the abstraction between ReadableStreamController
  // and WritableStreamController so that the pipeTo/pipeThrough/tryPipeTo can work
  // without caring about what kind of controller it is working with.
  //
  // A PipeController is obtained from tryPipeLock() as a kj::Ptr and is owned by the
  // readable controller's lock state: it is destroyed when the pipe lock is released.
  // Because kj::Ptr tracks liveness (asserting in debug builds if the target is
  // destroyed while pointers remain), no operation on this interface may release the
  // pipe lock. The pipe machinery must instead drop its kj::Ptr first and then call
  // ReadableStreamController::releasePipeLock() on the source's controller.
  class PipeController: public virtual kj::PtrTarget {
   public:
    virtual ~PipeController() noexcept(false) {}
    virtual bool isClosed() = 0;
    virtual kj::Maybe<jsg::JsValue> tryGetErrored(jsg::Lock& js) = 0;
    virtual void close(jsg::Lock& js) = 0;
    virtual void error(jsg::Lock& js, jsg::JsValue reason) = 0;
    virtual kj::Maybe<kj::Promise<void>> tryPumpTo(kj::Ptr<WritableStreamSink> sink, bool end) = 0;
    virtual jsg::Promise<ReadResult> read(jsg::Lock& js) = 0;
    virtual kj::Ptr<PipeController> getPtr() = 0;
  };

  virtual ~ReadableStreamController() noexcept(false) {}

  virtual void setOwnerRef(kj::Weak<ReadableStream> stream) = 0;

  virtual jsg::Ref<ReadableStream> addRef() = 0;

  // Returns true if the underlying source for this controller is byte-oriented and
  // therefore supports the pull into API. When false, the stream can be used to pass
  // any arbitrary JavaScript value through.
  virtual bool isByteOriented() const = 0;

  // Reads data from the stream. If the stream is byte-oriented, then the ByobOptions can be
  // specified to provide a v8::ArrayBuffer to be filled by the read operation. If the ByobOptions
  // are provided and the stream is not byte-oriented, the operation will return a rejected promise.
  virtual kj::Maybe<jsg::Promise<ReadResult>> read(
      jsg::Lock& js, kj::Maybe<ByobOptions> byobOptions) = 0;

  // Performs a draining read operation that:
  // 1. Drains all currently buffered data from the queue
  // 2. Pumps the controller for synchronously available data (respecting pull promise state)
  // 3. Returns bytes even for value streams (converting ArrayBuffer/ArrayBufferView/string)
  // 4. Has mutual exclusion with regular reads - returns rejected promise if pending regular reads
  // 5. Returns done: true with final data when stream is closing
  //
  // This is a C++ only API (not exposed to JavaScript) intended for optimized pipe operations.
  // Returns kj::none if the stream is locked in a way that prevents the read.
  //
  // The maxRead parameter provides a soft limit on how much data to read. Both the initial
  // buffer drain and subsequent synchronous pump attempts stop when the total bytes read
  // reaches maxRead (after finishing the current item). This prevents unbounded memory
  // accumulation when a fast producer outpaces a slow consumer.
  virtual kj::Maybe<jsg::Promise<DrainingReadResult>> drainingRead(
      jsg::Lock& js, size_t maxRead = kj::maxValue) = 0;

  // The pipeTo implementation fully consumes the stream by directing all of its data at the
  // destination. Controllers should try to be as efficient as possible here. For instance, if
  // a ReadableStreamInternalController is piping to a WritableStreamInternalController, then
  // a more efficient kj pipe should be possible.
  virtual jsg::Promise<void> pipeTo(
      jsg::Lock& js, WritableStreamController& destination, PipeToOptions options) = 0;

  // Indicates that the consumer no longer has any interest in the streams data.
  virtual jsg::Promise<void> cancel(jsg::Lock& js, jsg::Optional<jsg::JsValue> reason) = 0;

  // Branches the ReadableStreamController into two ReadableStream instances that will receive
  // this streams data. The specific details of how the branching occurs is entirely up to the
  // controller implementation.
  virtual Tee tee(jsg::Lock& js) = 0;

  virtual bool isClosedOrErrored() const = 0;

  virtual bool isClosed() const = 0;

  virtual bool isDisturbed() = 0;

  // True if a Reader has been locked to this controller.
  virtual bool isLockedToReader() const = 0;

  // Locks this controller to the given reader, returning true if the lock was successful, or false
  // if the controller was already locked.
  virtual bool lockReader(jsg::Lock& js, kj::Ptr<Reader> reader) = 0;

  // Removes the lock and releases the reader from this controller.
  // maybeJs will be nullptr when the isolate lock is not available.
  // If maybeJs is set, the reader's closed promise will be resolved.
  virtual void releaseReader(kj::Ptr<Reader> reader, kj::Maybe<jsg::Lock&> maybeJs) = 0;

  virtual kj::Maybe<kj::Ptr<PipeController>> tryPipeLock() = 0;

  // Releases the pipe lock acquired via tryPipeLock(), destroying the PipeController.
  // If maybeError is given, the stream is canceled with that reason first (unless it
  // is already closed or errored). A no-op if the stream is not currently pipe-locked,
  // so it is safe to call from multiple cleanup paths.
  //
  // The caller must drop every kj::Ptr<PipeController> it holds *before* calling this;
  // the PipeController's destructor asserts (in debug builds) that no pointers remain.
  //
  // WARNING: When maybeError is given and the stream is JS-backed, the stream's cancel
  // algorithm — arbitrary user JS — runs synchronously before the lock is released.
  // Callers must treat this like any other JS call site: copy any state needed
  // afterwards into locals first, and re-validate (or avoid touching) anything that
  // reentrant JS could have invalidated, including the caller's own `this`.
  virtual void releasePipeLock(jsg::Lock& js, kj::Maybe<jsg::JsValue> maybeError = kj::none) = 0;

  virtual void visitForGc(jsg::GcVisitor& visitor) {};

  // Fully consumes the ReadableStream. If the stream is already locked to a reader or
  // errored, the returned JS promise will reject. If the stream is already closed, the
  // returned JS promise will resolve with a zero-length result. Importantly, this will
  // lock the stream and will fully consume it.
  //
  // limit specifies an upper maximum bound on the number of bytes permitted to be read.
  // The promise will reject if the read will produce more bytes than the limit.
  virtual jsg::Promise<jsg::JsRef<jsg::JsArrayBuffer>> readAllBytes(
      jsg::Lock& js, uint64_t limit) = 0;

  // Fully consumes the ReadableStream. If the stream is already locked to a reader or
  // errored, the returned JS promise will reject. If the stream is already closed, the
  // returned JS promise will resolve with a zero-length result. Importantly, this will
  // lock the stream and will fully consume it.
  //
  // limit specifies an upper maximum bound on the number of bytes permitted to be read.
  // The promise will reject if the read will produce more bytes than the limit.
  virtual jsg::Promise<kj::String> readAllText(jsg::Lock& js, uint64_t limit) = 0;

  virtual kj::Maybe<uint64_t> tryGetLength(StreamEncoding encoding) = 0;

  // Chain-aware variant of tryGetLength(), mirroring ReadableStreamSource. The default maps
  // chains of at most one coding onto the single-encoding overload and answers kj::none for
  // longer chains; the internal controller overrides it to forward the chain to its source.
  virtual kj::Maybe<uint64_t> tryGetLength(kj::ArrayPtr<const StreamEncoding> encodings) {
    if (encodings.size() == 0) {
      return tryGetLength(StreamEncoding::IDENTITY);
    } else if (encodings.size() == 1) {
      return tryGetLength(encodings[0]);
    } else {
      return kj::none;
    }
  }

  virtual void setup(jsg::Lock& js,
      jsg::Optional<UnderlyingSource> maybeUnderlyingSource,
      jsg::Optional<StreamQueuingStrategy> maybeQueuingStrategy) {}

  virtual kj::Promise<DeferredProxy<void>> pumpTo(
      jsg::Lock& js, kj::Own<WritableStreamSink> sink, bool end) = 0;

  // If pumpTo() pumps to a system stream, what is the best encoding for that system stream to
  // use? This is just a hint.
  virtual StreamEncoding getPreferredEncoding() {
    return StreamEncoding::IDENTITY;
  }

  virtual kj::Own<ReadableStreamController> detach(jsg::Lock& js, bool ignoreDisturbed) = 0;

  // Used by sockets to signal that the ReadableStream shouldn't allow reads due to pending
  // closure.
  virtual void setPendingClosure() = 0;

  virtual kj::StringPtr jsgGetMemoryName() const = 0;
  virtual size_t jsgGetMemorySelfSize() const = 0;
  virtual void jsgGetMemoryInfo(jsg::MemoryTracker& tracker) const = 0;
};

kj::Own<ReadableStreamController> newReadableStreamJsController();
kj::Own<ReadableStreamController> newReadableStreamInternalController(
    IoContext& ioContext, kj::Own<ReadableStreamSource> source);

// A WritableStreamController provides the underlying implementation for a WritableStream.
// We will generally have two implementations:
//  * WritableStreamDefaultController
//  * WritableStreamInternalController
//
// The WritableStreamDefaultController is defined by the streams standard and directs all
// of the stream data to JavaScript functions provided by user code.
//
// The WritableStreamInternalController is Workers runtime specific and provides a bridge
// to the existing WritableStreamSink API.
//
// The WritableStreamController instance is meant to be a private member of the WritableStream,
// e.g.
//   class WritableStream {
//   public:
//     // ...
//   private:
//     WritableStreamController controller;
//   };
//
// As such, it exists within the V8 heap  (it's allocated directly as a member of the
// WritableStream) and will always execute within the V8 isolate lock.
//
// The methods here return jsg::Promise rather than kj::Promise because the controller
// operations here do not always require passing through the kj mechanisms or kj event loop.
// Likewise, we do not make use of kj::Exception in these interfaces because the stream
// standard dictates that streams can be canceled/aborted/errored using any arbitrary JavaScript
// value, not just Errors.
class WritableStreamController {
 public:
  // The WritableStreamController::Writer interface is a base for all WritableStream writer
  // implementations and is used solely as a means of attaching a Writer implementation to
  // the internal state of the controller. See the WritableStream::*Writer classes for the
  // full Writer API.
  class Writer: public virtual kj::PtrTarget {
   public:
    // When a Writer is locked to a controller, the controller will attach itself to the writer,
    // passing along the closed and ready promises that will be used to communicate state to the
    // user code.
    //
    // The Writer will hold a reference to the stream that will be cleared when the writer
    // is released or destroyed.
    virtual void attach(jsg::Lock& js,
        jsg::Ref<WritableStream> stream,
        jsg::Promise<void> closedPromise,
        jsg::Promise<void> readyPromise) = 0;

    // When a Writer lock is released, the controller will signal to the writer that is has been
    // detached.
    virtual void detach() = 0;

    // The ready promise can be replaced whenever backpressure is signaled by the underlying
    // controller.
    JSG_NO_JS virtual void replaceReadyPromise(jsg::Lock& js, jsg::Promise<void> readyPromise) = 0;
  };

  // PendingAbort is a GC traced struct. Do not hold it with a kj::Own or
  // kj::Rc as that will cause GC tracing issues. Once traced, the held
  // resolver and reason become weak. Moving the own does not change their
  // status and GC can reclaim them even while the PendingAbort is still
  // alive.
  struct PendingAbort {
    kj::Maybe<jsg::Promise<void>::Resolver> resolver;
    jsg::Promise<void> promise;
    jsg::JsRef<jsg::JsValue> reason;
    bool reject = false;

    PendingAbort(
        jsg::Lock& js, jsg::PromiseResolverPair<void> prp, jsg::JsValue reason, bool reject);

    PendingAbort(jsg::Lock& js, jsg::JsValue reason, bool reject);

    void complete(jsg::Lock& js);

    void fail(jsg::Lock& js, jsg::JsValue reason);

    inline jsg::Promise<void> whenResolved(jsg::Lock& js) {
      return promise.whenResolved(js);
    }

    inline jsg::Promise<void> whenResolved(auto&& func) {
      return promise.whenResolved(kj::fwd(func));
    }

    inline jsg::Promise<void> whenResolved(auto&& func, auto&& errFunc) {
      return promise.whenResolved(kj::fwd(func), kj::fwd(errFunc));
    }

    void visitForGc(jsg::GcVisitor& visitor) {
      visitor.visit(resolver, promise, reason);
    }

    JSG_MEMORY_INFO(PendingAbort) {
      tracker.trackField("resolver", resolver);
      tracker.trackField("promise", promise);
      tracker.trackField("reason", reason);
    }
  };

  virtual ~WritableStreamController() noexcept(false) {}

  virtual void setOwnerRef(kj::Weak<WritableStream> stream) = 0;

  virtual jsg::Ref<WritableStream> addRef() = 0;

  // The controller implementation will determine what kind of JavaScript data
  // it is capable of writing, returning a rejected promise if the written
  // data type is not supported.
  virtual jsg::Promise<void> write(jsg::Lock& js, jsg::Optional<jsg::JsValue> value) = 0;

  // Indicates that no additional data will be written to the controller. All
  // existing pending writes should be allowed to complete.
  virtual jsg::Promise<void> close(jsg::Lock& js, bool markAsHandled = false) = 0;

  // Owner teardown may join a close already queued by JavaScript. Value streams override
  // this to await that close rather than issuing a second public close operation.
  virtual jsg::Promise<void> closeForTeardown(jsg::Lock& js) {
    return close(js);
  }

  // Waits for pending data to be written. The returned promise is resolved when all pending writes
  // have completed.
  virtual jsg::Promise<void> flush(jsg::Lock& js, bool markAsHandled = false) = 0;

  // Immediately interrupts existing pending writes and errors the stream.
  virtual jsg::Promise<void> abort(jsg::Lock& js, jsg::Optional<jsg::JsValue> reason) = 0;

  // The tryPipeFrom attempts to establish a data pipe where source's data
  // is delivered to this WritableStreamController as efficiently as possible.
  virtual kj::Maybe<jsg::Promise<void>> tryPipeFrom(
      jsg::Lock& js, jsg::Ref<ReadableStream> source, PipeToOptions options) = 0;

  // Only byte-oriented WritableStreamController implementations will have a WritableStreamSink
  // that can be detached using removeSink. A nullptr should be returned by any controller that
  // does not support removing the sink. After the WritableStreamSink has been released, all other
  // methods on the controller should fail with an exception as the WritableStreamSink should be
  // the only way to interact with the underlying sink.
  virtual kj::Maybe<kj::Own<WritableStreamSink>> removeSink(jsg::Lock& js) = 0;

  // Detaches the WritableStreamController from its underlying implementation, leaving the
  // writable stream locked and in a state where no further writes can be made.
  virtual void detach(jsg::Lock& js) = 0;

  virtual kj::Maybe<int> getDesiredSize() = 0;

  // True if a Writer has been locked to this controller.
  virtual bool isLockedToWriter() const = 0;

  // Locks this controller to the given writer, returning true if the lock was successful, or false
  // if the controller was already locked.
  virtual bool lockWriter(jsg::Lock& js, kj::Ptr<Writer> writer) = 0;

  // Removes the lock and releases the writer from this controller.
  // maybeJs will be nullptr when the isolate lock is not available.
  // If maybeJs is set, the writer's closed and ready promises will be resolved.
  virtual void releaseWriter(kj::Ptr<Writer> writer, kj::Maybe<jsg::Lock&> maybeJs) = 0;

  virtual kj::Maybe<jsg::JsValue> isErroring(jsg::Lock& js) = 0;

  virtual void visitForGc(jsg::GcVisitor& visitor) {};

  virtual void setup(jsg::Lock& js,
      jsg::Optional<UnderlyingSink> underlyingSink,
      jsg::Optional<StreamQueuingStrategy> queuingStrategy) {}

  virtual bool isClosedOrClosing() = 0;
  virtual bool isErrored() = 0;

  // True is this controller requires ArrayBuffer(Views) to be written to it.
  virtual bool isByteOriented() const = 0;

  // Used by sockets to signal that the WritableStream shouldn't allow writes due to pending
  // closure.
  virtual void setPendingClosure() = 0;

  // For memory tracking
  virtual kj::StringPtr jsgGetMemoryName() const = 0;
  virtual size_t jsgGetMemorySelfSize() const = 0;
  virtual void jsgGetMemoryInfo(jsg::MemoryTracker& info) const = 0;
};

kj::Own<WritableStreamController> newWritableStreamJsController();
kj::Own<WritableStreamController> newWritableStreamInternalController(IoContext& ioContext,
    kj::Own<WritableStreamSink> sink,
    kj::Maybe<kj::Own<ByteStreamObserver>> observer,
    kj::Maybe<uint64_t> maybeHighWaterMark = kj::none,
    kj::Maybe<jsg::Promise<void>> maybeClosureWaitable = kj::none);

struct Unlocked {
  static constexpr kj::StringPtr NAME KJ_UNUSED = "unlocked"_kj;
};
struct Locked {
  static constexpr kj::StringPtr NAME KJ_UNUSED = "locked"_kj;
};

// When a reader is locked to a ReadableStream, a ReaderLock instance
// is used internally to represent the locked state in the ReadableStreamController.
class ReaderLocked {
 public:
  static constexpr kj::StringPtr NAME KJ_UNUSED = "reader-locked"_kj;
  ReaderLocked(kj::Ptr<ReadableStreamController::Reader> reader,
      jsg::Promise<void>::Resolver closedFulfiller,
      kj::Maybe<IoOwn<kj::Canceler>> canceler = kj::none)
      : reader(reader),
        closedFulfiller(kj::mv(closedFulfiller)),
        canceler(kj::mv(canceler)) {}

  ReaderLocked(ReaderLocked&& other)
      : reader(std::exchange(other.reader, kj::none)),
        closedFulfiller(std::exchange(other.closedFulfiller, kj::none)),
        canceler(std::exchange(other.canceler, kj::none)) {}
  ~ReaderLocked() noexcept(false) {
    KJ_IF_SOME(r, reader) {
      r->detach();
    }
  }
  KJ_DISALLOW_COPY(ReaderLocked);

  void visitForGc(jsg::GcVisitor& visitor) {
    visitor.visit(closedFulfiller);
  }

  kj::Ptr<ReadableStreamController::Reader> getReader() {
    return KJ_ASSERT_NONNULL(reader);
  }

  kj::Maybe<jsg::Promise<void>::Resolver>& getClosedFulfiller() {
    return closedFulfiller;
  }

  kj::Maybe<IoOwn<kj::Canceler>>& getCanceler() {
    return canceler;
  }

  void clear() {
    reader = kj::none;
    closedFulfiller = kj::none;
    canceler = kj::none;
  }

  JSG_MEMORY_INFO(ReaderLocked) {
    tracker.trackField("closedFulfiller", closedFulfiller);
    tracker.trackFieldWithSize("IoOwn<kj::Canceler>", sizeof(IoOwn<kj::Canceler>));
  }

 private:
  kj::Maybe<kj::Ptr<ReadableStreamController::Reader>> reader;
  kj::Maybe<jsg::Promise<void>::Resolver> closedFulfiller;
  kj::Maybe<IoOwn<kj::Canceler>> canceler;
};

// When a writer is locked to a WritableStream, a WriterLock instance
// is used internally to represent the locked state in the WritableStreamController.
class WriterLocked {
 public:
  static constexpr kj::StringPtr NAME KJ_UNUSED = "writer-locked"_kj;
  WriterLocked(kj::Ptr<WritableStreamController::Writer> writer,
      jsg::Promise<void>::Resolver closedFulfiller,
      kj::Maybe<jsg::Promise<void>::Resolver> readyFulfiller = kj::none)
      : writer(kj::mv(writer)),
        closedFulfiller(kj::mv(closedFulfiller)),
        readyFulfiller(kj::mv(readyFulfiller)) {}

  WriterLocked(WriterLocked&& other)
      : writer(std::exchange(other.writer, kj::none)),
        closedFulfiller(std::exchange(other.closedFulfiller, kj::none)),
        readyFulfiller(std::exchange(other.readyFulfiller, kj::none)) {}
  ~WriterLocked() noexcept(false) {
    KJ_IF_SOME(w, writer) {
      w->detach();
    }
  }

  void visitForGc(jsg::GcVisitor& visitor) {
    visitor.visit(closedFulfiller, readyFulfiller);
  }

  kj::Ptr<WritableStreamController::Writer> getWriter() {
    return KJ_ASSERT_NONNULL(writer);
  }

  kj::Maybe<jsg::Promise<void>::Resolver>& getClosedFulfiller() {
    return closedFulfiller;
  }

  kj::Maybe<jsg::Promise<void>::Resolver>& getReadyFulfiller() {
    return readyFulfiller;
  }

  void setReadyFulfiller(jsg::Lock& js, jsg::PromiseResolverPair<void>& pair) {
    KJ_IF_SOME(w, writer) {
      readyFulfiller = kj::mv(pair.resolver);
      w->replaceReadyPromise(js, kj::mv(pair.promise));
    }
  }

  void clear() {
    writer = kj::none;
    closedFulfiller = kj::none;
    readyFulfiller = kj::none;
  }

  JSG_MEMORY_INFO(WriterLocked) {
    tracker.trackField("closedFulfiller", closedFulfiller);
    tracker.trackField("readyFulfiller", readyFulfiller);
  }

 private:
  kj::Maybe<kj::Ptr<WritableStreamController::Writer>> writer;
  kj::Maybe<jsg::Promise<void>::Resolver> closedFulfiller;
  kj::Maybe<jsg::Promise<void>::Resolver> readyFulfiller;
};

template <typename T>
void maybeResolvePromise(
    jsg::Lock& js, kj::Maybe<typename jsg::Promise<T>::Resolver>& maybeResolver, T&& t) {
  // Resolving may trigger garbage collection, which can destroy the resolver
  // while we resolving. Doh!
  // Let's not rely on a possibly traced (and therefore weak) reference to the
  // resolver and move it into a local. Here and in the other maybeResolvePromise()
  // overload below and the maybeRejectPromise()
  auto theResolver = kj::mv(maybeResolver);
  // Check before resolving: resolving may re-enter JS and destroy the owner of maybeResolver.
  KJ_DASSERT(maybeResolver == kj::none);
  KJ_IF_SOME(resolver, theResolver) {
    resolver.resolve(js, kj::fwd<T>(t));
  }
}

inline void maybeResolvePromise(
    jsg::Lock& js, kj::Maybe<jsg::Promise<void>::Resolver>& maybeResolver) {
  auto theResolver = kj::mv(maybeResolver);
  KJ_DASSERT(maybeResolver == kj::none);
  KJ_IF_SOME(resolver, theResolver) {
    resolver.resolve(js);
  }
}

template <typename T>
void maybeRejectPromise(jsg::Lock& js,
    kj::Maybe<typename jsg::Promise<T>::Resolver>& maybeResolver,
    jsg::JsValue reason) {
  auto theResolver = kj::mv(maybeResolver);
  KJ_DASSERT(maybeResolver == kj::none);
  KJ_IF_SOME(resolver, theResolver) {
    resolver.reject(js, reason);
  }
}

template <typename T>
jsg::Promise<T> rejectedMaybeHandledPromise(jsg::Lock& js, jsg::JsValue reason, bool handled) {
  auto prp = js.newPromiseAndResolver<T>();
  if (handled) {
    prp.promise.markAsHandled(js);
  }
  prp.resolver.reject(js, reason);
  return kj::mv(prp.promise);
}

// Returns a promise rejected with `reason` for one step of a pipe, marked as handled. The pipe
// machinery consumes every such promise, and the caller learns the outcome from the pipe
// promise, which is settled separately. These promises are often returned already rejected
// from a promise continuation, and V8 attaches the handler that adopts them only in a later
// microtask; left unmarked, they can be reported as unhandled rejections before then.
inline jsg::Promise<void> rejectedPipeStep(jsg::Lock& js, jsg::JsValue reason) {
  return rejectedMaybeHandledPromise<void>(js, reason, true);
}

// Captures the current context's identity for stream objects without retaining a reference that
// could be destroyed from a different thread during garbage collection.
inline kj::Maybe<IoContext::Id> tryGetIoContextId() {
  return IoContext::tryGetCurrentId();
}

// A ReadableStreamSource backed by in-memory data. Unlike newSystemStream() wrapping a
// newMemoryInputStream(), this implementation does NOT support deferred proxying, so the data
// is always consumed before the IoContext goes away and `backing` can be something whose
// lifetime is tied to the IoContext.
//
// The `backing` parameter keeps the underlying memory alive for the lifetime of the stream.
// If not provided, the bytes are copied. The stream is destroyed on the kj event loop, without
// the isolate lock, so dropping `backing` there must be safe: a reference counted object it
// shares with JavaScript-reachable objects needs an atomic count (kj::Arc, not kj::Rc).
//
// Reads and pumps run on the kj event loop without the isolate lock, so `bytes` MUST be
// readable there.  When MPK protects isolate memory, that rules out anything inside the V8
// sandbox -- ArrayBuffer and Blob contents in particular.  Callers holding such data must
// omit `backing` and let this function copy, or copy it themselves beforehand.
//
// TODO(cleanup): It would be nice to eventually have some sort of stronger guarantee when
// deferred proxying can or cannot be used with a stream. Right now it's a bit ad hoc and
// error-prone. It requires the stream impl to keep track of whether it can be deferred-proxied
// or not, but in this case, that may be entirely opaque behind the details of the backing memory
// as is the case with kj::Array<kj::byte> instances that come from the type wrapper system.
kj::Own<ReadableStreamSource> newMemorySource(
    kj::ArrayPtr<const kj::byte> bytes, kj::Maybe<kj::Own<const void>> backing = kj::none);

// Wraps a kj::AsyncInputStream returned from a tee() call to ensure that it translates
// errors into equivalent JS exceptions. Typically this is used when customizing tee() on
// a ReadableStreamSource implementation.
kj::Own<kj::AsyncInputStream> wrapTeeBranch(kj::Own<kj::AsyncInputStream> branch);

}  // namespace workerd::api
