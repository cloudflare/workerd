// Copyright (c) 2017-2022 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#pragma once

#include "common.h"

#include <workerd/util/state-machine.h>

namespace capnp {
class ExplicitEndOutputStream;
}

namespace workerd::api {

class JsWritableStream;

class WritableStreamDefaultWriter: public jsg::Object, public WritableStreamController::Writer {
 public:
  explicit WritableStreamDefaultWriter();

  ~WritableStreamDefaultWriter() noexcept(false) override;

  // JavaScript API

  static jsg::Ref<WritableStreamDefaultWriter> constructor(
      jsg::Lock& js, jsg::Ref<WritableStream> stream);

  jsg::MemoizedIdentity<jsg::Promise<void>>& getClosed();
  jsg::MemoizedIdentity<jsg::Promise<void>>& getReady();
  kj::Maybe<int> getDesiredSize();

  jsg::Promise<void> abort(jsg::Lock& js, jsg::Optional<jsg::JsValue> reason);

  // Closes the stream. All present write requests will complete, but future write requests will
  // be rejected with a TypeError to the effect of "This writable stream has been closed."
  // `reason` will be passed to the underlying sink's close algorithm -- if this writable stream
  // is one side of a transform stream, then its close algorithm causes the transform's readable
  // side to become closed.
  //
  // Note: According to my reading of the Streams spec, if `writer.close()` is called on a
  //   transform stream while the readable side has readable chunks in its queue, those chunks get
  //   lost. This seems like a bug to me. Why would we wait for all present write requests to
  //   complete on this side if we don't care that they're actually read?
  jsg::Promise<void> close(jsg::Lock& js);

  jsg::Promise<void> write(jsg::Lock& js, jsg::Optional<jsg::JsValue> chunk);
  void releaseLock(jsg::Lock& js);

  JSG_RESOURCE_TYPE(WritableStreamDefaultWriter, CompatibilityFlags::Reader flags) {
    if (flags.getJsgPropertyOnPrototypeTemplate()) {
      JSG_READONLY_PROTOTYPE_PROPERTY(closed, getClosed);
      JSG_READONLY_PROTOTYPE_PROPERTY(ready, getReady);
      JSG_READONLY_PROTOTYPE_PROPERTY(desiredSize, getDesiredSize);
    } else {
      JSG_READONLY_INSTANCE_PROPERTY(closed, getClosed);
      JSG_READONLY_INSTANCE_PROPERTY(ready, getReady);
      JSG_READONLY_INSTANCE_PROPERTY(desiredSize, getDesiredSize);
    }
    JSG_METHOD(abort);
    JSG_METHOD(close);
    JSG_METHOD(write);
    JSG_METHOD(releaseLock);

    JSG_TS_OVERRIDE(<W = any> {
      write(chunk?: W): Promise<void>;
    });
  }

  // Internal API

  void attach(jsg::Lock& js,
      jsg::Ref<WritableStream> stream,
      jsg::Promise<void> closedPromise,
      jsg::Promise<void> readyPromise) override;

  void detach() override;

  void lockToStream(jsg::Lock& js, WritableStream& stream);

  void replaceReadyPromise(jsg::Lock& js, jsg::Promise<void> readyPromise) override;

  void visitForMemoryInfo(jsg::MemoryTracker& tracker) const;

  kj::Maybe<jsg::Promise<void>> isReady(jsg::Lock& js);

