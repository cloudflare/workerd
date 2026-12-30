// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#include <workerd/api/js-streams-bridge.h>
#include <workerd/api/js-writable-stream.h>
#include <workerd/api/streams/standard.h>
#include <workerd/api/worker-rpc.h>
#include <workerd/io/io-context.h>
#include <workerd/jsg/jsg.h>

#include <capnp/compat/byte-stream.h>
#include <kj/common.h>
#include <kj/debug.h>

namespace workerd::api {

namespace {

// The WritableStream constructor stamps the private brand used for no-JS recognition,
// matching isTypeScriptReadableStream(). Proxies do not convey the private-field brand.
bool isTypeScriptWritableStream(jsg::Lock& js, jsg::JsObject obj) {
  if (v8::Local<v8::Value>(obj)->IsProxy()) {
    return false;
  }
  return obj.getPrivate(js, "kWritableStreamBrand"_kj).isTrue();
}

bool getWritableStreamIsLocked(jsg::Lock& js, jsg::JsObject obj) {
  return webstreams::dispatchCall(js, "isWritableStreamLocked", obj).isTrue();
}

bool getWritableStreamIsClosedOrClosing(jsg::Lock& js, jsg::JsObject obj) {
  return webstreams::dispatchCall(js, "isWritableStreamClosedOrClosing", obj).isTrue();
}

// The forcible abort: the TS-side internal abort algorithm (spec WritableStreamAbort
// equivalent), which does not consult the writer lock.
jsg::Promise<void> writableStreamAbort(
    jsg::Lock& js, jsg::JsObject obj, jsg::Optional<jsg::JsValue>& reason) {
  jsg::JsValue result =
      webstreams::dispatchCall(js, "writableStreamAbort", obj, reason.orDefault(js.undefined()));
  // The result must be a promise
  jsg::JsPromise promise = KJ_REQUIRE_NONNULL(JSG_TRY_CAST_PROMISE(result));
  return js.toVoidPromise(promise);
}

// The forcible close: the TS-side internal close algorithm (spec WritableStreamClose
// equivalent), likewise lock-blind. A pending close is awaited; already closed resolves,
// and errored rejects with the stored error.
jsg::Promise<void> writableStreamClose(jsg::Lock& js, jsg::JsObject obj) {
  jsg::JsValue result = webstreams::dispatchCall(js, "writableStreamClose", obj);
  // The result must be a promise
  jsg::JsPromise promise = KJ_REQUIRE_NONNULL(JSG_TRY_CAST_PROMISE(result));
  return js.toVoidPromise(promise);
}

// The forcible flush: resolves once every write queued at call time has completed;
// rejects if the stream is closed/closing (TypeError "This WritableStream has been
// closed.") or errors first. flush is a workerd extension (not in the WHATWG spec); the
// TS side implements it as a positional marker in the controller's write queue,
// mirroring the legacy internal controller's Flush write-event. On a native sink, the
// marker also waits for the Durable Object output gate (WritableStreamNativeSink::flush()).
jsg::Promise<void> writableStreamFlush(jsg::Lock& js, jsg::JsObject obj) {
  jsg::JsValue result = webstreams::dispatchCall(js, "writableStreamFlush", obj);
  // The result must be a promise
  jsg::JsPromise promise = KJ_REQUIRE_NONNULL(JSG_TRY_CAST_PROMISE(result));
  return js.toVoidPromise(promise);
}

void setWritableStreamPendingClosure(jsg::Lock& js, jsg::JsObject obj) {
  // The result is undefined/ignored
  auto res KJ_UNUSED = webstreams::dispatchCall(js, "setWritableStreamPendingClosure", obj);
}

// Permanently neutralizes the stream. Throws (propagated as-is) with the legacy arm's
// exact error behavior: locked / closed-or-closing TypeErrors, or the stored error if
// the stream is errored.
void detachWritableStream(jsg::Lock& js, jsg::JsObject obj) {
  auto res KJ_UNUSED = webstreams::dispatchCall(js, "detachWritableStream", obj);
}

// Convert a write-hook chunk to owned bytes, mirroring the legacy internal controller's
// processChunk (internal.c++): ArrayBuffer / SharedArrayBuffer / ArrayBufferView chunks
// are copied under the isolate lock (the source buffer may be detached, transferred, or
// resized while the write's I/O is in flight), and strings are encoded as UTF-8 (the
// same ergonomic extension the legacy controller applies). Returns kj::none for absent
// or empty chunks -- nothing to write. Throws the legacy byte-types TypeError for
// anything else (on the TS path this rejects the write hook's promise, which errors the
// stream -- a deliberate, flag-guarded delta from the legacy controller, which fails only
// that write. Without spec_compliant_streams, the writer's write() refuses such a chunk
// itself, as the legacy controller does, so it does not get here).
kj::Maybe<kj::Array<kj::byte>> chunkToBytes(jsg::Lock& js, jsg::Optional<jsg::JsValue>& value) {
  KJ_IF_SOME(chunk, value) {
    KJ_IF_SOME(ab, chunk.tryCast<jsg::JsArrayBuffer>()) {
      if (ab.size() > 0) return ab.copy();
      return kj::none;
    } else KJ_IF_SOME(sab, chunk.tryCast<jsg::JsSharedArrayBuffer>()) {
      if (sab.size() > 0) return sab.copy();
      return kj::none;
    } else KJ_IF_SOME(view, chunk.tryCast<jsg::JsArrayBufferView>()) {
      if (view.size() > 0) return jsg::JsBufferSource(view).copy();
      return kj::none;
    } else if (chunk.isString()) {
      auto str = chunk.toString(js);
      if (str.size() == 0) return kj::none;
      return webstreams::stringToBytes(kj::mv(str));
    }
    JSG_FAIL_REQUIRE(TypeError, "This WritableStream only supports writing byte types.");
  }
  return kj::none;
}

// The endpoints of a native+native pipe (WritableStreamNativeSink::pipeFrom), held
// refcounted because the failure path needs them after the pump promise rejects, and an
// abort-signal canceler may destroy the pump at any suspension point.
struct PipeFromState {
  kj::Own<WritableStreamSink> sink;
  kj::Own<ReadableStreamSource> source;

