// Copyright (c) 2017-2022 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#pragma once

#include "common.h"

#include <kj/function.h>
#include <workerd/util/state-machine.h>

namespace workerd::api {

class ReadableStreamDefaultReader;
class ReadableStreamBYOBReader;
class JsReadableStream;
class RpcSerializerExternalHandler;

class ReaderImpl final {
public:
  ReaderImpl(kj::Ptr<ReadableStreamController::Reader> reader);

  ~ReaderImpl() noexcept(false);

  void attach(jsg::Ref<ReadableStream> stream, jsg::Promise<void> closedPromise);

  jsg::Promise<void> cancel(jsg::Lock& js, jsg::Optional<jsg::JsValue> maybeReason);

  void detach();
  void release();

  jsg::MemoizedIdentity<jsg::Promise<void>>& getClosed();

  void lockToStream(jsg::Lock& js, ReadableStream& stream);

  jsg::Promise<ReadResult> read(jsg::Lock& js,
                                 kj::Maybe<ReadableStreamController::ByobOptions> byobOptions);

  void releaseLock(jsg::Lock& js);

  void visitForGc(jsg::GcVisitor& visitor);

  kj::StringPtr jsgGetMemoryName() const;
  size_t jsgGetMemorySelfSize() const;
  void jsgGetMemoryInfo(jsg::MemoryTracker& tracker) const;

private:
  struct Initial {
    static constexpr kj::StringPtr NAME KJ_UNUSED = "initial"_kj;
  };
  // While a Reader is attached to a ReadableStream, it holds a strong reference to the
  // ReadableStream to prevent it from being GC'ed so long as the Reader is available.
  // Once the reader is closed, released, or GC'ed the reference to the ReadableStream
  // is cleared and the ReadableStream can be GC'ed if there are no other references to
  // it being held anywhere. If the reader is still attached to the ReadableStream when
  // it is destroyed, the ReadableStream's reference to the reader is cleared but the
  // ReadableStream remains in the "reader locked" state, per the spec.
  struct Attached {
    static constexpr kj::StringPtr NAME KJ_UNUSED = "attached"_kj;
    jsg::Ref<ReadableStream> stream;
  };
  // Released: The user explicitly called releaseLock() to detach the reader from the stream.
  // The stream remains usable and can be locked by a new reader.
  struct Released {
    static constexpr kj::StringPtr NAME KJ_UNUSED = "released"_kj;
  };
  // Closed: The underlying stream ended (closed or errored) while the reader was attached.
  // The stream is no longer usable.
  struct Closed {
    static constexpr kj::StringPtr NAME KJ_UNUSED = "closed"_kj;
  };

  // State machine for ReaderImpl:
  //   Initial -> Attached (attach() called)
  //   Attached -> Closed (detach() called when stream closes)
  //   Attached -> Released (releaseLock() called)
  // Closed and Released are terminal states.
  // Initial is not terminal but most methods assert if called in this state.
  using ReaderState = StateMachine<TerminalStates<Closed, Released>,
      ActiveState<Attached>,
      Initial,
      Attached,
      Closed,
      Released>;

  kj::Ptr<ReadableStreamController::Reader> reader;

  ReaderState state;

  inline void assertAttachedOrTerminal() const {
    KJ_ASSERT(!state.is<Initial>(), "this reader was never attached");
  }
  kj::Maybe<jsg::MemoizedIdentity<jsg::Promise<void>>> closedPromise;

