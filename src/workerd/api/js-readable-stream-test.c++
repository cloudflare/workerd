// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#include <workerd/api/blob.h>
#include <workerd/api/js-readable-stream.h>
#include <workerd/api/js-streams-bridge.h>
#include <workerd/api/js-writable-stream.h>
#include <workerd/api/per-isolate-bootstrap.h>
#include <workerd/api/worker-rpc.h>
#include <workerd/io/external-pusher.h>
#include <workerd/jsg/script.h>
#include <workerd/tests/test-fixture.h>
#include <workerd/util/autogate.h>
#include <workerd/util/strong-bool.h>

#include <capnp/message.h>
#include <capnp/serialize.h>
#include <kj/encoding.h>
#include <kj/test.h>
#include <kj/thread.h>

namespace workerd::api {
namespace {

constexpr uint64_t kLimit = 1024 * 1024;
constexpr kj::StringPtr kData = "hello world"_kj;

// The user-visible message produced when consuming an already-consumed stream. This must match
// the message historically produced by the Body mixin exactly.
constexpr kj::StringPtr kBodyUsedError =
    "Body has already been used. It can only be used once. Use tee() first if you need to "
    "read it twice."_kj;

// A ReadableStreamSource serving fixed content with a known length.
class ContentSource final: public ReadableStreamSource {
 public:
  ContentSource(kj::StringPtr data): data(data) {}

  kj::Promise<size_t> tryRead(void* buffer, size_t minBytes, size_t maxBytes) override {
    auto amount = kj::min(maxBytes, data.size() - offset);
    kj::arrayPtr(static_cast<kj::byte*>(buffer), amount)
        .write(data.slice(offset, offset + amount).asBytes());
    offset += amount;
    return amount;
  }

  kj::Maybe<uint64_t> tryGetLength(StreamEncoding encoding) override {
    if (encoding == StreamEncoding::IDENTITY) {
      return data.size() - offset;
    }
    return kj::none;
  }

 private:
  kj::StringPtr data;
  size_t offset = 0;
};

// A ContentSource variant that additionally serves reads synchronously via tryReadSync(),
// recording how each read was served so tests can assert which path ran.
class SyncContentSource final: public ReadableStreamSource {
 public:
  struct Counters {
    size_t syncReads = 0;
    size_t asyncReads = 0;
  };

  SyncContentSource(kj::StringPtr data, Counters& counters): data(data), counters(counters) {}

  kj::Promise<size_t> tryRead(void* buffer, size_t minBytes, size_t maxBytes) override {
    ++counters.asyncReads;
    return serve(kj::arrayPtr(static_cast<kj::byte*>(buffer), maxBytes));
  }

  kj::Maybe<size_t> tryReadSync(kj::ArrayPtr<kj::byte> buffer, size_t minBytes) override {
    ++counters.syncReads;
    return serve(buffer);
  }

  kj::Maybe<uint64_t> tryGetLength(StreamEncoding encoding) override {
    if (encoding == StreamEncoding::IDENTITY) {
      return data.size() - offset;
    }
    return kj::none;
  }

 private:
  kj::StringPtr data;
  Counters& counters;
  size_t offset = 0;

  size_t serve(kj::ArrayPtr<kj::byte> dest) {
    auto amount = kj::min(dest.size(), data.size() - offset);
    dest.write(data.slice(offset, offset + amount).asBytes());
    offset += amount;
    return amount;
  }
};

// A source whose synchronous read path throws while the asynchronous path reports EOF:
// exercises the pull fast path's error handling in the gated variant without affecting
// the ungated one.
class SyncThrowingSource final: public ReadableStreamSource {
 public:
  kj::Promise<size_t> tryRead(void* buffer, size_t minBytes, size_t maxBytes) override {
    return static_cast<size_t>(0);
  }

  kj::Maybe<size_t> tryReadSync(kj::ArrayPtr<kj::byte> buffer, size_t minBytes) override {
    kj::throwException(KJ_EXCEPTION(FAILED, "jsg.Error: sync read failed"));
  }

  kj::Maybe<uint64_t> tryGetLength(StreamEncoding encoding) override {
    return kj::none;
  }
};

// A WritableStreamSink accumulating written bytes into externally-owned state.
class CollectingSink final: public WritableStreamSink {
 public:
  CollectingSink(kj::Vector<kj::byte>& data, bool& ended): data(data), ended(ended) {}

  kj::Promise<void> write(kj::ArrayPtr<const kj::byte> buffer) override {
    data.addAll(buffer);
    return kj::READY_NOW;
  }

  kj::Promise<void> write(kj::ArrayPtr<const kj::ArrayPtr<const kj::byte>> pieces) override {
    for (auto& piece: pieces) {
      data.addAll(piece);
    }
    return kj::READY_NOW;
  }

  kj::Promise<void> end() override {
    ended = true;
    return kj::READY_NOW;
  }

  void abort(kj::Exception reason) override {}

 private:
  kj::Vector<kj::byte>& data;
  bool& ended;
};

struct StallingSinkCalls {
  uint writes = 0;
  bool ended = false;
  bool aborted = false;
  // Completes the latest write; it stops waiting if the write's promise is dropped.
  kj::Maybe<kj::Own<kj::PromiseFulfiller<void>>> pendingWrite;
};

// A sink whose writes stay pending until the test completes them, recording every call. Like a sink
// backed by external I/O (see system-streams.c++), it holds a pending event while a write is
// outstanding, so that the IoContext does not take the stalled write for a hang.
class StallingSink final: public WritableStreamSink {
 public:
  StallingSink(StallingSinkCalls& calls, IoContext& context): calls(calls), context(context) {}

  kj::Promise<void> write(kj::ArrayPtr<const kj::byte> buffer) override {
    return stall();
  }

  kj::Promise<void> write(kj::ArrayPtr<const kj::ArrayPtr<const kj::byte>> pieces) override {
    return stall();
  }

  kj::Promise<void> end() override {
    calls.ended = true;
    return kj::READY_NOW;
  }

  void abort(kj::Exception reason) override {
    calls.aborted = true;
  }

 private:
  StallingSinkCalls& calls;
  IoContext& context;

  kj::Promise<void> stall() {
    ++calls.writes;
    auto paf = kj::newPromiseAndFulfiller<void>();
    calls.pendingWrite = kj::mv(paf.fulfiller);
    return paf.promise.attach(context.registerPendingEvent());
  }
};

// A sink whose writes succeed and which reports a disconnection with `reason` once `disconnect`
// resolves.
class DisconnectableSink final: public WritableStreamSink {
 public:
  DisconnectableSink(kj::Promise<void> disconnect, kj::Exception reason)
      : disconnect(disconnect.fork()),
        reason(kj::mv(reason)) {}

  kj::Promise<void> write(kj::ArrayPtr<const kj::byte> buffer) override {
    return kj::READY_NOW;
  }

  kj::Promise<void> write(kj::ArrayPtr<const kj::ArrayPtr<const kj::byte>> pieces) override {
    return kj::READY_NOW;
  }

  kj::Promise<void> end() override {
    return kj::READY_NOW;
  }

  void abort(kj::Exception reason) override {}

  kj::Promise<kj::Exception> whenWriteDisconnected() override {
    return disconnect.addBranch().then(
        [reason = reason.clone()]() mutable { return kj::mv(reason); });
  }

 private:
  kj::ForkedPromise<void> disconnect;
  kj::Exception reason;
};

// A sink whose writes fail with `reason`.
class FailingSink final: public WritableStreamSink {
 public:
  explicit FailingSink(kj::Exception reason): reason(kj::mv(reason)) {}

  kj::Promise<void> write(kj::ArrayPtr<const kj::byte> buffer) override {
    return reason.clone();
  }

  kj::Promise<void> write(kj::ArrayPtr<const kj::ArrayPtr<const kj::byte>> pieces) override {
    return reason.clone();
  }

  kj::Promise<void> end() override {
    return reason.clone();
  }

  void abort(kj::Exception reason) override {
    KJ_FAIL_EXPECT("aborted a sink that had already failed", reason);
  }

 private:
  kj::Exception reason;
};

// A sink whose first write stays pending until another thread opens the gate.
class GatedSink final: public WritableStreamSink {
 public:
  explicit GatedSink(kj::Promise<void> gate): gate(kj::mv(gate)) {}

  kj::Promise<void> write(kj::ArrayPtr<const kj::byte> buffer) override {
    return kj::mv(gate);
  }

  kj::Promise<void> write(kj::ArrayPtr<const kj::ArrayPtr<const kj::byte>> pieces) override {
    return kj::mv(gate);
  }

  kj::Promise<void> end() override {
    return kj::READY_NOW;
  }

  void abort(kj::Exception reason) override {}

 private:
  kj::Promise<void> gate;
};

KJ_TEST("JsReadableStream null state") {
  TestFixture testFixture;
  testFixture.runInIoContext([](const TestFixture::Environment& env) {
    auto& js = env.js;

    JsReadableStream stream;
    KJ_EXPECT(stream.isNull());
    KJ_EXPECT(!stream.isBufferBacked());
    KJ_EXPECT(!stream.isDisturbed(js));
    KJ_EXPECT(!stream.isLocked(js));
    KJ_EXPECT(stream.tryGetLength(js) == kj::none);
    KJ_EXPECT(stream.tryClone(js) == kj::none);
    KJ_EXPECT(stream.addRef(js).isNull());
  });
}

KJ_TEST("JsReadableStream null stream consumption yields empty results") {
  TestFixture testFixture;
  testFixture.runInIoContext([](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto& js = env.js;

    JsReadableStream stream;
    auto promise = stream.text(js, kLimit)
                       .then(js,
                           [](jsg::Lock& js, kj::String text) {
      KJ_EXPECT(text == ""_kj);
      return JsReadableStream().arrayBuffer(js, kLimit);
    })
                       .then(js,
                           [](jsg::Lock& js, jsg::JsRef<jsg::JsArrayBuffer> buffer) {
      KJ_EXPECT(buffer.getHandle(js).size() == 0);
      return JsReadableStream().bytes(js, kLimit);
    })
                       .then(js, [](jsg::Lock& js, jsg::JsRef<jsg::JsUint8Array> bytes) {
      KJ_EXPECT(bytes.getHandle(js).size() == 0);
      return JsReadableStream().blob(js, kLimit, kj::str("text/plain"));
    }).then(js, [](jsg::Lock& js, jsg::Ref<Blob> blob) {
      KJ_EXPECT(blob->getSize() == 0);
      KJ_EXPECT(blob->getType() == "text/plain"_kj);
    });
    return env.context.awaitJs(js, kj::mv(promise));
  });
}

KJ_TEST("JsReadableStream null stream json() rejects like parsing an empty string") {
  TestFixture testFixture;
  testFixture.runInIoContext([](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto& js = env.js;

    JsReadableStream stream;
    auto promise = stream.json(js, kLimit).then(js, [](jsg::Lock& js, jsg::JsRef<jsg::JsValue>) {
      KJ_FAIL_REQUIRE("expected json() on a null stream to reject");
    }, [](jsg::Lock& js, jsg::Value exception) {
      auto e = js.exceptionToKj(kj::mv(exception));
      KJ_EXPECT(e.getDescription().contains("SyntaxError"), e.getDescription());
    });
    return env.context.awaitJs(js, kj::mv(promise));
  });
}

KJ_TEST("JsReadableStream buffer-backed stream") {
  TestFixture testFixture;
  testFixture.runInIoContext([](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto& js = env.js;

    JsReadableStream stream(js, kj::str(kData));
    KJ_EXPECT(!stream.isNull());
    KJ_EXPECT(stream.isBufferBacked());
    KJ_EXPECT(!stream.isDisturbed(js));
    KJ_EXPECT(!stream.isLocked(js));
    KJ_EXPECT(KJ_ASSERT_NONNULL(stream.tryGetLength(js)) == kData.size());

    auto promise = stream.text(js, kLimit).then(js, JSG_VISITABLE_LAMBDA((stream = kj::mv(stream)), (stream), (jsg::Lock& js, kj::String text) {
      KJ_EXPECT(text == kData);
      // Consumption leaves the underlying stream disturbed...
      KJ_EXPECT(stream.isDisturbed(js));
      // ...but the JsReadableStream remains buffer-backed and therefore rewindable.
      KJ_EXPECT(stream.isBufferBacked());
    }));
    return env.context.awaitJs(js, kj::mv(promise));
  });
}

KJ_TEST("JsReadableStream consuming twice rejects with the historical Body error") {
  // The C++ streams' error, so not under the @all-autogates variant's TS_WEB_STREAMS.
  TestFixture testFixture({.excludedFromAllAutogates = kj::arr(util::AutogateKey::TS_WEB_STREAMS)});
  testFixture.runInIoContext([](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto& js = env.js;

    JsReadableStream stream(js, kj::str(kData));
    auto promise = stream.text(js, kLimit)
                       .then(js,
                           JSG_VISITABLE_LAMBDA((stream = kj::mv(stream)), (stream),
                               (jsg::Lock& js, kj::String) { return stream.text(js, kLimit); }))
                       .then(js, [](jsg::Lock& js, kj::String) {
      KJ_FAIL_REQUIRE("expected second consumption to reject");
    }, [](jsg::Lock& js, jsg::Value exception) {
      auto e = js.exceptionToKj(kj::mv(exception));
      KJ_EXPECT(
          e.getDescription() == kj::str("jsg.TypeError: ", kBodyUsedError), e.getDescription());
    });
    return env.context.awaitJs(js, kj::mv(promise));
  });
}

KJ_TEST("JsReadableStream consumption helpers return stream content") {
  TestFixture testFixture;
  testFixture.runInIoContext([](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto& js = env.js;

    JsReadableStream forArrayBuffer(js, kj::str(kData));
    JsReadableStream forBytes(js, kj::str(kData));
    auto promise = forArrayBuffer.arrayBuffer(js, kLimit)
                       .then(js,
                           JSG_VISITABLE_LAMBDA((forBytes = kj::mv(forBytes)), (forBytes),
                               (jsg::Lock& js, jsg::JsRef<jsg::JsArrayBuffer> buffer) {
                                 auto handle = buffer.getHandle(js);
                                 KJ_EXPECT(handle.asArrayPtr() == kData.asBytes());
                                 return forBytes.bytes(js, kLimit);
                               }))
                       .then(js, [](jsg::Lock& js, jsg::JsRef<jsg::JsUint8Array> bytes) {
      KJ_EXPECT(bytes.getHandle(js).size() == kData.size());
    });
    return env.context.awaitJs(js, kj::mv(promise));
  });
}

KJ_TEST("JsReadableStream blob carries the given content type") {
  TestFixture testFixture;
  testFixture.runInIoContext([](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto& js = env.js;

    JsReadableStream stream(js, kj::str(kData));
    auto promise = stream.blob(js, kLimit, kj::str("text/plain;charset=UTF-8"))
                       .then(js, [](jsg::Lock& js, jsg::Ref<Blob> blob) {
      KJ_EXPECT(blob->getSize() == int(kData.size()));
      KJ_EXPECT(blob->getType() == "text/plain;charset=UTF-8"_kj);
    });
    return env.context.awaitJs(js, kj::mv(promise));
  });
}

KJ_TEST("JsReadableStream json parses stream content") {
  TestFixture testFixture;
  testFixture.runInIoContext([](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto& js = env.js;

    JsReadableStream stream(js, kj::str("{\"hello\":\"world\"}"));
    auto promise =
        stream.json(js, kLimit).then(js, [](jsg::Lock& js, jsg::JsRef<jsg::JsValue> value) {
      KJ_EXPECT(value.getHandle(js).isObject());
    });
    return env.context.awaitJs(js, kj::mv(promise));
  });
}

KJ_TEST("JsReadableStream addRef shares the underlying stream") {
  TestFixture testFixture;
  testFixture.runInIoContext([](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto& js = env.js;

    JsReadableStream stream(js, kj::str(kData));
    auto ref = stream.addRef(js);
    KJ_EXPECT(ref.isBufferBacked());
    KJ_EXPECT(!ref.isDisturbed(js));

    // Consuming through the addRef disturbs the original: both wrap the same stream.
    auto promise = ref.text(js, kLimit).then(js, JSG_VISITABLE_LAMBDA((stream = kj::mv(stream)), (stream), (jsg::Lock& js, kj::String text) {
      KJ_EXPECT(text == kData);
      KJ_EXPECT(stream.isDisturbed(js));
    }));
    return env.context.awaitJs(js, kj::mv(promise));
  });
}

KJ_TEST("JsReadableStream tryClone rewinds a consumed buffer-backed stream") {
  TestFixture testFixture;
  testFixture.runInIoContext([](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto& js = env.js;

    JsReadableStream stream(js, kj::str(kData));
    auto promise =
        stream.text(js, kLimit)
            .then(js,
                JSG_VISITABLE_LAMBDA((stream = kj::mv(stream)), (stream),
                    (jsg::Lock& js, kj::String) {
                      KJ_EXPECT(stream.isDisturbed(js));
                      // The clone is a fresh, independent, rewindable stream over the same bytes, even though
                      // the original has already been consumed. This is the property fetch() redirect handling
                      // relies upon.
                      auto clone = KJ_ASSERT_NONNULL(stream.tryClone(js));
                      KJ_EXPECT(clone.isBufferBacked());
                      KJ_EXPECT(!clone.isDisturbed(js));
                      return clone.text(js, kLimit);
                    }))
            .then(js, [](jsg::Lock& js, kj::String text) { KJ_EXPECT(text == kData); });
    return env.context.awaitJs(js, kj::mv(promise));
  });
}

KJ_TEST("JsReadableStream tee carries the buffer and nullifies the original") {
  TestFixture testFixture;
  testFixture.runInIoContext([](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto& js = env.js;

    JsReadableStream stream(js, kj::str(kData));
    auto tee = stream.tee(js);
    KJ_EXPECT(stream.isNull());
    KJ_EXPECT(tee.branch1.isBufferBacked());
    KJ_EXPECT(tee.branch2.isBufferBacked());

    auto promise = tee.branch1.text(js, kLimit)
                       .then(js,
                           JSG_VISITABLE_LAMBDA((branch2 = kj::mv(tee.branch2)), (branch2),
                               (jsg::Lock& js, kj::String text) {
                                 KJ_EXPECT(text == kData);
                                 return branch2.text(js, kLimit);
                               }))
                       .then(js, [](jsg::Lock& js, kj::String text) { KJ_EXPECT(text == kData); });
    return env.context.awaitJs(js, kj::mv(promise));
  });
}

// The isolate's external memory, including adjustments not yet applied.
int64_t getExternalMemory(jsg::Lock& js) {
  js.getExternalMemoryTarget()->applyDeferredMemoryUpdate();
  return js.v8Isolate->GetExternalMemory();
}

KJ_TEST("JsReadableStream reports its retransmit buffer as external memory, once") {
  TestFixture testFixture;
  testFixture.runInIoContext([](const TestFixture::Environment& env) {
    auto& js = env.js;
    constexpr size_t size = 1024 * 1024;
    auto source = jsg::JsArrayBuffer::create(js, size);

    auto before = getExternalMemory(js);
    JsReadableStream stream(js, jsg::JsBufferSource(source).addRef(js));
    auto created = getExternalMemory(js) - before;
    KJ_EXPECT(created >= size, created);
    // The stream itself only adds bookkeeping on top of the copied bytes.
    KJ_EXPECT(created < size + 64 * 1024, created);

    // Clones and tee branches share the one buffer, so they don't count it again.
    auto clone = KJ_ASSERT_NONNULL(stream.tryClone(js));
    auto tee = stream.tee(js);
    auto shared = getExternalMemory(js) - before;
    KJ_EXPECT(shared < size + 64 * 1024, shared);
  });
}

KJ_TEST("JsReadableStream retransmit buffer releases its external memory") {
  TestFixture testFixture;
  testFixture.runInIoContext([](const TestFixture::Environment& env) {
    auto& js = env.js;
    constexpr size_t size = 1024 * 1024;

    auto before = getExternalMemory(js);
    auto buffer = kj::rc<JsReadableStream::Buffer>(js, kj::heapArray<kj::byte>(size));
    KJ_EXPECT(getExternalMemory(js) - before == size);
    buffer = nullptr;
    KJ_EXPECT(getExternalMemory(js) == before);
  });
}

KJ_TEST("JsReadableStream detach takes over the stream, leaving a disturbed husk") {
  TestFixture testFixture;
  testFixture.runInIoContext([](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto& js = env.js;

    JsReadableStream stream(js, kj::str(kData));
    auto detached = stream.detach(js);
    // The original still holds the (now locked and disturbed) husk...
    KJ_EXPECT(!stream.isNull());
    KJ_EXPECT(stream.isDisturbed(js));
    KJ_EXPECT(stream.isLocked(js));
    // ...while the detached stream took over the state, including the retransmit buffer.
    KJ_EXPECT(detached.isBufferBacked());
    KJ_EXPECT(!detached.isDisturbed(js));

    auto promise = detached.text(js, kLimit).then(js, [](jsg::Lock& js, kj::String text) {
      KJ_EXPECT(text == kData);
    });
    return env.context.awaitJs(js, kj::mv(promise));
  });
}

KJ_TEST("JsReadableStream detach of a consumed stream throws without IgnoreDisturbed") {
  TestFixture testFixture;
  testFixture.runInIoContext([](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto& js = env.js;

    JsReadableStream stream(js, kj::str(kData));
    auto promise = stream.text(js, kLimit).then(js, JSG_VISITABLE_LAMBDA((stream = kj::mv(stream)), (stream), (jsg::Lock& js, kj::String) {
      JSG_TRY(js) {
      stream.detach(js);  // defaults to IgnoreDisturbed::NO
      KJ_FAIL_REQUIRE("expected detach() of a consumed stream to throw");
      }
      JSG_CATCH(exception) {
      auto e = js.exceptionToKj(kj::mv(exception));
      KJ_EXPECT(e.getDescription().contains("TypeError"), e.getDescription());
      };
    }));
    return env.context.awaitJs(js, kj::mv(promise));
  });
}

KJ_TEST("JsReadableStream detach accepts IgnoreDisturbed::YES") {
  TestFixture testFixture;
  testFixture.runInIoContext([](const TestFixture::Environment& env) {
    auto& js = env.js;

    JsReadableStream stream(js, kj::str(kData));
    auto detached = stream.detach(js, IgnoreDisturbed::YES);
    KJ_EXPECT(!detached.isNull());
    KJ_EXPECT(stream.isDisturbed(js));
  });
}

KJ_TEST("JsReadableStream cancel disturbs the stream; null cancel is a no-op") {
  TestFixture testFixture;
  testFixture.runInIoContext([](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto& js = env.js;

    // Canceling a null stream is a no-op that yields a resolved promise.
    auto nullPromise = JsReadableStream().cancel(js, kj::none);

    JsReadableStream stream(js, kj::str(kData));
    auto promise =
        stream.cancel(js, js.error("lost interest")).then(js, JSG_VISITABLE_LAMBDA((stream = kj::mv(stream)), (stream), (jsg::Lock& js) {
          // Cancellation counts as disturbing the stream.
          KJ_EXPECT(stream.isDisturbed(js));
        }));
    return env.context.awaitJs(js,
        nullPromise.then(
            js, [promise = kj::mv(promise)](jsg::Lock& js) mutable { return kj::mv(promise); }));
  });
}

KJ_TEST("JsReadableStream forceCancel cancels even when the stream is locked") {
  TestFixture testFixture;
  testFixture.runInIoContext([](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto& js = env.js;

    // detach() leaves the original as a locked (and disturbed) husk, which is a convenient way
    // to produce a locked stream without a reader.
    JsReadableStream stream(js, kj::str(kData));
    auto detached = stream.detach(js);
    KJ_EXPECT(stream.isLocked(js));

    // cancel() refuses to cancel a locked stream, exactly like ReadableStream.prototype.cancel.
    auto promise = stream.cancel(js, kj::none)
                       .then(js, [](jsg::Lock& js) {
      KJ_FAIL_REQUIRE("expected cancel() of a locked stream to reject");
    }, [](jsg::Lock& js, jsg::Value exception) {
      auto e = js.exceptionToKj(kj::mv(exception));
      KJ_EXPECT(e.getDescription().contains("locked to a reader"), e.getDescription());
    }).then(js, JSG_VISITABLE_LAMBDA((stream = kj::mv(stream)), (stream), (jsg::Lock& js) {
                         // forceCancel() tears the stream down regardless.
                         return stream.forceCancel(js, kj::none);
                       }));
    return env.context.awaitJs(js, kj::mv(promise));
  });
}

KJ_TEST("JsReadableStream setPendingClosure is safe on live and null streams") {
  TestFixture testFixture;
  testFixture.runInIoContext([](const TestFixture::Environment& env) {
    auto& js = env.js;

    JsReadableStream().setPendingClosure(js);  // null: no-op

    JsReadableStream stream(js, kj::str(kData));
    stream.setPendingClosure(js);
    KJ_EXPECT(!stream.isDisturbed(js));
  });
}

KJ_TEST("JsReadableStream onEof plumbs through to the underlying stream") {
  // Note: EOF signaling fires when the stream is consumed through reader-based reads (see the
  // signalEof() calls in ReadableStreamInternalController). The JsReadableStream consumption
  // helpers remove the underlying source and bypass that path, so end-to-end EOF behavior is
  // exercised by the socket tests instead. Here we just verify the plumbing: onEof() can be
  // registered and the stream remains fully usable afterwards.
  TestFixture testFixture;
  testFixture.runInIoContext([](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto& js = env.js;

    auto stream = JsReadableStream::create(js, env.context, kj::heap<ContentSource>(kData));
    auto eofPromise = stream.onEof(js);
    eofPromise.markAsHandled(js);
    auto promise = stream.text(js, kLimit).then(js, [](jsg::Lock& js, kj::String text) {
      KJ_EXPECT(text == kData);
    });
    return env.context.awaitJs(js, kj::mv(promise));
  });
}

KJ_TEST("JsReadableStream create wraps a native source") {
  TestFixture testFixture;
  testFixture.runInIoContext([](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto& js = env.js;

    auto stream = JsReadableStream::create(js, env.context, kj::heap<ContentSource>(kData));
    KJ_EXPECT(!stream.isNull());
    KJ_EXPECT(!stream.isBufferBacked());
    KJ_EXPECT(KJ_ASSERT_NONNULL(stream.tryGetLength(js)) == kData.size());

    auto promise = stream.text(js, kLimit).then(js, [](jsg::Lock& js, kj::String text) {
      KJ_EXPECT(text == kData);
    });
    return env.context.awaitJs(js, kj::mv(promise));
  });
}

KJ_TEST("JsReadableStream pumpTo drains into a sink and ends it") {
  TestFixture testFixture;
  kj::Vector<kj::byte> collected;
  bool ended = false;
  testFixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto& js = env.js;

    JsReadableStream stream(js, kj::str(kData));
    return stream.pumpTo(js, kj::heap<CollectingSink>(collected, ended), EndStream::YES)
        .then([](DeferredProxy<void> proxy) { return kj::mv(proxy.proxyTask); });
  });
  KJ_EXPECT(collected.asPtr() == kData.asBytes());
  KJ_EXPECT(ended);
}