  PipeFromState(kj::Own<WritableStreamSink> sink, kj::Own<ReadableStreamSource> source)
      : sink(kj::mv(sink)),
        source(kj::mv(source)) {}
};

// The pipe's pump. A free-standing coroutine (NOT a capturing lambda) so the state
// reference lives in the coroutine frame across suspension points. This pipe is
// isolate-consumed (the returned promise is awaited by JS), so there is no deferred-proxy
// phase to split off; both pump phases simply run to completion.
kj::Promise<void> pipeFromPump(kj::Rc<PipeFromState> state, EndStream end) {
  auto proxy = co_await state->source->pumpTo(state->sink->getPtr(), end == EndStream::YES);
  co_await kj::mv(proxy.proxyTask);
}

// A WritableStreamSink view of a TypeScript-implemented WritableStream, backing
// JsWritableStream::serialize()'s TypeScript arm: it holds the stream's writer (acquired by
// serialize(), which locks the stream) and dispatches each KJ-side operation into the isolate
// to drive it. This is the counterpart of the legacy WritableStreamJsRpcAdapter
// (streams/writable.c++), expressed as a WritableStreamSink so the WritableStreamRpcAdapter
// revoke machinery is reused through newWritableStreamRpcAdapter(): the adapter's revoke path
// cancels any in-flight operation and drops this sink, and the destructor then schedules the
// writer's abort algorithm (matching the legacy adapter's disconnect semantics). Writes are
// delivered to the stream as ArrayBuffers, like the legacy adapter's.
class TsWriterSink final: public WritableStreamSink {
 public:
  TsWriterSink(IoContext& context, jsg::JsRef<jsg::JsObject> writer)
      : context(context),
        writer(kj::mv(writer)) {}

  ~TsWriterSink() noexcept(false) {
    // If the stream was not explicitly ended and the writer is still held, being dropped
    // (the peer released the stream, or the revoke path canceled it) aborts the writer, so
    // the app's abort algorithm runs. The abort is scheduled as a task -- the destructor
    // cannot enter the isolate synchronously -- and may not run at all if the IoContext is
    // already tearing down; both behaviors match the legacy WritableStreamJsRpcAdapter, as
    // does the inability to convey the peer's actual abort reason.
    if (!ended) {
      KJ_IF_SOME(w, writer) {
        scheduleAbort(kj::mv(w), disconnectedException());
      }
      writer = kj::none;
    }
  }

  kj::Promise<void> write(kj::ArrayPtr<const byte> buffer) override {
    if (writer == kj::none) {
      return KJ_EXCEPTION(FAILED, "Write after stream has been closed.");
    }
    if (buffer == nullptr) return kj::READY_NOW;
    return context.run([weakThis = addWeakToThis(), buffer](Worker::Lock& lock) mutable {
      jsg::Lock& js = lock;
      auto ab = jsg::JsArrayBuffer::create(js, buffer);
      auto& self = KJ_REQUIRE_NONNULL(weakThis.tryGet(), "sink destroyed before write ran");
      return self.context.awaitJs(
          lock, self.invokeWriter(js, "writableStreamWriterWrite"_kj, jsg::JsValue(ab)));
    });
  }

  kj::Promise<void> write(kj::ArrayPtr<const kj::ArrayPtr<const byte>> pieces) override {
    if (writer == kj::none) {
      return KJ_EXCEPTION(FAILED, "Write after stream has been closed.");
    }
    size_t amount = 0;
    for (auto& piece: pieces) {
      amount += piece.size();
    }
    if (amount == 0) return kj::READY_NOW;
    return context.run([weakThis = addWeakToThis(), amount, pieces](Worker::Lock& lock) mutable {
      jsg::Lock& js = lock;
      // The received buffers are only guaranteed to live until the returned promise
      // resolves, but the application may hold the delivered ArrayBuffer longer, so the
      // bytes must be copied into a fresh allocation.
      auto ab = jsg::JsArrayBuffer::create(js, amount);
      auto ptr = ab.asArrayPtr();
      for (auto& piece: pieces) {
        if (piece.size() == 0) continue;
        ptr.write(piece);
      }
      auto& self = KJ_REQUIRE_NONNULL(weakThis.tryGet(), "sink destroyed before write ran");
      return self.context.awaitJs(
          lock, self.invokeWriter(js, "writableStreamWriterWrite"_kj, jsg::JsValue(ab)));
    });
  }

  kj::Promise<void> end() override {
    if (writer == kj::none) {
      return KJ_EXCEPTION(FAILED, "End after stream has been closed.");
    }
    ended = true;
    return context.run([weakThis = addWeakToThis()](Worker::Lock& lock) mutable {
      jsg::Lock& js = lock;
      auto& self = KJ_REQUIRE_NONNULL(weakThis.tryGet(), "sink destroyed before end ran");
      return self.context.awaitJs(lock, self.invokeWriter(js, "writableStreamWriterClose"_kj));
    });
  }

  void abort(kj::Exception reason) override {
    // Reached when the RPC adapter is dropped or revoked without a clean end() (the destructor
    // below covers the remaining case of the sink being dropped directly): forward the reason to
    // the writer's abort algorithm.
    KJ_IF_SOME(w, writer) {
      scheduleAbort(kj::mv(w), kj::mv(reason));
    }
    writer = kj::none;
  }

 private:
  IoContext& context;
  kj::Maybe<jsg::JsRef<jsg::JsObject>> writer;
  bool ended = false;

  // Drive a writer operation through the frozen cppExports internals (never the public
  // writer prototype methods, which are user-patchable: a replaced write/close must not be
  // able to intercept or fake a stream's RPC transfer), returning its (required) promise
  // result.
  jsg::Promise<void> invokeWriter(
      jsg::Lock& js, kj::StringPtr op, kj::Maybe<jsg::JsValue> arg = kj::none) {
    auto& w = KJ_UNWRAP_OR(writer, { kj::throwException(disconnectedException()); });
    auto result = webstreams::dispatchCall(
        js, op, jsg::JsValue(w.getHandle(js)), arg.orDefault(jsg::JsValue(js.undefined())));
    return js.toVoidPromise(KJ_REQUIRE_NONNULL(
        JSG_TRY_CAST_PROMISE(result), "writer operation did not return a promise", op));
  }