  friend class ReadableStreamDefaultReader;
  friend class ReadableStreamBYOBReader;
};

class ReadableStreamDefaultReader : public jsg::Object,
                                    public ReadableStreamController::Reader {
public:
  explicit ReadableStreamDefaultReader();

  // JavaScript API

  static jsg::Ref<ReadableStreamDefaultReader> constructor(
      jsg::Lock& js, jsg::Ref<ReadableStream> stream);

  jsg::MemoizedIdentity<jsg::Promise<void>>& getClosed();
  jsg::Promise<void> cancel(jsg::Lock& js, jsg::Optional<jsg::JsValue> reason);
  jsg::Promise<ReadResult> read(jsg::Lock& js);
  void releaseLock(jsg::Lock& js);

  JSG_RESOURCE_TYPE(ReadableStreamDefaultReader, CompatibilityFlags::Reader flags) {
    if (flags.getJsgPropertyOnPrototypeTemplate()) {
      JSG_READONLY_PROTOTYPE_PROPERTY(closed, getClosed);
    } else {
      JSG_READONLY_INSTANCE_PROPERTY(closed, getClosed);
    }
    JSG_METHOD(cancel);
    JSG_METHOD(read);
    JSG_METHOD(releaseLock);

    JSG_TS_OVERRIDE(<R = any> {
      read(): Promise<ReadableStreamReadResult<R>>;
    });
  }

  // Internal API

  void attach(jsg::Ref<ReadableStream> stream, jsg::Promise<void> closedPromise) override;

  void detach() override;
  void release() override;

  void lockToStream(jsg::Lock& js, ReadableStream& stream);

  inline bool isByteOriented() const override { return false; }

  void visitForMemoryInfo(jsg::MemoryTracker& tracker) const {
    tracker.trackField("impl", impl);
  }

private:
  ReaderImpl impl;

  void visitForGc(jsg::GcVisitor& visitor);
};

class ReadableStreamBYOBReader: public jsg::Object,
                                public ReadableStreamController::Reader {
public:
  explicit ReadableStreamBYOBReader();

  // JavaScript API

  static jsg::Ref<ReadableStreamBYOBReader> constructor(
      jsg::Lock& js,
      jsg::Ref<ReadableStream> stream);

  jsg::MemoizedIdentity<jsg::Promise<void>>& getClosed();
  jsg::Promise<void> cancel(jsg::Lock& js, jsg::Optional<jsg::JsValue> reason);

  struct ReadableStreamBYOBReaderReadOptions {
    jsg::Optional<int> min;
    JSG_STRUCT(min);
  };

  jsg::Promise<ReadResult> read(jsg::Lock& js, jsg::JsArrayBufferView byobBuffer,
      jsg::Optional<ReadableStreamBYOBReaderReadOptions> options = kj::none);

  // Non-standard extension so that reads can specify a minimum number of elements to read. It's a
  // struct so that we could eventually add things like timeouts if we need to. Since there's no
  // existing spec that's a leading contender, this is behind a different method name to avoid
  // conflicts with any changes to `read`. Fewer than `minElements` may be returned if EOF is hit
  // or the underlying stream is closed/errors out. In all cases the read result is either
  // {value: theChunk, done: false} or {value: undefined, done: true} as with read.
  // TODO(soon): Like fetch() and Cache.match(), readAtLeast() returns a promise for a V8 object.
  jsg::Promise<ReadResult> readAtLeast(jsg::Lock& js,
                                        int minElements,
                                        jsg::JsArrayBufferView byobBuffer);

  void releaseLock(jsg::Lock& js);

  JSG_RESOURCE_TYPE(ReadableStreamBYOBReader, CompatibilityFlags::Reader flags) {
    if (flags.getJsgPropertyOnPrototypeTemplate()) {
      JSG_READONLY_PROTOTYPE_PROPERTY(closed, getClosed);
    } else {
      JSG_READONLY_INSTANCE_PROPERTY(closed, getClosed);
    }
    JSG_METHOD(cancel);
    JSG_METHOD(read);
    JSG_METHOD(releaseLock);

    // Non-standard extension that should only apply to BYOB byte streams.
    JSG_METHOD(readAtLeast);

    JSG_TS_OVERRIDE(ReadableStreamBYOBReader {
      read<T extends ArrayBufferView>(view: T): Promise<ReadableStreamReadResult<T>>;
      readAtLeast<T extends ArrayBufferView>(minElements: number, view: T): Promise<ReadableStreamReadResult<T>>;
    });
  }

  // Internal API

  void attach(
      jsg::Ref<ReadableStream> stream,
      jsg::Promise<void> closedPromise) override;

  void detach() override;
  void release() override;

  void lockToStream(jsg::Lock& js, ReadableStream& stream);

  inline bool isByteOriented() const override { return true; }

  void visitForMemoryInfo(jsg::MemoryTracker& tracker) const {
    tracker.trackField("impl", impl);
  }

private:
  ReaderImpl impl;

  void visitForGc(jsg::GcVisitor& visitor);
};

// DrainingReader is a C++ only reader (not exposed to JavaScript) that performs
// draining reads. It locks the stream like standard readers but uses drainingRead()
// instead of regular read() to drain all synchronously available data at once.
// This is intended for optimized pipe operations.
//
// Destroying a DrainingReader releases its lock on the stream, which updates state that the
// garbage collector traces, so it must be destroyed under the isolate lock. An owner that may
// drop it without the lock, as pumpTo() does, defers it with jsg::IsolateBase::destroyUnderLock().
class DrainingReader: public ReadableStreamController::Reader {
 public:
  explicit DrainingReader();