KJ_TEST("JsReadableStream buffer is shared with a source dropped outside the isolate lock") {
  // The source a buffer-backed stream is pumped from holds a reference to the stream's Buffer,
  // and drops it on the pumping thread, on the event loop, without the isolate lock. Another
  // thread holding the isolate lock may take and drop references to the same Buffer meanwhile,
  // e.g. when JavaScript reads the `body` of a Response kept in a global.
  //
  // This test passes unless ThreadSanitizer reports the two threads' accesses to the Buffer's
  // reference count as a data race. Nothing orders the other thread's addRef() relative to the
  // drop of the source, so ThreadSanitizer reports an unsynchronized count whichever comes first.
  TestFixture testFixture;
  auto gate = kj::newPromiseAndCrossThreadFulfiller<void>();
  kj::Maybe<JsReadableStream> kept;
  kj::Maybe<kj::Own<kj::Thread>> otherThread;

  testFixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto& js = env.js;

    JsReadableStream stream(js, kj::str(kData));
    kept = stream.addRef(js);

    // The other thread gets the isolate lock once this callback returns. It lets the pump
    // finish only once it holds the lock, so the source is dropped no earlier than that. The
    // reference it takes needs a HandleScope when the stream is TypeScript-backed: one to a
    // TypeScript stream holds the stream's JavaScript object.
    otherThread = kj::heap<kj::Thread>([&]() {
      testFixture.enterWorkerLockSynchronously([&](Worker::Lock& lock) {
        auto& js = jsg::Lock::from(lock.getIsolate());
        gate.fulfiller->fulfill();
        js.withinHandleScope([&] { auto ref = KJ_ASSERT_NONNULL(kept).addRef(js); });
      });
    });

    return stream.pumpTo(js, kj::heap<GatedSink>(kj::mv(gate.promise)), EndStream::YES)
        .then([](DeferredProxy<void> proxy) { return kj::mv(proxy.proxyTask); });
  });

  otherThread = kj::none;
  testFixture.enterWorkerLock([&](Worker::Lock&) { kept = kj::none; });
}

KJ_TEST("JsReadableStream pumpTo with EndStream::NO leaves the sink open") {
  TestFixture testFixture;
  kj::Vector<kj::byte> collected;
  bool ended = false;
  testFixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto& js = env.js;

    JsReadableStream stream(js, kj::str(kData));
    return stream.pumpTo(js, kj::heap<CollectingSink>(collected, ended), EndStream::NO)
        .then([](DeferredProxy<void> proxy) { return kj::mv(proxy.proxyTask); });
  });
  KJ_EXPECT(collected.asPtr() == kData.asBytes());
  KJ_EXPECT(!ended);
}

// =======================================================================================
// ReadableStreamNativeSource

// A ContentSource that additionally records cancellation into externally-owned state.
class CancelableContentSource final: public ReadableStreamSource {
 public:
  CancelableContentSource(kj::StringPtr data, kj::Maybe<kj::Exception>& canceled)
      : data(data),
        canceled(canceled) {}

  kj::Promise<size_t> tryRead(void* buffer, size_t minBytes, size_t maxBytes) override {
    auto amount = kj::min(maxBytes, data.size() - offset);
    kj::arrayPtr(static_cast<kj::byte*>(buffer), amount)
        .write(data.slice(offset, offset + amount).asBytes());
    offset += amount;
    return amount;
  }

  kj::Maybe<uint64_t> tryGetLength(StreamEncoding encoding) override {
    if (encoding == StreamEncoding::IDENTITY) {
      return data.size() - offset;
    }
    return kj::none;
  }

  void cancel(kj::Exception reason) override {
    canceled = kj::mv(reason);
  }

 private:
  kj::StringPtr data;
  size_t offset = 0;
  kj::Maybe<kj::Exception>& canceled;
};

// A ReadableStreamSource whose reads always fail. Uses a tunneled JS exception so the
// failure surfaces to JavaScript with its message intact (a bare KJ exception would
// surface as an opaque "internal error").
class ErroringSource final: public ReadableStreamSource {
 public:
  kj::Promise<size_t> tryRead(void* buffer, size_t minBytes, size_t maxBytes) override {
    return JSG_KJ_EXCEPTION(FAILED, Error, "test read failure");
  }
};

// A ContentSource with an optimized tee: each branch is an independent ContentSource over
// the remaining content (exercising ReadableStreamNativeSource::tee()'s tryTee fast
// path).
class TeeableContentSource final: public ReadableStreamSource {
 public:
  TeeableContentSource(kj::StringPtr data): data(data) {}

  kj::Promise<size_t> tryRead(void* buffer, size_t minBytes, size_t maxBytes) override {
    auto amount = kj::min(maxBytes, data.size() - offset);
    kj::arrayPtr(static_cast<kj::byte*>(buffer), amount)
        .write(data.slice(offset, offset + amount).asBytes());
    offset += amount;
    return amount;
  }

  kj::Maybe<uint64_t> tryGetLength(StreamEncoding encoding) override {
    if (encoding == StreamEncoding::IDENTITY) {
      return data.size() - offset;
    }
    return kj::none;
  }

  kj::Maybe<Tee> tryTee(uint64_t limit) override {
    auto remaining = data.slice(offset);
    return Tee{
      .branches = {kj::heap<ContentSource>(remaining), kj::heap<ContentSource>(remaining)},
    };
  }

 private:
  kj::StringPtr data;
  size_t offset = 0;
};

// A ContentSource that produces at most `chunkSize` bytes per read. Like memory-backed
// sources, its length shrinks as soon as tryRead() is called, before the read's promise is
// consumed.
class ChunkingSource final: public ReadableStreamSource {
 public:
  ChunkingSource(kj::StringPtr data, size_t chunkSize): data(data), chunkSize(chunkSize) {}

  kj::Promise<size_t> tryRead(void* buffer, size_t minBytes, size_t maxBytes) override {
    auto amount = kj::min(kj::min(maxBytes, chunkSize), data.size() - offset);
    kj::arrayPtr(static_cast<kj::byte*>(buffer), amount)
        .write(data.slice(offset, offset + amount).asBytes());
    offset += amount;
    return amount;
  }

  kj::Maybe<uint64_t> tryGetLength(StreamEncoding encoding) override {
    if (encoding == StreamEncoding::IDENTITY) {
      return data.size() - offset;
    }
    return kj::none;
  }

 private:
  kj::StringPtr data;
  size_t chunkSize;
  size_t offset = 0;
};

// Records the conduit-side observations of a native source's deliveries.
struct MockControllerState {
  kj::Vector<kj::Array<kj::byte>> enqueued;
  bool closed = false;
  kj::Maybe<double> responded;
};

// Builds a mock of the TypeScript conduit's controller facade recording into `state`.
// `byobRequest` is null for default-read pulls, or a mock BYOB request object (see
// makeMockByobRequest).
jsg::JsObject makeMockController(
    jsg::Lock& js, MockControllerState& state, jsg::JsValue byobRequest) {
  auto obj = js.obj();
  obj.set(js, "byobRequest"_kj, byobRequest);
  obj.set(js, "enqueue"_kj,
      jsg::JsValue(js.wrapSimpleFunction(
          js.v8Context(), [&state](jsg::Lock& js, const v8::FunctionCallbackInfo<v8::Value>& info) {
    auto chunk = KJ_ASSERT_NONNULL(jsg::JsValue(info[0]).tryCast<jsg::JsUint8Array>());
    state.enqueued.add(kj::heapArray<kj::byte>(chunk.asArrayPtr()));
  })));
  obj.set(js, "close"_kj,
      jsg::JsValue(js.wrapSimpleFunction(
          js.v8Context(), [&state](jsg::Lock& js, const v8::FunctionCallbackInfo<v8::Value>& info) {
    state.closed = true;
  })));
  return obj;
}

// Builds a mock of the conduit's BYOB request facade over the given view, recording
// respond() calls into `state`. `elementSize` is left unset when omitted (the source then
// assumes 1).
jsg::JsObject makeMockByobRequest(jsg::Lock& js,
    MockControllerState& state,
    jsg::JsUint8Array view,
    double atLeast,
    kj::Maybe<double> elementSize = kj::none) {
  auto obj = js.obj();
  obj.set(js, "view"_kj, view);
  obj.set(js, "atLeast"_kj, js.num(atLeast));
  KJ_IF_SOME(size, elementSize) {
    obj.set(js, "elementSize"_kj, js.num(size));
  }
  obj.set(js, "respond"_kj,
      jsg::JsValue(js.wrapSimpleFunction(
          js.v8Context(), [&state](jsg::Lock& js, const v8::FunctionCallbackInfo<v8::Value>& info) {
    state.responded = info[0].As<v8::Number>()->Value();
  })));
  return obj;
}

JsAbortSignal freshSignal(jsg::Lock& js) {
  return JsAbortSignal::create(js);
}

// Reads a source's expectedLength (a JS bigint | undefined, per the conduit contract)
// back into C++ terms. Asserts the "unknown" representation is undefined specifically:
// null would pass a naive falsy check but is rejected by the conduit's validation.
kj::Maybe<uint64_t> expectedLengthOf(jsg::Lock& js, ReadableStreamNativeSource& source) {
  KJ_IF_SOME(bigint, source.getExpectedLength(js)) {
    return bigint.tryToUint64(js);
  }
  return kj::none;
}

KJ_TEST("ReadableStreamNativeSource default pull delivers chunks then closes at EOF") {
  TestFixture testFixture;
  MockControllerState state;
  testFixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto& js = env.js;

    auto source = js.alloc<ReadableStreamNativeSource>(env.context, kj::heap<ContentSource>(kData));
    auto controller = makeMockController(js, state, js.null());

    auto promise = source->pull(js, controller, freshSignal(js))
                       .then(js,
                           [&state, source = source.addRef(), controller = controller.addRef(js)](
                               jsg::Lock& js) mutable {
      KJ_EXPECT(state.enqueued.size() == 1);
      KJ_EXPECT(state.enqueued[0].asPtr() == kData.asBytes());
      KJ_EXPECT(!state.closed);
      // The next pull observes EOF and closes (never enqueues an empty chunk).
      return source->pull(js, controller.getHandle(js), freshSignal(js));
    }).then(js, [&state](jsg::Lock& js) {
      KJ_EXPECT(state.enqueued.size() == 1);
      KJ_EXPECT(state.closed);
    });
    return env.context.awaitJs(js, kj::mv(promise));
  });
}

KJ_TEST("ReadableStreamNativeSource BYOB pull fills the view; zero-byte EOF closes") {
  TestFixture testFixture;
  MockControllerState state;
  testFixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto& js = env.js;

    auto source = js.alloc<ReadableStreamNativeSource>(env.context, kj::heap<ContentSource>(kData));
    auto view = jsg::JsUint8Array::create(js, static_cast<size_t>(64));
    auto byobRequest = makeMockByobRequest(js, state, view, 4);
    auto controller = makeMockController(js, state, byobRequest);

    auto promise = source->pull(js, controller, freshSignal(js))
                       .then(js,
                           [&state, source = source.addRef(), controller = controller.addRef(js),
                               view = view.addRef(js)](jsg::Lock& js) mutable {
      KJ_EXPECT(KJ_ASSERT_NONNULL(state.responded) == kData.size());
      auto filled = view.getHandle(js).asArrayPtr().first(kData.size());
      KJ_EXPECT(filled == kData.asBytes());
      KJ_EXPECT(!state.closed);
      state.responded = kj::none;
      // EOF with zero bytes must be signaled via close(), never respond(0).
      return source->pull(js, controller.getHandle(js), freshSignal(js));
    }).then(js, [&state](jsg::Lock& js) {
      KJ_EXPECT(state.responded == kj::none);
      KJ_EXPECT(state.closed);
    });
    return env.context.awaitJs(js, kj::mv(promise));
  });
}

// Calls `op` twice from a request other than the one that created the object it uses,
// recording each outcome: a synchronous throw, or the promise's settlement.
template <typename Op>
kj::Promise<void> recordCrossRequestOutcomes(
    const TestFixture::Environment& env, kj::Vector<kj::String>& outcomes, Op op) {
  auto& js = env.js;
  for (int i = 0; i < 2; i++) {
    js.tryCatch([&] {
      op(js)
          .then(js, [&outcomes](jsg::Lock& js) { outcomes.add(kj::str("resolved")); },
              [&outcomes](jsg::Lock& js, jsg::Value e) {
        outcomes.add(kj::str("rejected: ", jsg::JsValue(e.getHandle(js))));
      }).markAsHandled(js);
    }, [&](jsg::Value e) { outcomes.add(kj::str("threw: ", jsg::JsValue(e.getHandle(js)))); });
  }
  return env.context.awaitJs(js, env.context.awaitIo(js, kj::Promise<void>(kj::READY_NOW)));
}

KJ_TEST("ReadableStreamNativeSource pull from another request leaves no pull in flight") {
  // The source's IoOwn belongs to the request that created it; dereferencing it from
  // another request throws. A pull that fails that way never started a read, so a
  // second pull must fail the same way rather than report a pull still in flight.
  TestFixture testFixture;
  MockControllerState state;
  // One source per read mode, both created by the first request.
  kj::Vector<jsg::Ref<ReadableStreamNativeSource>> held;
  testFixture.runInIoContext([&](const TestFixture::Environment& env) {
    for (int i = 0; i < 2; i++) {
      held.add(
          env.js.alloc<ReadableStreamNativeSource>(env.context, kj::heap<ContentSource>(kData)));
    }
  });
  for (bool byob: {false, true}) {
    kj::Vector<kj::String> outcomes;
    testFixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
      auto& js = env.js;
      auto source = held[byob].addRef();
      auto controller = byob ? makeMockController(js, state,
                                   makeMockByobRequest(js, state,
                                       jsg::JsUint8Array::create(js, static_cast<size_t>(64)), 1))
                             : makeMockController(js, state, js.null());
      return recordCrossRequestOutcomes(env, outcomes,
          [&, source = kj::mv(source), controller = controller.addRef(js)](jsg::Lock& js) mutable {
        return source->pull(js, controller.getHandle(js), freshSignal(js));
      });
    });
    KJ_ASSERT(outcomes.size() == 2, outcomes);
    for (auto& outcome: outcomes) {
      KJ_EXPECT(outcome.find("already in flight"_kj) == kj::none, byob, outcomes);
    }
    KJ_EXPECT(outcomes[0].find("different request"_kj) != kj::none, byob, outcomes);
  }
  testFixture.runInIoContext([&](const TestFixture::Environment& env) { held.clear(); });
}

KJ_TEST("ReadableStreamNativeSource rejects pulls reentered from metadata getters") {
  TestFixture fixture;
  for (const auto& field: kj::arr("byobRequest"_kj, "view"_kj, "atLeast"_kj, "elementSize"_kj)) {
    fixture.runInIoContext([field](const TestFixture::Environment& env) -> kj::Promise<void> {
      auto& js = env.js;
      auto& handler =
          KJ_ASSERT_NONNULL(js.tryGetTypeHandler<jsg::Ref<ReadableStreamNativeSource>>());
      auto source = jsg::JsValue(handler.wrap(
          js, js.alloc<ReadableStreamNativeSource>(env.context, kj::heap<ContentSource>(kData))));
      auto script = jsg::NonModuleScript::compile(js, R"js(
        (async (source, field) => {
          const signal = new AbortController().signal;
          const view = new Uint8Array(65536);
          let responded;
          let nested;
          const request = {
            view,
            atLeast: 65536,
            elementSize: 1,
            respond(amount) { responded = amount; },
          };
          const controller = { byobRequest: request, close() {} };
          const target = field === 'byobRequest' ? controller : request;
          const value = target[field];
          Object.defineProperty(target, field, {
            get() {
              try {
                nested = source.pull({ byobRequest: null, enqueue() {}, close() {} }, signal);
              } catch (error) {
                nested = Promise.reject(error);
              }
              nested.catch(() => {});
              return value;
            },
          });
          await source.pull(controller, signal);
          let rejected = false;
          try {
            await nested;
          } catch (error) {
            if (!(error instanceof TypeError) || !error.message.includes('already in flight')) {
              throw error;
            }
            rejected = true;
          }
          if (!rejected) throw new Error(`nested pull from ${field} was accepted`);
          if (responded !== 11 || new TextDecoder().decode(view.subarray(0, 11)) !== 'hello world') {
            throw new Error(`outer pull from ${field} lost its own bytes`);
          }
        })
      )js"_kj,
          "native-pull-reentry.js"_kj);
      auto fn = KJ_ASSERT_NONNULL(script.runAndReturn(js).tryCast<jsg::JsFunction>());
      auto result = fn.call(js, js.undefined(), source, js.str(field));
      return env.context.awaitJs(js, js.toPromise(result)).ignoreResult();
    });
  }
}

KJ_TEST("ReadableStreamNativeSource BYOB under-delivery responds then closes (fused EOF)") {
  TestFixture testFixture;
  MockControllerState state;
  testFixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto& js = env.js;

    auto source = js.alloc<ReadableStreamNativeSource>(env.context, kj::heap<ContentSource>(kData));
    // The source can only ever produce 11 bytes, so a minimum of 20 cannot be satisfied:
    // the partial bytes commit via respond() and EOF is signaled explicitly via close()
    // in the same pull turn (the fused close-commit), and the source is done.
    auto view = jsg::JsUint8Array::create(js, static_cast<size_t>(64));
    auto byobRequest = makeMockByobRequest(js, state, view, 20);
    auto controller = makeMockController(js, state, byobRequest);

    auto promise = source->pull(js, controller, freshSignal(js))
                       .then(js,
                           [&state, source = source.addRef(), controller = controller.addRef(js)](
                               jsg::Lock& js) mutable {
      KJ_EXPECT(KJ_ASSERT_NONNULL(state.responded) == kData.size());
      KJ_EXPECT(state.closed);
      state.responded = kj::none;
      // The source released itself at the under-delivery; a further (contract-violating)
      // pull is tolerated as an inert no-op.
      return source->pull(js, controller.getHandle(js), freshSignal(js));
    }).then(js, [&state](jsg::Lock& js) {
      KJ_EXPECT(state.responded == kj::none);
      KJ_EXPECT(state.enqueued.size() == 0);
    });
    return env.context.awaitJs(js, kj::mv(promise));
  });
}

KJ_TEST("ReadableStreamNativeSource BYOB pull responds whole elements; a partial one at EOF "
        "rejects") {
  TestFixture testFixture;
  MockControllerState state;
  testFixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto& js = env.js;

    // 11 bytes read into a view of 2-byte elements: the first pull responds with 10 and
    // keeps the last byte; at EOF that byte can never complete an element.
    auto source = js.alloc<ReadableStreamNativeSource>(env.context, kj::heap<ContentSource>(kData));
    auto view = jsg::JsUint8Array::create(js, static_cast<size_t>(64));
    auto byobRequest = makeMockByobRequest(js, state, view, 2, 2.0);
    auto controller = makeMockController(js, state, byobRequest);

    auto promise = source->pull(js, controller, freshSignal(js))
                       .then(js,
                           [&state, source = source.addRef(), controller = controller.addRef(js),
                               view = view.addRef(js)](jsg::Lock& js) mutable {
      KJ_EXPECT(KJ_ASSERT_NONNULL(state.responded) == 10);
      auto filled = view.getHandle(js).asArrayPtr().first(10);
      KJ_EXPECT(filled == kData.first(10).asBytes());
      KJ_EXPECT(!state.closed);
      state.responded = kj::none;
      return source->pull(js, controller.getHandle(js), freshSignal(js));
    }).then(js, [](jsg::Lock& js) {
      KJ_FAIL_EXPECT("the pull should have rejected");
    }, [&state](jsg::Lock& js, jsg::Value exception) {
      auto message = kj::str(jsg::JsValue(exception.getHandle(js)));
      KJ_EXPECT(
          message == "TypeError: Insufficient bytes to fill elements in the given view", message);
      KJ_EXPECT(state.responded == kj::none);
      KJ_EXPECT(!state.closed);
    });
    return env.context.awaitJs(js, kj::mv(promise));
  });
}

KJ_TEST("ReadableStreamNativeSource abandoned default pull stashes and redelivers") {
  TestFixture testFixture;
  MockControllerState state;
  testFixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto& js = env.js;

    auto source = js.alloc<ReadableStreamNativeSource>(env.context, kj::heap<ContentSource>(kData));
    auto controller = makeMockController(js, state, js.null());

    // Start a pull, then abort its signal before the read's completion is processed --
    // the consumer abandoned the read (e.g. releaseLock()). The bytes must not be
    // delivered OR dropped: they are retained for the next pull.
    auto abortSignal = JsAbortSignal::create(js);
    auto pullPromise = source->pull(js, controller, abortSignal.addRef(js));
    abortSignal.triggerAbort(js, kj::none);

    auto promise = pullPromise
                       .then(js,
                           [&state, source = source.addRef(), controller = controller.addRef(js)](
                               jsg::Lock& js) mutable {
      KJ_EXPECT(state.enqueued.size() == 0);
      KJ_EXPECT(!state.closed);
      // The next pull redelivers the stashed bytes without touching the source.
      return source->pull(js, controller.getHandle(js), freshSignal(js));
    }).then(js, [&state](jsg::Lock& js) {
      KJ_EXPECT(state.enqueued.size() == 1);
      KJ_EXPECT(state.enqueued[0].asPtr() == kData.asBytes());
    });
    return env.context.awaitJs(js, kj::mv(promise));
  });
}

KJ_TEST("ReadableStreamNativeSource abandoned BYOB pull stashes; redelivery is synchronous") {
  TestFixture testFixture;
  MockControllerState state;
  testFixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto& js = env.js;

    auto source = js.alloc<ReadableStreamNativeSource>(env.context, kj::heap<ContentSource>(kData));
    auto view = jsg::JsUint8Array::create(js, static_cast<size_t>(64));
    auto byobRequest = makeMockByobRequest(js, state, view, 4);
    auto controller = makeMockController(js, state, byobRequest);

    auto abortSignal = JsAbortSignal::create(js);
    auto pullPromise = source->pull(js, controller, abortSignal.addRef(js));
    abortSignal.triggerAbort(js, kj::none);

    auto promise = pullPromise.then(js,
        [&state, source = source.addRef(), controller = controller.addRef(js),
            view = view.addRef(js)](jsg::Lock& js) mutable {
      KJ_EXPECT(state.responded == kj::none);
      // The retained bytes satisfy the next read's minimum, so redelivery happens
      // synchronously from the stash (no I/O).
      auto promise = source->pull(js, controller.getHandle(js), freshSignal(js));
      KJ_EXPECT(KJ_ASSERT_NONNULL(state.responded) == kData.size());
      auto filled = view.getHandle(js).asArrayPtr().first(kData.size());
      KJ_EXPECT(filled == kData.asBytes());
      return kj::mv(promise);
    });
    return env.context.awaitJs(js, kj::mv(promise));
  });
}

KJ_TEST("ReadableStreamNativeSource cancel propagates and later pulls are inert") {
  TestFixture testFixture;
  MockControllerState state;
  kj::Maybe<kj::Exception> canceled;
  testFixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto& js = env.js;

    auto source = js.alloc<ReadableStreamNativeSource>(
        env.context, kj::heap<CancelableContentSource>(kData, canceled));
    KJ_EXPECT(KJ_ASSERT_NONNULL(expectedLengthOf(js, *source)) == kData.size());

    source->cancel(js, js.error("lost interest"));
    auto& e = KJ_ASSERT_NONNULL(canceled);
    KJ_EXPECT(e.getDescription().contains("lost interest"), e.getDescription());

    // The source has been released: expectedLength is unknown and pulls are inert.
    KJ_EXPECT(expectedLengthOf(js, *source) == kj::none);
    auto controller = makeMockController(js, state, js.null());
    auto promise = source->pull(js, controller, freshSignal(js)).then(js, [&state](jsg::Lock& js) {
      KJ_EXPECT(state.enqueued.size() == 0);
      KJ_EXPECT(!state.closed);
    });
    return env.context.awaitJs(js, kj::mv(promise));
  });
}

KJ_TEST("ReadableStreamNativeSource cancel during an in-flight pull defers the release") {
  TestFixture testFixture;
  MockControllerState state;
  kj::Maybe<kj::Exception> canceled;
  testFixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto& js = env.js;

    auto source = js.alloc<ReadableStreamNativeSource>(
        env.context, kj::heap<CancelableContentSource>(kData, canceled));
    auto controller = makeMockController(js, state, js.null());

    // Cancel while the pull's read is in flight: the source must not be destroyed out
    // from under its own read; the read's bytes are discarded at settlement.
    auto pullPromise = source->pull(js, controller, freshSignal(js));
    source->cancel(js, js.error("teardown"));
    KJ_EXPECT(canceled != kj::none);
    // Only the release is deferred: expectedLength is already unknown, as after a cancel
    // with no read in flight.
    KJ_EXPECT(expectedLengthOf(js, *source) == kj::none);
    // Likewise tee(): the source is done.
    KJ_EXPECT_THROW_MESSAGE("already been consumed", source->tee(js));

    auto promise = pullPromise
                       .then(js,
                           [&state, source = source.addRef(), controller = controller.addRef(js)](
                               jsg::Lock& js) mutable {
      KJ_EXPECT(state.enqueued.size() == 0);
      KJ_EXPECT(!state.closed);
      // The deferred teardown completed at settlement; the source is now done.
      KJ_EXPECT(expectedLengthOf(js, *source) == kj::none);
      return source->pull(js, controller.getHandle(js), freshSignal(js));
    }).then(js, [&state](jsg::Lock& js) { KJ_EXPECT(state.enqueued.size() == 0); });
    return env.context.awaitJs(js, kj::mv(promise));
  });
}

KJ_TEST("ReadableStreamNativeSource expectedLength queries the source live") {
  TestFixture testFixture;
  MockControllerState state;
  testFixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto& js = env.js;

    auto source = js.alloc<ReadableStreamNativeSource>(env.context, kj::heap<ContentSource>(kData));
    KJ_EXPECT(KJ_ASSERT_NONNULL(expectedLengthOf(js, *source)) == kData.size());

    auto controller = makeMockController(js, state, js.null());
    auto promise = source->pull(js, controller, freshSignal(js))
                       .then(js, [source = source.addRef()](jsg::Lock& js) mutable {
      // ContentSource reports its REMAINING length, and expectedLength is not cached, so
      // consuming the content is observable.
      KJ_EXPECT(KJ_ASSERT_NONNULL(expectedLengthOf(js, *source)) == 0);
    });
    return env.context.awaitJs(js, kj::mv(promise));
  });
}