 private:
  struct Initial {
    static constexpr kj::StringPtr NAME KJ_UNUSED = "initial"_kj;
  };
  // While a Writer is attached to a WritableStream, it holds a strong reference to the
  // WritableStream to prevent it from being GC'ed so long as the Writer is available.
  // Once the writer is closed, released, or GC'ed the reference to the WritableStream
  // is cleared and the WritableStream can be GC'ed if there are no other references to
  // it being held anywhere. If the writer is still attached to the WritableStream when
  // it is destroyed, the WritableStream's reference to the writer is cleared but the
  // WritableStream remains in the "writer locked" state, per the spec.
  struct Attached {
    static constexpr kj::StringPtr NAME KJ_UNUSED = "attached"_kj;
    jsg::Ref<WritableStream> stream;
  };
  // Released: The user explicitly called releaseLock() to detach the writer from the stream.
  // The stream remains usable and can be locked by a new writer.
  struct Released {
    static constexpr kj::StringPtr NAME KJ_UNUSED = "released"_kj;
  };
  // Closed: The underlying stream ended (closed or errored) while the writer was attached.
  // The stream is no longer usable.
  struct Closed {
    static constexpr kj::StringPtr NAME KJ_UNUSED = "closed"_kj;
  };

  // State machine for WritableStreamDefaultWriter:
  //   Initial -> Attached (attach() called)
  //   Attached -> Closed (detach() called when stream closes)
  //   Attached -> Released (releaseLock() called)
  // Closed and Released are terminal states.
  // Initial is not terminal but most methods assert if called in this state.
  using WriterState = StateMachine<TerminalStates<Closed, Released>,
      ActiveState<Attached>,
      Initial,
      Attached,
      Closed,
      Released>;

  WriterState state;

  inline void assertAttachedOrTerminal() const {
    KJ_ASSERT(!state.is<Initial>(), "this writer was never attached");
  }

  kj::Maybe<jsg::MemoizedIdentity<jsg::Promise<void>>> closedPromise;
  kj::Maybe<jsg::MemoizedIdentity<jsg::Promise<void>>> readyPromise;
  kj::Maybe<jsg::Promise<void>> readyPromisePending;

  void visitForGc(jsg::GcVisitor& visitor);
};

class WritableStream: public jsg::Object, public kj::PtrTarget {
 public:
  explicit WritableStream(IoContext& ioContext,
      kj::Own<WritableStreamSink> sink,
      kj::Maybe<kj::Own<ByteStreamObserver>> observer,
      kj::Maybe<uint64_t> maybeHighWaterMark = kj::none,
      kj::Maybe<jsg::Promise<void>> maybeClosureWaitable = kj::none);

  explicit WritableStream(kj::Own<WritableStreamController> controller);
  ~WritableStream() noexcept(false) = default;

  WritableStreamController& getController();

  jsg::Ref<WritableStream> addRef();
  kj::Maybe<jsg::Ref<WritableStream>> tryAddRef(jsg::Lock& js);

  // Remove and return the underlying implementation of this WritableStream. Throw a TypeError if
  // this WritableStream is locked or closed, otherwise this WritableStream becomes immediately
  // locked and closed. If this writable stream is errored, throw the stored error.
  // TODO(cleanup): There are a couple of places where we need to convert to using detach()
  // or the inner removeSink (on WritableStreamController) before we can remove this method.
  virtual KJ_DEPRECATED("Use detach() instead") kj::Own<WritableStreamSink> removeSink(
      jsg::Lock& js);
  virtual void detach(jsg::Lock& js);

  // ---------------------------------------------------------------------------
  // JS interface

  static jsg::Ref<WritableStream> constructor(jsg::Lock& js,
      jsg::Optional<UnderlyingSink> underlyingSink,
      jsg::Optional<StreamQueuingStrategy> queuingStrategy);

  bool isLocked();

  // Errors the stream. All present and future read requests are rejected with a TypeError to the
  // effect of "This writable stream has been requested to abort." `reason` will be passed to the
  // underlying sink's abort algorithm -- if this writable stream is one side of a transform stream,
  // then its abort algorithm causes the transform's readable side to become errored with `reason`.
  jsg::Promise<void> abort(jsg::Lock& js, jsg::Optional<jsg::JsValue> reason);

  jsg::Promise<void> close(jsg::Lock& js);
  jsg::Promise<void> flush(jsg::Lock& js);