  // Factory method to create and lock to a stream. Returns nullptr if stream is locked.
  static kj::Maybe<kj::Own<DrainingReader>> create(jsg::Lock& js, ReadableStream& stream);

  virtual ~DrainingReader() noexcept(false);

  // Performs a draining read, returning all synchronously available data as bytes.
  // The maxRead parameter is a soft limit - see ReadableStreamController::drainingRead.
  jsg::Promise<DrainingReadResult> read(jsg::Lock& js, size_t maxRead = kj::maxValue);

  // Cancels the stream.
  jsg::Promise<void> cancel(jsg::Lock& js, jsg::Optional<jsg::JsValue> maybeReason);

  // Releases the lock on the stream.
  void releaseLock(jsg::Lock& js);

  // Returns whether this reader is still attached to a stream.
  bool isAttached() const;

  // ReadableStreamController::Reader interface
  void attach(jsg::Ref<ReadableStream> stream, jsg::Promise<void> closedPromise) override;
  void detach() override;
  void release() override;
  bool isByteOriented() const override { return false; }

  void visitForGc(jsg::GcVisitor& visitor);

  kj::Ptr<ReadableStreamController::Reader> getPtr() { return addPtrToThis(); }

 private:
  struct Initial {};
  using Attached = jsg::Ref<ReadableStream>;
  struct Released {};

  kj::OneOf<Initial, Attached, StreamStates::Closed, Released> state = Initial();
  kj::Maybe<jsg::MemoizedIdentity<jsg::Promise<void>>> closedPromise;
};

class ReadableStream: public kj::PtrTarget, public jsg::Object {
private:
  friend class JsReadableStream;
  // Shared setup for the public constructor and the abstraction's internal value streams.
  static jsg::Ref<ReadableStream> createJsBacked(jsg::Lock& js,
      jsg::Optional<UnderlyingSource> underlyingSource,
      jsg::Optional<StreamQueuingStrategy> queuingStrategy);

  struct AsyncIteratorState {
    // Empty once return() has taken the reader.
    kj::Maybe<jsg::Ref<ReadableStreamDefaultReader>> reader;
    bool preventCancel;

    void visitForGc(jsg::GcVisitor& visitor) {
      visitor.visit(reader);
    }
  };

  static jsg::Promise<kj::Maybe<jsg::V8Ref<v8::Value>>> nextFunction(
      jsg::Lock& js,
      AsyncIteratorState& state);

  static jsg::Promise<void> returnFunction(
      jsg::Lock& js,
      AsyncIteratorState& state,
      jsg::Optional<jsg::V8Ref<v8::Value>>& value);

public:
  explicit ReadableStream(IoContext& ioContext,
                          kj::Own<ReadableStreamSource> source);

  explicit ReadableStream(kj::Own<ReadableStreamController> controller);

  ReadableStreamController& getController();

  jsg::Ref<ReadableStream> addRef();
  kj::Maybe<jsg::Ref<ReadableStream>> tryAddRef(jsg::Lock& js);

  bool isDisturbed();

  // ---------------------------------------------------------------------------
  // JS interface

  // Creates a new JS-backed ReadableStream using the provided source and strategy.
  // We use v8::Local<v8::Object>'s here instead of jsg structs because we need
  // to preserve the object references within the implementation.
  static jsg::Ref<ReadableStream> constructor(
      jsg::Lock& js,
      jsg::Optional<UnderlyingSource> underlyingSource,
      jsg::Optional<StreamQueuingStrategy> queuingStrategy);

  static jsg::Ref<ReadableStream> from(jsg::Lock& js, jsg::AsyncGenerator<jsg::V8Ref<v8::Value>> generator);

  bool isLocked();

  // Closes the stream. All present and future read requests are fulfilled with successful empty
  // results. `reason` will be passed to the underlying source's cancel algorithm -- if this
  // readable stream is one side of a transform stream, then its cancel algorithm causes the
  // transform's writable side to become errored with `reason`.
  jsg::Promise<void> cancel(jsg::Lock& js, jsg::Optional<jsg::JsValue> reason);

  using Reader = kj::OneOf<jsg::Ref<ReadableStreamDefaultReader>,
                           jsg::Ref<ReadableStreamBYOBReader>>;

  struct GetReaderOptions {
    jsg::Optional<kj::String> mode;  // can be "byob" or undefined

    JSG_STRUCT(mode);