KJ_TEST("ReadableStreamNativeSource expectedLength counts the bytes of a read in flight") {
  TestFixture testFixture;
  MockControllerState state;
  testFixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto& js = env.js;

    // ChunkingSource drops the read's bytes from its length as soon as tryRead() is
    // called, before they are delivered.
    auto source =
        js.alloc<ReadableStreamNativeSource>(env.context, kj::heap<ChunkingSource>(kData, 4));
    auto controller = makeMockController(js, state, js.null());
    auto abortSignal = JsAbortSignal::create(js);
    auto pull1 = source->pull(js, controller, abortSignal.addRef(js));
    KJ_EXPECT(KJ_ASSERT_NONNULL(expectedLengthOf(js, *source)) == kData.size());
    abortSignal.triggerAbort(js, kj::none);

    auto promise = pull1.then(js,
        [&state, source = source.addRef(), controller = controller.addRef(js)](
            jsg::Lock& js) mutable {
      // Abandoned: the bytes moved to the stash, and still count.
      KJ_EXPECT(KJ_ASSERT_NONNULL(expectedLengthOf(js, *source)) == kData.size());
      // Delivered from the stash: they no longer count.
      auto pull2 = source->pull(js, controller.getHandle(js), freshSignal(js));
      KJ_EXPECT(state.enqueued.size() == 1);
      KJ_EXPECT(KJ_ASSERT_NONNULL(expectedLengthOf(js, *source)) == kData.size() - 4);
      return kj::mv(pull2);
    });
    return env.context.awaitJs(js, kj::mv(promise));
  });
}

KJ_TEST("ReadableStreamNativeSource read failure rejects the pull") {
  TestFixture testFixture;
  MockControllerState state;
  testFixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto& js = env.js;

    auto source = js.alloc<ReadableStreamNativeSource>(env.context, kj::heap<ErroringSource>());
    auto controller = makeMockController(js, state, js.null());

    auto promise = source->pull(js, controller, freshSignal(js)).then(js, [](jsg::Lock& js) {
      KJ_FAIL_REQUIRE("expected pull() to reject");
    }, [&state](jsg::Lock& js, jsg::Value exception) {
      auto e = js.exceptionToKj(kj::mv(exception));
      KJ_EXPECT(e.getDescription().contains("test read failure"), e.getDescription());
      KJ_EXPECT(state.enqueued.size() == 0);
      KJ_EXPECT(!state.closed);
    });
    return env.context.awaitJs(js, kj::mv(promise));
  });
}

KJ_TEST("ReadableStreamNativeSource abandoned pull failure rejects and releases the source") {
  TestFixture testFixture;
  kj::Pin<MockControllerState> state;
  kj::Pin<size_t> checked(0);
  testFixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto& js = env.js;

    // A pull whose read fails, abandoned at once, as releasing the reader mid-read does. It
    // rejects with the read's failure, not the abort's reason, so the conduit errors the
    // stream with it as it would for a live pull.
    auto abandonedFailure = [&](jsg::JsObject controller) {
      auto source = js.alloc<ReadableStreamNativeSource>(env.context, kj::heap<ErroringSource>());
      auto abortSignal = JsAbortSignal::create(js);
      auto pull = source->pull(js, controller, abortSignal.addRef(js));
      abortSignal.triggerAbort(js, kj::none);
      return pull.then(js,
          [](jsg::Lock& js) -> jsg::Promise<void> {
        KJ_FAIL_REQUIRE("expected the abandoned pull to reject");
      },
          [state = state.addWeak(), checked = checked.addWeak(), source = source.addRef(),
              controller = controller.addRef(js)](jsg::Lock& js, jsg::Value exception) mutable {
        auto message = kj::str(jsg::JsValue(exception.getHandle(js)));
        KJ_EXPECT(message.contains("test read failure"), message);
        // The source was released: the next pull settles without delivering, closing or
        // erroring, and tee() refuses, as for a consumed source.
        auto next = source->pull(js, controller.getHandle(js), freshSignal(js));
        KJ_EXPECT_THROW_MESSAGE("already been consumed", source->tee(js));
        return next.then(js, [state, checked](jsg::Lock& js) {
          auto& s = KJ_REQUIRE_NONNULL(state.tryGet(), "state destroyed before pull completed");
          KJ_EXPECT(s.enqueued.size() == 0);
          KJ_EXPECT(s.responded == kj::none);
          KJ_EXPECT(!s.closed);
          ++KJ_REQUIRE_NONNULL(checked.tryGet(), "counter destroyed before pull completed");
        });
      });
    };
    // Through a default read's pull, then a BYOB read's.
    auto view = jsg::JsUint8Array::create(js, static_cast<size_t>(16));
    auto defaultPull = abandonedFailure(makeMockController(js, *state, js.null()));
    auto byobPull =
        abandonedFailure(makeMockController(js, *state, makeMockByobRequest(js, *state, view, 1)));
    auto promise = defaultPull.then(
        js, [byobPull = kj::mv(byobPull)](jsg::Lock& js) mutable { return kj::mv(byobPull); });
    return env.context.awaitJs(js, kj::mv(promise));
  });
  KJ_EXPECT(*checked == 2);
}

KJ_TEST("ReadableStreamNativeSource default pull fast path serves synchronously when gated on") {
  TestFixture testFixture;
  MockControllerState state;
  SyncContentSource::Counters counters;
  testFixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto& js = env.js;

    auto source = js.alloc<ReadableStreamNativeSource>(
        env.context, kj::heap<SyncContentSource>(kData, counters));
    auto controller = makeMockController(js, state, js.null());

    auto pullPromise = source->pull(js, controller, freshSignal(js));
    // The pull settled synchronously: the chunk was enqueued before pull() returned,
    // without an event-loop round trip.
    KJ_EXPECT(counters.syncReads == 1);
    KJ_EXPECT(counters.asyncReads == 0);
    KJ_EXPECT(state.enqueued.size() == 1);

    auto promise = pullPromise
                       .then(js,
                           [&state, source = source.addRef(), controller = controller.addRef(js)](
                               jsg::Lock& js) mutable {
      KJ_EXPECT(state.enqueued.size() == 1);
      KJ_EXPECT(state.enqueued[0].asPtr() == kData.asBytes());
      KJ_EXPECT(!state.closed);
      // The next pull observes EOF; when gated on, the close is likewise synchronous.
      auto next = source->pull(js, controller.getHandle(js), freshSignal(js));
      KJ_EXPECT(state.closed);
      return next;
    }).then(js, [&state](jsg::Lock& js) { KJ_EXPECT(state.closed); });
    return env.context.awaitJs(js, kj::mv(promise));
  });
}

KJ_TEST("ReadableStreamNativeSource BYOB pull fast path fills the view and fuses the EOF close") {
  TestFixture testFixture;
  MockControllerState state;
  SyncContentSource::Counters counters;
  testFixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto& js = env.js;

    auto source = js.alloc<ReadableStreamNativeSource>(
        env.context, kj::heap<SyncContentSource>(kData, counters));
    auto view = jsg::JsUint8Array::create(js, static_cast<size_t>(64));
    // atLeast exceeds the source's total content, so the single read under-delivers:
    // EOF, committed as a partial fill fused with the close.
    auto byobRequest = makeMockByobRequest(js, state, view, 16);
    auto controller = makeMockController(js, state, byobRequest);

    auto pullPromise = source->pull(js, controller, freshSignal(js));
    // Under-delivery (11 < 16) signals EOF: the fast path responds and fuses the
    // close, all before pull() returns.
    KJ_EXPECT(counters.syncReads == 1);
    KJ_EXPECT(KJ_ASSERT_NONNULL(state.responded) == kData.size());
    KJ_EXPECT(state.closed);
    KJ_EXPECT(view.asArrayPtr().first(kData.size()) == kData.asBytes());

    auto promise = pullPromise.then(js, [&state, view = view.addRef(js)](jsg::Lock& js) mutable {
      KJ_EXPECT(KJ_ASSERT_NONNULL(state.responded) == kData.size());
      KJ_EXPECT(state.closed);
      KJ_EXPECT(view.getHandle(js).asArrayPtr().first(kData.size()) == kData.asBytes());
    });
    return env.context.awaitJs(js, kj::mv(promise));
  });
}

KJ_TEST("ReadableStreamNativeSource pull fast path failure rejects and releases the source") {
  TestFixture testFixture;
  kj::Pin<MockControllerState> defaultState;
  kj::Pin<MockControllerState> byobState;
  testFixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto& js = env.js;

    auto failingPull = [&](kj::Weak<MockControllerState> state,
                           jsg::JsObject controller) -> jsg::Promise<void> {
      auto source =
          js.alloc<ReadableStreamNativeSource>(env.context, kj::heap<SyncThrowingSource>());

      return source->pull(js, controller, freshSignal(js))
          .then(js,
              [](jsg::Lock& js) -> jsg::Promise<void> {
        KJ_FAIL_ASSERT("pull should have rejected");
      },
              [state, source = source.addRef(), controller = controller.addRef(js)](
                  jsg::Lock& js, jsg::Value exception) mutable {
        auto message = kj::str(jsg::JsValue(exception.getHandle(js)));
        KJ_EXPECT(message.contains("sync read failed"), message);
        auto& s = KJ_REQUIRE_NONNULL(state.tryGet(), "state destroyed before pull completed");
        KJ_EXPECT(s.enqueued.size() == 0);
        KJ_EXPECT(!s.closed);
        // The source was released: a subsequent pull resolves defensively without
        // enqueuing or closing.
        return source->pull(js, controller.getHandle(js), freshSignal(js));
      }).then(js, [state](jsg::Lock& js) {
        auto& s = KJ_REQUIRE_NONNULL(state.tryGet(), "state destroyed before pull completed");
        KJ_EXPECT(s.enqueued.size() == 0);
        KJ_EXPECT(!s.closed);
      });
    };
    // Through a default read's pull, then a BYOB read's.
    auto view = jsg::JsUint8Array::create(js, static_cast<size_t>(16));
    auto defaultPull =
        failingPull(defaultState.addWeak(), makeMockController(js, *defaultState, js.null()));
    auto byobPull = failingPull(byobState.addWeak(),
        makeMockController(js, *byobState, makeMockByobRequest(js, *byobState, view, 1)));
    auto promise = defaultPull.then(
        js, [byobPull = kj::mv(byobPull)](jsg::Lock& js) mutable { return kj::mv(byobPull); });
    return env.context.awaitJs(js, kj::mv(promise));
  });
  KJ_EXPECT(byobState->responded == kj::none);
}

KJ_TEST("ReadableStreamNativeSource tee splits via the source's optimized tryTee") {
  TestFixture testFixture;
  MockControllerState state1;
  MockControllerState state2;
  testFixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto& js = env.js;

    auto source =
        js.alloc<ReadableStreamNativeSource>(env.context, kj::heap<TeeableContentSource>(kData));
    auto branches = source->tee(js);
    KJ_EXPECT(branches.size() == 2);
    // The original is consumed: its source is released and expectedLength is unknown.
    KJ_EXPECT(expectedLengthOf(js, *source) == kj::none);

    auto controller1 = makeMockController(js, state1, js.null());
    auto controller2 = makeMockController(js, state2, js.null());
    auto promise = branches[0]
                       ->pull(js, controller1, freshSignal(js))
                       .then(js,
                           [&state1, branch = branches[1].addRef(),
                               controller2 = controller2.addRef(js)](jsg::Lock& js) mutable {
      KJ_EXPECT(state1.enqueued.size() == 1);
      KJ_EXPECT(state1.enqueued[0].asPtr() == kData.asBytes());
      return branch->pull(js, controller2.getHandle(js), freshSignal(js));
    }).then(js, [&state2](jsg::Lock& js) {
      KJ_EXPECT(state2.enqueued.size() == 1);
      KJ_EXPECT(state2.enqueued[0].asPtr() == kData.asBytes());
    });
    return env.context.awaitJs(js, kj::mv(promise));
  });
}

KJ_TEST("ReadableStreamNativeSource tee falls back to a generic kj tee") {
  TestFixture testFixture;
  MockControllerState state1;
  MockControllerState state2;
  testFixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto& js = env.js;

    // ContentSource has no tryTee() override, so this exercises the kj::newTee fallback.
    auto source = js.alloc<ReadableStreamNativeSource>(env.context, kj::heap<ContentSource>(kData));
    auto branches = source->tee(js);
    KJ_EXPECT(branches.size() == 2);
    KJ_EXPECT(expectedLengthOf(js, *source) == kj::none);

    auto controller1 = makeMockController(js, state1, js.null());
    auto controller2 = makeMockController(js, state2, js.null());
    auto promise = branches[0]
                       ->pull(js, controller1, freshSignal(js))
                       .then(js,
                           [&state1, branch = branches[1].addRef(),
                               controller2 = controller2.addRef(js)](jsg::Lock& js) mutable {
      KJ_EXPECT(state1.enqueued.size() == 1);
      KJ_EXPECT(state1.enqueued[0].asPtr() == kData.asBytes());
      return branch->pull(js, controller2.getHandle(js), freshSignal(js));
    }).then(js, [&state2](jsg::Lock& js) {
      KJ_EXPECT(state2.enqueued.size() == 1);
      KJ_EXPECT(state2.enqueued[0].asPtr() == kData.asBytes());
    });
    return env.context.awaitJs(js, kj::mv(promise));
  });
}

KJ_TEST("ReadableStreamNativeSource tee seeds both branches with stashed bytes") {
  TestFixture testFixture;
  MockControllerState state0;
  MockControllerState state1;
  MockControllerState state2;
  testFixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto& js = env.js;

    auto source =
        js.alloc<ReadableStreamNativeSource>(env.context, kj::heap<TeeableContentSource>(kData));

    // Abandon a pull so its bytes land in the stash.
    auto controller = makeMockController(js, state0, js.null());
    auto abortSignal = JsAbortSignal::create(js);
    auto pullPromise = source->pull(js, controller, abortSignal.addRef(js));
    abortSignal.triggerAbort(js, kj::none);

    auto promise = pullPromise
                       .then(js, [&, source = source.addRef()](jsg::Lock& js) mutable {
      KJ_EXPECT(state0.enqueued.size() == 0);

      auto branches = source->tee(js);
      // The upstream is exhausted (the abandoned pull consumed everything); both branches
      // will produce exactly the inherited stash bytes, and their expectedLength accounts
      // for them (the conduit enforces expectedLength as an exact total, so this matters).
      KJ_EXPECT(KJ_ASSERT_NONNULL(expectedLengthOf(js, *branches[0])) == kData.size());
      KJ_EXPECT(KJ_ASSERT_NONNULL(expectedLengthOf(js, *branches[1])) == kData.size());

      auto controller1 = makeMockController(js, state1, js.null());
      auto controller2 = makeMockController(js, state2, js.null());
      auto p1 = branches[0]->pull(js, controller1, freshSignal(js));
      auto p2 = branches[1]->pull(js, controller2, freshSignal(js));
      return p1.then(js, [p2 = kj::mv(p2)](jsg::Lock& js) mutable { return kj::mv(p2); });
    }).then(js, [&](jsg::Lock& js) {
      KJ_EXPECT(state1.enqueued.size() == 1);
      KJ_EXPECT(state1.enqueued[0].asPtr() == kData.asBytes());
      KJ_EXPECT(state2.enqueued.size() == 1);
      KJ_EXPECT(state2.enqueued[0].asPtr() == kData.asBytes());
    });
    return env.context.awaitJs(js, kj::mv(promise));
  });
}

// Default-pulls `source` until it closes, recording into `state`.
jsg::Promise<void> pullUntilClosed(jsg::Lock& js,
    jsg::Ref<ReadableStreamNativeSource> source,
    kj::Weak<MockControllerState> state,
    jsg::JsRef<jsg::JsObject> controller) {
  auto pull = source->pull(js, controller.getHandle(js), freshSignal(js));
  return pull.then(js,
      [state = kj::mv(state), source = kj::mv(source), controller = kj::mv(controller)](
          jsg::Lock& js) mutable -> jsg::Promise<void> {
    if (KJ_REQUIRE_NONNULL(state.tryGet(), "state destroyed before pull completed").closed) {
      return js.resolvedPromise();
    }
    return pullUntilClosed(js, kj::mv(source), kj::mv(state), kj::mv(controller));
  });
}

kj::String enqueuedText(MockControllerState& state) {
  kj::Vector<char> text;
  for (auto& chunk: state.enqueued) {
    text.addAll(chunk.asChars());
  }
  return kj::heapString(text.asPtr());
}

KJ_TEST("ReadableStreamNativeSource tee during an in-flight pull hands its bytes to both "
        "branches") {
  TestFixture testFixture;
  MockControllerState state0;
  kj::Pin<MockControllerState> state1;
  kj::Pin<MockControllerState> state2;
  testFixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto& js = env.js;

    auto source =
        js.alloc<ReadableStreamNativeSource>(env.context, kj::heap<ChunkingSource>(kData, 4));
    auto controller = makeMockController(js, state0, js.null());

    // The first abandoned pull stashes "hell". The second, a BYOB pull whose minimum
    // exceeds the stash, reads "o wo" and is still in flight at the tee.
    auto abort1 = JsAbortSignal::create(js);
    auto pull1 = source->pull(js, controller, abort1.addRef(js));
    abort1.triggerAbort(js, kj::none);

    auto promise = pull1
                       .then(js, [&, source = source.addRef()](jsg::Lock& js) mutable {
      auto view = jsg::JsUint8Array::create(js, static_cast<size_t>(64));
      auto byobController =
          makeMockController(js, state0, makeMockByobRequest(js, state0, view, 8));
      auto abort2 = JsAbortSignal::create(js);
      auto pull2 = source->pull(js, byobController, abort2.addRef(js));
      abort2.triggerAbort(js, kj::none);
      auto branches = source->tee(js);
      // The branches report the whole stream's length: the stash, the in-flight read's
      // bytes, and the rest. The source already reports the in-flight read's bytes as
      // gone, so this counts them from the length when the read was issued.
      KJ_EXPECT(KJ_ASSERT_NONNULL(expectedLengthOf(js, *branches[0])) == kData.size());
      KJ_EXPECT(KJ_ASSERT_NONNULL(expectedLengthOf(js, *branches[1])) == kData.size());

      auto p1 = pullUntilClosed(js, branches[0].addRef(), state1.addWeak(),
          makeMockController(js, *state1, js.null()).addRef(js));
      auto p2 = pullUntilClosed(js, branches[1].addRef(), state2.addWeak(),
          makeMockController(js, *state2, js.null()).addRef(js));
      return pull2.then(js, [p1 = kj::mv(p1)](jsg::Lock& js) mutable {
        return kj::mv(p1);
      }).then(js, [p2 = kj::mv(p2)](jsg::Lock& js) mutable { return kj::mv(p2); });
    }).then(js, [&](jsg::Lock& js) {
      KJ_EXPECT(state0.enqueued.size() == 0);
      KJ_EXPECT(state0.responded == kj::none);
      KJ_EXPECT(enqueuedText(*state1) == kData, enqueuedText(*state1));
      KJ_EXPECT(enqueuedText(*state2) == kData, enqueuedText(*state2));
    });
    return env.context.awaitJs(js, kj::mv(promise));
  });
}

KJ_TEST("ReadableStreamNativeSource tee during an in-flight pull that reaches EOF") {
  TestFixture testFixture;
  MockControllerState state0;
  kj::Pin<MockControllerState> state1;
  kj::Pin<MockControllerState> state2;
  testFixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto& js = env.js;

    auto source = js.alloc<ReadableStreamNativeSource>(env.context, kj::heap<ContentSource>(kData));
    auto controller = makeMockController(js, state0, js.null());

    // The first abandoned pull stashes everything. The second, a BYOB pull whose minimum
    // exceeds the stash, is in flight at the tee and reads EOF.
    auto abort1 = JsAbortSignal::create(js);
    auto pull1 = source->pull(js, controller, abort1.addRef(js));
    abort1.triggerAbort(js, kj::none);

    auto promise = pull1
                       .then(js, [&, source = source.addRef()](jsg::Lock& js) mutable {
      auto view = jsg::JsUint8Array::create(js, static_cast<size_t>(64));
      auto byobController =
          makeMockController(js, state0, makeMockByobRequest(js, state0, view, 16));
      auto abort2 = JsAbortSignal::create(js);
      auto pull2 = source->pull(js, byobController, abort2.addRef(js));
      abort2.triggerAbort(js, kj::none);
      auto branches = source->tee(js);
      KJ_EXPECT(KJ_ASSERT_NONNULL(expectedLengthOf(js, *branches[0])) == kData.size());
      KJ_EXPECT(KJ_ASSERT_NONNULL(expectedLengthOf(js, *branches[1])) == kData.size());
      auto p1 = pullUntilClosed(js, branches[0].addRef(), state1.addWeak(),
          makeMockController(js, *state1, js.null()).addRef(js));
      auto p2 = pullUntilClosed(js, branches[1].addRef(), state2.addWeak(),
          makeMockController(js, *state2, js.null()).addRef(js));
      return pull2.then(js, [p1 = kj::mv(p1)](jsg::Lock& js) mutable {
        return kj::mv(p1);
      }).then(js, [p2 = kj::mv(p2)](jsg::Lock& js) mutable { return kj::mv(p2); });
    }).then(js, [&](jsg::Lock& js) {
      KJ_EXPECT(state0.responded == kj::none);
      KJ_EXPECT(!state0.closed);
      KJ_EXPECT(enqueuedText(*state1) == kData, enqueuedText(*state1));
      KJ_EXPECT(enqueuedText(*state2) == kData, enqueuedText(*state2));
    });
    return env.context.awaitJs(js, kj::mv(promise));
  });
}

KJ_TEST("ReadableStreamNativeSource tee during an in-flight pull that fails errors both "
        "branches") {
  TestFixture testFixture;
  MockControllerState state0;
  MockControllerState state1;
  MockControllerState state2;
  size_t failures = 0;
  testFixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto& js = env.js;

    auto source = js.alloc<ReadableStreamNativeSource>(env.context, kj::heap<ErroringSource>());
    auto pull = source->pull(js, makeMockController(js, state0, js.null()), freshSignal(js));
    auto branches = source->tee(js);

    auto expectFailure = [&failures](jsg::Lock& js, jsg::Value exception) {
      auto message = kj::str(jsg::JsValue(exception.getHandle(js)));
      KJ_EXPECT(message.contains("test read failure"), message);
      ++failures;
    };
    auto p0 = pull.then(js, [](jsg::Lock&) {}, kj::cp(expectFailure));
    auto p1 = branches[0]
                  ->pull(js, makeMockController(js, state1, js.null()), freshSignal(js))
                  .then(js, [](jsg::Lock&) {}, kj::cp(expectFailure));
    auto p2 = branches[1]
                  ->pull(js, makeMockController(js, state2, js.null()), freshSignal(js))
                  .then(js, [](jsg::Lock&) {}, kj::cp(expectFailure));
    auto promise = p0.then(js, [p1 = kj::mv(p1)](jsg::Lock& js) mutable {
      return kj::mv(p1);
    }).then(js, [p2 = kj::mv(p2)](jsg::Lock& js) mutable { return kj::mv(p2); });
    return env.context.awaitJs(js, kj::mv(promise));
  });
  KJ_EXPECT(failures == 3);
}

KJ_TEST("ReadableStreamNativeSource tee during an in-flight pull tolerates dropped branches") {
  TestFixture testFixture;
  MockControllerState state;
  testFixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto& js = env.js;

    auto source = js.alloc<ReadableStreamNativeSource>(env.context, kj::heap<ContentSource>(kData));
    auto pull = source->pull(js, makeMockController(js, state, js.null()), freshSignal(js));
    { auto branches KJ_UNUSED = source->tee(js); }
    // The read finishes with no branch waiting; its source is released then.
    return env.context.awaitJs(js, kj::mv(pull));
  });
  KJ_EXPECT(state.enqueued.size() == 0);
}

KJ_TEST("ReadableStreamNativeSource tee guards: consumed source") {
  TestFixture testFixture;
  MockControllerState state;
  kj::Maybe<kj::Exception> canceled;
  testFixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto& js = env.js;

    // A consumed (canceled) source refuses to tee.
    auto consumed = js.alloc<ReadableStreamNativeSource>(
        env.context, kj::heap<CancelableContentSource>(kData, canceled));
    consumed->cancel(js, kj::none);
    JSG_TRY(js) {
      auto branches KJ_UNUSED = consumed->tee(js);
      KJ_FAIL_REQUIRE("expected tee() of a consumed source to throw");
    }
    JSG_CATCH(exception) {
      auto e = js.exceptionToKj(kj::mv(exception));
      KJ_EXPECT(e.getDescription().contains("already been consumed"), e.getDescription());
    };

    // So does a source already teed while a read was in flight.
    auto source = js.alloc<ReadableStreamNativeSource>(env.context, kj::heap<ContentSource>(kData));
    auto pullPromise = source->pull(js, makeMockController(js, state, js.null()), freshSignal(js));
    auto branches KJ_UNUSED = source->tee(js);
    JSG_TRY(js) {
      auto again KJ_UNUSED = source->tee(js);
      KJ_FAIL_REQUIRE("expected a second tee() to throw");
    }
    JSG_CATCH(exception) {
      auto e = js.exceptionToKj(kj::mv(exception));
      KJ_EXPECT(e.getDescription().contains("already been consumed"), e.getDescription());
    };
    return env.context.awaitJs(js, kj::mv(pullPromise));
  });
}

KJ_TEST("ReadableStreamNativeSource instances carry the kNativeSource marker") {
  TestFixture testFixture;
  testFixture.runInIoContext([&](const TestFixture::Environment& env) {
    auto& js = env.js;

    // Template-created instances carry a private marker, not an ordinary API symbol.
    auto& handler = KJ_ASSERT_NONNULL(js.tryGetTypeHandler<jsg::Ref<ReadableStreamNativeSource>>());
    auto handle = handler.wrap(
        js, js.alloc<ReadableStreamNativeSource>(env.context, kj::heap<ContentSource>(kData)));
    auto obj = KJ_ASSERT_NONNULL(jsg::JsValue(handle).tryCast<jsg::JsObject>());

    auto symbol = jsg::JsValue(
        v8::Symbol::ForApi(js.v8Isolate, jsg::v8StrIntern(js.v8Isolate, "kNativeSource")));
    KJ_EXPECT(obj.getPrivate(js, "kNativeSource"_kj).isTrue());
    KJ_EXPECT(!obj.has(js, symbol, jsg::JsObject::HasOption::OWN));
  });
}