  void scheduleAbort(jsg::JsRef<jsg::JsObject> writer, kj::Exception reason) {
    // Once the last IncomingRequest is gone the IoContext can no longer usefully run JavaScript:
    // the task would be queued onto a task set that is already being torn down, so the app's
    // abort algorithm would never observe it. Drop the writer rather than queue unrunnable work.
    if (!context.hasCurrentIncomingRequest()) return;
    context.addTask(
        context.run([writer = kj::mv(writer), reason = kj::mv(reason)](Worker::Lock& lock) mutable {
      jsg::Lock& js = lock;
      auto ex = js.exceptionToJsValue(kj::mv(reason));
      // Same internal-dispatch requirement as invokeWriter above.
      auto result = webstreams::dispatchCall(js, "writableStreamWriterAbort",
          jsg::JsValue(writer.getHandle(js)), jsg::JsValue(ex.getHandle(js)));
      auto promise = js.toVoidPromise(KJ_REQUIRE_NONNULL(
          JSG_TRY_CAST_PROMISE(result), "writableStreamWriterAbort did not return a promise"));
      return IoContext::current().awaitJs(lock, kj::mv(promise));
    }));
  }

  static kj::Exception disconnectedException() {
    return JSG_KJ_EXCEPTION(DISCONNECTED, Error,
        "WritableStream received over RPC was disconnected because the remote execution context "
        "has ended.");
  }
};

}  // namespace

JsWritableStream::JsWritableStream(jsg::Ref<WritableStream> stream)
    : impl(Impl{
        .stream = StreamImpl(kj::mv(stream)),
      }) {}

JsWritableStream::JsWritableStream(jsg::Lock&, jsg::JsRef<jsg::JsObject> obj)
    : impl(Impl{.stream = kj::mv(obj)}) {}

JsWritableStream JsWritableStream::create(jsg::Lock& js,
    IoContext& ioContext,
    kj::Own<WritableStreamSink> sink,
    kj::Maybe<kj::Own<ByteStreamObserver>> observer,
    kj::Maybe<uint64_t> maybeHighWaterMark,
    kj::Maybe<jsg::Promise<void>> maybeClosureWaitable) {
  if (isTypeScriptStreamsEnabled(js)) {
    // TypeScript-implemented streams: wrap the native sink in a WritableStreamNativeSink
    // -- whose instances are born carrying the kNativeSink marker (JSG_PRIVATE_SYMBOL)
    // that the TypeScript WritableStream constructor detects -- and construct the
    // TypeScript stream over it via the createNativeWritableStream factory exposed
    // through the bootstrap's cpp_exports module. The factory (rather than the raw
    // constructor) is used so the backpressure strategy policy (byte-based sizing when a
    // highWaterMark is configured) lives with the TypeScript implementation.
    auto& handler = KJ_ASSERT_NONNULL(js.tryGetTypeHandler<jsg::Ref<WritableStreamNativeSink>>());
    auto sinkObj = jsg::JsValue(handler.wrap(js,
        js.alloc<WritableStreamNativeSink>(
            ioContext, kj::mv(sink), kj::mv(observer), kj::mv(maybeClosureWaitable))));
    jsg::JsValue stream = [&]() -> jsg::JsValue {
      KJ_IF_SOME(highWaterMark, maybeHighWaterMark) {
        return webstreams::dispatchCall(
            js, "createNativeWritableStream", sinkObj, js.num(static_cast<double>(highWaterMark)));
      }
      return webstreams::dispatchCall(js, "createNativeWritableStream", sinkObj);
    }();
    auto obj = KJ_REQUIRE_NONNULL(JSG_TRY_CAST_OBJECT(stream));
    return JsWritableStream(js, obj.addRef(js));
  }
  return JsWritableStream(js.alloc<WritableStream>(
      ioContext, kj::mv(sink), kj::mv(observer), maybeHighWaterMark, kj::mv(maybeClosureWaitable)));
}

JsWritableStream JsWritableStream::fromWrite(jsg::Lock& js,
    kj::Function<jsg::Promise<void>(jsg::Lock&, jsg::JsValue)> write,
    kj::Function<jsg::Promise<void>(jsg::Lock&)> close) {
  if (!isTypeScriptStreamsEnabled(js)) {
    UnderlyingSink underlyingSink;
    underlyingSink.close = [close = kj::mv(close)](jsg::Lock& js) mutable { return close(js); };
    underlyingSink.write = [write = kj::mv(write)](jsg::Lock& js, jsg::JsValue chunk,
                               UnderlyingSink::Controller) mutable { return write(js, chunk); };
    return JsWritableStream(WritableStream::createJsBacked(js, kj::mv(underlyingSink), kj::none));
  }

  // TypeScript arm
  auto tsWrite = js.wrapPromiseReturningFunction(js.v8Context(),
      [write = kj::mv(write)](jsg::Lock& js,
          const v8::FunctionCallbackInfo<v8::Value>& info) mutable -> jsg::Promise<jsg::Value> {
    return write(js, jsg::JsValue(info[0])).then(js, [](jsg::Lock& js) {
      return js.v8Ref<v8::Value>(js.v8Undefined());
    });
  });

  auto tsClose = js.wrapPromiseReturningFunction(js.v8Context(),
      [close = kj::mv(close)](jsg::Lock& js,
          const v8::FunctionCallbackInfo<v8::Value>&) mutable -> jsg::Promise<jsg::Value> {
    return close(js).then(js, [](jsg::Lock& js) { return js.v8Ref<v8::Value>(js.v8Undefined()); });
  });
  auto stream = webstreams::dispatchCall(
      js, "createInternalWritableStream", jsg::JsValue(tsWrite), jsg::JsValue(tsClose));
  return JsWritableStream(js, KJ_REQUIRE_NONNULL(JSG_TRY_CAST_OBJECT(stream)).addRef(js));
}

JsWritableStream JsWritableStream::addRef(jsg::Lock& js) {
  KJ_IF_SOME(i, impl) {
    KJ_SWITCH_ONEOF(i.stream) {
      KJ_CASE_ONEOF(stream, jsg::Ref<WritableStream>) {
        return JsWritableStream(Impl{
          .stream = StreamImpl(stream.addRef()),
        });
      }
      KJ_CASE_ONEOF(obj, jsg::JsRef<jsg::JsObject>) {
        return JsWritableStream(Impl{
          .stream = StreamImpl(obj.addRef(js)),
        });
      }
    }
    KJ_UNREACHABLE;
  }
  // addRef() of a null stream is a null stream.
  return JsWritableStream();
}

bool JsWritableStream::isNull() const {
  return impl == kj::none;
}

bool JsWritableStream::isLocked(jsg::Lock& js) {
  KJ_IF_SOME(i, impl) {
    KJ_SWITCH_ONEOF(i.stream) {
      KJ_CASE_ONEOF(stream, jsg::Ref<WritableStream>) {
        return stream->isLocked();
      }
      KJ_CASE_ONEOF(obj, jsg::JsRef<jsg::JsObject>) {
        if (js.isJavascriptExecutionDisallowed()) {
          // Asking the TypeScript side would execute JS, which is forbidden here. TS-backed
          // streams reachable in a no-JS scope are hydration-fresh (see the fuller reasoning
          // at JsReadableStream::isDisturbed()); fresh streams are unlocked by construction.
          return false;
        }
        return getWritableStreamIsLocked(js, obj.getHandle(js));
      }
    }
    KJ_UNREACHABLE;
  }
  return false;
}

bool JsWritableStream::isClosedOrClosing(jsg::Lock& js) {
  KJ_IF_SOME(i, impl) {
    KJ_SWITCH_ONEOF(i.stream) {
      KJ_CASE_ONEOF(stream, jsg::Ref<WritableStream>) {
        return stream->getController().isClosedOrClosing();
      }
      KJ_CASE_ONEOF(obj, jsg::JsRef<jsg::JsObject>) {
        // NOTE: deliberate (flag-guarded) delta from the legacy arm's heuristic: a pending
        // flush does not count as "closing" on the TS path (the legacy internal controller's
        // queue.back().isCloseOrFlush() quirk treats it as such). See the hook's doc comment
        // in writable.ts.
        return getWritableStreamIsClosedOrClosing(js, obj.getHandle(js));
      }
    }
    KJ_UNREACHABLE;
  }
  return false;
}

jsg::Promise<void> JsWritableStream::flush(jsg::Lock& js) {
  auto& i = KJ_ASSERT_NONNULL(impl, "flush() called on a null JsWritableStream");
  KJ_SWITCH_ONEOF(i.stream) {
    KJ_CASE_ONEOF(stream, jsg::Ref<WritableStream>) {
      // WritableStream::flush() itself performs the writer-lock check, rejecting with the
      // exact user-visible TypeError text when locked.
      return stream->flush(js);
    }
    KJ_CASE_ONEOF(obj, jsg::JsRef<jsg::JsObject>) {
      // Composed lock-checked flush: the isLocked query plus the forcible flush hook.
      // Semantically identical to the C++ arm's check-then-act (single-threaded under the
      // isolate lock; no interleaving hazard). The rejection text is user-visible and must
      // match WritableStream::flush() exactly.
      auto handle = obj.getHandle(js);
      if (getWritableStreamIsLocked(js, handle)) {
        return js.rejectedPromise<void>(
            js.typeError("This WritableStream is currently locked to a writer."_kj));
      }
      return writableStreamFlush(js, handle);
    }
  }
  KJ_UNREACHABLE;
}

jsg::Promise<void> JsWritableStream::forceFlush(jsg::Lock& js) {
  auto& i = KJ_ASSERT_NONNULL(impl, "forceFlush() called on a null JsWritableStream");
  KJ_SWITCH_ONEOF(i.stream) {
    KJ_CASE_ONEOF(stream, jsg::Ref<WritableStream>) {
      // Going through the controller (rather than WritableStream::flush()) deliberately
      // bypasses the "is locked to a writer" check.
      return stream->getController().flush(js);
    }
    KJ_CASE_ONEOF(obj, jsg::JsRef<jsg::JsObject>) {
      return writableStreamFlush(js, obj.getHandle(js));
    }
  }
  KJ_UNREACHABLE;
}

jsg::Promise<void> JsWritableStream::forceAbort(jsg::Lock& js, jsg::Optional<jsg::JsValue> reason) {
  KJ_IF_SOME(i, impl) {
    KJ_SWITCH_ONEOF(i.stream) {
      KJ_CASE_ONEOF(stream, jsg::Ref<WritableStream>) {
        // Going through the controller (rather than WritableStream::abort()) deliberately
        // bypasses the "is locked to a writer" check: this aborts the stream out from under any
        // writer.
        return stream->getController().abort(js, kj::mv(reason));
      }
      KJ_CASE_ONEOF(obj, jsg::JsRef<jsg::JsObject>) {
        // The TS-side internal abort algorithm is likewise lock-blind.
        return writableStreamAbort(js, obj.getHandle(js), reason);
      }
    }
    KJ_UNREACHABLE;
  }
  // Force-aborting a null stream is a no-op.
  return js.resolvedPromise();
}

jsg::Promise<void> JsWritableStream::forceClose(jsg::Lock& js) {
  auto& i = KJ_ASSERT_NONNULL(impl, "forceClose() called on a null JsWritableStream");
  KJ_SWITCH_ONEOF(i.stream) {
    KJ_CASE_ONEOF(stream, jsg::Ref<WritableStream>) {
      // Going through the controller (rather than WritableStream::close()) deliberately
      // bypasses the "is locked to a writer" check.
      return stream->getController().closeForTeardown(js);
    }
    KJ_CASE_ONEOF(obj, jsg::JsRef<jsg::JsObject>) {
      // The TS-side internal close algorithm is likewise lock-blind.
      return writableStreamClose(js, obj.getHandle(js));
    }
  }
  KJ_UNREACHABLE;
}

void JsWritableStream::setPendingClosure(jsg::Lock& js) {
  KJ_IF_SOME(i, impl) {
    KJ_SWITCH_ONEOF(i.stream) {
      KJ_CASE_ONEOF(stream, jsg::Ref<WritableStream>) {
        stream->getController().setPendingClosure();
      }
      KJ_CASE_ONEOF(obj, jsg::JsRef<jsg::JsObject>) {
        setWritableStreamPendingClosure(js, obj.getHandle(js));
      }
    }
  }
}

void JsWritableStream::detach(jsg::Lock& js) {
  auto& i = KJ_ASSERT_NONNULL(impl, "detach() called on a null JsWritableStream");
  KJ_SWITCH_ONEOF(i.stream) {
    KJ_CASE_ONEOF(stream, jsg::Ref<WritableStream>) {
      stream->detach(js);
    }
    KJ_CASE_ONEOF(obj, jsg::JsRef<jsg::JsObject>) {
      // The hook throws (locked / closed / stored error) exactly as the legacy arm does;
      // the exception propagates as-is.
      detachWritableStream(js, obj.getHandle(js));
    }
  }
}

jsg::Promise<void> JsWritableStream::writeForTest(jsg::Lock& js, jsg::JsValue chunk) {
  auto& i = KJ_ASSERT_NONNULL(impl, "writeForTest() called on a null JsWritableStream");
  KJ_SWITCH_ONEOF(i.stream) {
    KJ_CASE_ONEOF(stream, jsg::Ref<WritableStream>) {
      return stream->getController().write(js, chunk);
    }
    KJ_CASE_ONEOF(obj, jsg::JsRef<jsg::JsObject>) {
      // The legacy arm writes with no writer at all. Here a writer is acquired, written to
      // and released through the internal algorithms. The release is the spec's, which
      // leaves queued and in-flight writes to proceed to the sink (only the writer's own
      // promises detach), unlike the public releaseLock() under legacy_streams, which
      // cancels queued writes as the legacy writer does.
      auto writer = KJ_REQUIRE_NONNULL(JSG_TRY_CAST_OBJECT(webstreams::dispatchCall(
                                           js, "acquireWritableStreamWriter", obj.getHandle(js))),
          "acquireWritableStreamWriter did not return an object");
      auto writeResult =
          webstreams::dispatchCall(js, "writableStreamWriterWrite", jsg::JsValue(writer), chunk);
      auto promise =
          js.toPromise(v8::Local<v8::Value>(KJ_REQUIRE_NONNULL(JSG_TRY_CAST_PROMISE(writeResult),
              "writableStreamWriterWrite did not return a promise")));
      auto released KJ_UNUSED =
          webstreams::dispatchCall(js, "writableStreamWriterRelease", jsg::JsValue(writer));
      return promise.then(js, [](jsg::Lock& js, jsg::Value) {});
    }
  }
  KJ_UNREACHABLE;
}

void JsWritableStream::serialize(jsg::Lock& js, jsg::Serializer& serializer) {
  auto& i = KJ_ASSERT_NONNULL(impl, "serialize() called on a null JsWritableStream");
  KJ_SWITCH_ONEOF(i.stream) {
    KJ_CASE_ONEOF(stream, jsg::Ref<WritableStream>) {
      stream->serialize(js, serializer);
    }
    KJ_CASE_ONEOF(obj, jsg::JsRef<jsg::JsObject>) {
      // Mirrors WritableStream::serialize()'s JavaScript-backed arm (streams/writable.c++):
      // the peer's bytes are driven through the stream's writer, always in IDENTITY encoding.
      // (Like that arm, this could someday learn to extract a wrapped native sink and
      // transfer it encoding-aware; see the detach extension hook.)
      auto& handler = JSG_REQUIRE_NONNULL(serializer.getExternalHandler(), DOMDataCloneError,
          "WritableStream can only be serialized for RPC.");
      auto externalHandler = dynamic_cast<RpcSerializerExternalHandler*>(&handler);
      JSG_REQUIRE(externalHandler != nullptr, DOMDataCloneError,
          "WritableStream can only be serialized for RPC.");

      IoContext& ioctx = IoContext::current();

      // Destination setup can fail synchronously. Resolve it before acquiring a writer changes
      // the source stream.
      externalHandler->resolveDestinationAndGetSpanParents();

      // NOTE: We're counting on writer acquisition to check that the stream is not locked
      // and other common checks. It's important we don't modify the WritableStream before
      // this call. Acquisition goes through the frozen cppExports internals -- NOT the
      // public getWriter, which is user-patchable and must not be able to fake the
      // transfer -- with the public method's exact semantics (same constructor path,
      // including the locked TypeError).
      auto writerValue =
          webstreams::dispatchCall(js, "acquireWritableStreamWriter", obj.getHandle(js));
      auto writerObj = KJ_REQUIRE_NONNULL(
          JSG_TRY_CAST_OBJECT(writerValue), "acquireWritableStreamWriter did not return an object");

      auto wrapper =
          newWritableStreamRpcAdapter(kj::heap<TsWriterSink>(ioctx, jsg::JsRef(js, writerObj)));

      // Make sure this stream will be revoked if the IoContext ends.
      ioctx.addTask(wrapper.completionOrRevoke.attach(ioctx.registerPendingEvent()));

      auto capnpStream = ioctx.getByteStreamFactory().kjToCapnp(kj::mv(wrapper.stream));

      externalHandler->write(
          [capnpStream = kj::mv(capnpStream)](rpc::JsValue::External::Builder builder) mutable {
        auto ws = builder.initWritableStream();
        ws.setByteStream(kj::mv(capnpStream));
        ws.setEncoding(StreamEncoding::IDENTITY);
      });
    }
  }
}

void JsWritableStream::visitForGc(jsg::GcVisitor& visitor) {
  KJ_IF_SOME(i, impl) {
    KJ_SWITCH_ONEOF(i.stream) {
      KJ_CASE_ONEOF(stream, jsg::Ref<WritableStream>) {
        visitor.visit(stream);
      }
      KJ_CASE_ONEOF(obj, jsg::JsRef<jsg::JsObject>) {
        visitor.visit(obj);
      }
    }
  }
}

void JsWritableStream::visitForMemoryInfo(jsg::MemoryTracker& tracker) const {
  KJ_IF_SOME(i, impl) {
    KJ_SWITCH_ONEOF(i.stream) {
      KJ_CASE_ONEOF(stream, jsg::Ref<WritableStream>) {
        tracker.trackField("stream", stream);
      }
      KJ_CASE_ONEOF(obj, jsg::JsRef<jsg::JsObject>) {
        // TODO(streams-ts): track the JS object's memory once TS-backed streams are supported.
        // (jsg::JsRef does not satisfy the MemoryRetainer concept, so it can't be passed to
        // trackField() directly.)
      }
    }
  }
}

kj::Maybe<JsWritableStream> JsWritableStream::tryUnwrapTs(
    jsg::Lock& js, v8::Local<v8::Value> handle) {
  // Without the flag there is no TypeScript implementation (and no bootstrap export to
  // ask), so nothing can match. This also keeps the flag-off unwrap path allocation- and
  // JS-call-free.
  if (!isTypeScriptStreamsEnabled(js)) {
    return kj::none;
  }
  KJ_IF_SOME(obj, JSG_TRY_CAST_OBJECT(jsg::JsValue(handle))) {
    if (isTypeScriptWritableStream(js, obj)) {
      return JsWritableStream(js, obj.addRef(js));
    }
  }
  return kj::none;
}

kj::Maybe<jsg::Ref<WritableStream>> JsWritableStream::tryGetLegacy(jsg::Lock& js) {
  KJ_IF_SOME(i, impl) {
    KJ_SWITCH_ONEOF(i.stream) {
      KJ_CASE_ONEOF(stream, jsg::Ref<WritableStream>) {
        return stream.addRef();
      }
      KJ_CASE_ONEOF(obj, jsg::JsRef<jsg::JsObject>) {
        return kj::none;
      }
    }
    KJ_UNREACHABLE;
  }
  // A null stream is backed by neither arm.
  return kj::none;
}

kj::Maybe<jsg::JsObject> JsWritableStream::tryGetTs(jsg::Lock& js) {
  KJ_IF_SOME(i, impl) {
    KJ_SWITCH_ONEOF(i.stream) {
      KJ_CASE_ONEOF(stream, jsg::Ref<WritableStream>) {
        return kj::none;
      }
      KJ_CASE_ONEOF(obj, jsg::JsRef<jsg::JsObject>) {
        return obj.getHandle(js);
      }
    }
    KJ_UNREACHABLE;
  }
  // A null stream is backed by neither arm.
  return kj::none;
}

void JsReadableWritablePair::visitForGc(jsg::GcVisitor& visitor) {
  visitor.visit(readable, writable);
}

void JsReadableWritablePair::visitForMemoryInfo(jsg::MemoryTracker& tracker) const {
  readable.visitForMemoryInfo(tracker);
  writable.visitForMemoryInfo(tracker);
}

// =======================================================================================
// WritableStreamNativeSink

WritableStreamNativeSink::WritableStreamNativeSink(IoContext& ioContext,
    kj::Own<WritableStreamSink> sink,
    kj::Maybe<kj::Own<ByteStreamObserver>> observer,
    kj::Maybe<jsg::Promise<void>> maybeClosureWaitable)
    : state(Active{.sink = ioContext.addObject(kj::mv(sink)),
        .canceler = ioContext.addObject(kj::heap<kj::Canceler>())}),
      observer(kj::mv(observer)),
      maybeClosureWaitable(kj::mv(maybeClosureWaitable)) {}

jsg::Promise<void> WritableStreamNativeSink::write(
    jsg::Lock& js, jsg::Optional<jsg::JsValue> chunk) {
  // Defensive: the TS machinery serializes sink operations (at most one write or close in
  // flight), so a concurrent write is a contract violation and must fail loudly.
  JSG_REQUIRE(!writeInFlight, TypeError, "write() is already in flight.");

  KJ_IF_SOME(active, state) {
    KJ_IF_SOME(data, chunkToBytes(js, chunk)) {
      size_t len = data.size();
      auto& ioContext = IoContext::current();

      // Fast path: complete the write synchronously when the sink can accept the bytes
      // immediately, settling the hook's promise without an event-loop round trip.
      // Requires ALL of:
      // - A non-empty chunk.
      // - We are not running in an actor. An actor's output gate must serialize with
      //   writes, and there is no synchronous way to check that the gate is open
      //   (waitForOutputLocksIfNecessary() returns a promise for every actor).
      //
      // The legacy controller's queue-empty condition holds here by construction: the
      // writeInFlight guard above plus the TS machinery's own serialization mean no other
      // sink operation can be outstanding. Backpressure accounting lives in the TS
      // machinery and is driven by this hook promise's settlement, so a synchronously
      // resolved promise is spec-normal.
      if (len > 0 && ioContext.getActor() == kj::none) {
        bool syncSuccess = false;
        KJ_TRY {
          syncSuccess = active.sink->tryWriteSync(data.asPtr());
        }
        KJ_CATCH(exception) {
          // tryWriteSync() may throw when a synchronous write is possible but fails.
          // Handle it exactly like the asynchronous catch_ below: the sink is no longer
          // usable; reject the hook's promise so the TS machinery errors the stream.
          state = kj::none;
          return js.rejectedPromise<void>(
              jsg::JsValue(js.exceptionToJs(kj::mv(exception)).getHandle(js)));
        }
        if (syncSuccess) {
          // The write completed synchronously, so there is no in-flight window: no
          // writeInFlight to track and no deferred abort() release to settle. We still
          // inform the observer that a chunk passed through.
          KJ_IF_SOME(o, observer) {
            o->onChunkEnqueued(len);
            o->onChunkDequeued(len);
          }
          return js.resolvedPromise();
        }
      }

      // Durable Object output gate: the write's bytes must not become externally
      // observable while an output lock is pending, exactly like the legacy internal
      // controller, which stores an output lock with every queued write event and awaits
      // it before touching the sink. The sink reference taken here stays valid for the
      // whole wait+write window: writeInFlight defers any abort() release to the write's
      // settlement, detach() cancels the wrapped wait+write before it releases the sink,
      // and pipeFrom() refuses to move the sink while it is set. The write's I/O runs
      // outside the isolate lock; the copied bytes ride the promise.
      //
      // Dereferencing the IoOwns throws when called from another request: the write is
      // started before it is marked in flight (and counted by the observer), so a write
      // that never started leaves no flag behind.
      auto& sink = *active.sink;
      auto& canceler = *active.canceler;
      kj::Promise<void> promise = nullptr;
      KJ_IF_SOME(lock, ioContext.waitForOutputLocksIfNecessary()) {
        promise = lock.then([weakSink = sink.addWeak(), data = kj::mv(data)]() mutable {
          return KJ_REQUIRE_NONNULL(weakSink.tryGet(), "sink released before write ran")
              .write(data.asPtr())
              .attach(kj::mv(data));
        });
      } else {
        promise = sink.write(data.asPtr()).attach(kj::mv(data));
      }
      promise = canceler.wrap(kj::mv(promise));
      KJ_IF_SOME(o, observer) {
        o->onChunkEnqueued(len);
      }
      writeInFlight = true;
      return ioContext
          .awaitIo(js, kj::mv(promise), [self = JSG_THIS, len](jsg::Lock& js) mutable {
        self->writeInFlight = false;
        KJ_IF_SOME(o, self->observer) {
          o->onChunkDequeued(len);
        }
        if (self->pendingAbort) {
          // abort() arrived while the write was in flight: complete the deferred release.
          self->pendingAbort = false;
          self->state = kj::none;
        }
      }).catch_(js, [self = JSG_THIS, len](jsg::Lock& js, jsg::Value exception) mutable {
        // The write failed; the sink is no longer usable. Rethrow to reject the write
        // hook's promise -- the TS machinery errors the stream.
        self->writeInFlight = false;
        self->pendingAbort = false;
        KJ_IF_SOME(o, self->observer) {
          o->onChunkDequeued(len);
        }
        self->state = kj::none;
        js.throwException(kj::mv(exception));
      });
    }
    // Nothing to write (an absent, undefined, or empty chunk resolves without touching
    // the sink -- matching the legacy controller).
    return js.resolvedPromise();
  }

  // The sink was already released (aborted, closed, or consumed by pipeFrom). The TS
  // machinery stops dispatching once it observes those transitions; tolerate defensively.
  return js.resolvedPromise();
}

jsg::Promise<void> WritableStreamNativeSink::close(jsg::Lock& js) {
  // Defensive: the TS machinery serializes sink operations.
  JSG_REQUIRE(!writeInFlight, TypeError, "close() while a write is in flight.");

  KJ_IF_SOME(waitable, maybeClosureWaitable) {
    // Closing is gated on the waitable (e.g. a Socket's `opened` promise). Consume it:
    // the TS machinery calls close at most once.
    auto promise = kj::mv(waitable);
    maybeClosureWaitable = kj::none;
    return promise.then(js, [self = JSG_THIS](jsg::Lock& js) mutable {
      return self->closeImpl(js);
    }, [self = JSG_THIS](jsg::Lock& js, jsg::Value exception) mutable {
      // Legacy quirk (WritableStreamInternalController::close): a rejected
      // closure waitable resolves the close WITHOUT ending the sink -- the failure is
      // reported through the owning object's own promises (e.g. Socket.closed/opened)
      // instead. Release the sink; it will never be driven again.
      self->state = kj::none;
      return js.resolvedPromise();
    });
  }
  return closeImpl(js);
}

jsg::Promise<void> WritableStreamNativeSink::closeImpl(jsg::Lock& js) {
  KJ_IF_SOME(active, state) {
    auto& ioContext = IoContext::current();
    // Durable Object output gate: like the legacy controller's queued Close event, the
    // sink must not be ended while an output lock is pending. The sink reference stays
    // valid across the wait: the TS machinery serializes sink operations, abort() only
    // releases the sink itself, and pipeFrom() -- the one path that could move the sink
    // out from under this wait -- rejects while closeInFlight is set.
    closeInFlight = true;
    kj::Promise<void> endPromise = nullptr;
    KJ_IF_SOME(lock, ioContext.waitForOutputLocksIfNecessary()) {
      endPromise = lock.then([weakSink = active.sink->addWeak()]() {
        return KJ_REQUIRE_NONNULL(weakSink.tryGet(), "sink released before end ran").end();
      });
    } else {
      endPromise = active.sink->end();
    }
    return ioContext
        .awaitIo(js, kj::mv(endPromise), [self = JSG_THIS](jsg::Lock& js) mutable {
      self->closeInFlight = false;
      self->state = kj::none;
    }).catch_(js, [self = JSG_THIS](jsg::Lock& js, jsg::Value exception) mutable {
      // The end failed; the sink is no longer usable either way.
      self->closeInFlight = false;
      self->state = kj::none;
      js.throwException(kj::mv(exception));
    });
  }
  // Already released (an abort raced ahead, or a repeated close); nothing to end.
  return js.resolvedPromise();
}

jsg::Optional<jsg::Promise<void>> WritableStreamNativeSink::flush(jsg::Lock& js) {
  // The wait touches neither the sink nor the in-flight flags, so a pipeFrom() that moves
  // the sink, or an abort() or detach() during the wait, leaves it valid. The latter two
  // reject the flush through the TS queue, which then ignores the wait's settlement.
  auto& ioContext = IoContext::current();
  KJ_IF_SOME(lock, ioContext.waitForOutputLocksIfNecessary()) {
    return ioContext.awaitIo(js, kj::mv(lock));
  }
  return kj::none;
}

jsg::Promise<void> WritableStreamNativeSink::abort(
    jsg::Lock& js, jsg::Optional<jsg::JsValue> reason) {
  if ((state == kj::none && pipeCanceler == kj::none) || pendingAbort) return js.resolvedPromise();

  // Exception conversion reads user properties and may reenter abort(), detach(), or pipeFrom().
  kj::Exception exception = [&]() {
    KJ_IF_SOME(r, reason) {
      return js.exceptionToKj(r);
    }
    return JSG_KJ_EXCEPTION(DISCONNECTED, Error, "This WritableStream was aborted.");
  }();
  if (pendingAbort) return js.resolvedPromise();

  KJ_IF_SOME(active, state) {
    active.sink->abort(exception.clone());
    if (writeInFlight) {
      // A write's I/O is in flight; releasing the sink now would destroy it out from
      // under its own write. Defer the release to the write's settlement.
      pendingAbort = true;
    } else {
      state = kj::none;
    }
  }
  KJ_IF_SOME(canceler, pipeCanceler) {
    // pipeFrom() moved the sink into a pipe, which this aborts like the legacy controller's
    // abort does: the pipe's shutdown aborts the sink, cancels the source, and rejects the
    // pipe with the reason.
    canceler->cancel(kj::mv(exception));
  }
  // Aborting an already-released sink is otherwise a no-op.
  return js.resolvedPromise();
}

jsg::JsValue WritableStreamNativeSink::detach(jsg::Lock& js) {
  // The legacy controller's detach destroys its Writable, whose canceler rejects the
  // in-flight write with this exception; the write's rejection then rejects every queued
  // write with the same JS error.
  auto exception = KJ_EXCEPTION(DISCONNECTED, "operation canceled");
  KJ_IF_SOME(active, state) {
    // releaseLock() does not wait for pending writes, so a write can genuinely be in flight
    // here. Cancel its I/O: the connection now belongs to the takeover. The write hook's
    // promise rejects later, when the stream is already closed and ignores it.
    active.canceler->cancel(exception);
  }
  state = kj::none;
  pendingAbort = false;
  // The stream is permanently locked after detach, so close() can never be dispatched
  // again; drop the closure waitable's promise ref eagerly.
  maybeClosureWaitable = kj::none;
  return jsg::JsValue(js.exceptionToJs(kj::mv(exception)).getHandle(js));
}

jsg::Promise<void> WritableStreamNativeSink::pipeFrom(
    jsg::Lock& js, jsg::JsObject sourceObj, jsg::JsObject optionsObj) {
  // The TS pipeTo dispatch extracted both endpoints before calling (extraction only
  // checks the lock), so a released sink here means the stream was already closed or
  // aborted out from under the pipe.
  auto& active = JSG_REQUIRE_NONNULL(state, TypeError, "This WritableStream has been closed.");
  // The TS pipe dispatch routes destinations with a write or close queued or in flight to
  // the JS pump before extracting, so these are unreachable through pipeTo; they keep the
  // sink's lifetime preconditions self-contained (the in-flight write or end() references
  // the sink this call would move into the pump).
  JSG_REQUIRE(!writeInFlight, TypeError, "pipeFrom() while a write is in flight.");
  JSG_REQUIRE(!closeInFlight, TypeError, "pipeFrom() while a close() is in flight.");

  // The TS dispatch converted and validated the options BEFORE extraction (spec getter
  // order, spec error text), so these are side-effect-free reads of plain data
  // properties, and the signal check below is defense-in-depth. The dispatch currently
  // routes any pipe with a prevent* option to the JS pump (extraction cannot honor
  // post-pipe endpoint usability), so the prevent* values here are false today; the
  // handling below is kept as the intended fast-path semantics should the dispatch gate
  // ever widen (see the TODO(streams-ts) at the dispatch).
  bool preventAbort = optionsObj.get(js, "preventAbort"_kj).isTrue();
  bool preventCancel = optionsObj.get(js, "preventCancel"_kj).isTrue();
  bool preventClose = optionsObj.get(js, "preventClose"_kj).isTrue();
  auto signalValue = optionsObj.get(js, "signal"_kj);
  kj::Maybe<JsAbortSignal> maybeSignal;
  if (!signalValue.isUndefined()) {
    maybeSignal = JSG_REQUIRE_NONNULL(JsAbortSignal::tryUnwrap(js, signalValue), TypeError,
        "options.signal must be an AbortSignal");
  }

  // Unwrap the extracted source and release it for the pump (any stashed bytes are folded
  // in ahead of the source by releaseForPump itself).
  auto& sourceHandler =
      KJ_ASSERT_NONNULL(js.tryGetTypeHandler<jsg::Ref<ReadableStreamNativeSource>>());
  auto source = JSG_REQUIRE_NONNULL(sourceHandler.tryUnwrap(js, jsg::JsValue(sourceObj)), TypeError,
      "pipeFrom() requires a native ReadableStream source");
  auto releasedSource = source->releaseForPump(js);

  // Consume the sink: after extraction the TS stream is permanently locked and no further
  // hooks will be dispatched; the pipe owns both endpoints outright.
  auto sink = kj::Own<WritableStreamSink>(kj::mv(active.sink));
  state = kj::none;

  // A pre-aborted signal short-circuits: perform the option-gated shutdown and reject
  // with the signal's reason.
  KJ_IF_SOME(signal, maybeSignal) {
    if (signal.getAborted(js)) {
      auto reason = signal.getReason(js);
      auto exception = js.exceptionToKj(reason);
      if (!preventAbort) sink->abort(exception.clone());
      if (!preventCancel) releasedSource->cancel(kj::mv(exception));
      return js.rejectedPromise<void>(reason);
    }
  }

  auto pipeState = kj::rc<PipeFromState>(kj::mv(sink), kj::mv(releasedSource));
  // Durable Object output gate: like the legacy controller's queued Pipe event, the pump
  // must not start while an output lock is pending. The lock is consulted once, at pipe
  // start, matching the legacy event's single wait. The pump coroutine must be CREATED
  // inside the continuation -- KJ coroutines run eagerly, so a pre-created pump would
  // progress regardless of what its promise is chained behind.
  auto end = preventClose ? EndStream::NO : EndStream::YES;
  kj::Promise<void> pump = nullptr;
  KJ_IF_SOME(lock, IoContext::current().waitForOutputLocksIfNecessary()) {
    pump = lock.then([pipeState = pipeState.addRef(), end]() mutable {
      return pipeFromPump(kj::mv(pipeState), end);
    });
  } else {
    pump = pipeFromPump(pipeState.addRef(), end);
  }
  KJ_IF_SOME(signal, maybeSignal) {
    // The canceler destroys the pump at its suspension point when the signal fires; the
    // shutdown continuation below is attached OUTSIDE the wrap, so it still runs and
    // performs the option-gated teardown with the signal's exception.
    pump = signal.wrap(js, kj::mv(pump));
  }
  // abort() cancels the pump the same way, for example when a Socket closes while it is
  // being piped to.
  auto& ioContext = IoContext::current();
  pump = pipeCanceler.emplace(ioContext.addObject(kj::heap<kj::Canceler>()))->wrap(kj::mv(pump));
  pump = pump.catch_([pipeState = kj::mv(pipeState), preventAbort, preventCancel](
                         kj::Exception&& exception) mutable -> kj::Promise<void> {
    // Option-gated shutdown, mirroring the TS pump's error actions: abort the destination
    // unless prevented; cancel the source unless prevented.
    if (!preventAbort) pipeState->sink->abort(exception.clone());
    if (!preventCancel) pipeState->source->cancel(exception.clone());
    return kj::mv(exception);
  });
  return ioContext.awaitIo(js, kj::mv(pump), [signal = kj::mv(maybeSignal)](jsg::Lock& js) {
    // The signal ref (if any) rides here only to keep its canceler alive for the pump's
    // duration.
  });
}

void WritableStreamNativeSink::visitForGc(jsg::GcVisitor& visitor) {
  visitor.visit(maybeClosureWaitable);
}

void WritableStreamNativeSink::visitForMemoryInfo(jsg::MemoryTracker& tracker) const {
  // The sink and observer are KJ-owned; there is no JS-heap-proportional state to report
  // beyond the object itself.
}

}  // namespace workerd::api