    JSG_STRUCT_TS_OVERRIDE({ mode: "byob" });
    // Intentionally required, so we can use `GetReaderOptions` directly in the
    // `ReadableStream#getReader()` overload.
  };

  Reader getReader(jsg::Lock& js, jsg::Optional<GetReaderOptions> options);

  // Options specifically for the values() function.
  struct ValuesOptions {
    jsg::Optional<bool> preventCancel = false;
    JSG_STRUCT(preventCancel);
  };

  JSG_ASYNC_ITERATOR_WITH_OPTIONS(ReadableStreamAsyncIterator,
                                   values,
                                   jsg::V8Ref<v8::Value>,
                                   AsyncIteratorState,
                                   nextFunction,
                                   returnFunction,
                                   ValuesOptions);
  struct Transform {
    jsg::Ref<ReadableStream> readable;
    jsg::Ref<WritableStream> writable;

    JSG_STRUCT(readable, writable);
    JSG_STRUCT_TS_OVERRIDE(ReadableWritablePair<R = any, W = any> {
      readable: ReadableStream<R>;
      writable: WritableStream<W>;
    });
  };

  jsg::Ref<ReadableStream> pipeThrough(
      jsg::Lock& js,
      Transform transform,
      jsg::Optional<PipeToOptions> options);

  jsg::Promise<void> pipeTo(
      jsg::Lock& js,
      jsg::Ref<WritableStream> destination,
      jsg::Optional<PipeToOptions> options);

  // Locks the stream and returns a pair of two new ReadableStreams, each of which read the same
  // data as this ReadableStream would.
  kj::Array<jsg::Ref<ReadableStream>> tee(jsg::Lock& js);

  jsg::JsString inspectState(jsg::Lock& js);
  bool inspectSupportsBYOB();
  jsg::Optional<uint64_t> inspectLength();

  JSG_RESOURCE_TYPE(ReadableStream, CompatibilityFlags::Reader flags) {
    if (flags.getJsgPropertyOnPrototypeTemplate()) {
      JSG_READONLY_PROTOTYPE_PROPERTY(locked, isLocked);
    } else {
      JSG_READONLY_INSTANCE_PROPERTY(locked, isLocked);
    }
    JSG_METHOD(cancel);
    JSG_METHOD(getReader);
    JSG_METHOD(pipeThrough);
    JSG_METHOD(pipeTo);
    JSG_METHOD(tee);
    JSG_METHOD(values);
    JSG_STATIC_METHOD(from);

    JSG_INSPECT_PROPERTY(state, inspectState);
    JSG_INSPECT_PROPERTY(supportsBYOB, inspectSupportsBYOB);
    JSG_INSPECT_PROPERTY(length, inspectLength);

    JSG_ASYNC_ITERABLE(values);

    if (flags.getJsgPropertyOnPrototypeTemplate()) {
      JSG_TS_DEFINE(interface ReadableStream<R = any> {
        get locked(): boolean;

        cancel(reason?: any): Promise<void>;

        getReader(): ReadableStreamDefaultReader<R>;
        getReader(options: ReadableStreamGetReaderOptions): ReadableStreamBYOBReader;

        pipeThrough<T>(transform: ReadableWritablePair<T, R>, options?: StreamPipeOptions): ReadableStream<T>;
        pipeTo(destination: WritableStream<R>, options?: StreamPipeOptions): Promise<void>;

        tee(): [ReadableStream<R>, ReadableStream<R>];

        values(options?: ReadableStreamValuesOptions): AsyncIterableIterator<R>;
        [Symbol.asyncIterator](options?: ReadableStreamValuesOptions): AsyncIterableIterator<R>;
      });
    } else {
      JSG_TS_DEFINE(interface ReadableStream<R = any> {
        readonly locked: boolean;

        cancel(reason?: any): Promise<void>;

        getReader(): ReadableStreamDefaultReader<R>;
        getReader(options: ReadableStreamGetReaderOptions): ReadableStreamBYOBReader;

        pipeThrough<T>(transform: ReadableWritablePair<T, R>, options?: StreamPipeOptions): ReadableStream<T>;
        pipeTo(destination: WritableStream<R>, options?: StreamPipeOptions): Promise<void>;

        tee(): [ReadableStream<R>, ReadableStream<R>];

        values(options?: ReadableStreamValuesOptions): AsyncIterableIterator<R>;
        [Symbol.asyncIterator](options?: ReadableStreamValuesOptions): AsyncIterableIterator<R>;
      });
    }
    // Replace ReadableStream class with an interface and const, so we can have
    // two constructors with differing type parameters for byte-oriented and
    // value-oriented streams.
    JSG_TS_OVERRIDE(const ReadableStream: {
      prototype: ReadableStream;
      new (underlyingSource: UnderlyingByteSource, strategy?: QueuingStrategy<Uint8Array>): ReadableStream<Uint8Array>;
      new <R = any>(underlyingSource?: UnderlyingSource<R>, strategy?: QueuingStrategy<R>): ReadableStream<R>;
      from<R>(iterable: Iterable<R> | AsyncIterable<R>): ReadableStream<R extends Promise<infer T> ? T : R>;
    });
  }