// =======================================================================================
// pumpTo of TypeScript-backed streams

// Builds a TestFixture with the TS_WEB_STREAMS autogate enabled, so the TypeScript streams
// implementation is active, and with streams_enable_constructors, which it consults as the C++
// implementation does, for the JavaScript-backed streams the tests construct.
WD_STRONG_BOOL(StripBomInReadAllText);

struct TsStreamsOptions {
  StripBomInReadAllText stripBom = StripBomInReadAllText::NO;
  // Off by default, so the TypeScript streams reproduce the C++ implementation's behaviors.
  bool specCompliantStreams = false;
};

TestFixture makeTsStreamsFixture(TsStreamsOptions options = {}) {
  // The fixture copies the flags as it is constructed.
  capnp::MallocMessageBuilder flagsMessage;
  auto flags = flagsMessage.initRoot<CompatibilityFlags>();
  flags.setStreamsJavaScriptControllers(true);
  flags.setStripBomInReadAllText(static_cast<bool>(options.stripBom));
  flags.setSpecCompliantStreams(options.specCompliantStreams);
  return TestFixture({
    .featureFlags = flags.asReader(),
    .autogateKeys = kj::arr(util::AutogateKey::TS_WEB_STREAMS),
  });
}

KJ_TEST("RPC readable stream length is available before its push resolves") {
  for (bool typescript: {false, true}) {
    auto fixture = typescript ? makeTsStreamsFixture() : TestFixture();
    for (auto content: {kData, ""_kj}) {
      for (bool metadata: {false, true}) {
        fixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
          auto& js = env.js;
          // Holding the pusher unresolved prevents both the push and its pipelined input
          // capability from settling, regardless of how much work hydration schedules.
          auto pusher = kj::newPromiseAndFulfiller<rpc::JsValue::ExternalPusher::Client>();
          RpcSerializerExternalHandler handler(RpcSerializerExternalHandler::TRANSFER,
              rpc::JsValue::ExternalPusher::Client(kj::mv(pusher.promise)), kj::none);
          jsg::Serializer serializer(js, {.externalHandler = handler});
          auto original =
              JsReadableStream::create(js, env.context, kj::heap<ContentSource>(content));
          original.serialize(js, serializer);
          serializer.release();

          capnp::BuilderCapabilityTable builderCaps;
          capnp::MallocMessageBuilder message;
          auto value = builderCaps.imbue(message.initRoot<rpc::JsValue>());
          value.adoptExternals(handler.build(capnp::Orphanage::getForMessageContaining(value)));
          auto descriptor = value.getExternals()[0].getReadableStream();
          KJ_EXPECT(descriptor.getIdentityLength().isKnown());
          KJ_EXPECT(descriptor.getIdentityLength().getKnown() == content.size());

          // The default unknown value models an old sender omitting identityLength.
          if (!metadata) descriptor.initIdentityLength().setUnknown();

          auto words = capnp::messageToFlatArray(message);
          capnp::FlatArrayMessageReader wireReader(words);
          capnp::ReaderCapabilityTable readerCaps(KJ_MAP(cap, builderCaps.getTable()) {
            return cap.map([](kj::Rc<capnp::ClientHook>& hook) { return hook.addRef(); });
          });
          auto receivedDescriptor = readerCaps.imbue(wireReader.getRoot<rpc::JsValue>())
                                        .getExternals()[0]
                                        .getReadableStream();
          KJ_EXPECT(receivedDescriptor.getIdentityLength().isKnown() == metadata);
          if (metadata) {
            KJ_EXPECT(receivedDescriptor.getIdentityLength().getKnown() == content.size());
          } else {
            KJ_EXPECT(receivedDescriptor.getIdentityLength().isUnknown());
          }
          auto received = hydrateRpcReadableStream(js, env.context, receivedDescriptor);
          auto expected = metadata ? kj::Maybe<uint64_t>(content.size()) : kj::none;
          KJ_EXPECT(received.tryGetLength(js) == expected, typescript, metadata);

          pusher.fulfiller->fulfill(env.context.getExternalPusher());
          auto consumed =
              received.text(js, kLimit).then(js, [content](jsg::Lock&, kj::String text) {
            KJ_EXPECT(text == content);
          });
          return env.context.awaitJs(js, kj::mv(consumed));
        });
      }
    }
  }
}

class LengthOnlySource final: public ReadableStreamSource {
 public:
  explicit LengthOnlySource(uint64_t length): length(length) {}

  kj::Promise<size_t> tryRead(void*, size_t, size_t) override {
    return kj::NEVER_DONE;
  }

  kj::Maybe<uint64_t> tryGetLength(StreamEncoding encoding) override {
    return encoding == StreamEncoding::IDENTITY ? kj::Maybe<uint64_t>(length) : kj::none;
  }

 private:
  uint64_t length;
};

KJ_TEST("RPC readable stream identity length retains the full UInt64 range") {
  for (bool typescript: {false, true}) {
    auto fixture = typescript ? makeTsStreamsFixture() : TestFixture();
    for (uint64_t length: {uint64_t{0}, (uint64_t{1} << 53) + 1, uint64_t{kj::maxValue}}) {
      fixture.runInIoContext([&](const TestFixture::Environment& env) {
        RpcSerializerExternalHandler handler(RpcSerializerExternalHandler::TRANSFER,
            rpc::JsValue::ExternalPusher::Client(
                kj::Promise<rpc::JsValue::ExternalPusher::Client>(kj::NEVER_DONE)),
            kj::none);
        jsg::Serializer serializer(env.js, {.externalHandler = handler});
        auto original =
            JsReadableStream::create(env.js, env.context, kj::heap<LengthOnlySource>(length));
        original.serialize(env.js, serializer);
        serializer.release();
        capnp::MallocMessageBuilder message;
        auto externals = handler.build(message.getOrphanage());
        auto descriptor = externals.get()[0].getReadableStream();
        KJ_EXPECT(descriptor.getIdentityLength().getKnown() == length);
        for (auto encoding:
            {StreamEncoding::IDENTITY, StreamEncoding::GZIP, StreamEncoding::BROTLI}) {
          descriptor.setEncoding(encoding);
          auto received = hydrateRpcReadableStream(env.js, env.context, descriptor.asReader());
          KJ_EXPECT(
              received.tryGetLength(env.js) == kj::Maybe<uint64_t>(length), typescript, encoding);
        }
        // This fixture only transfers metadata; its source never produces body bytes.
      });
    }
  }
}

// Settles after n event loop turns.
kj::Promise<void> settleTurns(int n) {
  for (int i = 0; i < n; i++) {
    co_await kj::evalLater([]() {});
  }
}

// Constructs a TypeScript ReadableStream over the given underlying source object (via
// the constructor exposed through the bootstrap's cpp_exports module) and adopts it as a
// TypeScript-backed JsReadableStream.
JsReadableStream makeTsStream(jsg::Lock& js, jsg::JsValue underlyingSource) {
  auto cppExports = KJ_ASSERT_NONNULL(tryGetBootstrapExport(js, "webstreams/cpp_exports"));
  auto exportsObj = KJ_ASSERT_NONNULL(cppExports.tryCast<jsg::JsObject>());
  auto constructor =
      KJ_ASSERT_NONNULL(exportsObj.get(js, "ReadableStream"_kj).tryCast<jsg::JsFunction>());
  return JsReadableStream(js, constructor.newInstance(js, underlyingSource).addRef(js));
}

// Builds a plain-JS underlying source (the queued backend) that enqueues kData once as
// bytes and closes.
jsg::JsValue makeQueuedByteSource(jsg::Lock& js) {
  auto underlying = js.obj();
  underlying.set(js, "start"_kj,
      jsg::JsValue(js.wrapSimpleFunction(
          js.v8Context(), [](jsg::Lock& js, const v8::FunctionCallbackInfo<v8::Value>& info) {
    auto controller = KJ_ASSERT_NONNULL(jsg::JsValue(info[0]).tryCast<jsg::JsObject>());
    auto enqueue = KJ_ASSERT_NONNULL(controller.get(js, "enqueue"_kj).tryCast<jsg::JsFunction>());
    enqueue.call(js, controller, jsg::JsUint8Array::create(js, kData.asBytes()));
    auto close = KJ_ASSERT_NONNULL(controller.get(js, "close"_kj).tryCast<jsg::JsFunction>());
    close.call(js, controller);
  })));
  return jsg::JsValue(underlying);
}

KJ_TEST("JsReadableStream pumpTo drains a TypeScript-backed native stream") {
  auto fixture = makeTsStreamsFixture();
  kj::Vector<kj::byte> collected;
  bool ended = false;
  fixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto& js = env.js;

    // Under the flag, create() produces a TypeScript-backed stream over the native
    // source; pumpTo() must extract it and pump at the C++ layer.
    auto stream = JsReadableStream::create(js, env.context, kj::heap<ContentSource>(kData));
    return stream.pumpTo(js, kj::heap<CollectingSink>(collected, ended), EndStream::YES)
        .then([](DeferredProxy<void> proxy) { return kj::mv(proxy.proxyTask); });
  });
  KJ_EXPECT(collected.asPtr() == kData.asBytes());
  KJ_EXPECT(ended);
}

KJ_TEST("JsReadableStream pumpTo of a TypeScript-backed stream honors EndStream::NO") {
  auto fixture = makeTsStreamsFixture();
  kj::Vector<kj::byte> collected;
  bool ended = false;
  fixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto& js = env.js;

    auto stream = JsReadableStream::create(js, env.context, kj::heap<ContentSource>(kData));
    return stream.pumpTo(js, kj::heap<CollectingSink>(collected, ended), EndStream::NO)
        .then([](DeferredProxy<void> proxy) { return kj::mv(proxy.proxyTask); });
  });
  KJ_EXPECT(collected.asPtr() == kData.asBytes());
  KJ_EXPECT(!ended);
}

KJ_TEST("JsReadableStream pumpTo emits stashed bytes before the source") {
  auto fixture = makeTsStreamsFixture();
  MockControllerState state;
  kj::Vector<kj::byte> collected;
  bool ended = false;
  fixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto& js = env.js;

    // Stash the whole content by abandoning a pull, then build a TypeScript stream over
    // the source. Extraction hands the stash to the pump as a prefix.
    auto source = js.alloc<ReadableStreamNativeSource>(env.context, kj::heap<ContentSource>(kData));
    auto controller = makeMockController(js, state, js.null());
    auto abortSignal = JsAbortSignal::create(js);
    auto pullPromise = source->pull(js, controller, abortSignal.addRef(js));
    abortSignal.triggerAbort(js, kj::none);

    auto promise = pullPromise.then(js, [&, source = source.addRef()](jsg::Lock& js) mutable {
      auto& handler =
          KJ_ASSERT_NONNULL(js.tryGetTypeHandler<jsg::Ref<ReadableStreamNativeSource>>());
      auto stream = makeTsStream(js, jsg::JsValue(handler.wrap(js, kj::mv(source))));
      auto pump = stream.pumpTo(js, kj::heap<CollectingSink>(collected, ended), EndStream::YES)
                      .then([](DeferredProxy<void> proxy) { return kj::mv(proxy.proxyTask); });
      return IoContext::current().awaitIo(js, kj::mv(pump));
    });
    return env.context.awaitJs(js, kj::mv(promise));
  });
  KJ_EXPECT(collected.asPtr() == kData.asBytes());
  KJ_EXPECT(ended);
}

KJ_TEST("JsReadableStream pumpTo of an already-completed native stream just finishes") {
  auto fixture = makeTsStreamsFixture();
  kj::Vector<kj::byte> collected;
  bool ended = false;
  fixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto& js = env.js;

    // The source completes (via cancel) before the stream is even constructed;
    // extraction of a closed stream is legal and the pump simply ends.
    auto source = js.alloc<ReadableStreamNativeSource>(env.context, kj::heap<ContentSource>(kData));
    source->cancel(js, kj::none);
    auto& handler = KJ_ASSERT_NONNULL(js.tryGetTypeHandler<jsg::Ref<ReadableStreamNativeSource>>());
    auto stream = makeTsStream(js, jsg::JsValue(handler.wrap(js, kj::mv(source))));
    return stream.pumpTo(js, kj::heap<CollectingSink>(collected, ended), EndStream::YES)
        .then([](DeferredProxy<void> proxy) { return kj::mv(proxy.proxyTask); });
  });
  KJ_EXPECT(collected.size() == 0);
  KJ_EXPECT(ended);
}

KJ_TEST("JsReadableStream pumpTo drains a TypeScript-backed queued stream") {
  auto fixture = makeTsStreamsFixture();
  kj::Vector<kj::byte> collected;
  bool ended = false;
  fixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto& js = env.js;

    // A plain JS underlying source (no native marker): the queued backend, pumped via
    // the internal DrainingReader.
    auto stream = makeTsStream(js, makeQueuedByteSource(js));
    return stream.pumpTo(js, kj::heap<CollectingSink>(collected, ended), EndStream::YES)
        .then([](DeferredProxy<void> proxy) { return kj::mv(proxy.proxyTask); });
  });
  KJ_EXPECT(collected.asPtr() == kData.asBytes());
  KJ_EXPECT(ended);
}

KJ_TEST("JsReadableStream pumpTo rejects when a queued stream produces non-byte chunks") {
  auto fixture = makeTsStreamsFixture();
  kj::Vector<kj::byte> collected;
  bool ended = false;
  fixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto& js = env.js;

    auto underlying = js.obj();
    underlying.set(js, "start"_kj,
        jsg::JsValue(js.wrapSimpleFunction(
            js.v8Context(), [](jsg::Lock& js, const v8::FunctionCallbackInfo<v8::Value>& info) {
      auto controller = KJ_ASSERT_NONNULL(jsg::JsValue(info[0]).tryCast<jsg::JsObject>());
      auto enqueue = KJ_ASSERT_NONNULL(controller.get(js, "enqueue"_kj).tryCast<jsg::JsFunction>());
      enqueue.call(js, controller, js.num(42));
    })));

    auto stream = makeTsStream(js, underlying);
    return stream.pumpTo(js, kj::heap<CollectingSink>(collected, ended), EndStream::YES)
        .then([](DeferredProxy<void> proxy) {
      return kj::mv(proxy.proxyTask);
    }).then([]() {
      KJ_FAIL_REQUIRE("expected the pump to reject");
    }, [](kj::Exception&& exception) {
      KJ_EXPECT(
          exception.getDescription().contains("did not return bytes"), exception.getDescription());
    });
  });
  KJ_EXPECT(!ended);
}

struct QueuedSourceCancels {
  uint count = 0;
  // What the source was last canceled with: an error's name and message, or anything else
  // converted to a string.
  kj::String reason;
};

// What a queued pump cancels its source with, with spec_compliant_streams, when the destination
// goes away and the sink gives no JavaScript reason.
constexpr kj::StringPtr kDestinationDisconnected =
    "AbortError: The stream's destination was disconnected."_kj;

// What JavaScript sees for a plain DISCONNECTED exception. Without spec_compliant_streams, a queued
// pump of a JavaScript stream cancels it with the sink's exception, as the C++ streams do, and so
// with this when the sink fails with a plain disconnect.
constexpr kj::StringPtr kNetworkConnectionLost = "Error: Network connection lost."_kj;

// Builds a plain-JS underlying source (the queued backend) that enqueues kData once as bytes,
// then closes if `close` is set or otherwise stays open with nothing more to produce, recording
// calls to its cancel algorithm.
jsg::JsValue makeCancelTrackingQueuedSource(
    jsg::Lock& js, QueuedSourceCancels& cancels, bool close) {
  auto underlying = js.obj();
  underlying.set(js, "start"_kj,
      jsg::JsValue(js.wrapSimpleFunction(
          js.v8Context(), [close](jsg::Lock& js, const v8::FunctionCallbackInfo<v8::Value>& info) {
    auto controller = KJ_ASSERT_NONNULL(jsg::JsValue(info[0]).tryCast<jsg::JsObject>());
    auto enqueue = KJ_ASSERT_NONNULL(controller.get(js, "enqueue"_kj).tryCast<jsg::JsFunction>());
    enqueue.call(js, controller, jsg::JsUint8Array::create(js, kData.asBytes()));
    if (close) {
      auto closeFn = KJ_ASSERT_NONNULL(controller.get(js, "close"_kj).tryCast<jsg::JsFunction>());
      closeFn.call(js, controller);
    }
  })));
  underlying.set(js, "cancel"_kj,
      jsg::JsValue(js.wrapSimpleFunction(js.v8Context(),
          [&cancels](jsg::Lock& js, const v8::FunctionCallbackInfo<v8::Value>& info) {
    ++cancels.count;
    auto reason = jsg::JsValue(info[0]);
    KJ_IF_SOME(error, reason.tryCast<jsg::JsObject>()) {
      cancels.reason = kj::str(
          error.get(js, "name"_kj).toString(js), ": ", error.get(js, "message"_kj).toString(js));
    } else {
      cancels.reason = reason.toString(js);
    }
  })));
  return jsg::JsValue(underlying);
}

// When the consumer of a pump goes away (e.g. the client disconnects and the HTTP layer drops the
// response-body pump) while the source is idle, the source's cancel algorithm must run so that it
// stops producing data. Without spec_compliant_streams, it is canceled with undefined, as the C++
// streams cancel the source of a dropped pump.
void testDroppedQueuedPumpCancelsSource(bool specCompliantStreams) {
  auto fixture = makeTsStreamsFixture({.specCompliantStreams = specCompliantStreams});
  QueuedSourceCancels cancels;
  kj::Vector<kj::byte> collected;
  bool ended = false;
  kj::Maybe<kj::Promise<DeferredProxy<void>>> pump;
  // Stands in for I/O the idle source would be waiting on, so that the IoContext does not abort
  // the request as hung.
  kj::Own<void> pendingEvent;

  auto request = fixture.newIncomingRequest();
  fixture.enterContext(*request, [&](const TestFixture::Environment& env) {
    auto& js = env.js;
    pendingEvent = env.context.registerPendingEvent();
    auto stream = makeTsStream(js, makeCancelTrackingQueuedSource(js, cancels, false));
    pump = stream.pumpTo(js, kj::heap<CollectingSink>(collected, ended), EndStream::YES);
  });

  fixture.pollEventLoop();
  KJ_ASSERT(collected.asPtr() == kData.asBytes());
  KJ_ASSERT(cancels.count == 0);

  // Drop the pump while it is parked waiting for more data.
  pump = kj::none;

  fixture.drainAndDestroy(kj::mv(request));
  KJ_EXPECT(cancels.count == 1);
  auto expected = specCompliantStreams ? kDestinationDisconnected : "undefined"_kj;
  KJ_EXPECT(cancels.reason == expected, cancels.reason);
  KJ_EXPECT(!ended);
}

KJ_TEST("JsReadableStream pumpTo of a queued TypeScript stream cancels it when dropped") {
  testDroppedQueuedPumpCancelsSource(false);
  testDroppedQueuedPumpCancelsSource(true);
}

// Dropping the pump while the sink is still writing cancels that write, and the loop touches the
// sink no more: no further write, no end() that would make the truncated body look complete, and
// no abort().
void testQueuedPumpDroppedDuringWrite(bool specCompliantStreams) {
  auto fixture = makeTsStreamsFixture({.specCompliantStreams = specCompliantStreams});
  QueuedSourceCancels cancels;
  StallingSinkCalls calls;
  kj::Maybe<kj::Promise<DeferredProxy<void>>> pump;

  auto request = fixture.newIncomingRequest();
  fixture.enterContext(*request, [&](const TestFixture::Environment& env) {
    auto& js = env.js;
    auto stream = makeTsStream(js, makeCancelTrackingQueuedSource(js, cancels, false));
    pump = stream.pumpTo(js, kj::heap<StallingSink>(calls, env.context), EndStream::YES);
  });

  fixture.pollEventLoop();
  KJ_ASSERT(calls.writes == 1);
  auto& pendingWrite = *KJ_ASSERT_NONNULL(calls.pendingWrite);
  KJ_ASSERT(pendingWrite.isWaiting());

  pump = kj::none;
  KJ_EXPECT(!pendingWrite.isWaiting(), "the write in flight was not canceled");
  // Should the write have survived the drop, its completion must not resume the loop either.
  pendingWrite.fulfill();
  fixture.pollEventLoop();

  fixture.drainAndDestroy(kj::mv(request));
  KJ_EXPECT(cancels.count == 1);
  auto expected = specCompliantStreams ? kDestinationDisconnected : "undefined"_kj;
  KJ_EXPECT(cancels.reason == expected, cancels.reason);
  KJ_EXPECT(calls.writes == 1);
  KJ_EXPECT(!calls.ended);
  KJ_EXPECT(!calls.aborted);
}

KJ_TEST("JsReadableStream pumpTo of a queued TypeScript stream dropped during a write") {
  testQueuedPumpDroppedDuringWrite(false);
  testQueuedPumpDroppedDuringWrite(true);
}

// Pumps a queued TypeScript stream that stays open into a sink that, once the source is idle,
// reports a disconnection with `exception`, and returns what the source was canceled with.
kj::String cancelReasonOnSinkDisconnect(kj::Exception exception, bool specCompliantStreams) {
  auto fixture = makeTsStreamsFixture({.specCompliantStreams = specCompliantStreams});
  QueuedSourceCancels cancels;
  auto disconnect = kj::newPromiseAndFulfiller<void>();
  kj::Maybe<kj::Promise<DeferredProxy<void>>> pump;
  // Stands in for I/O the idle source would be waiting on, so that the IoContext does not abort
  // the request as hung.
  kj::Own<void> pendingEvent;

  auto request = fixture.newIncomingRequest();
  fixture.enterContext(*request, [&](const TestFixture::Environment& env) {
    auto& js = env.js;
    pendingEvent = env.context.registerPendingEvent();
    auto stream = makeTsStream(js, makeCancelTrackingQueuedSource(js, cancels, false));
    auto sink = kj::heap<DisconnectableSink>(kj::mv(disconnect.promise), kj::mv(exception));
    pump = stream.pumpTo(js, kj::mv(sink), EndStream::YES);
  });

  fixture.pollEventLoop();
  KJ_ASSERT(cancels.count == 0);

  // The cancel settles the pump's pending read as done, which ends the pump.
  disconnect.fulfiller->fulfill();
  KJ_ASSERT_NONNULL(pump).wait(fixture.getWaitScope());
  pump = kj::none;

  fixture.drainAndDestroy(kj::mv(request));
  KJ_ASSERT(cancels.count == 1);
  return kj::mv(cancels.reason);
}

KJ_TEST("JsReadableStream pumpTo of a queued TypeScript stream whose sink disconnects") {
  // A sink that disconnects without a JavaScript reason, as an HTTP response body does when the
  // client goes away, cancels the source with the pump's AbortError, rather than with KJ's
  // description of the disconnect. Without spec_compliant_streams, it cancels the source with the
  // sink's exception, as the C++ streams do.
  for (bool specCompliantStreams: {false, true}) {
    auto reason = cancelReasonOnSinkDisconnect(
        KJ_EXCEPTION(DISCONNECTED, "connection reset"), specCompliantStreams);
    auto expected = specCompliantStreams ? kDestinationDisconnected : kNetworkConnectionLost;
    KJ_EXPECT(reason == expected, reason);
  }
}

KJ_TEST("JsReadableStream pumpTo of a queued TypeScript stream keeps a sink's JavaScript reason") {
  // A disconnect that carries a JavaScript error, as the peer of an RPC-transferred stream
  // reports a cancel, cancels the source with that error.
  for (bool specCompliantStreams: {false, true}) {
    auto reason = cancelReasonOnSinkDisconnect(
        JSG_KJ_EXCEPTION(DISCONNECTED, Error, "The peer canceled the stream."),
        specCompliantStreams);
    KJ_EXPECT(reason == "Error: The peer canceled the stream.", reason);
  }
}

// A write that fails with a plain disconnect cancels the source with the same AbortError as the
// sink's disconnect watch and the pump's drop, which race it when a client goes away; without
// spec_compliant_streams, with the sink's exception, as the C++ streams do. The pump itself fails
// with the sink's exception, as the C++ streams' pump does, and not with that exception converted
// to JavaScript and back, which awaiting the pump's JavaScript loop would log as an uncaught
// exception.
void testQueuedPumpWriteDisconnects(bool specCompliantStreams) {
  auto fixture = makeTsStreamsFixture({.specCompliantStreams = specCompliantStreams});
  QueuedSourceCancels cancels;
  fixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto& js = env.js;
    auto stream = makeTsStream(js, makeCancelTrackingQueuedSource(js, cancels, false));
    auto sink = kj::heap<FailingSink>(KJ_EXCEPTION(DISCONNECTED, "connection reset"));
    return stream.pumpTo(js, kj::mv(sink), EndStream::YES)
        .then([](DeferredProxy<void> proxy) {
      return kj::mv(proxy.proxyTask);
    }).then([]() {
      KJ_FAIL_REQUIRE("expected the pump to reject");
    }, [](kj::Exception&& exception) {
      KJ_EXPECT(exception.getType() == kj::Exception::Type::DISCONNECTED);
      KJ_EXPECT(exception.getDescription() == "connection reset", exception.getDescription());
    });
  });
  KJ_EXPECT(cancels.count == 1);
  auto expected = specCompliantStreams ? kDestinationDisconnected : kNetworkConnectionLost;
  KJ_EXPECT(cancels.reason == expected, cancels.reason);
}

KJ_TEST("JsReadableStream pumpTo of a queued TypeScript stream whose write disconnects") {
  testQueuedPumpWriteDisconnects(false);
  testQueuedPumpWriteDisconnects(true);
}

// A write that fails because the far end of an RPC-transferred stream canceled it carries the reason
// serialized in the exception's detail. The source is canceled with that value, not with the
// exception converted to a JavaScript error, which has lost it.
KJ_TEST("JsReadableStream pumpTo of a queued TypeScript stream cancels with a write's RPC reason") {
  for (bool specCompliantStreams: {false, true}) {
    auto fixture = makeTsStreamsFixture({.specCompliantStreams = specCompliantStreams});
    QueuedSourceCancels cancels;
    fixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
      auto& js = env.js;
      auto reason = KJ_EXCEPTION(DISCONNECTED, "the peer canceled the stream");
      jsg::Serializer serializer(js, jsg::Serializer::Options{.version = 15});
      serializer.write(js, jsg::JsValue(js.str("enough"_kj)));
      reason.setDetail(SERIALIZED_CANCEL_REASON_DETAIL_ID, serializer.release().data);
      auto stream = makeTsStream(js, makeCancelTrackingQueuedSource(js, cancels, false));
      return stream.pumpTo(js, kj::heap<FailingSink>(kj::mv(reason)), EndStream::YES)
          .then([](DeferredProxy<void> proxy) {
        return kj::mv(proxy.proxyTask);
      }).then([]() {
        KJ_FAIL_REQUIRE("expected the pump to reject");
      }, [](kj::Exception&& exception) {
        KJ_EXPECT(exception.getType() == kj::Exception::Type::DISCONNECTED);
      });
    });
    KJ_EXPECT(cancels.count == 1);
    KJ_EXPECT(cancels.reason == "enough", cancels.reason);
  }
}