  jsg::Ref<WritableStreamDefaultWriter> getWriter(jsg::Lock& js);

  jsg::JsString inspectState(jsg::Lock& js);
  bool inspectExpectsBytes();

  JSG_RESOURCE_TYPE(WritableStream, CompatibilityFlags::Reader flags) {
    if (flags.getJsgPropertyOnPrototypeTemplate()) {
      JSG_READONLY_PROTOTYPE_PROPERTY(locked, isLocked);
    } else {
      JSG_READONLY_INSTANCE_PROPERTY(locked, isLocked);
    }
    JSG_METHOD(abort);
    JSG_METHOD(close);
    JSG_METHOD(getWriter);

    JSG_INSPECT_PROPERTY(state, inspectState);
    JSG_INSPECT_PROPERTY(expectsBytes, inspectExpectsBytes);

    JSG_TS_OVERRIDE(<W = any> {
      getWriter(): WritableStreamDefaultWriter<W>;
    });
  }

  void serialize(jsg::Lock& js, jsg::Serializer& serializer);

  // Deserializes to a JsWritableStream (rather than a jsg::Ref<WritableStream>) so that the
  // received stream is backed by whichever stream implementation this isolate runs: under the
  // typescript_implemented_streams compat flag the result wraps a TypeScript-implemented
  // stream (and is an instance of the global WritableStream class), otherwise a legacy
  // stream exactly as before. Wire-compatible with peers running either implementation.
  static JsWritableStream deserialize(
      jsg::Lock& js, rpc::SerializationTag tag, jsg::Deserializer& deserializer);

  JSG_SERIALIZABLE(rpc::SerializationTag::WRITABLE_STREAM);

  void visitForMemoryInfo(jsg::MemoryTracker& tracker) const;

 private:
  friend class JsWritableStream;
  // Shared setup for the public constructor and the abstraction's internal value streams.
  static jsg::Ref<WritableStream> createJsBacked(jsg::Lock& js,
      jsg::Optional<UnderlyingSink> underlyingSink,
      jsg::Optional<StreamQueuingStrategy> queuingStrategy);

  kj::Own<WritableStreamController> controller;

  void visitForGc(jsg::GcVisitor& visitor);

  template <typename T>
  friend class WritableImpl;
};

// The pieces of a WritableStreamSink wrapped for transfer over capnp RPC (the sending side of
// a WritableStream serialization): `stream` is the capnp-compatible wrapper to hand to the
// ByteStreamFactory, and `completionOrRevoke` must be added as a task on the IoContext (with a
// pending event registered). The promise resolves when the peer drops the stream; if it is
// canceled first (the IoContext ends), the wrapped stream is revoked: pending operations are
// canceled and the sink is dropped.
struct WritableStreamRpcWrapper {
  kj::Own<capnp::ExplicitEndOutputStream> stream;
  kj::Promise<void> completionOrRevoke;
};

// Wrap the given sink for transfer over capnp RPC. Shared by WritableStream::serialize()'s
// native-sink arm and JsWritableStream's TypeScript arm (whose sink dispatches into the
// isolate to drive the TypeScript writer).
WritableStreamRpcWrapper newWritableStreamRpcAdapter(kj::Own<WritableStreamSink> inner);

// Materializes a writable stream received over RPC from its external-table entry: adopts the
// peer's ByteStream, wraps it as a system sink of the declared encoding, and constructs the
// stream through JsWritableStream::create()'s implementation dispatch. Runs during
// RpcDeserializerExternalHandler::prepare() -- before the V8 graph read -- because the
// TypeScript arm of create() executes JavaScript, which the graph read forbids;
// WritableStream::deserialize() then claims the result.
JsWritableStream hydrateRpcWritableStream(
    jsg::Lock& js, IoContext& ioctx, rpc::JsValue::External::WritableStream::Reader reader);

}  // namespace workerd::api