  // Detaches this ReadableStream from its underlying controller state, returning a
  // new ReadableStream instance that takes over the underlying state. This is used to
  // support the "create a proxy" of a ReadableStream algorithm in the streams spec
  // (see https://streams.spec.whatwg.org/#readablestream-create-a-proxy). In that
  // algorithm, it says to create a proxy of a stream by creating a new TransformStream
  // and piping the original through it. The readable side of the created transform
  // becomes the proxy. That is quite inefficient so instead, we create a new
  // ReadableStream that will take over ownership of the internal state of this one,
  // leaving this ReadableStream locked and disturbed so that it is no longer usable.
  // The name "detach" here is used in the sense of "detaching the internal state".
  jsg::Ref<ReadableStream> detach(jsg::Lock& js, bool ignoreDisturbed=false);

  kj::Maybe<uint64_t> tryGetLength(StreamEncoding encoding);

  // A potentially optimized version of pipe that sends this stream's data to the given
  // sink. The entire stream is consumed. The ReadableStream will be left locked and
  // disturbed and the DeferredProxy returned will take over ownership of the internal
  // state of the readable.
  kj::Promise<DeferredProxy<void>> pumpTo(jsg::Lock& js,
                                          kj::Own<WritableStreamSink> sink,
                                          bool end);

  // Initializes signalling mechanism for EOF detection. Returns a promise that will resolve when
  // EOF is reached.
  //
  // This method should only be called once.
  jsg::Promise<void> onEof(jsg::Lock& js);

  // Used by ReadableStreamInternalController to signal EOF being reached. Can be called even if
  // `onEof` wasn't called.
  void signalEof(jsg::Lock& js);

  void serialize(jsg::Lock& js, jsg::Serializer& serializer);

  // Deserializes to a JsReadableStream (rather than a jsg::Ref<ReadableStream>) so that the
  // received stream is backed by whichever stream implementation this isolate runs: under the
  // typescript_implemented_streams compat flag the result wraps a TypeScript-implemented
  // stream (and is an instance of the global ReadableStream class), otherwise a legacy
  // stream exactly as before. Wire-compatible with peers running either implementation.
  static JsReadableStream deserialize(
      jsg::Lock& js, rpc::SerializationTag tag, jsg::Deserializer& deserializer);

  JSG_SERIALIZABLE(rpc::SerializationTag::READABLE_STREAM);

  void visitForMemoryInfo(jsg::MemoryTracker& tracker) const;

private:
  kj::Own<ReadableStreamController> controller;

  // Used to signal when this ReadableStream reads EOF. This signal is required for TCP sockets.
  kj::Maybe<jsg::PromiseResolverPair<void>> eofResolverPair;

  void visitForGc(jsg::GcVisitor& visitor);
};

struct QueuingStrategyInit {
  double highWaterMark;
  JSG_STRUCT(highWaterMark);
};

using QueuingStrategySizeFunction = jsg::Optional<uint32_t>(jsg::Optional<jsg::JsValue>);

// Utility class defined by the streams spec that uses byteLength to calculate
// backpressure changes.
class ByteLengthQueuingStrategy: public jsg::Object {
public:
  ByteLengthQueuingStrategy(QueuingStrategyInit init) : init(init) {}

  static jsg::Ref<ByteLengthQueuingStrategy> constructor(jsg::Lock& js, QueuingStrategyInit init) {
    return js.alloc<ByteLengthQueuingStrategy>(init);
  }

  double getHighWaterMark() const { return init.highWaterMark; }

  jsg::Function<QueuingStrategySizeFunction> getSize() const { return &size; }