// Once a write fails, the pump fails only when the cancel of its source settles, as the C++
// streams' pump does, and as pipeTo() does when its destination errors.
void testQueuedPumpFailsOnceCancelSettles(bool specCompliantStreams) {
  auto fixture = makeTsStreamsFixture({.specCompliantStreams = specCompliantStreams});
  kj::Maybe<kj::Promise<DeferredProxy<void>>> pump;
  kj::Maybe<jsg::JsRef<jsg::JsFunction>> settleCancel;
  // Stands in for I/O the source's cancel would be waiting on, so that the IoContext does not
  // abort the request as hung.
  kj::Own<void> pendingEvent;

  auto request = fixture.newIncomingRequest();
  fixture.enterContext(*request, [&](const TestFixture::Environment& env) {
    auto& js = env.js;
    pendingEvent = env.context.registerPendingEvent();
    auto parts = KJ_ASSERT_NONNULL(jsg::NonModuleScript::compile(js, R"js(
      (() => {
        let settle;
        const source = {
          start(controller) { controller.enqueue(new Uint8Array([1])); },
          cancel() { return new Promise((resolve) => { settle = resolve; }); },
        };
        return { source, settleCancel() { settle(); } };
      })()
    )js"_kj,
        "cancel-settles.js"_kj)
                                       .runAndReturn(js)
                                       .tryCast<jsg::JsObject>());
    settleCancel =
        KJ_ASSERT_NONNULL(parts.get(js, "settleCancel"_kj).tryCast<jsg::JsFunction>()).addRef(js);
    auto sink = kj::heap<FailingSink>(KJ_EXCEPTION(DISCONNECTED, "connection reset"));
    pump = makeTsStream(js, parts.get(js, "source"_kj)).pumpTo(js, kj::mv(sink), EndStream::YES);
  });

  fixture.pollEventLoop();
  auto& promise = KJ_ASSERT_NONNULL(pump);
  KJ_EXPECT(!promise.poll(fixture.getWaitScope()), "the pump failed before the cancel settled");

  fixture.enterContext(*request, [&](const TestFixture::Environment& env) {
    auto& js = env.js;
    auto settle = KJ_ASSERT_NONNULL(kj::mv(settleCancel));
    settleCancel = kj::none;
    settle.getHandle(js).call(js, js.undefined());
  });

  KJ_IF_SOME(exception,
      kj::runCatchingExceptions([&]() { promise.wait(fixture.getWaitScope()); })) {
    KJ_EXPECT(exception.getType() == kj::Exception::Type::DISCONNECTED);
    KJ_EXPECT(exception.getDescription() == "connection reset", exception.getDescription());
  } else {
    KJ_FAIL_EXPECT("expected the pump to reject");
  }
  pump = kj::none;
  fixture.drainAndDestroy(kj::mv(request));
}

KJ_TEST("JsReadableStream pumpTo of a queued TypeScript stream fails once its cancel settles") {
  testQueuedPumpFailsOnceCancelSettles(false);
  testQueuedPumpFailsOnceCancelSettles(true);
}

// An IdentityTransformStream's readable is a stream C++ implements as an internal one, which it
// pumps through KJ and never cancels: once the pump is dropped, the stream's writer sees a plain
// disconnect on its next write. Without spec_compliant_streams, the queued pump of the TypeScript
// stream cancels it with that disconnect; with the flag, with the pump's AbortError. Returns what
// the writer's next write rejects with.
kj::String lateIdentityWriteError(bool specCompliantStreams) {
  auto fixture = makeTsStreamsFixture({.specCompliantStreams = specCompliantStreams});
  kj::Vector<kj::byte> collected;
  bool ended = false;
  kj::Maybe<kj::Promise<DeferredProxy<void>>> pump;
  // Stands in for I/O the idle stream would be waiting on, so that the IoContext does not abort
  // the request as hung.
  kj::Own<void> pendingEvent;
  kj::Maybe<jsg::JsRef<jsg::JsObject>> writer;
  kj::String error;

  auto request = fixture.newIncomingRequest();
  fixture.enterContext(*request, [&](const TestFixture::Environment& env) {
    auto& js = env.js;
    pendingEvent = env.context.registerPendingEvent();
    auto identity =
        KJ_ASSERT_NONNULL(KJ_ASSERT_NONNULL(tryGetBootstrapExport(js, "webstreams/identity"))
                              .tryCast<jsg::JsObject>());
    auto constructor = KJ_ASSERT_NONNULL(
        identity.get(js, "IdentityTransformStream"_kj).tryCast<jsg::JsFunction>());
    auto pair = constructor.newInstance(js);
    auto readable = KJ_ASSERT_NONNULL(pair.get(js, "readable"_kj).tryCast<jsg::JsObject>());
    auto writable = KJ_ASSERT_NONNULL(pair.get(js, "writable"_kj).tryCast<jsg::JsObject>());
    writer = KJ_ASSERT_NONNULL(
        JSG_TRY_CAST_OBJECT(webstreams::invokeMethod(js, writable, "getWriter"_kj)))
                 .addRef(js);
    pump = JsReadableStream(js, readable.addRef(js))
               .pumpTo(js, kj::heap<CollectingSink>(collected, ended), EndStream::YES);
  });

  // Drop the pump while it is parked waiting for a write, and let its cancel run.
  fixture.pollEventLoop();
  pump = kj::none;
  fixture.pollEventLoop();

  fixture.enterContext(*request, [&](const TestFixture::Environment& env) {
    auto& js = env.js;
    auto ref = KJ_ASSERT_NONNULL(kj::mv(writer));
    writer = kj::none;
    auto write = KJ_ASSERT_NONNULL(JSG_TRY_CAST_PROMISE(webstreams::invokeMethod(
        js, ref.getHandle(js), "write"_kj, jsg::JsUint8Array::create(js, kData.asBytes()))));
    auto settled =
        js.toPromise(v8::Local<v8::Value>(write)).then(js, [&error](jsg::Lock&, jsg::Value) {
      error = kj::str("fulfilled");
    }, [&error](jsg::Lock& js, jsg::Value reason) {
      auto value = jsg::JsValue(reason.getHandle(js));
      KJ_IF_SOME(object, value.tryCast<jsg::JsObject>()) {
        error = kj::str(object.get(js, "name"_kj).toString(js), ": ",
            object.get(js, "message"_kj).toString(js));
      } else {
        error = value.toString(js);
      }
    });
    settled.markAsHandled(js);
  });

  fixture.pollEventLoop();
  fixture.drainAndDestroy(kj::mv(request));
  KJ_EXPECT(!ended);
  return kj::mv(error);
}

KJ_TEST("JsReadableStream pumpTo of a TypeScript IdentityTransformStream fails a late write") {
  auto withoutFlag = lateIdentityWriteError(false);
  KJ_EXPECT(withoutFlag == kNetworkConnectionLost, withoutFlag);
  auto withFlag = lateIdentityWriteError(true);
  KJ_EXPECT(withFlag == kDestinationDisconnected, withFlag);
}

KJ_TEST("JsReadableStream pumpTo of a queued TypeScript stream does not cancel it once done") {
  auto fixture = makeTsStreamsFixture();
  QueuedSourceCancels cancels;
  kj::Vector<kj::byte> collected;
  bool ended = false;
  kj::Maybe<kj::Promise<DeferredProxy<void>>> pump;

  auto request = fixture.newIncomingRequest();
  fixture.enterContext(*request, [&](const TestFixture::Environment& env) {
    auto& js = env.js;
    auto stream = makeTsStream(js, makeCancelTrackingQueuedSource(js, cancels, true));
    pump = stream.pumpTo(js, kj::heap<CollectingSink>(collected, ended), EndStream::YES);
  });

  KJ_ASSERT_NONNULL(pump).wait(fixture.getWaitScope());
  pump = kj::none;

  fixture.drainAndDestroy(kj::mv(request));
  KJ_EXPECT(collected.asPtr() == kData.asBytes());
  KJ_EXPECT(ended);
  KJ_EXPECT(cancels.count == 0);
}

KJ_TEST("JsReadableStream pumpTo of a queued TypeScript stream dropped in IoContext teardown") {
  // A pump can be owned by the IoContext's own task sets, in which case it is dropped while the
  // IoContext is being destroyed. There is nothing left to run the cancel algorithm in, so the
  // drop must be a safe no-op.
  auto fixture = makeTsStreamsFixture();
  QueuedSourceCancels cancels;
  kj::Vector<kj::byte> collected;
  bool ended = false;
  // Stands in for I/O the idle source would be waiting on, so that the IoContext does not abort
  // the request as hung.
  kj::Own<void> pendingEvent;

  auto request = fixture.newIncomingRequest();
  fixture.enterContext(*request, [&](const TestFixture::Environment& env) {
    auto& js = env.js;
    pendingEvent = env.context.registerPendingEvent();
    auto stream = makeTsStream(js, makeCancelTrackingQueuedSource(js, cancels, false));
    env.context.addTask(
        stream.pumpTo(js, kj::heap<CollectingSink>(collected, ended), EndStream::YES)
            .then([](DeferredProxy<void> proxy) { return kj::mv(proxy.proxyTask); }));
  });

  fixture.pollEventLoop();
  KJ_ASSERT(collected.asPtr() == kData.asBytes());

  // Destroying the request destroys the IoContext, and with it the task that owns the pump.
  fixture.drainAndDestroy(kj::mv(request));
  KJ_EXPECT(cancels.count == 0);
  KJ_EXPECT(!ended);
}

KJ_TEST("JsReadableStream pumpTo writes a queued stream's string chunks as UTF-8") {
  auto fixture = makeTsStreamsFixture();
  kj::Vector<kj::byte> collected;
  bool ended = false;
  fixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto& js = env.js;

    // Bytes, then strings, in one batch, as the legacy pump's valueToBytes() writes them.
    auto underlying = js.obj();
    underlying.set(js, "start"_kj,
        jsg::JsValue(js.wrapSimpleFunction(
            js.v8Context(), [](jsg::Lock& js, const v8::FunctionCallbackInfo<v8::Value>& info) {
      auto controller = KJ_ASSERT_NONNULL(jsg::JsValue(info[0]).tryCast<jsg::JsObject>());
      auto enqueue = KJ_ASSERT_NONNULL(controller.get(js, "enqueue"_kj).tryCast<jsg::JsFunction>());
      enqueue.call(js, controller, jsg::JsUint8Array::create(js, "ab"_kjb));
      enqueue.call(js, controller, js.str("cd"_kj));
      enqueue.call(js, controller, js.str("\xc3\xa9"_kj));
      auto close = KJ_ASSERT_NONNULL(controller.get(js, "close"_kj).tryCast<jsg::JsFunction>());
      close.call(js, controller);
    })));

    auto stream = makeTsStream(js, underlying);
    return stream.pumpTo(js, kj::heap<CollectingSink>(collected, ended), EndStream::YES)
        .then([](DeferredProxy<void> proxy) { return kj::mv(proxy.proxyTask); });
  });
  KJ_EXPECT(collected.asPtr() == "abcd\xc3\xa9"_kjb);
  KJ_EXPECT(ended);
}

KJ_TEST("JsReadableStream text() over the limit cancels a queued TypeScript stream") {
  auto fixture = makeTsStreamsFixture();
  kj::Maybe<kj::String> cancelReason;
  fixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto& js = env.js;

    // A queued source that enqueues kData and stays open, so the cancel that the limit
    // breach triggers reaches its cancel().
    auto underlying = js.obj();
    underlying.set(js, "start"_kj,
        jsg::JsValue(js.wrapSimpleFunction(
            js.v8Context(), [](jsg::Lock& js, const v8::FunctionCallbackInfo<v8::Value>& info) {
      auto controller = KJ_ASSERT_NONNULL(jsg::JsValue(info[0]).tryCast<jsg::JsObject>());
      auto enqueue = KJ_ASSERT_NONNULL(controller.get(js, "enqueue"_kj).tryCast<jsg::JsFunction>());
      enqueue.call(js, controller, jsg::JsUint8Array::create(js, kData.asBytes()));
    })));
    underlying.set(js, "cancel"_kj,
        jsg::JsValue(js.wrapSimpleFunction(js.v8Context(),
            [&cancelReason](jsg::Lock& js, const v8::FunctionCallbackInfo<v8::Value>& info) {
      cancelReason = jsg::JsValue(info[0]).toString(js);
    })));
    auto stream = makeTsStream(js, jsg::JsValue(underlying));

    auto promise = stream.text(js, kData.size() - 1).then(js, [](jsg::Lock& js, kj::String) {
      KJ_FAIL_REQUIRE("expected text() over the limit to reject");
    }, [](jsg::Lock& js, jsg::Value exception) {
      auto e = js.exceptionToKj(kj::mv(exception));
      KJ_EXPECT(e.getDescription() == "jsg.TypeError: Memory limit exceeded before EOF.",
          e.getDescription());
    });
    return env.context.awaitJs(js, kj::mv(promise));
  });
  KJ_EXPECT(KJ_ASSERT_NONNULL(cancelReason) == "TypeError: Memory limit exceeded before EOF.");
}

KJ_TEST("JsReadableStream text() rejects a declared length over the limit before reading") {
  auto fixture = makeTsStreamsFixture();
  kj::Maybe<kj::Exception> canceled;
  fixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto& js = env.js;

    // A native source declaring kData.size() bytes, consumed under a smaller limit: the
    // declaration alone settles it, with the message the C++ AllReader uses for a
    // Content-Length it cannot buffer, and the cancel reaches the source.
    auto stream = JsReadableStream::create(
        js, env.context, kj::heap<CancelableContentSource>(kData, canceled));

    auto promise = stream.text(js, kData.size() - 1).then(js, [](jsg::Lock& js, kj::String) {
      KJ_FAIL_REQUIRE("expected text() over the declared length to reject");
    }, [](jsg::Lock& js, jsg::Value exception) {
      auto e = js.exceptionToKj(kj::mv(exception));
      KJ_EXPECT(e.getDescription() == "jsg.TypeError: Memory limit would be exceeded before EOF.",
          e.getDescription());
    });
    return env.context.awaitJs(js, kj::mv(promise));
  });
  auto& e = KJ_ASSERT_NONNULL(canceled);
  KJ_EXPECT(e.getDescription().contains("Memory limit would be exceeded before EOF."),
      e.getDescription());
}

// A source that delivers `data` while declaring a total of `declared` bytes, if any, which may
// be untrue. Records the minimum of each read and the reason it is canceled with.
class DeclaringSource final: public ReadableStreamSource {
 public:
  DeclaringSource(kj::ArrayPtr<const kj::byte> data,
      kj::Maybe<uint64_t> declared,
      kj::Vector<size_t>& minimums,
      kj::Maybe<kj::Exception>& canceled)
      : data(data),
        declared(declared),
        minimums(minimums),
        canceled(canceled) {}

  kj::Promise<size_t> tryRead(void* buffer, size_t minBytes, size_t maxBytes) override {
    minimums.add(minBytes);
    auto amount = kj::min(maxBytes, data.size() - offset);
    kj::arrayPtr(static_cast<kj::byte*>(buffer), amount)
        .copyFrom(data.slice(offset, offset + amount));
    offset += amount;
    return amount;
  }

  kj::Maybe<uint64_t> tryGetLength(StreamEncoding encoding) override {
    if (encoding != StreamEncoding::IDENTITY) return kj::none;
    return declared.map([&](uint64_t total) { return total - kj::min(total, offset); });
  }

  void cancel(kj::Exception reason) override {
    canceled = kj::mv(reason);
  }

 private:
  kj::ArrayPtr<const kj::byte> data;
  kj::Maybe<uint64_t> declared;
  size_t offset = 0;
  kj::Vector<size_t>& minimums;
  kj::Maybe<kj::Exception>& canceled;
};

// Consumes a native TypeScript stream over a DeclaringSource with arrayBuffer() and reports
// the rejection's description, or the bytes it resolves with.
struct DeclaringConsumption {
  kj::Vector<size_t> minimums;
  kj::Maybe<kj::Exception> canceled;
  kj::Maybe<kj::String> rejection;
  kj::Maybe<kj::Array<kj::byte>> bytes;
  bool lockedAfter = false;
  bool disturbedAfter = false;
};

DeclaringConsumption consumeDeclaring(
    kj::ArrayPtr<const kj::byte> data, kj::Maybe<uint64_t> declared, uint64_t limit) {
  auto fixture = makeTsStreamsFixture();
  DeclaringConsumption result;
  fixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto& js = env.js;
    auto stream = JsReadableStream::create(js, env.context,
        kj::heap<DeclaringSource>(data, declared, result.minimums, result.canceled));
    auto promise = stream.arrayBuffer(js, limit).then(
        js, [&result](jsg::Lock& js, jsg::JsRef<jsg::JsArrayBuffer> buffer) {
      result.bytes = kj::heapArray(buffer.getHandle(js).asArrayPtr().asConst());
    }, [&result](jsg::Lock& js, jsg::Value exception) {
      result.rejection = kj::str(js.exceptionToKj(kj::mv(exception)).getDescription());
    });
    result.lockedAfter = stream.isLocked(js);
    result.disturbedAfter = stream.isDisturbed(js);
    return env.context.awaitJs(js, kj::mv(promise));
  });
  return result;
}

KJ_TEST("JsReadableStream consumption collects a native TypeScript stream from its source") {
  // The bytes are collected in C++ straight from the source, in reads of the whole declared
  // length (the JavaScript conduit asks for at least one byte at a time), and the stream is
  // handed off: locked and disturbed from the start of the consumption.
  auto result = consumeDeclaring(kData.asBytes(), kData.size(), kLimit);
  KJ_EXPECT(KJ_ASSERT_NONNULL(result.bytes).asPtr() == kData.asBytes());
  KJ_ASSERT(result.minimums.size() == 1, result.minimums.size());
  KJ_EXPECT(result.minimums[0] > kData.size(), result.minimums[0]);
  KJ_EXPECT(result.lockedAfter);
  KJ_EXPECT(result.disturbedAfter);
  KJ_EXPECT(result.canceled == kj::none);

  // Without a declared length, the reads are bounded by the read size, not the limit.
  auto undeclared = consumeDeclaring(kData.asBytes(), kj::none, kLimit);
  KJ_EXPECT(KJ_ASSERT_NONNULL(undeclared.bytes).asPtr() == kData.asBytes());
}

KJ_TEST("JsReadableStream consumption reads a declared length of up to 512 KiB at once") {
  // As the legacy AllReader does. Without a declaration, the same bytes take 128 KiB reads.
  auto data = kj::heapArray<kj::byte>(300 * 1024);
  data.asPtr().fill('x');
  auto declared = consumeDeclaring(data, data.size(), kLimit);
  KJ_EXPECT(KJ_ASSERT_NONNULL(declared.bytes).asPtr() == data.asPtr());
  KJ_ASSERT(declared.minimums.size() == 1, declared.minimums.size());
  KJ_EXPECT(declared.minimums[0] == data.size() + 1, declared.minimums[0]);

  auto undeclared = consumeDeclaring(data, kj::none, kLimit);
  KJ_EXPECT(KJ_ASSERT_NONNULL(undeclared.bytes).asPtr() == data.asPtr());
  KJ_EXPECT(undeclared.minimums.size() == 3, undeclared.minimums.size());
}

KJ_TEST("JsReadableStream consumption of a native stream holds it to its declared length") {
  // As the native conduit does: more bytes than declared, or fewer, fail the consumption
  // without canceling the source.
  auto over = consumeDeclaring(kData.asBytes(), 5, kLimit);
  KJ_EXPECT(KJ_ASSERT_NONNULL(over.rejection) ==
          "jsg.RangeError: native source delivered more bytes than its declared expectedLength",
      over.rejection);
  KJ_EXPECT(over.canceled == kj::none);

  auto under = consumeDeclaring(kData.asBytes(), kData.size() + 5, kLimit);
  KJ_EXPECT(KJ_ASSERT_NONNULL(under.rejection) ==
          "jsg.RangeError: native source closed before producing its declared expectedLength",
      under.rejection);
  KJ_EXPECT(under.canceled == kj::none);
}

KJ_TEST("JsReadableStream consumption of a native stream over the limit cancels its source") {
  auto result = consumeDeclaring(kData.asBytes(), kj::none, kData.size() - 1);
  KJ_EXPECT(
      KJ_ASSERT_NONNULL(result.rejection) == "jsg.TypeError: Memory limit exceeded before EOF.",
      result.rejection);
  auto& e = KJ_ASSERT_NONNULL(result.canceled);
  KJ_EXPECT(e.getDescription().contains("Memory limit exceeded before EOF."), e.getDescription());
}

KJ_TEST("JsReadableStream text() strips a native stream's BOM across several reads if flagged") {
  // Longer than one read, so the collected bytes come in several buffers.
  auto data = kj::heapArray<kj::byte>(UTF8_BOM_SIZE + 600 * 1024);
  data.first(UTF8_BOM_SIZE).copyFrom(kj::arrayPtr(UTF8_BOM, UTF8_BOM_SIZE));
  data.slice(UTF8_BOM_SIZE).fill('x');
  for (auto stripBom: {StripBomInReadAllText::YES, StripBomInReadAllText::NO}) {
    auto expected = stripBom ? data.slice(UTF8_BOM_SIZE) : data.asPtr();
    for (auto declared: {kj::Maybe<uint64_t>(data.size()), kj::Maybe<uint64_t>(kj::none)}) {
      auto fixture = makeTsStreamsFixture({.stripBom = stripBom});
      kj::Vector<size_t> minimums;
      kj::Maybe<kj::Exception> canceled;
      fixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
        auto& js = env.js;
        auto stream = JsReadableStream::create(
            js, env.context, kj::heap<DeclaringSource>(data, declared, minimums, canceled));
        auto promise = stream.text(js, kLimit).then(js, [&](jsg::Lock& js, kj::String text) {
          KJ_EXPECT(text.size() == expected.size(), text.size(), stripBom);
          KJ_EXPECT(text.asBytes() == expected.asConst(), stripBom);
        });
        return env.context.awaitJs(js, kj::mv(promise));
      });
      KJ_EXPECT(minimums.size() > 1, minimums.size());
    }
  }
}

KJ_TEST("JsReadableStream pumpTo of a locked TypeScript-backed stream throws") {
  auto fixture = makeTsStreamsFixture();
  kj::Vector<kj::byte> collected;
  bool ended = false;
  fixture.runInIoContext([&](const TestFixture::Environment& env) {
    auto& js = env.js;

    auto cppExports = KJ_ASSERT_NONNULL(tryGetBootstrapExport(js, "webstreams/cpp_exports"));
    auto exportsObj = KJ_ASSERT_NONNULL(cppExports.tryCast<jsg::JsObject>());
    auto constructor =
        KJ_ASSERT_NONNULL(exportsObj.get(js, "ReadableStream"_kj).tryCast<jsg::JsFunction>());
    auto streamObj = constructor.newInstance(js, jsg::JsValue(js.obj()));
    auto stream = JsReadableStream(js, streamObj.addRef(js));

    // Lock the stream by acquiring the internal draining reader, then verify the
    // legacy-parity precondition.
    auto acquire = KJ_ASSERT_NONNULL(
        exportsObj.get(js, "acquireReadableStreamDrainingReader"_kj).tryCast<jsg::JsFunction>());
    auto reader KJ_UNUSED = acquire.call(js, js.undefined(), jsg::JsValue(streamObj));
    KJ_EXPECT(stream.isLocked(js));

    JSG_TRY(js) {
      auto pump KJ_UNUSED =
          stream.pumpTo(js, kj::heap<CollectingSink>(collected, ended), EndStream::YES);
      KJ_FAIL_REQUIRE("expected pumpTo() of a locked stream to throw");
    }
    JSG_CATCH(exception) {
      auto e = js.exceptionToKj(kj::mv(exception));
      KJ_EXPECT(e.getDescription().contains("locked to a reader"), e.getDescription());
    };
  });
}

KJ_TEST("ReadableStreamNativeSource rejects concurrent pulls") {
  TestFixture testFixture;
  MockControllerState state;
  testFixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto& js = env.js;

    auto source = js.alloc<ReadableStreamNativeSource>(env.context, kj::heap<ContentSource>(kData));
    auto controller = makeMockController(js, state, js.null());

    auto pullPromise = source->pull(js, controller, freshSignal(js));

    // The conduit structurally guarantees pull serialization; the guard is defensive and
    // must fail loudly.
    JSG_TRY(js) {
      auto ignored KJ_UNUSED = source->pull(js, controller, freshSignal(js));
      KJ_FAIL_REQUIRE("expected concurrent pull() to throw");
    }
    JSG_CATCH(exception) {
      auto e = js.exceptionToKj(kj::mv(exception));
      KJ_EXPECT(e.getDescription().contains("already in flight"), e.getDescription());
    };

    auto promise = pullPromise.then(js, [&state](jsg::Lock& js) {
      // The original pull is unaffected by the rejected concurrent attempt.
      KJ_EXPECT(state.enqueued.size() == 1);
      KJ_EXPECT(state.enqueued[0].asPtr() == kData.asBytes());
    });
    return env.context.awaitJs(js, kj::mv(promise));
  });
}

// =======================================================================================
// The TypeScript conduit's side of the native source contract
//
// The conduit takes any object carrying the kNativeSource marker as a native source, so a
// scripted plain object stands in for ReadableStreamNativeSource here: the script settles
// each pull itself, and can break the contract.

// Every conduit script runs after this prologue, as the body of an async function whose
// `markers` argument provides private-slot labels and test-only native accessors.
// scriptedSource() builds a native source whose pull() records { controller, signal,
// resolve, reject } in `pulls` and stays pending until the script settles it.
// erroredBy(reader, read) waits for `read` and the reader's closed promise to reject with
// one error, closed first (the stream errors before the reads it ends settle), and returns
// the error.
constexpr kj::StringPtr kConduitScriptPrologue = R"js(
  const assert = (condition, message) => {
    if (!condition) throw new Error(message);
  };
  // Lets the reactions already queued run, and those they queue in turn.
  const microtasks = async () => {
    for (let i = 0; i < 10; i++) await undefined;
  };
  const markNativeSource = (source) => {
    markers.setPrivate(source, markers.kNativeSource, true);
    return source;
  };
  const scriptedSource = (members = {}) => {
    const pulls = [];
    const source = markNativeSource({
      pull(controller, signal) {
        const { promise, resolve, reject } = Promise.withResolvers();
        pulls.push({ controller, signal, resolve, reject });
        return promise;
      },
      ...members,
    });
    return { source, pulls };
  };
  const erroredBy = async (reader, read) => {
    const order = [];
    const rejection = (promise, name) => promise.then(
      (value) => {
        throw new Error(`${name} fulfilled with ${JSON.stringify(value)}`);
      },
      (reason) => {
        order.push(name);
        return reason;
      });
    const [closedError, readError] =
      await Promise.all([rejection(reader.closed, 'closed'), rejection(read, 'read')]);
    assert(closedError === readError, 'closed and the read rejected with different errors');
    assert(order.join() === 'closed,read', 'the read rejected before closed');
    return readError;
  };
)js"_kj;

// Runs `body` after kConduitScriptPrologue, and waits for the promise it returns.
kj::Promise<void> runConduitScript(const TestFixture::Environment& env, kj::StringPtr body) {
  auto& js = env.js;
  auto markers = js.obj();
  for (auto& name: kj::arr("kNativeSource"_kj, "kExtractNativeSource"_kj, "kNativeSink"_kj,
           "kExtractNativeSink"_kj)) {
    markers.set(js, name, js.str(name));
  }
  markers.set(js, "setPrivate"_kj,
      jsg::JsValue(js.wrapSimpleFunction(
          js.v8Context(), [](jsg::Lock& js, const v8::FunctionCallbackInfo<v8::Value>& args) {
    auto object = KJ_ASSERT_NONNULL(jsg::JsValue(args[0]).tryCast<jsg::JsObject>());
    auto name = KJ_ASSERT_NONNULL(jsg::JsValue(args[1]).tryCast<jsg::JsString>());
    object.setPrivate(js, name, jsg::JsValue(args[2]));
  })));
  markers.set(js, "getPrivate"_kj,
      jsg::JsValue(js.wrapReturningFunction(js.v8Context(),
          [](jsg::Lock& js,
              const v8::FunctionCallbackInfo<v8::Value>& args) -> v8::Local<v8::Value> {
    auto object = KJ_ASSERT_NONNULL(jsg::JsValue(args[0]).tryCast<jsg::JsObject>());
    auto name = KJ_ASSERT_NONNULL(jsg::JsValue(args[1]).tryCast<jsg::JsString>());
    return object.getPrivate(js, name);
  })));
  auto code = kj::str("(async (markers) => {", kConduitScriptPrologue, body, "})");
  auto fn = KJ_ASSERT_NONNULL(jsg::NonModuleScript::compile(js, code, "conduit-script.js"_kj)
                                  .runAndReturn(js)
                                  .tryCast<jsg::JsFunction>());
  auto promise = fn.call(js, js.undefined(), jsg::JsValue(markers));
  return env.context.awaitJs(js, js.toPromise(promise)).ignoreResult();
}

KJ_TEST("TypeScript native stream errors when its source enqueues an empty chunk") {
  auto fixture = makeTsStreamsFixture();
  fixture.runInIoContext([](const TestFixture::Environment& env) -> kj::Promise<void> {
    // ReadableStreamNativeSource never enqueues an empty chunk: a zero-byte read is its EOF,
    // which it signals with close(). The refusal errors the stream, so the read rejects with
    // it rather than handing the reader an empty chunk.
    return runConduitScript(env, R"js(
      const reader = new ReadableStream(markNativeSource({
        pull(controller) {
          controller.enqueue(new Uint8Array(0));
        },
      })).getReader();
      const error = await erroredBy(reader, reader.read());
      assert(error instanceof TypeError && error.message ===
        'enqueue() of an empty chunk is not supported for native streams; an empty ' +
          'answer means end-of-stream, so call close() instead',
        `errored with ${error}`);
    )js"_kj);
  });
}

KJ_TEST("TypeScript native stream errors when its source responds with zero bytes") {
  auto fixture = makeTsStreamsFixture();
  fixture.runInIoContext([](const TestFixture::Environment& env) -> kj::Promise<void> {
    // As with an empty chunk, a zero-byte answer to a BYOB read would mean end-of-stream,
    // which the source signals with close(). The refusal errors the stream, so the read
    // rejects with it.
    return runConduitScript(env, R"js(
      const reader = new ReadableStream(markNativeSource({
        pull(controller) {
          controller.byobRequest.respond(0);
        },
      })).getReader({ mode: 'byob' });
      const error = await erroredBy(reader, reader.read(new Uint8Array(4)));
      assert(error instanceof TypeError && error.message ===
        'respond(0) is not supported for native streams; an empty answer means ' +
          'end-of-stream, so call close() instead',
        `errored with ${error}`);
    )js"_kj);
  });
}

KJ_TEST("TypeScript native stream pulls its source one pull at a time") {
  // Without spec_compliant_streams, a second read of a native stream rejects while one is
  // pending, as in C++, so two reads wait together only with the flag.
  auto fixture = makeTsStreamsFixture({.specCompliantStreams = true});
  fixture.runInIoContext([](const TestFixture::Environment& env) -> kj::Promise<void> {
    // ReadableStreamNativeSource rejects a pull while one is in flight (above), so a read
    // made while a pull is pending waits for it to settle.
    return runConduitScript(env, R"js(
      const { source, pulls } = scriptedSource();
      const reader = new ReadableStream(source).getReader();
      const first = reader.read();
      const second = reader.read();
      assert(pulls.length === 1, `two reads started ${pulls.length} pulls`);
      pulls[0].controller.enqueue(new Uint8Array([1]));
      pulls[0].resolve();
      assert((await first).value[0] === 1, 'the first read missed its chunk');
      await microtasks();
      assert(pulls.length === 2, 'the second read did not pull once the first pull settled');
      pulls[1].controller.enqueue(new Uint8Array([2]));
      pulls[1].resolve();
      assert((await second).value[0] === 2, 'the second read missed its chunk');
    )js"_kj);
  });
}

KJ_TEST("TypeScript native stream waits out a pull its reader abandoned") {
  // Without spec_compliant_streams, releaseLock() throws while a read of a native stream is
  // pending, as in C++, so a reader abandons a pull only with the flag.
  auto fixture = makeTsStreamsFixture({.specCompliantStreams = true});
  fixture.runInIoContext([](const TestFixture::Environment& env) -> kj::Promise<void> {
    // Releasing the reader aborts its pull, and ReadableStreamNativeSource keeps the bytes
    // that pull would have delivered for the next one. The next pull starts once the
    // aborted one settles. A fulfillment is not the source's answer to anything, nor is a
    // rejection with the abort's reason, which reports only the abort.
    return runConduitScript(env, R"js(
      const settlements = {
        fulfilled: (pull) => pull.resolve(),
        'rejected with the abort reason': (pull) => pull.reject(pull.signal.reason),
      };
      for (const [outcome, settle] of Object.entries(settlements)) {
        const { source, pulls } = scriptedSource();
        const stream = new ReadableStream(source);
        const released = stream.getReader();
        const abandoned = released.read().then(() => undefined, (e) => e);
        released.releaseLock();
        assert(pulls[0].signal.aborted, 'releasing the reader did not abort its pull');
        assert((await abandoned) instanceof TypeError, 'releasing the reader left its read');
        const read = stream.getReader().read();
        assert(pulls.length === 1, `${outcome}: pulled while the aborted pull was pending`);
        settle(pulls[0]);
        await microtasks();
        assert(pulls.length === 2, `${outcome}: the new read did not pull`);
        pulls[1].controller.enqueue(new Uint8Array([7]));
        pulls[1].resolve();
        const { done, value } = await read;
        assert(!done && value[0] === 7, `${outcome}: the new read missed the next chunk`);
      }
    )js"_kj);
  });
}

KJ_TEST("TypeScript native stream starts every pull with an unaborted signal") {
  // Without spec_compliant_streams, releaseLock() throws while a read of a native stream is
  // pending, as in C++, so a reader abandons a pull only with the flag.
  auto fixture = makeTsStreamsFixture({.specCompliantStreams = true});
  fixture.runInIoContext([](const TestFixture::Environment& env) -> kj::Promise<void> {
    // A pull whose signal settles unaborted hands it on to the next pull; a pull after an
    // aborted one gets a new signal.
    return runConduitScript(env, R"js(
      const { source, pulls } = scriptedSource();
      const stream = new ReadableStream(source);
      let reader = stream.getReader();
      for (let i = 0; i < 2; i++) {
        const read = reader.read();
        pulls[i].controller.enqueue(new Uint8Array([i]));
        pulls[i].resolve();
        assert((await read).value[0] === i, `read ${i} missed its chunk`);
      }
      assert(pulls[1].signal === pulls[0].signal, 'a settled pull did not hand on its signal');
      const abandoned = reader.read().then(() => undefined, () => undefined);
      reader.releaseLock();
      await abandoned;
      assert(pulls[2].signal === pulls[1].signal && pulls[2].signal.aborted,
        'releasing the reader did not abort the reused signal');
      reader = stream.getReader();
      const read = reader.read();
      pulls[2].resolve();
      await microtasks();
      assert(pulls.length === 4, 'the new read did not pull');
      assert(pulls[3].signal !== pulls[2].signal && !pulls[3].signal.aborted,
        'the pull after an abort did not get a new signal');
      pulls[3].controller.enqueue(new Uint8Array([3]));
      pulls[3].resolve();
      assert((await read).value[0] === 3, 'the new read missed its chunk');
    )js"_kj);
  });
}

KJ_TEST("TypeScript native stream errors when a pull its reader abandoned fails") {
  // Without spec_compliant_streams, releaseLock() throws while a read of a native stream is
  // pending, as in C++, so a reader abandons a pull only with the flag.
  auto fixture = makeTsStreamsFixture({.specCompliantStreams = true});
  fixture.runInIoContext([](const TestFixture::Environment& env) -> kj::Promise<void> {
    // Any other rejection of the aborted pull is the source's error, as a live pull's is:
    // ReadableStreamNativeSource rejects with the failure of its read. The stream errors at
    // once, so the next reader's closed rejects whether or not it has a read waiting.
    return runConduitScript(env, R"js(
      const failure = new Error('the aborted read failed');
      for (const waiting of [false, true]) {
        const when = waiting ? 'with a read waiting' : 'with no read waiting';
        const { source, pulls } = scriptedSource();
        const stream = new ReadableStream(source);
        const released = stream.getReader();
        const abandoned = released.read().then(() => undefined, (e) => e);
        released.releaseLock();
        assert((await abandoned) instanceof TypeError, 'releasing the reader left its read');
        const reader = stream.getReader();
        const settled = [];
        const observe = (promise, name) => promise.then(
          () => settled.push(`${name} fulfilled`),
          (e) => settled.push(e === failure ? `${name} rejected` : `${name} rejected with ${e}`));
        observe(reader.closed, 'closed');
        if (waiting) observe(reader.read(), 'read');
        pulls[0].reject(failure);
        await microtasks();
        assert(pulls.length === 1, `${when}: pulled again after the aborted pull failed`);
        const expected = waiting ? 'closed rejected,read rejected' : 'closed rejected';
        assert(settled.join() === expected, `${when}: ${settled.join() || 'nothing settled'}`);
      }
    )js"_kj);
  });
}

KJ_TEST("TypeScript native stream errors when a pull settles without delivering") {
  auto fixture = makeTsStreamsFixture();
  fixture.runInIoContext([](const TestFixture::Environment& env) -> kj::Promise<void> {
    // A native source answers every pull by delivering, closing or erroring. A source that
    // settles a pull with none of them would be pulled again and again, so the stream errors
    // instead.
    return runConduitScript(env, R"js(
      const { source, pulls } = scriptedSource();
      const reader = new ReadableStream(source).getReader();
      const errored = erroredBy(reader, reader.read());
      pulls[0].resolve();
      await microtasks();
      assert(pulls.length === 1, 'pulled again after a pull that delivered nothing');
      const error = await errored;
      assert(error instanceof TypeError && error.message ===
        'native source pull settled without delivering, closing, or erroring; the ' +
          'source appears broken',
        `errored with ${error}`);
    )js"_kj);
  });
}

KJ_TEST("TypeScript native stream errors when its source ends short of its expectedLength") {
  auto fixture = makeTsStreamsFixture();
  fixture.runInIoContext([](const TestFixture::Environment& env) -> kj::Promise<void> {
    // A source that declares an expectedLength delivers exactly that many bytes. Ending
    // short of it errors the stream, whether by close() or by answering a read with fewer
    // bytes than its minimum, which ends the stream.
    return runConduitScript(env, R"js(
      {
        const { source, pulls } = scriptedSource({ expectedLength: 4n });
        const reader = new ReadableStream(source).getReader();
        const first = reader.read();
        pulls[0].controller.enqueue(new Uint8Array([1, 2]));
        pulls[0].resolve();
        assert((await first).value.length === 2, 'the first read missed its chunk');
        const errored = erroredBy(reader, reader.read());
        pulls[1].controller.close();
        const error = await errored;
        assert(error instanceof RangeError && error.message ===
          'native source closed before producing its declared expectedLength',
          `close() errored the stream with ${error}`);
      }
      {
        const { source, pulls } = scriptedSource({ expectedLength: 4n });
        const reader = new ReadableStream(source).getReader({ mode: 'byob' });
        const errored = erroredBy(reader, reader.read(new Uint8Array(4), { min: 3 }));
        const request = pulls[0].controller.byobRequest;
        request.view.set([1, 2]);
        request.respond(2);
        const error = await errored;
        assert(error instanceof RangeError && error.message ===
          'native source closed (via min-read under-delivery) before producing its ' +
            'declared expectedLength',
          `the short answer errored the stream with ${error}`);
      }
    )js"_kj);
  });
}

KJ_TEST("TypeScript native stream settles every read a cancel or close answers") {
  // Under spec_compliant_streams, which resolves the reads a cancel answers. Without it, they
  // reject with the reason, as in C++, and a rejection looks up no then.
  auto fixture = makeTsStreamsFixture({.specCompliantStreams = true});
  fixture.runInIoContext([](const TestFixture::Environment& env) -> kj::Promise<void> {
    // cancel(), and the source's close(), answer every pending read at once. A then getter
    // that releases the reader from the first read's result reaches none of the others: the
    // next read still resolves done rather than rejecting with the release.
    return runConduitScript(env, R"js(
      const ends = {
        cancel: (reader) => reader.cancel('bye'),
        close: (reader, pulls) => {
          pulls[0].controller.close();
          pulls[0].resolve();
        },
      };
      for (const mode of [undefined, 'byob']) {
        for (const [name, end] of Object.entries(ends)) {
          const { source, pulls } = scriptedSource();
          const reader = new ReadableStream(source).getReader({ mode });
          const read = () => mode === 'byob' ? reader.read(new Uint8Array(4)) : reader.read();
          const reads = [read(), read()];
          let fired = 0;
          Object.defineProperty(Object.prototype, 'then', {
            get() {
              if (Object.hasOwn(this, 'done') && fired++ === 0) reader.releaseLock();
              return undefined;
            },
            configurable: true,
          });
          const outcomes = [];
          try {
            const ended = end(reader, pulls);
            for (const pending of reads) {
              outcomes.push(await pending.then((result) => result.done, (e) => `${e}`));
            }
            await ended;
          } finally {
            delete Object.prototype.then;
          }
          assert(fired > 0, `${mode ?? 'default'} reads at ${name}: the then getter did not run`);
          assert(outcomes.join() === 'true,true',
            `${mode ?? 'default'} reads at ${name}: ${outcomes.join()}`);
        }
      }
    )js"_kj);
  });
}

KJ_TEST("TypeScript streams recognize only private native markers and hide extractors") {
  auto fixture = makeTsStreamsFixture();
  fixture.runInIoContext([](const TestFixture::Environment& env) -> kj::Promise<void> {
    // Native classification does not consult ordinary properties, symbols, or proxy traps.
    // Only the fixture's native accessor can create or inspect these private slots.
    return runConduitScript(env, R"js(
      const kinds = [
        [ReadableStream, markers.kNativeSource, markers.kExtractNativeSource, 'source'],
        [WritableStream, markers.kNativeSink, markers.kExtractNativeSink, 'sink'],
      ];
      for (const [Stream, marker, extractor, kind] of kinds) {
        const mark = (object, value = true) => {
          markers.setPrivate(object, marker, value);
          return object;
        };
        const native = new Stream(mark({}));
        assert(typeof markers.getPrivate(native, extractor) === 'function',
          `a private ${kind} marker was not taken`);
        assert(Object.getOwnPropertySymbols(native).length === 0,
          `the ${kind} extractor or brand was reflected`);
        assert(!Reflect.ownKeys(native).includes(extractor), `the ${kind} extractor was a property`);
        const isNative = (underlying) =>
          markers.getPrivate(new Stream(underlying), extractor) !== undefined;
        assert(!isNative({ [marker]: true, [Symbol.for(marker)]: true }),
          `an ordinary ${kind} marker was taken`);
        assert(!isNative(Object.create(mark({}))),
          `an inherited ${kind} marker was taken`);
        const accessor = Object.defineProperty({}, marker, {
          get() {
            throw new Error(`the ${kind} marker accessor ran`);
          },
        });
        assert(!isNative(accessor), `a ${kind} marker accessor was taken`);
        assert(!isNative(new Proxy({}, {
          getOwnPropertyDescriptor() { throw new Error(`the ${kind} descriptor trap ran`); },
        })), `a ${kind} proxy was taken`);
        let error;
        try {
          new Stream(mark({}, 'invalid'));
        } catch (e) {
          error = e;
        }
        assert(error instanceof TypeError &&
          error.message === `Invalid native stream ${kind} marker`,
          `a ${kind} marker of another value threw ${error}`);
      }
    )js"_kj);
  });
}

// =======================================================================================
// jsgTryUnwrap of TypeScript-backed streams

KJ_TEST("JsReadableStream::tryUnwrapTs adopts TypeScript streams and rejects impostors") {
  auto fixture = makeTsStreamsFixture();
  fixture.runInIoContext([&](const TestFixture::Environment& env) {
    auto& js = env.js;

    auto cppExports = KJ_ASSERT_NONNULL(tryGetBootstrapExport(js, "webstreams/cpp_exports"));
    auto exportsObj = KJ_ASSERT_NONNULL(cppExports.tryCast<jsg::JsObject>());
    auto constructor =
        KJ_ASSERT_NONNULL(exportsObj.get(js, "ReadableStream"_kj).tryCast<jsg::JsFunction>());
    auto streamObj = constructor.newInstance(js, jsg::JsValue(js.obj()));

    // A genuine TypeScript stream unwraps.
    auto unwrapped = KJ_ASSERT_NONNULL(JsReadableStream::tryUnwrapTs(js, jsg::JsValue(streamObj)));
    KJ_EXPECT(!unwrapped.isNull());
    KJ_EXPECT(!unwrapped.isLocked(js));

    // Unwrap ADOPTS the same underlying stream (it does not copy): locking through the
    // original JS handle is visible through the adopted JsReadableStream.
    auto acquire = KJ_ASSERT_NONNULL(
        exportsObj.get(js, "acquireReadableStreamDrainingReader"_kj).tryCast<jsg::JsFunction>());
    auto reader KJ_UNUSED = acquire.call(js, js.undefined(), jsg::JsValue(streamObj));
    KJ_EXPECT(unwrapped.isLocked(js));

    // Unwrap has no locked/disturbed preconditions (legacy parity): a locked stream
    // still unwraps; consumers enforce their own requirements.
    auto unwrappedWhileLocked =
        KJ_ASSERT_NONNULL(JsReadableStream::tryUnwrapTs(js, jsg::JsValue(streamObj)));
    KJ_EXPECT(unwrappedWhileLocked.isLocked(js));

    // Impostors do not unwrap: plain objects, primitives, and JSG resource objects that
    // are not streams all fail the brand check.
    KJ_EXPECT(JsReadableStream::tryUnwrapTs(js, jsg::JsValue(js.obj())) == kj::none);
    KJ_EXPECT(JsReadableStream::tryUnwrapTs(js, js.str("stream"_kj)) == kj::none);
    KJ_EXPECT(JsReadableStream::tryUnwrapTs(js, js.num(42.0)) == kj::none);
    auto& handler = KJ_ASSERT_NONNULL(js.tryGetTypeHandler<jsg::Ref<ReadableStreamNativeSource>>());
    auto sourceObj = jsg::JsValue(handler.wrap(
        js, js.alloc<ReadableStreamNativeSource>(env.context, kj::heap<ContentSource>(kData))));
    KJ_EXPECT(JsReadableStream::tryUnwrapTs(js, sourceObj) == kj::none);

    // An ordinary API symbol cannot forge the constructor's private brand.
    auto impostorObj = js.obj();
    impostorObj.setNonEnumerable(js, js.symbolInternal("kReadableStreamBrand"), js.boolean(true));
    KJ_EXPECT(JsReadableStream::tryUnwrapTs(js, jsg::JsValue(impostorObj)) == kj::none);
    {
      v8::Isolate::DisallowJavascriptExecutionScope noJs(
          js.v8Isolate, v8::Isolate::DisallowJavascriptExecutionScope::CRASH_ON_FAILURE);
      KJ_EXPECT(JsReadableStream::tryUnwrapTs(js, jsg::JsValue(streamObj)) != kj::none);
      KJ_EXPECT(JsReadableStream::tryUnwrapTs(js, jsg::JsValue(impostorObj)) == kj::none);
    }
  });
}

KJ_TEST("JsReadableStream::tryUnwrapTs is inert without the compat flag") {
  TestFixture testFixture;
  testFixture.runInIoContext([&](const TestFixture::Environment& env) {
    auto& js = env.js;
    // Without the flag there is no TypeScript implementation and no bootstrap export;
    // the guard must return none rather than reaching for the absent export.
    KJ_EXPECT(JsReadableStream::tryUnwrapTs(js, jsg::JsValue(js.obj())) == kj::none);
  });
}

// =======================================================================================
// tee of TypeScript-backed streams

KJ_TEST("JsReadableStream::tee splits a TypeScript-backed queued stream") {
  auto fixture = makeTsStreamsFixture();
  kj::Vector<kj::byte> collected1;
  kj::Vector<kj::byte> collected2;
  bool ended1 = false;
  bool ended2 = false;
  fixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto& js = env.js;

    auto stream = makeTsStream(js, makeQueuedByteSource(js));
    auto tee = stream.tee(js);
    // tee() consumes the wrapper, exactly like the legacy arm (Body::clone relies on it).
    KJ_EXPECT(stream.isNull());
    KJ_EXPECT(!tee.branch1.isNull());
    KJ_EXPECT(!tee.branch2.isNull());

    // Both branches produce the full content independently (pumped via the queued
    // drain-loop pump; both pumps run concurrently, sequenced only for awaiting).
    auto p1 = tee.branch1.pumpTo(js, kj::heap<CollectingSink>(collected1, ended1), EndStream::YES)
                  .then([](DeferredProxy<void> proxy) { return kj::mv(proxy.proxyTask); });
    auto p2 = tee.branch2.pumpTo(js, kj::heap<CollectingSink>(collected2, ended2), EndStream::YES)
                  .then([](DeferredProxy<void> proxy) { return kj::mv(proxy.proxyTask); });
    return p1.then([p2 = kj::mv(p2)]() mutable { return kj::mv(p2); });
  });
  KJ_EXPECT(collected1.asPtr() == kData.asBytes());
  KJ_EXPECT(collected2.asPtr() == kData.asBytes());
  KJ_EXPECT(ended1);
  KJ_EXPECT(ended2);
}

KJ_TEST("JsReadableStream::tee splits a TypeScript-backed native stream") {
  auto fixture = makeTsStreamsFixture();
  kj::Vector<kj::byte> collected1;
  kj::Vector<kj::byte> collected2;
  bool ended1 = false;
  bool ended2 = false;
  fixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto& js = env.js;

    // create() under the flag builds a TypeScript stream over the native source; the
    // C++ tee arm then routes through the TS tee, which drives the native tee hook
    // (ReadableStreamNativeSource::tee -> tryTee fast path here).
    auto stream = JsReadableStream::create(js, env.context, kj::heap<TeeableContentSource>(kData));
    auto tee = stream.tee(js);
    KJ_EXPECT(stream.isNull());

    auto p1 = tee.branch1.pumpTo(js, kj::heap<CollectingSink>(collected1, ended1), EndStream::YES)
                  .then([](DeferredProxy<void> proxy) { return kj::mv(proxy.proxyTask); });
    auto p2 = tee.branch2.pumpTo(js, kj::heap<CollectingSink>(collected2, ended2), EndStream::YES)
                  .then([](DeferredProxy<void> proxy) { return kj::mv(proxy.proxyTask); });
    return p1.then([p2 = kj::mv(p2)]() mutable { return kj::mv(p2); });
  });
  KJ_EXPECT(collected1.asPtr() == kData.asBytes());
  KJ_EXPECT(collected2.asPtr() == kData.asBytes());
  KJ_EXPECT(ended1);
  KJ_EXPECT(ended2);
}

KJ_TEST("JsReadableStream::tee of a locked TypeScript-backed stream throws") {
  auto fixture = makeTsStreamsFixture();
  fixture.runInIoContext([&](const TestFixture::Environment& env) {
    auto& js = env.js;

    auto cppExports = KJ_ASSERT_NONNULL(tryGetBootstrapExport(js, "webstreams/cpp_exports"));
    auto exportsObj = KJ_ASSERT_NONNULL(cppExports.tryCast<jsg::JsObject>());
    auto constructor =
        KJ_ASSERT_NONNULL(exportsObj.get(js, "ReadableStream"_kj).tryCast<jsg::JsFunction>());
    auto streamObj = constructor.newInstance(js, jsg::JsValue(js.obj()));
    auto stream = JsReadableStream(js, streamObj.addRef(js));

    auto acquire = KJ_ASSERT_NONNULL(
        exportsObj.get(js, "acquireReadableStreamDrainingReader"_kj).tryCast<jsg::JsFunction>());
    auto reader KJ_UNUSED = acquire.call(js, js.undefined(), jsg::JsValue(streamObj));
    KJ_EXPECT(stream.isLocked(js));

    JSG_TRY(js) {
      auto tee KJ_UNUSED = stream.tee(js);
      KJ_FAIL_REQUIRE("expected tee() of a locked stream to throw");
    }
    JSG_CATCH(exception) {
      auto e = js.exceptionToKj(kj::mv(exception));
      KJ_EXPECT(e.getDescription().contains("locked"), e.getDescription());
    };
    // The precondition throw happens before consumption: the wrapper is intact.
    KJ_EXPECT(!stream.isNull());
    KJ_EXPECT(stream.isLocked(js));
  });
}