  JSG_RESOURCE_TYPE(ByteLengthQueuingStrategy) {
    JSG_READONLY_PROTOTYPE_PROPERTY(highWaterMark, getHighWaterMark);
    JSG_READONLY_PROTOTYPE_PROPERTY(size, getSize);

    // QueuingStrategy requires the result of the size function to be defined
    JSG_TS_OVERRIDE(implements QueuingStrategy<ArrayBufferView> {
      get size(): (chunk?: any) => number;
    });
  }

private:
  static jsg::Optional<uint32_t> size(jsg::Lock& js, jsg::Optional<jsg::JsValue>);

  QueuingStrategyInit init;
};

// Utility class defined by the streams spec that uses a fixed value of 1 to calculate
// backpressure change
class CountQueuingStrategy: public jsg::Object {
public:
  CountQueuingStrategy(QueuingStrategyInit init) : init(init) {}

  static jsg::Ref<CountQueuingStrategy> constructor(jsg::Lock& js, QueuingStrategyInit init) {
    return js.alloc<CountQueuingStrategy>(init);
  }

  double getHighWaterMark() const { return init.highWaterMark; }

  jsg::Function<QueuingStrategySizeFunction> getSize() const { return &size; }

  JSG_RESOURCE_TYPE(CountQueuingStrategy) {
    JSG_READONLY_PROTOTYPE_PROPERTY(highWaterMark, getHighWaterMark);
    JSG_READONLY_PROTOTYPE_PROPERTY(size, getSize);

    // QueuingStrategy requires the result of the size function to be defined
    JSG_TS_OVERRIDE(implements QueuingStrategy {
      get size(): (chunk?: any) => number;
    });
  }

private:
  static jsg::Optional<uint32_t> size(jsg::Lock& js, jsg::Optional<jsg::JsValue>) {
    return 1;
  }

  QueuingStrategyInit init;
};

// Wraps a ReadableStreamSource so that pumpTo() is never deferred past the IoContext's lifetime.
// Needed for RPC/session-bound sources (e.g. a Socket transferred over RPC), whose backing stream
// disconnects when the IoContext is destroyed (the JsRpcCustomEvent is canceled). See the
// implementation in readable.c++ for details.
kj::Own<ReadableStreamSource> newNoDeferredProxyReadableStream(
    IoContext& context, kj::Own<ReadableStreamSource> inner);

// Resolves the RPC handler backing `serializer`, throwing DOMDataCloneError when there is none
// (structuredClone(), for one, cannot transfer a stream). Both readable-stream serialize arms
// resolve the handler before anything else they need, so an unsupported serialize attempt
// reports this error rather than whichever later requirement happens to fail first -- notably
// IoContext::current(), which is unavailable in global scope.
RpcSerializerExternalHandler& requireReadableStreamRpcSerializer(jsg::Serializer& serializer);

// Builds the wire plumbing for transferring a readable stream over RPC: pushes a ByteStream to
// the peer, writes the external-table entry describing it (encoding plus identity length, when
// known), and returns the local sink the stream's remaining content must be pumped into (ending
// the sink when the stream ends). Shared by ReadableStream::serialize() and JsReadableStream's
// TypeScript arm, which differ only in how the encoding/length are obtained and how the pump is
// driven.
//
// `encodedLength` is the exact remaining byte count in `encoding`, used to size the RPC transport.
// `identityLength` is the remaining decoded byte count advertised to consumers. Pass kj::none for
// either unknown count, not an estimate. Both may be supplied; they must agree for IDENTITY.
// Omitting `identityLength` can leave the decoded length unknown even when `encodedLength` is
// known, so consumers requiring a known length may reject the stream. Incorrect lengths can cause
// stream errors or truncation; this helper does not validate `identityLength` against the content.
kj::Own<WritableStreamSink> newReadableStreamSerializeSink(
    RpcSerializerExternalHandler& externalHandler,
    StreamEncoding encoding,
    kj::Maybe<uint64_t> encodedLength,
    kj::Maybe<uint64_t> identityLength);

// Materializes a readable stream received over RPC from its external-table entry: adopts the
// pushed ByteStream, wraps it as a system stream of the peer's declared encoding (with deferred
// proxying suppressed, since the stream dies with the RPC session's IoContext), and constructs
// the stream through JsReadableStream::create()'s implementation dispatch. Runs during
// RpcDeserializerExternalHandler::prepare() -- before the V8 graph read -- because the
// TypeScript arm of create() executes JavaScript, which the graph read forbids;
// ReadableStream::deserialize() then claims the result.
JsReadableStream hydrateRpcReadableStream(
    jsg::Lock& js, IoContext& ioctx, rpc::JsValue::External::ReadableStream::Reader reader);

}  // namespace workerd::api