// =======================================================================================
// buffer-backed streams under the TypeScript implementation

// A stand-in for the JSG type wrapper accepted by JsReadableStream::jsgWrap. Wrapping a
// TypeScript-backed stream never consults the wrapper (the TS object IS the handle), so
// reaching the legacy arm -- the only jsgWrap path that calls wrap() -- means the stream
// was legacy-backed: fail loudly.
struct RequireTsBackedWrapper {
  v8::Local<v8::Value> wrap(jsg::Lock&,
      v8::Local<v8::Context>,
      kj::Maybe<v8::Local<v8::Object>>,
      jsg::Ref<ReadableStream>) {
    KJ_FAIL_ASSERT("expected a TypeScript-backed stream, got a legacy-backed one");
  }
};

KJ_TEST("JsReadableStream buffer-backed streams are TypeScript-backed under the flag") {
  auto fixture = makeTsStreamsFixture();
  fixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto& js = env.js;

    JsReadableStream stream(js, kj::str(kData));
    KJ_EXPECT(stream.isBufferBacked());
    KJ_EXPECT(KJ_ASSERT_NONNULL(stream.tryGetLength(js)) == kData.size());

    // The constructed stream is the TypeScript implementation's object: wrapping yields
    // the TS handle without consulting the type wrapper, and the handle carries the TS
    // private brand (tryUnwrapTs adopts it).
    RequireTsBackedWrapper wrapper;
    auto handle =
        JsReadableStream::jsgWrap(wrapper, js, js.v8Context(), kj::none, stream.addRef(js));
    KJ_EXPECT(JsReadableStream::tryUnwrapTs(js, handle) != kj::none);

    // Consumption drains the buffer contents through the TS conduit.
    auto promise = stream.text(js, kLimit).then(js, JSG_VISITABLE_LAMBDA((stream = kj::mv(stream)), (stream), (jsg::Lock& js, kj::String text) {
      KJ_EXPECT(text == kData);
      KJ_EXPECT(stream.isDisturbed(js));
      // Consumption leaves the wrapper buffer-backed and therefore
      // rewindable.
      KJ_EXPECT(stream.isBufferBacked());
    }));
    return env.context.awaitJs(js, kj::mv(promise));
  });
}

KJ_TEST("JsReadableStream tryClone rewinds a TypeScript-backed buffer stream") {
  auto fixture = makeTsStreamsFixture();
  fixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto& js = env.js;

    JsReadableStream stream(js, kj::str(kData));
    auto promise = stream.text(js, kLimit)
                       .then(js,
                           JSG_VISITABLE_LAMBDA((stream = kj::mv(stream)), (stream),
                               (jsg::Lock& js, kj::String) {
                                 KJ_EXPECT(stream.isDisturbed(js));
                                 // The clone is a fresh, independent, rewindable TypeScript-backed stream
                                 // over the same bytes, even though the original has been consumed. This
                                 // is the property fetch() redirect handling relies upon.
                                 auto clone = KJ_ASSERT_NONNULL(stream.tryClone(js));
                                 KJ_EXPECT(clone.isBufferBacked());
                                 KJ_EXPECT(!clone.isDisturbed(js));
                                 return clone.text(js, kLimit);
                               }))
                       .then(js, [](jsg::Lock& js, kj::String text) { KJ_EXPECT(text == kData); });
    return env.context.awaitJs(js, kj::mv(promise));
  });
}

KJ_TEST("JsReadableStream tee of a TypeScript-backed buffer stream carries the buffer") {
  auto fixture = makeTsStreamsFixture();
  fixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto& js = env.js;

    JsReadableStream stream(js, kj::str(kData));
    auto tee = stream.tee(js);
    KJ_EXPECT(stream.isNull());
    KJ_EXPECT(tee.branch1.isBufferBacked());
    KJ_EXPECT(tee.branch2.isBufferBacked());

    auto promise = tee.branch1.text(js, kLimit)
                       .then(js,
                           JSG_VISITABLE_LAMBDA((branch2 = kj::mv(tee.branch2)), (branch2),
                               (jsg::Lock& js, kj::String text) {
                                 KJ_EXPECT(text == kData);
                                 return branch2.text(js, kLimit);
                               }))
                       .then(js, [](jsg::Lock& js, kj::String text) { KJ_EXPECT(text == kData); });
    return env.context.awaitJs(js, kj::mv(promise));
  });
}

// Invalid UTF-8 (a stray continuation byte, a byte that never appears in UTF-8, and a truncated
// sequence) around valid UTF-8 and an embedded NUL.
constexpr kj::StringPtr kNotUtf8 = "\x80\xff\xe2\x82 caf\xc3\xa9\0end"_kj;

KJ_TEST("JsReadableStream text() returns the stream's bytes undecoded") {
  // Body::formData() parses text()'s result as bytes, so a UTF-8 decode, which replaces each
  // invalid sequence with U+FFFD, would corrupt binary file parts.
  for (bool typescript: {false, true}) {
    auto fixture = typescript ? makeTsStreamsFixture() : TestFixture();
    fixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
      auto& js = env.js;

      JsReadableStream stream(js, kj::str(kNotUtf8));
      auto promise = stream.text(js, kLimit).then(js, [typescript](jsg::Lock&, kj::String text) {
        KJ_EXPECT(text == kNotUtf8, typescript, kj::encodeHex(text.asBytes()));
      });
      return env.context.awaitJs(js, kj::mv(promise));
    });
  }
}

KJ_TEST("JsReadableStream pumpTo drains a TypeScript-backed buffer stream") {
  auto fixture = makeTsStreamsFixture();
  kj::Vector<kj::byte> collected;
  bool ended = false;
  fixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto& js = env.js;

    // Buffer-backed streams under the flag are native-backed TypeScript streams over the
    // shared in-memory source: pumpTo extracts the source and pumps at the C++ layer.
    JsReadableStream stream(js, kj::str(kData));
    return stream.pumpTo(js, kj::heap<CollectingSink>(collected, ended), EndStream::YES)
        .then([](DeferredProxy<void> proxy) { return kj::mv(proxy.proxyTask); });
  });
  KJ_EXPECT(collected.asPtr() == kData.asBytes());
  KJ_EXPECT(ended);
}

// =======================================================================================
// detach of TypeScript-backed streams

KJ_TEST("JsReadableStream detach takes over a TypeScript-backed native stream") {
  auto fixture = makeTsStreamsFixture();
  kj::Vector<kj::byte> collected;
  bool ended = false;
  fixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto& js = env.js;

    auto stream = JsReadableStream::create(js, env.context, kj::heap<ContentSource>(kData));
    auto detached = stream.detach(js);
    // The original still holds the (now locked and disturbed) husk...
    KJ_EXPECT(!stream.isNull());
    KJ_EXPECT(stream.isDisturbed(js));
    KJ_EXPECT(stream.isLocked(js));
    // ...while the detached stream took over the source, starting fresh.
    KJ_EXPECT(!detached.isDisturbed(js));
    KJ_EXPECT(!detached.isLocked(js));

    return detached.pumpTo(js, kj::heap<CollectingSink>(collected, ended), EndStream::YES)
        .then([](DeferredProxy<void> proxy) { return kj::mv(proxy.proxyTask); });
  });
  KJ_EXPECT(collected.asPtr() == kData.asBytes());
  KJ_EXPECT(ended);
}

KJ_TEST("JsReadableStream detach of a TypeScript-backed buffer stream stays rewindable") {
  auto fixture = makeTsStreamsFixture();
  fixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto& js = env.js;

    JsReadableStream stream(js, kj::str(kData));
    auto detached = stream.detach(js);
    KJ_EXPECT(stream.isDisturbed(js));
    KJ_EXPECT(stream.isLocked(js));
    // The detached stream carries the retransmit buffer forward: it is itself
    // buffer-backed (rewindable), like the legacy arm.
    KJ_EXPECT(detached.isBufferBacked());
    KJ_EXPECT(!detached.isDisturbed(js));

    auto promise = detached.text(js, kLimit).then(js, [](jsg::Lock& js, kj::String text) {
      KJ_EXPECT(text == kData);
    });
    return env.context.awaitJs(js, kj::mv(promise));
  });
}

KJ_TEST("JsReadableStream detach transfers a queued TypeScript stream's cursor") {
  auto fixture = makeTsStreamsFixture();
  kj::Vector<kj::byte> collected;
  bool ended = false;
  fixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto& js = env.js;

    // A queued (plain JS underlying source) stream: detach must move the cursor to the
    // detached stream on the shared queue.
    auto stream = makeTsStream(js, makeQueuedByteSource(js));
    auto detached = stream.detach(js);
    KJ_EXPECT(stream.isDisturbed(js));
    KJ_EXPECT(stream.isLocked(js));
    KJ_EXPECT(!detached.isDisturbed(js));

    return detached.pumpTo(js, kj::heap<CollectingSink>(collected, ended), EndStream::YES)
        .then([](DeferredProxy<void> proxy) { return kj::mv(proxy.proxyTask); });
  });
  KJ_EXPECT(collected.asPtr() == kData.asBytes());
  KJ_EXPECT(ended);
}

KJ_TEST("JsReadableStream detach of a partially-read queued TypeScript stream") {
  auto fixture = makeTsStreamsFixture();
  kj::Vector<kj::byte> collected;
  bool ended = false;
  fixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto& js = env.js;

    // Two chunks; the first is consumed through a real reader before the detach, so the
    // moved cursor must resume at the second chunk.
    auto underlying = js.obj();
    underlying.set(js, "start"_kj,
        jsg::JsValue(js.wrapSimpleFunction(
            js.v8Context(), [](jsg::Lock& js, const v8::FunctionCallbackInfo<v8::Value>& info) {
      auto controller = KJ_ASSERT_NONNULL(jsg::JsValue(info[0]).tryCast<jsg::JsObject>());
      auto enqueue = KJ_ASSERT_NONNULL(controller.get(js, "enqueue"_kj).tryCast<jsg::JsFunction>());
      enqueue.call(js, controller, jsg::JsUint8Array::create(js, "hello "_kj.asBytes()));
      enqueue.call(js, controller, jsg::JsUint8Array::create(js, "world"_kj.asBytes()));
      auto close = KJ_ASSERT_NONNULL(controller.get(js, "close"_kj).tryCast<jsg::JsFunction>());
      close.call(js, controller);
    })));

    auto cppExports = KJ_ASSERT_NONNULL(tryGetBootstrapExport(js, "webstreams/cpp_exports"));
    auto exportsObj = KJ_ASSERT_NONNULL(cppExports.tryCast<jsg::JsObject>());
    auto constructor =
        KJ_ASSERT_NONNULL(exportsObj.get(js, "ReadableStream"_kj).tryCast<jsg::JsFunction>());
    auto streamObj = constructor.newInstance(js, jsg::JsValue(underlying));
    auto stream = JsReadableStream(js, streamObj.addRef(js));

    // Read the first chunk through the real JS reader machinery.
    auto reader = KJ_ASSERT_NONNULL(
        JSG_TRY_CAST_OBJECT(webstreams::invokeMethod(js, streamObj, "getReader"_kj)));
    auto readPromise = js.toPromise(v8::Local<v8::Value>(
        KJ_ASSERT_NONNULL(JSG_TRY_CAST_PROMISE(webstreams::invokeMethod(js, reader, "read"_kj)))));

    auto promise = readPromise.then(js,
        JSG_VISITABLE_LAMBDA(
            (stream = kj::mv(stream), reader = jsg::JsRef(js, reader), &collected, &ended),
            (stream, reader), (jsg::Lock & js, jsg::Value result) mutable {
              // Release the reader: the stream is left unlocked but disturbed.
              webstreams::invokeMethod(js, reader.getHandle(js), "releaseLock"_kj);
              KJ_EXPECT(stream.isDisturbed(js));
              KJ_EXPECT(!stream.isLocked(js));

              // Disturbed without IgnoreDisturbed: rejected with the legacy text.
              JSG_TRY(js) {
              auto detached KJ_UNUSED = stream.detach(js);
              KJ_FAIL_REQUIRE("expected detach() of a disturbed stream to throw");
              }
              JSG_CATCH(exception) {
              auto e = js.exceptionToKj(kj::mv(exception));
              KJ_EXPECT(e.getDescription().contains("already been read"), e.getDescription());
              };

              // With IgnoreDisturbed::YES the takeover succeeds, resuming at the second chunk.
              auto detached = stream.detach(js, IgnoreDisturbed::YES);
              KJ_EXPECT(stream.isLocked(js));
              KJ_EXPECT(stream.isDisturbed(js));
              auto pump =
                  detached.pumpTo(js, kj::heap<CollectingSink>(collected, ended), EndStream::YES)
                      .then([](DeferredProxy<void> proxy) { return kj::mv(proxy.proxyTask); });
              return IoContext::current().awaitIo(js, kj::mv(pump));
            }));
    return env.context.awaitJs(js, kj::mv(promise));
  });
  KJ_EXPECT(collected.asPtr() == "world"_kj.asBytes());
  KJ_EXPECT(ended);
}

KJ_TEST("JsReadableStream detach of a locked TypeScript-backed stream throws") {
  auto fixture = makeTsStreamsFixture();
  fixture.runInIoContext([&](const TestFixture::Environment& env) {
    auto& js = env.js;

    auto cppExports = KJ_ASSERT_NONNULL(tryGetBootstrapExport(js, "webstreams/cpp_exports"));
    auto exportsObj = KJ_ASSERT_NONNULL(cppExports.tryCast<jsg::JsObject>());
    auto constructor =
        KJ_ASSERT_NONNULL(exportsObj.get(js, "ReadableStream"_kj).tryCast<jsg::JsFunction>());
    auto streamObj = constructor.newInstance(js, jsg::JsValue(js.obj()));
    auto stream = JsReadableStream(js, streamObj.addRef(js));

    auto reader KJ_UNUSED = webstreams::invokeMethod(js, streamObj, "getReader"_kj);
    KJ_EXPECT(stream.isLocked(js));

    JSG_TRY(js) {
      auto detached KJ_UNUSED = stream.detach(js);
      KJ_FAIL_REQUIRE("expected detach() of a locked stream to throw");
    }
    JSG_CATCH(exception) {
      auto e = js.exceptionToKj(kj::mv(exception));
      KJ_EXPECT(e.getDescription().contains("locked to a reader"), e.getDescription());
    };
    // The precondition throw leaves the original intact (and still locked).
    KJ_EXPECT(!stream.isNull());
    KJ_EXPECT(stream.isLocked(js));
  });
}

KJ_TEST("JsReadableStream detach of a closed TypeScript-backed stream yields a closed stream") {
  auto fixture = makeTsStreamsFixture();
  kj::Vector<kj::byte> collected;
  bool ended = false;
  fixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto& js = env.js;

    // A queued source that closes immediately without enqueuing: the stream is closed but
    // undisturbed, so detach() succeeds and produces a closed (state-copy) stream.
    auto underlying = js.obj();
    underlying.set(js, "start"_kj,
        jsg::JsValue(js.wrapSimpleFunction(
            js.v8Context(), [](jsg::Lock& js, const v8::FunctionCallbackInfo<v8::Value>& info) {
      auto controller = KJ_ASSERT_NONNULL(jsg::JsValue(info[0]).tryCast<jsg::JsObject>());
      auto close = KJ_ASSERT_NONNULL(controller.get(js, "close"_kj).tryCast<jsg::JsFunction>());
      close.call(js, controller);
    })));
    auto stream = makeTsStream(js, jsg::JsValue(underlying));
    auto detached = stream.detach(js);
    KJ_EXPECT(stream.isDisturbed(js));
    KJ_EXPECT(stream.isLocked(js));

    // The detached stream reads as immediately-EOF.
    return detached.pumpTo(js, kj::heap<CollectingSink>(collected, ended), EndStream::YES)
        .then([](DeferredProxy<void> proxy) { return kj::mv(proxy.proxyTask); });
  });
  KJ_EXPECT(collected.size() == 0);
  KJ_EXPECT(ended);
}

// A ReadableStreamSource that reports a (pretend) pre-encoded gzip length in addition to
// its identity length, and prefers GZIP delivery, mimicking system streams whose bytes are
// stored encoded and can be passed through without a recompression round trip.
class EncodedLengthSource final: public ReadableStreamSource {
 public:
  kj::Promise<size_t> tryRead(void* buffer, size_t minBytes, size_t maxBytes) override {
    return static_cast<size_t>(0);  // Immediate EOF; only the length reporting matters here.
  }

  kj::Maybe<uint64_t> tryGetLength(StreamEncoding encoding) override {
    if (encoding == StreamEncoding::IDENTITY) return kIdentityLength;
    if (encoding == StreamEncoding::GZIP) return kGzipLength;
    return kj::none;
  }

  StreamEncoding getPreferredEncoding() override {
    return StreamEncoding::GZIP;
  }

  static constexpr uint64_t kIdentityLength = 100;
  static constexpr uint64_t kGzipLength = 42;
};

KJ_TEST("JsReadableStream tryGetLength forwards the encoding to a native TypeScript stream") {
  auto fixture = makeTsStreamsFixture();
  fixture.runInIoContext([&](const TestFixture::Environment& env) {
    auto& js = env.js;

    auto stream = JsReadableStream::create(js, env.context, kj::heap<EncodedLengthSource>());
    KJ_EXPECT(KJ_ASSERT_NONNULL(stream.tryGetLength(js)) == EncodedLengthSource::kIdentityLength);
    // Non-identity encodings are answered by the underlying source (legacy
    // internal-controller parity): the pre-encoded gzip length, NOT the identity length.
    KJ_EXPECT(KJ_ASSERT_NONNULL(stream.tryGetLength(js, StreamEncoding::GZIP)) ==
        EncodedLengthSource::kGzipLength);
  });
}

KJ_TEST("ReadableStreamNativeSource encoded length is unknown while a read is in flight") {
  TestFixture testFixture;
  MockControllerState state;
  testFixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto& js = env.js;

    auto source =
        js.alloc<ReadableStreamNativeSource>(env.context, kj::heap<EncodedLengthSource>());
    KJ_EXPECT(KJ_ASSERT_NONNULL(source->tryGetLength(StreamEncoding::GZIP)) ==
        EncodedLengthSource::kGzipLength);

    // The read's bytes are identity bytes drawn from the source, so the source's encoded
    // length no longer describes the remainder.
    auto pull = source->pull(js, makeMockController(js, state, js.null()), freshSignal(js));
    KJ_EXPECT(source->tryGetLength(StreamEncoding::GZIP) == kj::none);
    KJ_EXPECT(KJ_ASSERT_NONNULL(source->tryGetLength(StreamEncoding::IDENTITY)) ==
        EncodedLengthSource::kIdentityLength);
    return env.context.awaitJs(js, kj::mv(pull));
  });
}

KJ_TEST("JsReadableStream tryGetLength answers none for encoded queries on non-native streams") {
  auto fixture = makeTsStreamsFixture();
  fixture.runInIoContext([&](const TestFixture::Environment& env) {
    auto& js = env.js;

    // Queued streams declaring the (identity) expectedLength extension, from a byte source
    // or a default one: the identity query reports it, but an encoded query must NOT (an
    // identity byte count is never a valid encoded length).
    auto underlying = js.obj();
    underlying.set(js, "type"_kj, js.str("bytes"_kj));
    underlying.set(js, "expectedLength"_kj, jsg::JsValue(js.num(11)));
    auto queued = makeTsStream(js, jsg::JsValue(underlying));
    KJ_EXPECT(KJ_ASSERT_NONNULL(queued.tryGetLength(js)) == 11);
    KJ_EXPECT(queued.tryGetLength(js, StreamEncoding::GZIP) == kj::none);

    auto defaultUnderlying = js.obj();
    defaultUnderlying.set(js, "expectedLength"_kj, jsg::JsValue(js.num(7)));
    auto queuedDefault = makeTsStream(js, jsg::JsValue(defaultUnderlying));
    KJ_EXPECT(KJ_ASSERT_NONNULL(queuedDefault.tryGetLength(js)) == 7);
    KJ_EXPECT(queuedDefault.tryGetLength(js, StreamEncoding::GZIP) == kj::none);

    // Buffer-backed streams sit on the in-memory source, which is identity-only.
    JsReadableStream buffered(js, kj::str(kData));
    KJ_EXPECT(KJ_ASSERT_NONNULL(buffered.tryGetLength(js)) == kData.size());
    KJ_EXPECT(buffered.tryGetLength(js, StreamEncoding::GZIP) == kj::none);
  });
}

KJ_TEST("JsReadableStream getPreferredEncoding forwards from the native source (both arms)") {
  {
    // TypeScript arm: reached through the non-detaching source accessor.
    auto fixture = makeTsStreamsFixture();
    fixture.runInIoContext([&](const TestFixture::Environment& env) {
      auto& js = env.js;

      auto native = JsReadableStream::create(js, env.context, kj::heap<EncodedLengthSource>());
      KJ_EXPECT(native.getPreferredEncoding(js) == StreamEncoding::GZIP);

      // JS-sourced (queued) streams produce identity bytes.
      auto queued = makeTsStream(js, jsg::JsValue(js.obj()));
      KJ_EXPECT(queued.getPreferredEncoding(js) == StreamEncoding::IDENTITY);

      // Buffer-backed streams sit on the identity-only in-memory source.
      JsReadableStream buffered(js, kj::str(kData));
      KJ_EXPECT(buffered.getPreferredEncoding(js) == StreamEncoding::IDENTITY);
    });
  }

  {
    // Legacy arm: forwards through the controller.
    TestFixture fixture;
    fixture.runInIoContext([&](const TestFixture::Environment& env) {
      auto& js = env.js;
      auto legacy = JsReadableStream::create(js, env.context, kj::heap<EncodedLengthSource>());
      KJ_EXPECT(legacy.getPreferredEncoding(js) == StreamEncoding::GZIP);
    });
  }
}

// A source with actual content that prefers GZIP delivery, for exercising the interaction
// between the stash and the preferred-encoding report.
class EncodedContentSource final: public ReadableStreamSource {
 public:
  EncodedContentSource(kj::StringPtr data): data(data) {}

  kj::Promise<size_t> tryRead(void* buffer, size_t minBytes, size_t maxBytes) override {
    auto amount = kj::min(maxBytes, data.size() - offset);
    kj::arrayPtr(static_cast<kj::byte*>(buffer), amount)
        .write(data.slice(offset, offset + amount).asBytes());
    offset += amount;
    return amount;
  }

  StreamEncoding getPreferredEncoding() override {
    return StreamEncoding::GZIP;
  }

 private:
  kj::StringPtr data;
  size_t offset = 0;
};

KJ_TEST("JsReadableStream serialize of a TypeScript-backed stream requires an RPC serializer") {
  auto fixture = makeTsStreamsFixture();
  fixture.runInIoContext([&](const TestFixture::Environment& env) {
    auto& js = env.js;

    // Parity with ReadableStream::serialize(): a serializer without an RPC external handler
    // must be rejected with DOMDataCloneError before the stream is touched.
    auto stream = makeTsStream(js, jsg::JsValue(js.obj()));
    jsg::Serializer serializer(js);
    KJ_EXPECT_THROW_MESSAGE(
        "ReadableStream can only be serialized for RPC", stream.serialize(js, serializer));
    KJ_EXPECT(!stream.isDisturbed(js));
    KJ_EXPECT(!stream.isLocked(js));
  });
}

KJ_TEST("ReadableStreamNativeSource stashed bytes force IDENTITY preferred encoding") {
  TestFixture testFixture;
  MockControllerState state;
  testFixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto& js = env.js;

    auto source =
        js.alloc<ReadableStreamNativeSource>(env.context, kj::heap<EncodedContentSource>(kData));
    auto controller = makeMockController(js, state, js.null());

    // Untouched: the source's own preference passes through.
    KJ_EXPECT(source->getPreferredEncoding() == StreamEncoding::GZIP);

    // Abandon a pull so its bytes land in the stash: the stashed bytes are identity bytes
    // already drawn from the source, so the remainder is no longer entirely GZIP.
    auto abortSignal = JsAbortSignal::create(js);
    auto pullPromise = source->pull(js, controller, abortSignal.addRef(js));
    abortSignal.triggerAbort(js, kj::none);

    auto promise = pullPromise
                       .then(js,
                           [&state, source = source.addRef(), controller = controller.addRef(js)](
                               jsg::Lock& js) mutable {
      KJ_EXPECT(state.enqueued.size() == 0);
      KJ_EXPECT(source->getPreferredEncoding() == StreamEncoding::IDENTITY);
      // Redelivery drains the stash, restoring the source's own preference.
      return source->pull(js, controller.getHandle(js), freshSignal(js))
          .then(js, [source = kj::mv(source)](jsg::Lock& js) mutable {
        KJ_EXPECT(source->getPreferredEncoding() == StreamEncoding::GZIP);
      });
    }).then(js, [&state](jsg::Lock& js) {
      KJ_EXPECT(state.enqueued.size() == 1);
      KJ_EXPECT(state.enqueued[0].asPtr() == kData.asBytes());
    });
    return env.context.awaitJs(js, kj::mv(promise));
  });
}

KJ_TEST("JsReadableStream cancel of a locked TypeScript-backed stream rejects") {
  auto fixture = makeTsStreamsFixture();
  fixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto& js = env.js;

    auto cppExports = KJ_ASSERT_NONNULL(tryGetBootstrapExport(js, "webstreams/cpp_exports"));
    auto exportsObj = KJ_ASSERT_NONNULL(cppExports.tryCast<jsg::JsObject>());
    auto constructor =
        KJ_ASSERT_NONNULL(exportsObj.get(js, "ReadableStream"_kj).tryCast<jsg::JsFunction>());
    auto streamObj = constructor.newInstance(js, jsg::JsValue(js.obj()));
    auto stream = JsReadableStream(js, streamObj.addRef(js));

    auto reader KJ_UNUSED = webstreams::invokeMethod(js, streamObj, "getReader"_kj);
    KJ_EXPECT(stream.isLocked(js));

    auto promise = stream.cancel(js, kj::none)
                       .then(js, [](jsg::Lock& js) -> void {
      KJ_FAIL_REQUIRE("expected cancel() of a locked stream to reject");
    }, [](jsg::Lock& js, jsg::Value exception) -> void {
      auto e = js.exceptionToKj(kj::mv(exception));
      KJ_EXPECT(e.getDescription().contains("currently locked to a reader"), e.getDescription());
    }).then(js, JSG_VISITABLE_LAMBDA((stream = kj::mv(stream)), (stream), (jsg::Lock & js) mutable {
                         // forceCancel bypasses the lock check (forcible teardown semantics) and leaves the
                         // stream disturbed.
                         auto forced = stream.forceCancel(js, kj::none);
                         KJ_EXPECT(stream.isDisturbed(js));
                         return kj::mv(forced);
                       }));
    return env.context.awaitJs(js, kj::mv(promise));
  });
}

KJ_TEST("JsReadableStream cancel of an unlocked TypeScript-backed stream disturbs it") {
  auto fixture = makeTsStreamsFixture();
  fixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto& js = env.js;

    auto stream = JsReadableStream::create(js, env.context, kj::heap<ContentSource>(kData));
    KJ_EXPECT(!stream.isDisturbed(js));
    auto promise = stream.cancel(js, jsg::JsValue(js.str("no longer interested"_kj))).then(js, JSG_VISITABLE_LAMBDA((stream = kj::mv(stream)), (stream), (jsg::Lock& js) {
      KJ_EXPECT(stream.isDisturbed(js));
    }));
    return env.context.awaitJs(js, kj::mv(promise));
  });
}

// =======================================================================================
// onEof of TypeScript-backed streams (S1 semantics: fires when the native source's EOF is
// observed through the conduit; never on cancel, error, extraction, or queued streams)

KJ_TEST("JsReadableStream onEof fires when a native TypeScript stream is read to EOF") {
  auto fixture = makeTsStreamsFixture();
  bool fired = false;
  fixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto& js = env.js;

    auto source = js.alloc<ReadableStreamNativeSource>(env.context, kj::heap<ContentSource>(kData));
    auto& handler = KJ_ASSERT_NONNULL(js.tryGetTypeHandler<jsg::Ref<ReadableStreamNativeSource>>());
    auto cppExports = KJ_ASSERT_NONNULL(tryGetBootstrapExport(js, "webstreams/cpp_exports"));
    auto exportsObj = KJ_ASSERT_NONNULL(cppExports.tryCast<jsg::JsObject>());
    auto constructor =
        KJ_ASSERT_NONNULL(exportsObj.get(js, "ReadableStream"_kj).tryCast<jsg::JsFunction>());
    auto streamObj = constructor.newInstance(js, jsg::JsValue(handler.wrap(js, kj::mv(source))));
    auto stream = JsReadableStream(js, streamObj.addRef(js));

    stream.onEof(js).then(js, [&fired](jsg::Lock&) { fired = true; }).markAsHandled(js);

    // Drive reader-driven reads through the real JS reader machinery: the first read
    // delivers the content, the second observes EOF.
    auto reader = KJ_ASSERT_NONNULL(
        JSG_TRY_CAST_OBJECT(webstreams::invokeMethod(js, streamObj, "getReader"_kj)));
    auto read1 = js.toPromise(v8::Local<v8::Value>(
        KJ_ASSERT_NONNULL(JSG_TRY_CAST_PROMISE(webstreams::invokeMethod(js, reader, "read"_kj)))));
    auto promise =
        read1
            .then(js,
                JSG_VISITABLE_LAMBDA((reader = jsg::JsRef(js, reader)), (reader),
                    (jsg::Lock & js, jsg::Value) mutable {
                      return js.toPromise(
                          v8::Local<v8::Value>(KJ_ASSERT_NONNULL(JSG_TRY_CAST_PROMISE(
                              webstreams::invokeMethod(js, reader.getHandle(js), "read"_kj)))));
                    }))
            .then(js, [](jsg::Lock& js, jsg::Value) {});
    return env.context.awaitJs(js, kj::mv(promise));
  });
  KJ_EXPECT(fired);
}

KJ_TEST("buffered TypeScript body consumption signals EOF before delivering the result") {
  auto fixture = makeTsStreamsFixture();
  bool fired = false;
  fixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto& js = env.js;
    JsReadableStream stream(js, kj::str(kData));
    stream.onEof(js).then(js, [&fired](jsg::Lock&) { fired = true; }).markAsHandled(js);
    auto promise = stream.text(js, kLimit).then(js, [&fired](jsg::Lock&, kj::String text) {
      KJ_EXPECT(fired);
      KJ_EXPECT(text == kData);
    });
    return env.context.awaitJs(js, kj::mv(promise));
  });
}

KJ_TEST("JsReadableStream onEof fires for DrainingReader consumption of a native stream") {
  auto fixture = makeTsStreamsFixture();
  bool fired = false;
  fixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto& js = env.js;

    // S1 semantics: the EOF signal fires when C++ consumption reaches the source's EOF,
    // whether the conduit reads it or the bridge collects the extracted source. (Deliberate
    // divergence from the legacy arm, whose readAllBytes detaches the source before EOF; see
    // the plan's decision log.)
    auto stream = JsReadableStream::create(js, env.context, kj::heap<ContentSource>(kData));
    stream.onEof(js).then(js, [&fired](jsg::Lock&) { fired = true; }).markAsHandled(js);

    auto promise = stream.text(js, kLimit).then(js, [](jsg::Lock& js, kj::String text) {
      KJ_EXPECT(text == kData);
    });
    return env.context.awaitJs(js, kj::mv(promise));
  });
  KJ_EXPECT(fired);
}

KJ_TEST("JsReadableStream onEof does not fire on cancel") {
  auto fixture = makeTsStreamsFixture();
  bool fired = false;
  fixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto& js = env.js;

    auto stream = JsReadableStream::create(js, env.context, kj::heap<ContentSource>(kData));
    stream.onEof(js).then(js, [&fired](jsg::Lock&) { fired = true; }).markAsHandled(js);

    return env.context.awaitJs(js, stream.cancel(js, kj::none));
  });
  KJ_EXPECT(!fired);
}

KJ_TEST("JsReadableStream onEof does not fire for an extraction-based pump") {
  auto fixture = makeTsStreamsFixture();
  bool fired = false;
  kj::Vector<kj::byte> collected;
  bool ended = false;
  fixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto& js = env.js;

    // pumpTo extracts the source out of the conduit; its EOF happens at the KJ layer,
    // beyond the conduit's observation (legacy pumpTo parity).
    auto stream = JsReadableStream::create(js, env.context, kj::heap<ContentSource>(kData));
    stream.onEof(js).then(js, [&fired](jsg::Lock&) { fired = true; }).markAsHandled(js);

    return stream.pumpTo(js, kj::heap<CollectingSink>(collected, ended), EndStream::YES)
        .then([](DeferredProxy<void> proxy) { return kj::mv(proxy.proxyTask); });
  });
  KJ_EXPECT(collected.asPtr() == kData.asBytes());
  KJ_EXPECT(!fired);
}

KJ_TEST("JsReadableStream onEof never fires for a queued TypeScript stream") {
  auto fixture = makeTsStreamsFixture();
  bool fired = false;
  fixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto& js = env.js;

    // Legacy parity: the JS controller never signals EOF, so queued (JS-backed) streams
    // never resolve onEof, even when read all the way to EOF.
    auto stream = makeTsStream(js, makeQueuedByteSource(js));
    stream.onEof(js).then(js, [&fired](jsg::Lock&) { fired = true; }).markAsHandled(js);

    auto promise = stream.text(js, kLimit).then(js, [](jsg::Lock& js, kj::String text) {
      KJ_EXPECT(text == kData);
    });
    return env.context.awaitJs(js, kj::mv(promise));
  });
  KJ_EXPECT(!fired);
}

// =======================================================================================
// setPendingClosure gates on TypeScript-backed streams (legacy internal-controller
// parity: reader reads, draining reads/consumption, pipeTo, and tee fail fast once the
// owning object's closure begins; cancel and the teardown operations stay open)

KJ_TEST("JsReadableStream setPendingClosure gates reader reads") {
  auto fixture = makeTsStreamsFixture();
  fixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto& js = env.js;

    auto& handler = KJ_ASSERT_NONNULL(js.tryGetTypeHandler<jsg::Ref<ReadableStreamNativeSource>>());
    auto cppExports = KJ_ASSERT_NONNULL(tryGetBootstrapExport(js, "webstreams/cpp_exports"));
    auto exportsObj = KJ_ASSERT_NONNULL(cppExports.tryCast<jsg::JsObject>());
    auto constructor =
        KJ_ASSERT_NONNULL(exportsObj.get(js, "ReadableStream"_kj).tryCast<jsg::JsFunction>());

    // Default reader read.
    auto source1 =
        js.alloc<ReadableStreamNativeSource>(env.context, kj::heap<ContentSource>(kData));
    auto streamObj1 = constructor.newInstance(js, jsg::JsValue(handler.wrap(js, kj::mv(source1))));
    auto stream1 = JsReadableStream(js, streamObj1.addRef(js));
    stream1.setPendingClosure(js);
    auto reader1 = KJ_ASSERT_NONNULL(
        JSG_TRY_CAST_OBJECT(webstreams::invokeMethod(js, streamObj1, "getReader"_kj)));
    auto read1 = js.toPromise(v8::Local<v8::Value>(
        KJ_ASSERT_NONNULL(JSG_TRY_CAST_PROMISE(webstreams::invokeMethod(js, reader1, "read"_kj)))));

    // BYOB reader read (native streams are byte-capable).
    auto source2 =
        js.alloc<ReadableStreamNativeSource>(env.context, kj::heap<ContentSource>(kData));
    auto streamObj2 = constructor.newInstance(js, jsg::JsValue(handler.wrap(js, kj::mv(source2))));
    auto stream2 = JsReadableStream(js, streamObj2.addRef(js));
    stream2.setPendingClosure(js);
    auto byobOptions = js.obj();
    byobOptions.set(js, "mode"_kj, js.str("byob"_kj));
    auto reader2 = KJ_ASSERT_NONNULL(JSG_TRY_CAST_OBJECT(
        webstreams::invokeMethod(js, streamObj2, "getReader"_kj, jsg::JsValue(byobOptions))));
    auto view = jsg::JsUint8Array::create(js, kj::heapArray<kj::byte>(16));
    auto read2 = js.toPromise(v8::Local<v8::Value>(KJ_ASSERT_NONNULL(
        JSG_TRY_CAST_PROMISE(webstreams::invokeMethod(js, reader2, "read"_kj, view)))));

    auto expectGated = [](jsg::Lock& js, jsg::Value exception) -> void {
      auto e = js.exceptionToKj(kj::mv(exception));
      KJ_EXPECT(
          e.getDescription().contains("belongs to an object that is closing"), e.getDescription());
    };
    auto promise = read1
                       .then(js,
                           [](jsg::Lock& js, jsg::Value) -> void {
      KJ_FAIL_REQUIRE("expected read() after setPendingClosure to reject");
    }, expectGated)
                       .then(js, [read2 = kj::mv(read2)](jsg::Lock& js) mutable {
      return kj::mv(read2);
    }).then(js, [](jsg::Lock& js, jsg::Value) -> void {
      KJ_FAIL_REQUIRE("expected BYOB read() after setPendingClosure to reject");
    }, expectGated);
    return env.context.awaitJs(js, kj::mv(promise));
  });
}

KJ_TEST("JsReadableStream setPendingClosure gates consumption and tee") {
  auto fixture = makeTsStreamsFixture();
  fixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto& js = env.js;

    auto stream = JsReadableStream::create(js, env.context, kj::heap<ContentSource>(kData));
    stream.setPendingClosure(js);

    // tee() throws synchronously with the legacy text.
    JSG_TRY(js) {
      auto tee KJ_UNUSED = stream.tee(js);
      KJ_FAIL_REQUIRE("expected tee() after setPendingClosure to throw");
    }
    JSG_CATCH(exception) {
      auto e = js.exceptionToKj(kj::mv(exception));
      KJ_EXPECT(
          e.getDescription().contains("belongs to an object that is closing"), e.getDescription());
    };

    // Consumption (the DrainingReader path) rejects with the legacy text.
    auto promise = stream.text(js, kLimit).then(js, [](jsg::Lock& js, kj::String) -> void {
      KJ_FAIL_REQUIRE("expected text() after setPendingClosure to reject");
    }, [](jsg::Lock& js, jsg::Value exception) -> void {
      auto e = js.exceptionToKj(kj::mv(exception));
      KJ_EXPECT(
          e.getDescription().contains("belongs to an object that is closing"), e.getDescription());
    });
    return env.context.awaitJs(js, kj::mv(promise));
  });
}

KJ_TEST("JsReadableStream setPendingClosure gates the JS pipeThrough entry point") {
  auto fixture = makeTsStreamsFixture();
  kj::Vector<kj::byte> collected;
  bool ended = false;
  fixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto& js = env.js;

    // The JS prototype's pipeThrough reaches the pipe machinery through
    // readableStreamPipeThroughTo, NOT through readableStreamPipeTo's precondition
    // block, so it carries its own pending-closure gate. Like the legacy controller's
    // gate, it must fire BEFORE the pipe locks the endpoints or touches the transform:
    // pipeThrough returns the transform's readable normally (hidden, handled rejection)
    // and both endpoints stay unlocked.
    auto& handler = KJ_ASSERT_NONNULL(js.tryGetTypeHandler<jsg::Ref<ReadableStreamNativeSource>>());
    auto cppExports = KJ_ASSERT_NONNULL(tryGetBootstrapExport(js, "webstreams/cpp_exports"));
    auto exportsObj = KJ_ASSERT_NONNULL(cppExports.tryCast<jsg::JsObject>());
    auto constructor =
        KJ_ASSERT_NONNULL(exportsObj.get(js, "ReadableStream"_kj).tryCast<jsg::JsFunction>());

    auto source = js.alloc<ReadableStreamNativeSource>(env.context, kj::heap<ContentSource>(kData));
    auto streamObj = constructor.newInstance(js, jsg::JsValue(handler.wrap(js, kj::mv(source))));
    auto stream = JsReadableStream(js, streamObj.addRef(js));
    stream.setPendingClosure(js);

    // A transform pair of independent TypeScript endpoints.
    auto pairReadableObj = constructor.newInstance(js, jsg::JsValue(js.obj()));
    auto pairWritable = JsWritableStream::create(
        js, env.context, kj::heap<CollectingSink>(collected, ended), kj::none);
    auto pairWritableObj = KJ_ASSERT_NONNULL(pairWritable.tryGetTs(js));
    auto pairObj = js.obj();
    pairObj.set(js, "readable"_kj, jsg::JsValue(pairReadableObj));
    pairObj.set(js, "writable"_kj, jsg::JsValue(pairWritableObj));

    auto result = webstreams::invokeMethod(js, streamObj, "pipeThrough"_kj, jsg::JsValue(pairObj));
    // pipeThrough returns the pair's readable, without throwing.
    KJ_EXPECT(result == jsg::JsValue(pairReadableObj));

    // Let any (buggy) pipe startup settle, then verify the gate fired BEFORE the pipe
    // machinery ran. Lock checks alone cannot discriminate -- an ungated pipe's first
    // read hits the read-side pending-closure gate and the pump's finalize releases both
    // locks again -- so the decisive probe is the transform's continued usability: an
    // ungated pipe aborts (errors) the transform's writable, after which the write below
    // would reject with the pending-closure error.
    auto promise = env.context.awaitIo(js, settleTurns(10)).then(js, JSG_VISITABLE_LAMBDA((stream = kj::mv(stream), pairWritable = kj::mv(pairWritable)), (stream, pairWritable), (jsg::Lock & js) mutable {
      KJ_EXPECT(!stream.isLocked(js));
      KJ_EXPECT(!pairWritable.isLocked(js));
      auto written =
          pairWritable.writeForTest(js, jsg::JsValue(jsg::JsUint8Array::create(js, "hi"_kjb)));
      return written.then(js,
          JSG_VISITABLE_LAMBDA((pairWritable = kj::mv(pairWritable)), (pairWritable),
              (jsg::Lock & js) mutable { return pairWritable.forceClose(js); }));
    }));
    return env.context.awaitJs(js, kj::mv(promise));
  });
  // The transform's sink received the probe write and a clean close: it was never
  // touched by the gated pipe.
  KJ_EXPECT(collected.asPtr() == "hi"_kjb);
  KJ_EXPECT(ended);
}

KJ_TEST("JsReadableStream setPendingClosure gates pipeTo but not cancel") {
  auto fixture = makeTsStreamsFixture();
  kj::Vector<kj::byte> collected;
  bool ended = false;
  fixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto& js = env.js;

    auto stream = JsReadableStream::create(js, env.context, kj::heap<ContentSource>(kData));
    stream.setPendingClosure(js);
    auto destination = JsWritableStream::create(
        js, env.context, kj::heap<CollectingSink>(collected, ended), kj::none);

    auto promise = stream.pipeTo(js, destination)
                       .then(js, [](jsg::Lock& js) -> void {
      KJ_FAIL_REQUIRE("expected pipeTo() after setPendingClosure to reject");
    }, [](jsg::Lock& js, jsg::Value exception) -> void {
      auto e = js.exceptionToKj(kj::mv(exception));
      KJ_EXPECT(
          e.getDescription().contains("belongs to an object that is closing"), e.getDescription());
    }).then(js, JSG_VISITABLE_LAMBDA((stream = kj::mv(stream)), (stream), (jsg::Lock & js) mutable {
                         // cancel is deliberately NOT gated: the teardown itself cancels the readable.
                         return stream.cancel(js, kj::none);
                       }));
    return env.context.awaitJs(js, kj::mv(promise));
  });
}

KJ_TEST("JsReadableStream consumption helpers drain TypeScript-backed streams") {
  auto fixture = makeTsStreamsFixture();
  fixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto& js = env.js;

    // One TypeScript-backed (buffer-backed) stream per helper; text() is covered by the
    // buffer-backed tests above.
    JsReadableStream forArrayBuffer(js, kj::str(kData));
    JsReadableStream forBytes(js, kj::str(kData));
    JsReadableStream forJson(js, kj::str("{\"hello\":\"world\"}"));
    JsReadableStream forBlob(js, kj::str(kData));

    auto promise =
        forArrayBuffer.arrayBuffer(js, kLimit)
            .then(js,
                JSG_VISITABLE_LAMBDA((forBytes = kj::mv(forBytes)), (forBytes),
                    (jsg::Lock & js, jsg::JsRef<jsg::JsArrayBuffer> buffer) mutable {
                      KJ_EXPECT(buffer.getHandle(js).asArrayPtr() == kData.asBytes());
                      return forBytes.bytes(js, kLimit);
                    }))
            .then(js,
                JSG_VISITABLE_LAMBDA((forJson = kj::mv(forJson)), (forJson),
                    (jsg::Lock & js, jsg::JsRef<jsg::JsUint8Array> bytes) mutable {
                      KJ_EXPECT(bytes.getHandle(js).size() == kData.size());
                      return forJson.json(js, kLimit);
                    }))
            .then(js,
                JSG_VISITABLE_LAMBDA((forBlob = kj::mv(forBlob)), (forBlob),
                    (jsg::Lock & js, jsg::JsRef<jsg::JsValue> value) mutable {
                      auto obj = KJ_ASSERT_NONNULL(value.getHandle(js).tryCast<jsg::JsObject>());
                      KJ_EXPECT(js.toString(obj.get(js, "hello"_kj)) == "world"_kj);
                      return forBlob.blob(js, kLimit, kj::str("text/plain"));
                    }))
            .then(js, [](jsg::Lock& js, jsg::Ref<Blob> blob) {
      KJ_EXPECT(blob->getSize() == kData.size());
      KJ_EXPECT(blob->getType() == "text/plain"_kj);
    });
    return env.context.awaitJs(js, kj::mv(promise));
  });
}

KJ_TEST("JsReadableStream consumption of a TypeScript stream ignores Object.prototype.then") {
  // The bytes reach C++ through a promise TypeScript resolves. Resolving one with an object
  // looks up its then, so a patched Object.prototype.then would replace them; here it would hand
  // each helper 'intercepted' instead.
  auto fixture = makeTsStreamsFixture();
  uint thenCalls = 0;
  fixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto& js = env.js;
    auto objectPrototype = KJ_ASSERT_NONNULL(js.obj().getPrototype(js).tryCast<jsg::JsObject>());
    objectPrototype.set(js, "then"_kj,
        jsg::JsValue(js.wrapSimpleFunction(js.v8Context(),
            [&thenCalls](jsg::Lock& js, const v8::FunctionCallbackInfo<v8::Value>& info) {
      ++thenCalls;
      auto onFulfilled = KJ_ASSERT_NONNULL(jsg::JsValue(info[0]).tryCast<jsg::JsFunction>());
      onFulfilled.call(js, js.undefined(), js.str("intercepted"_kj));
    })));

    JsReadableStream forArrayBuffer(js, kj::str(kData));
    JsReadableStream forBytes(js, kj::str(kData));
    JsReadableStream forText(js, kj::str(kData));
    JsReadableStream forJson(js, kj::str("{\"hello\":\"world\"}"));
    JsReadableStream forBlob(js, kj::str(kData));

    auto promise =
        forArrayBuffer.arrayBuffer(js, kLimit)
            .then(js,
                JSG_VISITABLE_LAMBDA((forBytes = kj::mv(forBytes)), (forBytes),
                    (jsg::Lock & js, jsg::JsRef<jsg::JsArrayBuffer> buffer) mutable {
                      KJ_EXPECT(buffer.getHandle(js).asArrayPtr() == kData.asBytes());
                      return forBytes.bytes(js, kLimit);
                    }))
            .then(js,
                JSG_VISITABLE_LAMBDA((forText = kj::mv(forText)), (forText),
                    (jsg::Lock & js, jsg::JsRef<jsg::JsUint8Array> bytes) mutable {
                      KJ_EXPECT(bytes.getHandle(js).asArrayPtr() == kData.asBytes());
                      return forText.text(js, kLimit);
                    }))
            .then(js,
                JSG_VISITABLE_LAMBDA((forJson = kj::mv(forJson)), (forJson),
                    (jsg::Lock & js, kj::String text) mutable {
                      KJ_EXPECT(text == kData);
                      return forJson.json(js, kLimit);
                    }))
            .then(js,
                JSG_VISITABLE_LAMBDA((forBlob = kj::mv(forBlob)), (forBlob),
                    (jsg::Lock & js, jsg::JsRef<jsg::JsValue> value) mutable {
                      auto obj = KJ_ASSERT_NONNULL(value.getHandle(js).tryCast<jsg::JsObject>());
                      KJ_EXPECT(js.toString(obj.get(js, "hello"_kj)) == "world"_kj);
                      return forBlob.blob(js, kLimit, kj::str("text/plain"));
                    }))
            .then(js,
                JSG_VISITABLE_LAMBDA((objectPrototype = jsg::JsRef(js, objectPrototype)),
                    (objectPrototype), (jsg::Lock& js, jsg::Ref<Blob> blob) {
                      KJ_EXPECT(blob->getSize() == kData.size());
                      objectPrototype.getHandle(js).delete_(js, "then"_kj);
                    }));
    return env.context.awaitJs(js, kj::mv(promise));
  });
  KJ_EXPECT(thenCalls == 0);
}

KJ_TEST("JsReadableStream addRef shares a TypeScript-backed stream") {
  auto fixture = makeTsStreamsFixture();
  fixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto& js = env.js;

    auto stream = JsReadableStream::create(js, env.context, kj::heap<ContentSource>(kData));
    auto ref = stream.addRef(js);
    KJ_EXPECT(!ref.isDisturbed(js));

    // Consuming through the addRef disturbs the original: both wrap the same stream.
    auto promise = ref.text(js, kLimit).then(js, JSG_VISITABLE_LAMBDA((stream = kj::mv(stream)), (stream), (jsg::Lock& js, kj::String text) {
      KJ_EXPECT(text == kData);
      KJ_EXPECT(stream.isDisturbed(js));
    }));
    return env.context.awaitJs(js, kj::mv(promise));
  });
}

KJ_TEST("JsReadableStream pipeThrough pipes TypeScript-backed endpoints") {
  auto fixture = makeTsStreamsFixture();
  kj::Vector<kj::byte> collected;
  bool ended = false;
  fixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto& js = env.js;

    // A hand-assembled transform pair (independent TS endpoints): pipeThrough must lock
    // and pump this stream into the pair's writable and hand back the pair's readable.
    auto source = JsReadableStream::create(js, env.context, kj::heap<ContentSource>(kData));
    auto pairReadable =
        JsReadableStream::create(js, env.context, kj::heap<ContentSource>("pair"_kj));
    auto pairWritable = JsWritableStream::create(
        js, env.context, kj::heap<CollectingSink>(collected, ended), kj::none);

    auto result = source.pipeThrough(js,
        JsReadableWritablePair{
          .readable = kj::mv(pairReadable),
          .writable = kj::mv(pairWritable),
        });
    // The returned stream is the pair's readable, usable immediately.
    auto promise = result.text(js, kLimit).then(js, [](jsg::Lock& js, kj::String text) {
      KJ_EXPECT(text == "pair"_kj);
    });
    // The pipe, marked handled by pipeThrough, settles on its own: wait until nothing else is
    // left to run.
    return env.context.awaitJs(js, kj::mv(promise)).then([]() { return kj::evalLast([]() {}); });
  });
  // The pipe pumped this stream into the pair's writable.
  KJ_EXPECT(collected.asPtr() == kData.asBytes());
  KJ_EXPECT(ended);
}

KJ_TEST("JsReadableStream detach of a tee branch carries the composite cancel hook") {
  auto fixture = makeTsStreamsFixture();
  bool sourceCanceled = false;
  fixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto& js = env.js;

    // A queued source whose cancel hook records that it ran. Tee composes branch cancels:
    // the source is canceled only once BOTH branches have canceled.
    auto underlying = js.obj();
    underlying.set(js, "cancel"_kj,
        jsg::JsValue(js.wrapSimpleFunction(js.v8Context(),
            [&sourceCanceled](jsg::Lock& js, const v8::FunctionCallbackInfo<v8::Value>& info) {
      sourceCanceled = true;
    })));
    auto stream = makeTsStream(js, jsg::JsValue(underlying));
    auto tee = stream.tee(js);

    // Detach branch1: the composite-cancel hook must move to the detached stream.
    auto detached = tee.branch1.detach(js);

    auto p1 = detached.cancel(js, jsg::JsValue(js.str("one"_kj)));
    // Only one branch has canceled: the composite has not fired yet.
    KJ_EXPECT(!sourceCanceled);
    auto p2 = tee.branch2.cancel(js, jsg::JsValue(js.str("two"_kj)));
    // Both branches canceled: the composite fires the source cancel synchronously.
    KJ_EXPECT(sourceCanceled);

    auto joined = p1.then(js, [p2 = kj::mv(p2)](jsg::Lock& js) mutable { return kj::mv(p2); });
    return env.context.awaitJs(js, kj::mv(joined));
  });
  KJ_EXPECT(sourceCanceled);
}

}  // namespace
}  // namespace workerd::api
