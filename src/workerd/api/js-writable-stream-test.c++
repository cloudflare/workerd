// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#include <workerd/api/js-streams-bridge.h>
#include <workerd/api/js-writable-stream.h>
#include <workerd/api/per-isolate-bootstrap.h>
#include <workerd/api/streams/identity-transform-stream.h>
#include <workerd/jsg/script.h>
#include <workerd/jsg/type-wrapper.h>
#include <workerd/tests/test-fixture.h>
#include <workerd/util/autogate.h>

#include <capnp/message.h>
#include <kj/test.h>

namespace workerd::api {
namespace {

// The full wrap/unwrap template bodies are only instantiated once these types appear in
// JSG-visible signatures; until then, at least pin the SelfConvertible signatures.
static_assert(jsg::SelfConvertible<JsWritableStream>);
static_assert(jsg::SelfConvertible<JsReadableWritablePair>);

constexpr uint64_t kLimit = 1024 * 1024;
constexpr kj::StringPtr kData = "hello world"_kj;
constexpr kj::StringPtr kMoreData = " and goodbye"_kj;

// A WritableStreamSink recording its interactions into externally-owned state.
class RecordingSink final: public WritableStreamSink {
 public:
  RecordingSink(kj::Vector<kj::byte>& data, bool& ended, bool& aborted, bool& destroyed)
      : data(data),
        ended(ended),
        aborted(aborted),
        destroyed(destroyed) {}

  ~RecordingSink() noexcept(false) {
    destroyed = true;
  }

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

  void abort(kj::Exception reason) override {
    aborted = true;
  }

 private:
  kj::Vector<kj::byte>& data;
  bool& ended;
  bool& aborted;
  bool& destroyed;
};

// Test state bundling the externally-owned sink observations. Declared outside runInIoContext
// (which runs synchronously to completion) so the sink's references remain valid for the whole
// test.
struct SinkState {
  kj::Vector<kj::byte> written;
  bool ended = false;
  bool aborted = false;
  bool destroyed = false;

  kj::Own<RecordingSink> makeSink() {
    return kj::heap<RecordingSink>(written, ended, aborted, destroyed);
  }
};

// A sink that additionally accepts writes synchronously via tryWriteSync(), recording how
// each write was served so tests can assert which path ran.
class SyncCollectingSink final: public WritableStreamSink {
 public:
  struct State {
    kj::Vector<kj::byte> data;
    size_t syncWrites = 0;
    size_t asyncWrites = 0;
  };

  SyncCollectingSink(State& state): state(state) {}

  kj::Promise<void> write(kj::ArrayPtr<const kj::byte> buffer) override {
    ++state.asyncWrites;
    state.data.addAll(buffer);
    return kj::READY_NOW;
  }

  kj::Promise<void> write(kj::ArrayPtr<const kj::ArrayPtr<const kj::byte>> pieces) override {
    ++state.asyncWrites;
    for (auto& piece: pieces) {
      state.data.addAll(piece);
    }
    return kj::READY_NOW;
  }

  bool tryWriteSync(kj::ArrayPtr<const kj::byte> buffer) override {
    ++state.syncWrites;
    state.data.addAll(buffer);
    return true;
  }

  bool tryWriteSync(kj::ArrayPtr<const kj::ArrayPtr<const kj::byte>> pieces) override {
    ++state.syncWrites;
    for (auto& piece: pieces) {
      state.data.addAll(piece);
    }
    return true;
  }

  kj::Promise<void> end() override {
    return kj::READY_NOW;
  }

  void abort(kj::Exception reason) override {}

 private:
  State& state;
};

// A sink whose synchronous write path throws while the asynchronous path succeeds:
// exercises the write fast path's error handling in the gated variant without affecting
// the ungated one.
class SyncThrowingSink final: public WritableStreamSink {
 public:
  struct State {
    size_t asyncWrites = 0;
  };

  SyncThrowingSink(State& state): state(state) {}

  kj::Promise<void> write(kj::ArrayPtr<const kj::byte> buffer) override {
    ++state.asyncWrites;
    return kj::READY_NOW;
  }

  kj::Promise<void> write(kj::ArrayPtr<const kj::ArrayPtr<const kj::byte>> pieces) override {
    ++state.asyncWrites;
    return kj::READY_NOW;
  }

  bool tryWriteSync(kj::ArrayPtr<const kj::byte> buffer) override {
    kj::throwException(KJ_EXCEPTION(FAILED, "jsg.Error: sync write failed"));
  }

  kj::Promise<void> end() override {
    return kj::READY_NOW;
  }

  void abort(kj::Exception reason) override {}

 private:
  State& state;
};

// Builds a TestFixture that runs the C++ streams implementation, for tests that pin its
// behavior, even in the @all-autogates variant, whose TS_WEB_STREAMS would swap in the
// TypeScript one.
TestFixture makeCppStreamsFixture() {
  return TestFixture({.excludedFromAllAutogates = kj::arr(util::AutogateKey::TS_WEB_STREAMS)});
}

KJ_TEST("JsWritableStream null state") {
  TestFixture testFixture;
  testFixture.runInIoContext([](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto& js = env.js;

    JsWritableStream stream;
    KJ_EXPECT(stream.isNull());
    KJ_EXPECT(!stream.isLocked(js));
    KJ_EXPECT(!stream.isClosedOrClosing(js));
    KJ_EXPECT(stream.addRef(js).isNull());
    // A null stream is backed by neither arm.
    KJ_EXPECT(stream.tryGetLegacy(js) == kj::none);
    KJ_EXPECT(stream.tryGetTs(js) == kj::none);

    // setPendingClosure() and forceAbort() are teardown-path operations that tolerate null.
    stream.setPendingClosure(js);
    return env.context.awaitJs(js, stream.forceAbort(js, kj::none));
  });
}

KJ_TEST("JsWritableStream create wraps a native sink; forceClose ends it") {
  TestFixture testFixture;
  SinkState state;
  testFixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto& js = env.js;

    auto stream = JsWritableStream::create(js, env.context, state.makeSink(), kj::none);
    KJ_EXPECT(!stream.isNull());
    KJ_EXPECT(!stream.isLocked(js));
    KJ_EXPECT(!stream.isClosedOrClosing(js));

    auto promise = stream.forceClose(js).then(js, [stream = kj::mv(stream)](jsg::Lock& js) mutable {
      KJ_EXPECT(stream.isClosedOrClosing(js));
    });
    return env.context.awaitJs(js, kj::mv(promise));
  });
  KJ_EXPECT(state.ended);
  KJ_EXPECT(!state.aborted);
}

KJ_TEST("JsWritableStream writeForTest drives a write through the legacy backend") {
  TestFixture testFixture;
  SinkState state;
  testFixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto& js = env.js;

    auto stream = JsWritableStream::create(js, env.context, state.makeSink(), kj::none);
    auto promise =
        stream.writeForTest(js, jsg::JsValue(jsg::JsUint8Array::create(js, "hi"_kjb))).then(js, JSG_VISITABLE_LAMBDA((stream = kj::mv(stream)), (stream), (jsg::Lock & js) mutable {
          return stream.forceClose(js);
        }));
    return env.context.awaitJs(js, kj::mv(promise));
  });
  KJ_EXPECT(state.written.asPtr() == "hi"_kjb);
  KJ_EXPECT(state.ended);
}

KJ_TEST("JsWritableStream forceAbort aborts the sink") {
  TestFixture testFixture;
  SinkState state;
  testFixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto& js = env.js;

    auto stream = JsWritableStream::create(js, env.context, state.makeSink(), kj::none);
    return env.context.awaitJs(js, stream.forceAbort(js, js.error("connection lost")));
  });
  KJ_EXPECT(state.aborted);
  KJ_EXPECT(!state.ended);
}

KJ_TEST("JsWritableStream flush resolves on an idle stream") {
  TestFixture testFixture;
  SinkState state;
  testFixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto& js = env.js;

    auto stream = JsWritableStream::create(js, env.context, state.makeSink(), kj::none);
    return env.context.awaitJs(js, stream.flush(js));
  });
  // flush() completes pending writes but does not end the stream.
  KJ_EXPECT(!state.ended);
}

KJ_TEST("JsWritableStream flush rejects when a writer is held; forceFlush succeeds") {
  TestFixture testFixture;
  SinkState state;
  testFixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto& js = env.js;

    // Pre-lock the stream by attaching a writer to the underlying legacy WritableStream before
    // adopting it into the abstraction.
    // NOLINTNEXTLINE(workerd-legacy-stream-alloc)
    auto ws = js.alloc<WritableStream>(env.context, state.makeSink(), kj::none);
    auto writer = ws->getWriter(js);
    JsWritableStream stream(kj::mv(ws));
    KJ_EXPECT(stream.isLocked(js));

    auto promise = stream.flush(js)
                       .then(js, [](jsg::Lock& js) mutable {
      KJ_FAIL_REQUIRE("expected flush() of a writer-locked stream to reject");
    }, [](jsg::Lock& js, jsg::Value exception) {
      auto e = js.exceptionToKj(kj::mv(exception));
      KJ_EXPECT(e.getDescription().contains("locked"), e.getDescription());
    }).then(js, [stream = kj::mv(stream)](jsg::Lock& js) mutable {
      // forceFlush() bypasses the writer lock.
      return stream.forceFlush(js);
    });
    return env.context.awaitJs(js, kj::mv(promise)).attach(kj::mv(writer));
  });
}

KJ_TEST("JsWritableStream forceAbort succeeds despite a held writer") {
  TestFixture testFixture;
  SinkState state;
  testFixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto& js = env.js;

    // Pre-lock the stream via the legacy WritableStream's writer before adopting it.
    // NOLINTNEXTLINE(workerd-legacy-stream-alloc)
    auto ws = js.alloc<WritableStream>(env.context, state.makeSink(), kj::none);
    auto writer = ws->getWriter(js);
    JsWritableStream stream(kj::mv(ws));
    KJ_EXPECT(stream.isLocked(js));

    return env.context.awaitJs(js, stream.forceAbort(js, kj::none)).attach(kj::mv(writer));
  });
  KJ_EXPECT(state.aborted);
}

KJ_TEST("JsWritableStream forceClose succeeds despite a held writer") {
  TestFixture testFixture;
  SinkState state;
  testFixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto& js = env.js;

    // Pre-lock the stream via the legacy WritableStream's writer before adopting it.
    // NOLINTNEXTLINE(workerd-legacy-stream-alloc)
    auto ws = js.alloc<WritableStream>(env.context, state.makeSink(), kj::none);
    auto writer = ws->getWriter(js);
    JsWritableStream stream(kj::mv(ws));
    KJ_EXPECT(stream.isLocked(js));

    return env.context.awaitJs(js, stream.forceClose(js)).attach(kj::mv(writer));
  });
  KJ_EXPECT(state.ended);
}

KJ_TEST("JsWritableStream detach neutralizes the stream without ending the sink") {
  TestFixture testFixture;
  SinkState state;
  testFixture.runInIoContext([&](const TestFixture::Environment& env) {
    auto& js = env.js;

    auto stream = JsWritableStream::create(js, env.context, state.makeSink(), kj::none);
    stream.detach(js);

    // The stream is left permanently locked and closed to further writes...
    KJ_EXPECT(stream.isLocked(js));
    KJ_EXPECT(stream.isClosedOrClosing(js));

    // ...and the sink is released immediately (a takeover leaves nothing behind to hold
    // the taken-over connection), not at some later GC.
    KJ_EXPECT(state.destroyed);
  });
  // ...but detach is a takeover, not a close: the sink is dropped without end().
  KJ_EXPECT(!state.ended);
  KJ_EXPECT(!state.aborted);
}

KJ_TEST("JsWritableStream detach throws when a writer is held") {
  TestFixture testFixture;
  SinkState state;
  testFixture.runInIoContext([&](const TestFixture::Environment& env) {
    auto& js = env.js;

    // Pre-lock the stream via the legacy WritableStream's writer before adopting it.
    // NOLINTNEXTLINE(workerd-legacy-stream-alloc)
    auto ws = js.alloc<WritableStream>(env.context, state.makeSink(), kj::none);
    auto writer = ws->getWriter(js);
    JsWritableStream stream(kj::mv(ws));

    JSG_TRY(js) {
      stream.detach(js);
      KJ_FAIL_REQUIRE("expected detach() of a writer-locked stream to throw");
    }
    JSG_CATCH(exception) {
      auto e = js.exceptionToKj(kj::mv(exception));
      KJ_EXPECT(e.getDescription().contains("locked"), e.getDescription());
    };
  });
}

KJ_TEST("JsWritableStream detach of a closed stream throws") {
  TestFixture testFixture;
  SinkState state;
  testFixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto& js = env.js;

    auto stream = JsWritableStream::create(js, env.context, state.makeSink(), kj::none);
    auto promise = stream.forceClose(js).then(js, [stream = kj::mv(stream)](jsg::Lock& js) mutable {
      KJ_EXPECT(stream.isClosedOrClosing(js));
      JSG_TRY(js) {
        stream.detach(js);
        KJ_FAIL_REQUIRE("expected detach() of a closed stream to throw");
      }
      JSG_CATCH(exception) {
        auto e = js.exceptionToKj(kj::mv(exception));
        KJ_EXPECT(
            e.getDescription().contains("This WritableStream is closed."), e.getDescription());
      };
    });
    return env.context.awaitJs(js, kj::mv(promise));
  });
}

KJ_TEST("JsWritableStream addRef shares the underlying stream") {
  TestFixture testFixture;
  SinkState state;
  testFixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto& js = env.js;

    auto stream = JsWritableStream::create(js, env.context, state.makeSink(), kj::none);
    auto ref = stream.addRef(js);
    KJ_EXPECT(!ref.isNull());
    KJ_EXPECT(!ref.isClosedOrClosing(js));

    // Closing through the addRef closes the original: both wrap the same stream.
    auto promise = ref.forceClose(js).then(js, [stream = kj::mv(stream)](jsg::Lock& js) mutable {
      KJ_EXPECT(stream.isClosedOrClosing(js));
    });
    return env.context.awaitJs(js, kj::mv(promise));
  });
  KJ_EXPECT(state.ended);
}

KJ_TEST("JsWritableStream setPendingClosure is safe on live and null streams") {
  TestFixture testFixture;
  SinkState state;
  testFixture.runInIoContext([&](const TestFixture::Environment& env) {
    auto& js = env.js;

    JsWritableStream().setPendingClosure(js);  // null: no-op

    auto stream = JsWritableStream::create(js, env.context, state.makeSink(), kj::none);
    stream.setPendingClosure(js);
    KJ_EXPECT(!stream.isNull());
  });
}

// Build a JsReadableWritablePair from the two ends of an IdentityTransformStream, the way the
// two-tier unwrap's brand-first path would.
JsReadableWritablePair makeIdentityPair(jsg::Lock& js) {
  auto transform = IdentityTransformStream::constructor(js);
  return JsReadableWritablePair{
    .readable = JsReadableStream(transform->getReadable()),
    .writable = JsWritableStream(transform->getWritable()),
  };
}

KJ_TEST("JsReadableStream pipeTo pipes into a JsWritableStream and closes it") {
  TestFixture testFixture;
  SinkState state;
  testFixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto& js = env.js;

    JsReadableStream source(js, kj::str(kData));
    auto destination = JsWritableStream::create(js, env.context, state.makeSink(), kj::none);
    // pipeTo() self-retains the source; the destination must still outlive the pipe because the
    // pipe's write loop runs inside the writable controller.
    auto promise =
        source.pipeTo(js, destination).then(js, [destination = kj::mv(destination)](jsg::Lock& js) {
    });
    return env.context.awaitJs(js, kj::mv(promise));
  });
  KJ_EXPECT(state.written.asPtr() == kData.asBytes());
  KJ_EXPECT(state.ended);
}

KJ_TEST("JsReadableStream pipeTo with preventClose leaves the destination open") {
  TestFixture testFixture;
  SinkState state;
  testFixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto& js = env.js;

    JsReadableStream source(js, kj::str(kData));
    auto destination = JsWritableStream::create(js, env.context, state.makeSink(), kj::none);
    auto promise = source.pipeTo(js, destination, PipeToOptions{.preventClose = true})
                       .then(js, [destination = kj::mv(destination)](jsg::Lock& js) {});
    return env.context.awaitJs(js, kj::mv(promise));
  });
  KJ_EXPECT(state.written.asPtr() == kData.asBytes());
  KJ_EXPECT(!state.ended);
}

KJ_TEST("JsReadableStream pipeTo rejects when the source is locked") {
  auto testFixture = makeCppStreamsFixture();
  SinkState state;
  testFixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto& js = env.js;

    // detach() leaves the original as a locked husk, which is a convenient way to produce a
    // locked stream without a reader.
    JsReadableStream source(js, kj::str(kData));
    auto detached = source.detach(js);
    KJ_EXPECT(source.isLocked(js));

    auto destination = JsWritableStream::create(js, env.context, state.makeSink(), kj::none);
    auto promise = source.pipeTo(js, destination).then(js, [](jsg::Lock& js) {
      KJ_FAIL_REQUIRE("expected pipeTo() from a locked source to reject");
    }, [](jsg::Lock& js, jsg::Value exception) {
      auto e = js.exceptionToKj(kj::mv(exception));
      KJ_EXPECT(e.getDescription().contains("locked to a reader"), e.getDescription());
    });
    return env.context.awaitJs(js, kj::mv(promise));
  });
  KJ_EXPECT(!state.ended);
}

KJ_TEST("JsReadableStream pipeTo rejects when the destination is locked") {
  auto testFixture = makeCppStreamsFixture();
  SinkState state;
  testFixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto& js = env.js;

    JsReadableStream source(js, kj::str(kData));
    // Pre-lock the destination via the legacy WritableStream's writer before adopting it.
    // NOLINTNEXTLINE(workerd-legacy-stream-alloc)
    auto ws = js.alloc<WritableStream>(env.context, state.makeSink(), kj::none);
    auto writer = ws->getWriter(js);
    JsWritableStream destination(kj::mv(ws));

    auto promise = source.pipeTo(js, destination).then(js, [](jsg::Lock& js) {
      KJ_FAIL_REQUIRE("expected pipeTo() into a locked destination to reject");
    }, [](jsg::Lock& js, jsg::Value exception) {
      auto e = js.exceptionToKj(kj::mv(exception));
      KJ_EXPECT(e.getDescription().contains("locked"), e.getDescription());
    });
    return env.context.awaitJs(js, kj::mv(promise)).attach(kj::mv(writer));
  });
}

KJ_TEST("JsReadableStream pipeThrough pipes through an identity transform") {
  auto testFixture = makeCppStreamsFixture();
  testFixture.runInIoContext([](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto& js = env.js;

    JsReadableStream source(js, kj::str(kData));
    auto result = source.pipeThrough(js, makeIdentityPair(js));
    KJ_EXPECT(!result.isNull());
    // The source is now locked into the pipe.
    KJ_EXPECT(source.isLocked(js));

    auto promise = result.text(js, kLimit).then(js, [](jsg::Lock& js, kj::String text) {
      KJ_EXPECT(text == kData);
    });
    return env.context.awaitJs(js, kj::mv(promise));
  });
}

KJ_TEST("JsReadableStream pipeThrough composes with pipeTo") {
  // The readable returned by pipeThrough() feeds directly into further pipeline calls:
  // source.pipeThrough(transform).pipeTo(destination). (Chaining two IdentityTransformStreams
  // back to back is NOT covered here: the legacy C++ implementation rejects direct
  // inter-IdentityTransformStream pipes -- "Inter-TransformStream ReadableStream.pipeTo() is
  // not implemented", identity-transform-stream.c++ -- a pre-existing implementation
  // limitation, identical in JavaScript, and not this abstraction's behavior to pin.)
  auto testFixture = makeCppStreamsFixture();
  SinkState state;
  testFixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto& js = env.js;

    JsReadableStream source(js, kj::str(kData));
    auto destination = JsWritableStream::create(js, env.context, state.makeSink(), kj::none);
    auto piped = source.pipeThrough(js, makeIdentityPair(js));
    // pipeTo() self-retains the piped source; pipeThrough() self-retains the original source
    // via JSG_THIS; only the destination needs explicit keepalive.
    auto promise =
        piped.pipeTo(js, destination).then(js, [destination = kj::mv(destination)](jsg::Lock& js) {
    });
    return env.context.awaitJs(js, kj::mv(promise));
  });
  KJ_EXPECT(state.written.asPtr() == kData.asBytes());
  KJ_EXPECT(state.ended);
}

KJ_TEST("JsReadableStream pipeThrough throws synchronously when the source is locked") {
  TestFixture testFixture;
  testFixture.runInIoContext([](const TestFixture::Environment& env) {
    auto& js = env.js;

    JsReadableStream source(js, kj::str(kData));
    auto detached = source.detach(js);
    KJ_EXPECT(source.isLocked(js));

    JSG_TRY(js) {
      source.pipeThrough(js, makeIdentityPair(js));
      KJ_FAIL_REQUIRE("expected pipeThrough() from a locked source to throw");
    }
    JSG_CATCH(exception) {
      auto e = js.exceptionToKj(kj::mv(exception));
      KJ_EXPECT(e.getDescription().contains("locked to a reader"), e.getDescription());
    };
  });
}

KJ_TEST("JsReadableStream pipeThrough throws synchronously when the transform writable is locked") {
  TestFixture testFixture;
  testFixture.runInIoContext([](const TestFixture::Environment& env) {
    auto& js = env.js;

    JsReadableStream source(js, kj::str(kData));

    auto transform = IdentityTransformStream::constructor(js);
    auto writable = transform->getWritable();
    auto writer = writable->getWriter(js);
    JsReadableWritablePair pair{
      .readable = JsReadableStream(transform->getReadable()),
      .writable = JsWritableStream(kj::mv(writable)),
    };

    JSG_TRY(js) {
      source.pipeThrough(js, kj::mv(pair));
      KJ_FAIL_REQUIRE("expected pipeThrough() into a locked transform writable to throw");
    }
    JSG_CATCH(exception) {
      auto e = js.exceptionToKj(kj::mv(exception));
      // pipeThrough's synchronous destination-locked message carries the trailing period,
      // unlike pipeTo's rejection.
      KJ_EXPECT(e.getDescription().contains("locked"), e.getDescription());
    };
  });
}

KJ_TEST("JsWritableStream create honors the closure waitable") {
  // Note: create()'s maybeHighWaterMark is likewise a pass-through to the internal controller;
  // its backpressure behavior is not observable through the abstraction's narrow API and is
  // pinned by streams/internal-test.c++ and the socket tests.
  TestFixture testFixture;
  SinkState state;
  testFixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto& js = env.js;

    auto prp = js.newPromiseAndResolver<void>();
    auto stream = JsWritableStream::create(
        js, env.context, state.makeSink(), kj::none, kj::none, kj::mv(prp.promise));

    auto closePromise = stream.forceClose(js);
    // The closure waitable has not resolved, so the close must not have completed (the internal
    // controller's closeImpl is gated on the waitable and cannot have run yet).
    KJ_EXPECT(!state.ended);

    prp.resolver.resolve(js);
    return env.context.awaitJs(js, kj::mv(closePromise));
  });
  KJ_EXPECT(state.ended);
}

// =======================================================================================
// TypeScript-backed streams

struct TsStreamsOptions {
  // With an actor, the Durable Object output gate is in play.
  kj::Maybe<Worker::Actor::Id> actorId;
  bool specCompliantStreams = false;
  bool captureAsyncApiThrows = false;
};

// Builds a TestFixture with the TS_WEB_STREAMS autogate enabled, so the TypeScript streams
// implementation is active, and with streams_enable_constructors, which it consults as the C++
// implementation does, for the JavaScript-backed streams the tests construct.
TestFixture makeTsStreamsFixture(TsStreamsOptions options = {}) {
  // The fixture copies the flags as it is constructed.
  capnp::MallocMessageBuilder flagsMessage;
  auto flags = flagsMessage.initRoot<CompatibilityFlags>();
  flags.setStreamsJavaScriptControllers(true);
  flags.setSpecCompliantStreams(options.specCompliantStreams);
  flags.setCaptureThrowsAsRejections(options.captureAsyncApiThrows);
  return TestFixture({
    .featureFlags = flags.asReader(),
    .autogateKeys = kj::arr(util::AutogateKey::TS_WEB_STREAMS),
    .actorId = kj::mv(options.actorId),
  });
}

// makeTsStreamsFixture() with an actor (used by the output-gate tests below).
TestFixture makeTsStreamsActorFixture(kj::StringPtr actorName) {
  return makeTsStreamsFixture({.actorId = Worker::Actor::Id(kj::str(actorName))});
}

// A ReadableStreamSource serving fixed content with a known length (for pipe tests).
class ContentSource final: public ReadableStreamSource {
 public:
  ContentSource(kj::StringPtr data): data(data) {}

  kj::Promise<size_t> tryRead(void* buffer, size_t minBytes, size_t maxBytes) override {
    auto amount = kj::min(maxBytes, data.size() - offset);
    kj::arrayPtr(static_cast<kj::byte*>(buffer), amount)
        .copyFrom(data.slice(offset, offset + amount).asBytes());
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

// A WritableStreamSink whose writes complete only when the externally-owned gate is
// fulfilled. Used to observe operations parked behind an in-flight write.
class GatedSink final: public WritableStreamSink {
 public:
  GatedSink(kj::Vector<kj::byte>& data, kj::Maybe<kj::Own<kj::PromiseFulfiller<void>>>& gate)
      : data(data),
        gate(gate) {}

  kj::Promise<void> write(kj::ArrayPtr<const kj::byte> buffer) override {
    data.addAll(buffer);
    auto paf = kj::newPromiseAndFulfiller<void>();
    gate = kj::mv(paf.fulfiller);
    return kj::mv(paf.promise);
  }

  kj::Promise<void> write(kj::ArrayPtr<const kj::ArrayPtr<const kj::byte>> pieces) override {
    for (auto& piece: pieces) {
      data.addAll(piece);
    }
    auto paf = kj::newPromiseAndFulfiller<void>();
    gate = kj::mv(paf.fulfiller);
    return kj::mv(paf.promise);
  }

  kj::Promise<void> end() override {
    return kj::READY_NOW;
  }

  void abort(kj::Exception reason) override {}

 private:
  kj::Vector<kj::byte>& data;
  kj::Maybe<kj::Own<kj::PromiseFulfiller<void>>>& gate;
};

// A WritableStreamSink recording into a SinkState whose FIRST write completes only when the
// externally-owned gate is fulfilled; later writes complete immediately. Holds one write in
// flight while other operations start behind it.
class FirstWriteGatedSink final: public WritableStreamSink {
 public:
  FirstWriteGatedSink(SinkState& state, kj::Maybe<kj::Own<kj::PromiseFulfiller<void>>>& gate)
      : state(state),
        gate(gate) {}

  kj::Promise<void> write(kj::ArrayPtr<const kj::byte> buffer) override {
    state.written.addAll(buffer);
    return maybeGate();
  }

  kj::Promise<void> write(kj::ArrayPtr<const kj::ArrayPtr<const kj::byte>> pieces) override {
    for (auto& piece: pieces) {
      state.written.addAll(piece);
    }
    return maybeGate();
  }

  kj::Promise<void> end() override {
    state.ended = true;
    return kj::READY_NOW;
  }

  void abort(kj::Exception reason) override {
    state.aborted = true;
  }

 private:
  SinkState& state;
  kj::Maybe<kj::Own<kj::PromiseFulfiller<void>>>& gate;
  bool gated = false;

  kj::Promise<void> maybeGate() {
    if (gated) return kj::READY_NOW;
    gated = true;
    auto paf = kj::newPromiseAndFulfiller<void>();
    gate = kj::mv(paf.fulfiller);
    return kj::mv(paf.promise);
  }
};

// A ContentSource variant recording whether cancel() reached the underlying source (for
// preventCancel pipe tests).
class CancelRecordingSource final: public ReadableStreamSource {
 public:
  CancelRecordingSource(kj::StringPtr data, bool& cancelled): data(data), cancelled(cancelled) {}

  kj::Promise<size_t> tryRead(void* buffer, size_t minBytes, size_t maxBytes) override {
    auto amount = kj::min(maxBytes, data.size() - offset);
    kj::arrayPtr(static_cast<kj::byte*>(buffer), amount)
        .copyFrom(data.slice(offset, offset + amount).asBytes());
    offset += amount;
    return amount;
  }

  void cancel(kj::Exception reason) override {
    cancelled = true;
  }

 private:
  kj::StringPtr data;
  bool& cancelled;
  size_t offset = 0;
};

// A WritableStreamSink whose writes always fail (for pipe failure-path tests).
class FailingSink final: public WritableStreamSink {
 public:
  kj::Promise<void> write(kj::ArrayPtr<const kj::byte> buffer) override {
    return KJ_EXCEPTION(FAILED, "jsg.Error: write failed");
  }

  kj::Promise<void> write(kj::ArrayPtr<const kj::ArrayPtr<const kj::byte>> pieces) override {
    return KJ_EXCEPTION(FAILED, "jsg.Error: write failed");
  }

  kj::Promise<void> end() override {
    return KJ_EXCEPTION(FAILED, "jsg.Error: end failed");
  }

  void abort(kj::Exception reason) override {}
};

KJ_TEST("WritableStreamNativeSink instances carry the kNativeSink marker") {
  TestFixture testFixture;
  SinkState state;
  testFixture.runInIoContext([&](const TestFixture::Environment& env) {
    auto& js = env.js;

    // Template-created instances carry a private marker, not an ordinary API symbol.
    auto& handler = KJ_ASSERT_NONNULL(js.tryGetTypeHandler<jsg::Ref<WritableStreamNativeSink>>());
    auto handle = handler.wrap(
        js, js.alloc<WritableStreamNativeSink>(env.context, state.makeSink(), kj::none, kj::none));
    auto obj = KJ_ASSERT_NONNULL(jsg::JsValue(handle).tryCast<jsg::JsObject>());

    auto symbol = jsg::JsValue(
        v8::Symbol::ForApi(js.v8Isolate, jsg::v8StrIntern(js.v8Isolate, "kNativeSink")));
    KJ_EXPECT(obj.getPrivate(js, "kNativeSink"_kj).isTrue());
    KJ_EXPECT(!obj.has(js, symbol, jsg::JsObject::HasOption::OWN));
  });
}

KJ_TEST("WritableStreamNativeSink write fast path completes synchronously when gated on") {
  TestFixture testFixture;
  SyncCollectingSink::State state;
  testFixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto& js = env.js;

    auto sink = js.alloc<WritableStreamNativeSink>(
        env.context, kj::heap<SyncCollectingSink>(state), kj::none, kj::none);

    auto writePromise = sink->write(js, jsg::JsValue(jsg::JsUint8Array::create(js, "hi"_kjb)));
    // The write completed synchronously, before write() returned.
    KJ_EXPECT(state.syncWrites == 1);
    KJ_EXPECT(state.asyncWrites == 0);

    auto promise = writePromise.then(
        js, [&state](jsg::Lock& js) { KJ_EXPECT(state.data.asPtr() == "hi"_kjb); });
    return env.context.awaitJs(js, kj::mv(promise));
  });
}

KJ_TEST("WritableStreamNativeSink write fast path failure rejects and releases the sink") {
  TestFixture testFixture;
  SyncThrowingSink::State state;
  testFixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto& js = env.js;

    auto sink = js.alloc<WritableStreamNativeSink>(
        env.context, kj::heap<SyncThrowingSink>(state), kj::none, kj::none);

    auto promise = sink->write(js, jsg::JsValue(jsg::JsUint8Array::create(js, "hi"_kjb)))
                       .then(js, [](jsg::Lock& js) -> jsg::Promise<void> {
      KJ_FAIL_ASSERT("write should have rejected");
    }, [&state, sink = sink.addRef()](jsg::Lock& js, jsg::Value exception) mutable {
      KJ_EXPECT(state.asyncWrites == 0);
      // The sink was released: a subsequent write resolves defensively without touching
      // the sink.
      return sink->write(js, jsg::JsValue(jsg::JsUint8Array::create(js, "bye"_kjb)));
    }).then(js, [&state](jsg::Lock& js) { KJ_EXPECT(state.asyncWrites == 0); });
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

KJ_TEST("WritableStreamNativeSink write from another request leaves no write in flight") {
  // The sink's IoOwn belongs to the request that created it; dereferencing it from
  // another request throws. A write that fails that way never started, so a second write
  // must fail the same way rather than report a write still in flight.
  TestFixture testFixture;
  SinkState state;
  kj::Maybe<jsg::Ref<WritableStreamNativeSink>> held;
  testFixture.runInIoContext([&](const TestFixture::Environment& env) {
    held =
        env.js.alloc<WritableStreamNativeSink>(env.context, state.makeSink(), kj::none, kj::none);
  });
  kj::Vector<kj::String> outcomes;
  testFixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto sink = KJ_ASSERT_NONNULL(held).addRef();
    return recordCrossRequestOutcomes(env, outcomes, [sink = kj::mv(sink)](jsg::Lock& js) mutable {
      return sink->write(js, jsg::JsValue(jsg::JsUint8Array::create(js, "hi"_kjb)));
    });
  });
  KJ_ASSERT(outcomes.size() == 2, outcomes);
  for (auto& outcome: outcomes) {
    KJ_EXPECT(outcome.find("already in flight"_kj) == kj::none, outcomes);
  }
  KJ_EXPECT(outcomes[0].find("different request"_kj) != kj::none, outcomes);
  KJ_EXPECT(state.written.size() == 0);
  testFixture.runInIoContext([&](const TestFixture::Environment& env) { held = kj::none; });
}

KJ_TEST("JsWritableStream create under the flag produces a TypeScript-backed stream") {
  auto fixture = makeTsStreamsFixture();
  SinkState state;
  fixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto& js = env.js;

    auto stream = JsWritableStream::create(js, env.context, state.makeSink(), kj::none);
    KJ_EXPECT(!stream.isNull());
    KJ_EXPECT(stream.tryGetLegacy(js) == kj::none);
    KJ_EXPECT(stream.tryGetTs(js) != kj::none);
    KJ_EXPECT(!stream.isLocked(js));
    KJ_EXPECT(!stream.isClosedOrClosing(js));

    // forceClose drives the native sink's close hook; the query flips through the TS arm.
    auto promise = stream.forceClose(js).then(js, [stream = kj::mv(stream)](jsg::Lock& js) mutable {
      KJ_EXPECT(stream.isClosedOrClosing(js));
      // The forcible close is idempotent, matching the legacy controller.
      return stream.forceClose(js);
    });
    return env.context.awaitJs(js, kj::mv(promise));
  });
  KJ_EXPECT(state.ended);
  KJ_EXPECT(!state.aborted);
}

KJ_TEST("JsWritableStream forceAbort aborts a TypeScript-backed stream's sink") {
  auto fixture = makeTsStreamsFixture();
  SinkState state;
  fixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto& js = env.js;

    auto stream = JsWritableStream::create(js, env.context, state.makeSink(), kj::none);
    auto promise = stream.forceAbort(js, js.error("connection lost"))
                       .then(js, [stream = kj::mv(stream)](jsg::Lock& js) mutable {
      // Aborting an already-errored stream is a no-op (resolved), matching the legacy arm.
      return stream.forceAbort(js, kj::none);
    });
    return env.context.awaitJs(js, kj::mv(promise));
  });
  KJ_EXPECT(state.aborted);
  KJ_EXPECT(!state.ended);
}

KJ_TEST("JsWritableStream flush TS arm: locked rejection, terminal-state rejections") {
  auto fixture = makeTsStreamsFixture();
  SinkState state;
  fixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto& js = env.js;

    auto stream = JsWritableStream::create(js, env.context, state.makeSink(), kj::none);

    // flush() on an idle stream resolves.
    auto promise = stream.flush(js).then(js, [stream = stream.addRef(js)](jsg::Lock& js) mutable {
      // Acquire a writer through JS; the lock-checked flush must reject with the exact
      // legacy text.
      auto handle = KJ_ASSERT_NONNULL(stream.tryGetTs(js));
      auto writer = KJ_ASSERT_NONNULL(
          webstreams::invokeMethod(js, handle, "getWriter"_kj).tryCast<jsg::JsObject>());
      KJ_EXPECT(stream.isLocked(js));

      auto locked = stream.flush(js).then(js, [](jsg::Lock& js) {
        KJ_FAIL_REQUIRE("expected flush() of a writer-locked stream to reject");
      }, [](jsg::Lock& js, jsg::Value exception) {
        auto e = js.exceptionToKj(kj::mv(exception));
        KJ_EXPECT(
            e.getDescription().contains("This WritableStream is currently locked to a writer."),
            e.getDescription());
      });

      // forceFlush() bypasses the writer lock.
      return locked
          .then(js,
              [stream = stream.addRef(js)](jsg::Lock& js) mutable { return stream.forceFlush(js); })
          .then(
              js, [stream = stream.addRef(js), writer = writer.addRef(js)](jsg::Lock& js) mutable {
        // Release the writer so the closed-stream flush below exercises the terminal-state
        // rejection rather than the locked one (the composed flush checks the lock first).
        auto releaseResult KJ_UNUSED =
            webstreams::invokeMethod(js, writer.getHandle(js), "releaseLock"_kj);
        return stream.forceClose(js);
      }).then(js, [stream = stream.addRef(js)](jsg::Lock& js) mutable {
        // flush of a closed stream rejects with the legacy text.
        return stream.flush(js).then(js, [](jsg::Lock& js) {
          KJ_FAIL_REQUIRE("expected flush() of a closed stream to reject");
        }, [](jsg::Lock& js, jsg::Value exception) {
          auto e = js.exceptionToKj(kj::mv(exception));
          KJ_EXPECT(e.getDescription().contains("This WritableStream has been closed."),
              e.getDescription());
        });
      });
    });
    return env.context.awaitJs(js, kj::mv(promise));
  });
  KJ_EXPECT(state.ended);
}

KJ_TEST("JsWritableStream flush TS arm parks behind an in-flight write") {
  auto fixture = makeTsStreamsFixture();
  kj::Vector<kj::byte> written;
  kj::Maybe<kj::Own<kj::PromiseFulfiller<void>>> gate;
  // Observed by continuations that run after the runInIoContext body has returned, so it
  // must live at test scope (the body's stack frame is gone by then).
  kj::Pin<bool> flushed{};  // Value-initialized to false.
  fixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto& js = env.js;

    auto stream =
        JsWritableStream::create(js, env.context, kj::heap<GatedSink>(written, gate), kj::none);
    auto handle = KJ_ASSERT_NONNULL(stream.tryGetTs(js));
    auto writer = KJ_ASSERT_NONNULL(
        webstreams::invokeMethod(js, handle, "getWriter"_kj).tryCast<jsg::JsObject>());
    auto writeResult = webstreams::invokeMethod(
        js, writer, "write"_kj, jsg::JsUint8Array::create(js, kData.asBytes()));
    KJ_ASSERT_NONNULL(writeResult.tryCast<jsg::JsPromise>());

    // The flush is positional: its marker is queued behind the (gated) write.
    auto flushPromise =
        stream.forceFlush(js).then(js, [flushed = flushed.addWeak()](jsg::Lock& js) {
      KJ_REQUIRE_NONNULL(flushed.tryGet(), "test state destroyed") = true;
    });

    // A KJ roundtrip drains the microtask queue, so by the continuation the write has
    // reached the (gated) sink while the flush is still parked.
    auto sequence = env.context
                        .awaitIo(js, kj::Promise<void>(kj::READY_NOW),
                            [&written, &gate, &flushed](jsg::Lock& js) {
      KJ_EXPECT(written.asPtr() == kData.asBytes());
      KJ_EXPECT(!*flushed);
      KJ_ASSERT_NONNULL(gate)->fulfill();
    })
                        .then(js,
                            [flushPromise = kj::mv(flushPromise), writer = writer.addRef(js),
                                stream = kj::mv(stream)](
                                jsg::Lock& js) mutable { return kj::mv(flushPromise); });
    auto done = sequence.then(js, [&flushed](jsg::Lock& js) { KJ_EXPECT(*flushed); });
    return env.context.awaitJs(js, kj::mv(done));
  });
  KJ_EXPECT(written.asPtr() == kData.asBytes());
}

KJ_TEST("WritableStreamNativeSink write hook: strings and non-byte chunks") {
  auto fixture = makeTsStreamsFixture();
  SinkState state;
  fixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto& js = env.js;

    auto stream = JsWritableStream::create(js, env.context, state.makeSink(), kj::none);
    auto handle = KJ_ASSERT_NONNULL(stream.tryGetTs(js));
    auto writer = KJ_ASSERT_NONNULL(
        webstreams::invokeMethod(js, handle, "getWriter"_kj).tryCast<jsg::JsObject>());

    // Strings are written as UTF-8 (the legacy controller's ergonomic extension).
    auto writeResult = webstreams::invokeMethod(js, writer, "write"_kj, js.str(kData));
    auto writePromise = KJ_ASSERT_NONNULL(writeResult.tryCast<jsg::JsPromise>());
    auto promise = js.toVoidPromise(writePromise)
                       .then(js,
                           [&state, writer = writer.addRef(js), stream = kj::mv(stream)](
                               jsg::Lock& js) mutable {
      KJ_EXPECT(state.written.asPtr() == kData.asBytes());

      // A non-byte chunk fails the write with the C++ streams' error.
      // Without capture_async_api_throws, write() throws it.
      JSG_TRY(js) {
        webstreams::invokeMethod(js, writer.getHandle(js), "write"_kj, jsg::JsValue(js.obj()));
        KJ_FAIL_REQUIRE("expected a non-byte write to throw");
      }
      JSG_CATCH(exception) {
        auto e = js.exceptionToKj(kj::mv(exception));
        KJ_EXPECT(
            e.getDescription().contains("This TransformStream is being used as a byte stream"),
            e.getDescription());
      };
    });
    return env.context.awaitJs(js, kj::mv(promise));
  });
}

KJ_TEST("WritableStreamNativeSink: a non-byte chunk rejects only its own write") {
  // With capture_async_api_throws, write() returns a rejected promise, and the stream and
  // its sink are untouched, as in C++.
  auto fixture = makeTsStreamsFixture({.captureAsyncApiThrows = true});
  SinkState state;
  fixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto& js = env.js;

    auto stream = JsWritableStream::create(js, env.context, state.makeSink(), kj::none);
    auto handle = KJ_ASSERT_NONNULL(stream.tryGetTs(js));
    auto writer = KJ_ASSERT_NONNULL(
        webstreams::invokeMethod(js, handle, "getWriter"_kj).tryCast<jsg::JsObject>());

    auto refused =
        KJ_ASSERT_NONNULL(webstreams::invokeMethod(js, writer, "write"_kj, jsg::JsValue(js.obj()))
                              .tryCast<jsg::JsPromise>());
    auto promise =
        js.toVoidPromise(refused)
            .then(js, [](jsg::Lock& js) { KJ_FAIL_REQUIRE("expected a non-byte write to reject"); },
                [](jsg::Lock& js, jsg::Value exception) {
      auto e = js.exceptionToKj(kj::mv(exception));
      KJ_EXPECT(e.getDescription().contains("This TransformStream is being used as a byte stream"),
          e.getDescription());
    })
            .then(js,
                [&state, writer = writer.addRef(js), stream = kj::mv(stream)](
                    jsg::Lock& js) mutable {
      KJ_EXPECT(!state.aborted);
      KJ_EXPECT(!state.destroyed);
      auto written = KJ_ASSERT_NONNULL(
          webstreams::invokeMethod(js, writer.getHandle(js), "write"_kj, js.str(kData))
              .tryCast<jsg::JsPromise>());
      return js.toVoidPromise(written).then(
          js, [writer = kj::mv(writer), stream = kj::mv(stream)](jsg::Lock& js) {});
    });
    return env.context.awaitJs(js, kj::mv(promise));
  });
  KJ_EXPECT(state.written.asPtr() == kData.asBytes());
  KJ_EXPECT(!state.aborted);
}

KJ_TEST("JsWritableStream detach TS arm neutralizes and enforces preconditions") {
  auto fixture = makeTsStreamsFixture();
  SinkState state;
  fixture.runInIoContext([&](const TestFixture::Environment& env) {
    auto& js = env.js;

    // detach() neutralizes: the stream is left permanently locked, without touching the
    // sink (a takeover, not a close).
    auto stream = JsWritableStream::create(js, env.context, state.makeSink(), kj::none);
    stream.detach(js);
    KJ_EXPECT(stream.isLocked(js));

    // The sink is released immediately (legacy parity): the controller's stored hook
    // algorithms still reference the WritableStreamNativeSink wrapper until the stream
    // is GC'd, but the C++ sink it owned must not survive the takeover.
    KJ_EXPECT(state.destroyed);

    // detach() of a locked stream throws the exact legacy text (including the period).
    auto locked = JsWritableStream::create(js, env.context, state.makeSink(), kj::none);
    auto handle = KJ_ASSERT_NONNULL(locked.tryGetTs(js));
    auto writer KJ_UNUSED = webstreams::invokeMethod(js, handle, "getWriter"_kj);
    JSG_TRY(js) {
      locked.detach(js);
      KJ_FAIL_REQUIRE("expected detach() of a writer-locked stream to throw");
    }
    JSG_CATCH(exception) {
      auto e = js.exceptionToKj(kj::mv(exception));
      KJ_EXPECT(e.getDescription().contains("This WritableStream is currently locked to a writer."),
          e.getDescription());
    };
  });
  KJ_EXPECT(!state.ended);
  KJ_EXPECT(!state.aborted);
}

KJ_TEST("JsWritableStream detach TS arm cancels an in-flight write and rejects pending writes") {
  auto fixture = makeTsStreamsFixture();
  kj::Vector<kj::byte> written;
  kj::Maybe<kj::Own<kj::PromiseFulfiller<void>>> gate;
  // Observed by continuations that run after the runInIoContext body has returned.
  kj::Vector<kj::String> outcomes;
  fixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto& js = env.js;

    // Two writes through a released writer: the first reaches the gated sink and stays in
    // flight, the second is queued behind it.
    auto stream =
        JsWritableStream::create(js, env.context, kj::heap<GatedSink>(written, gate), kj::none);
    for (const auto& chunk: {"a"_kjb, "b"_kjb}) {
      stream.writeForTest(js, jsg::JsValue(jsg::JsUint8Array::create(js, chunk)))
          .then(js, [&outcomes](jsg::Lock& js) { outcomes.add(kj::str("fulfilled")); },
              [&outcomes](jsg::Lock& js, jsg::Value error) {
        outcomes.add(kj::str(jsg::JsValue(error.getHandle(js))));
      }).markAsHandled(js);
    }
    // A flush queued behind them is dropped with the controller's queue.
    stream.forceFlush(js)
        .then(js, [&outcomes](jsg::Lock& js) { outcomes.add(kj::str("flush fulfilled")); },
            [&outcomes](jsg::Lock& js, jsg::Value error) {
      outcomes.add(kj::str(jsg::JsValue(error.getHandle(js))));
    }).markAsHandled(js);

    // A KJ roundtrip drains the microtask queue, so by the continuation the first write is
    // in flight. The detach cancels its I/O (the gate's promise is dropped) and rejects
    // both writes and the queued flush with the disconnect error; a second roundtrip lets
    // the rejections land.
    auto sequence = env.context
                        .awaitIo(js, kj::Promise<void>(kj::READY_NOW),
                            [&written, &gate, stream = kj::mv(stream)](jsg::Lock& js) mutable {
      KJ_EXPECT(written.asPtr() == "a"_kjb);
      KJ_EXPECT(KJ_ASSERT_NONNULL(gate)->isWaiting());
      stream.detach(js);
      KJ_EXPECT(!KJ_ASSERT_NONNULL(gate)->isWaiting());
    }).then(js, [](jsg::Lock& js) {
      return IoContext::current().awaitIo(js, kj::Promise<void>(kj::READY_NOW));
    });
    return env.context.awaitJs(js, kj::mv(sequence));
  });
  KJ_EXPECT(written.asPtr() == "a"_kjb);
  KJ_ASSERT(outcomes.size() == 3, outcomes.size());
  for (auto& outcome: outcomes) {
    KJ_EXPECT(outcome == "Error: Network connection lost.", outcome);
  }
}

KJ_TEST("JsWritableStream detach TS arm: closed and errored streams throw") {
  auto fixture = makeTsStreamsFixture();
  SinkState state;
  SinkState errorState;
  fixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto& js = env.js;

    // NOTE: both streams are created and both terminal transitions initiated HERE, in the
    // body: the TestFixture only guarantees the IoContext is current for the body's own
    // turn (and the awaitIo machinery's continuations), and create()/the native sink
    // hooks require it. The detach precondition checks chained below are pure JS dispatch
    // and are safe in any later microtask drain.
    auto closed = JsWritableStream::create(js, env.context, state.makeSink(), kj::none);
    auto errored = JsWritableStream::create(js, env.context, errorState.makeSink(), kj::none);
    auto closePromise = closed.forceClose(js);
    auto abortPromise = errored.forceAbort(js, js.error("boom"));

    auto promise = closePromise
                       .then(js,
                           [closed = kj::mv(closed)](jsg::Lock& js) mutable {
      JSG_TRY(js) {
        closed.detach(js);
        KJ_FAIL_REQUIRE("expected detach() of a closed stream to throw");
      }
      JSG_CATCH(exception) {
        auto e = js.exceptionToKj(kj::mv(exception));
        KJ_EXPECT(
            e.getDescription().contains("This WritableStream is closed."), e.getDescription());
      };
    })
                       .then(js, [abortPromise = kj::mv(abortPromise)](jsg::Lock& js) mutable {
      return kj::mv(abortPromise);
    }).then(js, [errored = kj::mv(errored)](jsg::Lock& js) mutable {
      // detach() of an errored stream throws the stored error.
      JSG_TRY(js) {
        errored.detach(js);
        KJ_FAIL_REQUIRE("expected detach() of an errored stream to throw");
      }
      JSG_CATCH(exception) {
        auto e = js.exceptionToKj(kj::mv(exception));
        KJ_EXPECT(e.getDescription().contains("boom"), e.getDescription());
      };
    });
    return env.context.awaitJs(js, kj::mv(promise));
  });
  KJ_EXPECT(errorState.aborted);
}

KJ_TEST("JsWritableStream addRef shares a TypeScript-backed stream") {
  auto fixture = makeTsStreamsFixture();
  SinkState state;
  fixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto& js = env.js;

    auto stream = JsWritableStream::create(js, env.context, state.makeSink(), kj::none);
    auto ref = stream.addRef(js);
    KJ_EXPECT(!ref.isNull());

    // Both handles reference the same JS object...
    auto handle1 = KJ_ASSERT_NONNULL(stream.tryGetTs(js));
    auto handle2 = KJ_ASSERT_NONNULL(ref.tryGetTs(js));
    KJ_EXPECT(jsg::JsValue(handle1) == jsg::JsValue(handle2));

    // ...so state changes through one are visible through the other.
    auto promise = ref.forceClose(js).then(js, [stream = kj::mv(stream)](jsg::Lock& js) mutable {
      KJ_EXPECT(stream.isClosedOrClosing(js));
    });
    return env.context.awaitJs(js, kj::mv(promise));
  });
  KJ_EXPECT(state.ended);
}

KJ_TEST("JsWritableStream writeForTest drives a write through the TypeScript backend") {
  auto fixture = makeTsStreamsFixture();
  SinkState state;
  fixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto& js = env.js;

    auto stream = JsWritableStream::create(js, env.context, state.makeSink(), kj::none);
    auto promise =
        stream.writeForTest(js, jsg::JsValue(jsg::JsUint8Array::create(js, "hi"_kjb))).then(js, JSG_VISITABLE_LAMBDA((stream = kj::mv(stream)), (stream), (jsg::Lock & js) mutable {
          // The writer used internally was released: the stream is usable afterwards.
          KJ_EXPECT(!stream.isLocked(js));
          return stream.forceClose(js);
        }));
    return env.context.awaitJs(js, kj::mv(promise));
  });
  KJ_EXPECT(state.written.asPtr() == "hi"_kjb);
  KJ_EXPECT(state.ended);
}

// Turn-based settling: resolves after n event loop turns (mirrors sockets-test.c++).
kj::Promise<void> settleTurns(int n) {
  for (int i = 0; i < n; i++) {
    co_await kj::evalLater([]() {});
  }
}

constexpr kj::StringPtr kActorErrorsToIgnore[] = {
  "failed to invoke drain()"_kj,
  "no subrequests"_kj,
};

KJ_TEST("WritableStreamNativeSink write waits for the actor output gate") {
  auto fixture = makeTsStreamsActorFixture("test-actor-ts-write-gate");
  SinkState state;
  fixture.runInIoContext(kj::Function<kj::Promise<void>(const TestFixture::Environment&)>(
                             [&](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto& actor = env.context.getActorOrThrow();

    // Lock the output gate, then enqueue a write. While the gate is locked, the write's
    // bytes must not reach the sink.
    auto paf = kj::newPromiseAndFulfiller<void>();
    auto blocker = actor.getOutputGate().lockWhile(kj::mv(paf.promise), nullptr);
    auto stream = JsWritableStream::create(env.js, env.context, state.makeSink(), kj::none);
    stream.writeForTest(env.js, jsg::JsValue(jsg::JsUint8Array::create(env.js, "hi"_kjb)))
        .markAsHandled(env.js);

    co_await settleTurns(20);
    KJ_EXPECT(state.written.size() == 0, "write must not reach the sink while gated");

    paf.fulfiller->fulfill();
    co_await settleTurns(20);
    KJ_EXPECT(state.written.asPtr() == "hi"_kjb);
  }),
      kActorErrorsToIgnore);
}

KJ_TEST("WritableStreamNativeSink close waits for the actor output gate") {
  auto fixture = makeTsStreamsActorFixture("test-actor-ts-close-gate");
  SinkState state;
  fixture.runInIoContext(kj::Function<kj::Promise<void>(const TestFixture::Environment&)>(
                             [&](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto& actor = env.context.getActorOrThrow();

    // Close-only (no preceding write, so the close is not vicariously blocked behind a
    // gated write): the end itself must wait for the gate.
    auto paf = kj::newPromiseAndFulfiller<void>();
    auto blocker = actor.getOutputGate().lockWhile(kj::mv(paf.promise), nullptr);
    auto stream = JsWritableStream::create(env.js, env.context, state.makeSink(), kj::none);
    stream.forceClose(env.js).markAsHandled(env.js);

    co_await settleTurns(20);
    KJ_EXPECT(!state.ended, "close must not reach the sink while gated");

    paf.fulfiller->fulfill();
    co_await settleTurns(20);
    KJ_EXPECT(state.ended);
  }),
      kActorErrorsToIgnore);
}

KJ_TEST("JsWritableStream flush TS arm waits for the actor output gate") {
  auto fixture = makeTsStreamsActorFixture("test-actor-ts-flush-gate");
  SinkState state;
  // Observed by continuations that run after the runInIoContext body has returned, so it
  // must live at test scope.
  kj::Pin<bool> flushed{};  // Value-initialized to false.
  fixture.runInIoContext(kj::Function<kj::Promise<void>(const TestFixture::Environment&)>(
                             [&](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto& actor = env.context.getActorOrThrow();

    // Nothing is queued on the stream, so only the gate can hold the flush back.
    auto paf = kj::newPromiseAndFulfiller<void>();
    auto blocker = actor.getOutputGate().lockWhile(kj::mv(paf.promise), nullptr);
    auto stream = JsWritableStream::create(env.js, env.context, state.makeSink(), kj::none);
    stream.forceFlush(env.js)
        .then(env.js, [flushed = flushed.addWeak()](jsg::Lock& js) {
      KJ_REQUIRE_NONNULL(flushed.tryGet(), "test state destroyed") = true;
    }).markAsHandled(env.js);

    co_await settleTurns(20);
    KJ_EXPECT(!*flushed, "flush must not resolve while gated");

    paf.fulfiller->fulfill();
    co_await settleTurns(20);
    KJ_EXPECT(*flushed);
  }),
      kActorErrorsToIgnore);
}

KJ_TEST("JsWritableStream flush TS arm waits for an output lock taken after a write started") {
  auto fixture = makeTsStreamsActorFixture("test-actor-ts-flush-gate-in-flight");
  kj::Vector<kj::byte> written;
  kj::Maybe<kj::Own<kj::PromiseFulfiller<void>>> sinkGate;
  kj::Pin<bool> flushed{};  // Value-initialized to false.
  fixture.runInIoContext(kj::Function<kj::Promise<void>(const TestFixture::Environment&)>(
                             [&](const TestFixture::Environment& env) -> kj::Promise<void> {
    // `env` refers to the caller's frame, which is gone once the body first suspends.
    auto& context = env.context;
    auto& actor = context.getActorOrThrow();

    auto stream =
        JsWritableStream::create(env.js, context, kj::heap<GatedSink>(written, sinkGate), kj::none);
    stream.writeForTest(env.js, jsg::JsValue(jsg::JsUint8Array::create(env.js, "hi"_kjb)))
        .markAsHandled(env.js);
    // The write passes the open gate and parks in the sink.
    co_await settleTurns(20);
    KJ_ASSERT(written.asPtr() == "hi"_kjb);

    // The write consulted the gate before this lock was taken, so completing it must not
    // release the flush queued behind it: the flush waits on the lock itself.
    auto paf = kj::newPromiseAndFulfiller<void>();
    auto blocker = actor.getOutputGate().lockWhile(kj::mv(paf.promise), nullptr);
    // The isolate lock is not held across the co_await above; re-enter the isolate.
    co_await context.run([&stream, flushed = flushed.addWeak()](Worker::Lock& lock) mutable {
      jsg::Lock& js = lock;
      stream.forceFlush(js)
          .then(js, [flushed = kj::mv(flushed)](jsg::Lock& js) {
        KJ_REQUIRE_NONNULL(flushed.tryGet(), "test state destroyed") = true;
      }).markAsHandled(js);
    });
    KJ_ASSERT_NONNULL(sinkGate)->fulfill();

    co_await settleTurns(20);
    KJ_EXPECT(!*flushed, "flush must not resolve while gated");

    paf.fulfiller->fulfill();
    co_await settleTurns(20);
    KJ_EXPECT(*flushed);
  }),
      kActorErrorsToIgnore);
}

// What the output-gate flush tests below observe from continuations that run after the
// runInIoContext body has returned.
struct FlushObservations {
  kj::Maybe<kj::String> flushOutcome;
  kj::Maybe<kj::String> writeOutcome;
};

// Records how `promise` settles into `outcome`, through a weak reference to the test state.
void recordOutcome(jsg::Lock& js,
    jsg::Promise<void> promise,
    kj::Weak<FlushObservations> observations,
    kj::Maybe<kj::String> FlushObservations::*outcome) {
  promise
      .then(js, [observations, outcome](jsg::Lock& js) {
    KJ_REQUIRE_NONNULL(observations.tryGet(), "test state destroyed").*outcome =
        kj::str("fulfilled");
  }, [observations, outcome](jsg::Lock& js, jsg::Value error) {
    KJ_REQUIRE_NONNULL(observations.tryGet(), "test state destroyed").*outcome =
        kj::str(jsg::JsValue(error.getHandle(js)));
  }).markAsHandled(js);
}

KJ_TEST("JsWritableStream flush TS arm holds back writes queued behind it until it resolves") {
  auto fixture = makeTsStreamsActorFixture("test-actor-ts-flush-gate-holds-writes");
  SinkState state;
  kj::Pin<FlushObservations> observations;
  fixture.runInIoContext(kj::Function<kj::Promise<void>(const TestFixture::Environment&)>(
                             [&](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto& js = env.js;
    auto& actor = env.context.getActorOrThrow();

    auto paf = kj::newPromiseAndFulfiller<void>();
    auto blocker = actor.getOutputGate().lockWhile(kj::mv(paf.promise), nullptr);
    auto stream = JsWritableStream::create(js, env.context, state.makeSink(), kj::none);
    auto flushPromise = stream.forceFlush(js);
    // A write queued behind the flush, as when a Socket is written to after startTls().
    recordOutcome(js,
        stream.writeForTest(js, jsg::JsValue(jsg::JsUint8Array::create(js, "late"_kjb))),
        observations.addWeak(), &FlushObservations::writeOutcome);
    // Like startTls(), detach once the flush resolves, which must cancel the later write
    // before it reaches the sink.
    recordOutcome(js, flushPromise.then(js,
            JSG_VISITABLE_LAMBDA(
                (stream = kj::mv(stream)), (stream), (jsg::Lock & js) mutable { stream.detach(js); })),
        observations.addWeak(), &FlushObservations::flushOutcome);

    co_await settleTurns(20);
    KJ_EXPECT(observations->flushOutcome == kj::none, "flush must not resolve while gated");

    paf.fulfiller->fulfill();
    co_await settleTurns(20);
    KJ_EXPECT(KJ_ASSERT_NONNULL(observations->flushOutcome) == "fulfilled");
    KJ_EXPECT(KJ_ASSERT_NONNULL(observations->writeOutcome) == "Error: Network connection lost.");
    KJ_EXPECT(state.written.size() == 0, "the write behind the flush must not reach the sink");
  }),
      kActorErrorsToIgnore);
}

KJ_TEST("JsWritableStream flush TS arm rejects with the reason of an abort during the gate wait") {
  auto fixture = makeTsStreamsActorFixture("test-actor-ts-flush-gate-abort");
  SinkState state;
  kj::Pin<FlushObservations> observations;
  fixture.runInIoContext(kj::Function<kj::Promise<void>(const TestFixture::Environment&)>(
                             [&](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto& js = env.js;
    auto& actor = env.context.getActorOrThrow();

    auto paf = kj::newPromiseAndFulfiller<void>();
    auto blocker = actor.getOutputGate().lockWhile(kj::mv(paf.promise), nullptr);
    auto stream = JsWritableStream::create(js, env.context, state.makeSink(), kj::none);
    recordOutcome(
        js, stream.forceFlush(js), observations.addWeak(), &FlushObservations::flushOutcome);
    stream.forceAbort(js, js.error("boom")).markAsHandled(js);

    // The abort rejects the flush at once, without waiting for the gate.
    co_await settleTurns(20);
    KJ_EXPECT(KJ_ASSERT_NONNULL(observations->flushOutcome) == "Error: boom");

    // The gate wait's settlement is then ignored.
    paf.fulfiller->fulfill();
    co_await settleTurns(20);
    KJ_EXPECT(KJ_ASSERT_NONNULL(observations->flushOutcome) == "Error: boom");
    KJ_EXPECT(state.aborted);
  }),
      kActorErrorsToIgnore);
}

KJ_TEST("JsReadableStream pipeTo native+native rejects a close-queued destination") {
  auto fixture = makeTsStreamsFixture();
  SinkState state;
  bool cancelled = false;
  fixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto& js = env.js;

    auto source = JsReadableStream::create(
        js, env.context, kj::heap<CancelRecordingSource>(kData, cancelled));
    auto destination = JsWritableStream::create(js, env.context, state.makeSink(), kj::none);

    // Queue a close on the destination (writer close + releaseLock leaves the stream
    // unlocked, state still 'writable', with the close queued/in flight).
    auto handle = KJ_ASSERT_NONNULL(destination.tryGetTs(js));
    auto writer = KJ_ASSERT_NONNULL(
        webstreams::invokeMethod(js, handle, "getWriter"_kj).tryCast<jsg::JsObject>());
    auto closeResult KJ_UNUSED = webstreams::invokeMethod(js, writer, "close"_kj);
    auto releaseResult KJ_UNUSED = webstreams::invokeMethod(js, writer, "releaseLock"_kj);

    // Spec (closing must be propagated backward) and legacy tryPipeFrom both reject a
    // closing destination; the native+native fast path must not pump instead. The fixture
    // runs without spec_compliant_streams, so the rejection carries C++'s text.
    auto promise = source.pipeTo(js, destination).then(js, [](jsg::Lock& js) -> void {
      KJ_FAIL_REQUIRE("expected pipeTo() to a close-queued destination to reject");
    }, [](jsg::Lock& js, jsg::Value exception) -> void {
      auto e = js.exceptionToKj(kj::mv(exception));
      KJ_EXPECT(e.getDescription().contains("This destination writable stream is closed."),
          e.getDescription());
    });
    return env.context.awaitJs(js, kj::mv(promise));
  });
  // Propagate-backward cancels the source; nothing may have been pumped.
  KJ_EXPECT(cancelled);
  KJ_EXPECT(state.written.size() == 0);
}

KJ_TEST("JsReadableStream pipeTo native+native queues behind a write made before start") {
  auto fixture = makeTsStreamsFixture();
  SinkState state;
  fixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto& js = env.js;

    auto source = JsReadableStream::create(js, env.context, kj::heap<ContentSource>(kMoreData));
    auto destination = JsWritableStream::create(js, env.context, state.makeSink(), kj::none);

    // Write and release in the destination's first turn: its controller has not started,
    // so the write is still queued (it has not reached the sink) when the pipe begins.
    auto handle = KJ_ASSERT_NONNULL(destination.tryGetTs(js));
    auto writer = KJ_ASSERT_NONNULL(
        webstreams::invokeMethod(js, handle, "getWriter"_kj).tryCast<jsg::JsObject>());
    auto writeResult KJ_UNUSED = webstreams::invokeMethod(
        js, writer, "write"_kj, jsg::JsUint8Array::create(js, kData.asBytes()));
    auto releaseResult KJ_UNUSED = webstreams::invokeMethod(js, writer, "releaseLock"_kj);

    // Extracting the sink now would drop the queued write: the pipe must write behind it
    // (the JS pump, which releases both locks when it settles).
    auto promise = source.pipeTo(js, destination)
                       .then(js,
                           [source = source.addRef(js), destination = destination.addRef(js)](
                               jsg::Lock& js) mutable {
      KJ_EXPECT(!source.isLocked(js));
      KJ_EXPECT(!destination.isLocked(js));
    });
    return env.context.awaitJs(js, kj::mv(promise));
  });
  auto expected = kj::str(kData, kMoreData);
  KJ_EXPECT(state.written.asPtr() == expected.asBytes());
  KJ_EXPECT(state.ended);
  KJ_EXPECT(!state.aborted);
}

KJ_TEST("JsReadableStream pipeTo native+native queues behind an in-flight write") {
  auto fixture = makeTsStreamsFixture();
  SinkState state;
  kj::Maybe<kj::Own<kj::PromiseFulfiller<void>>> gate;
  fixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto& js = env.js;

    auto source = JsReadableStream::create(js, env.context, kj::heap<ContentSource>(kMoreData));
    auto destination = JsWritableStream::create(
        js, env.context, kj::heap<FirstWriteGatedSink>(state, gate), kj::none);

    // Write without awaiting, then release: the common "write a header, then pipe the
    // body" shape.
    auto handle = KJ_ASSERT_NONNULL(destination.tryGetTs(js));
    auto writer = KJ_ASSERT_NONNULL(
        webstreams::invokeMethod(js, handle, "getWriter"_kj).tryCast<jsg::JsObject>());
    auto writeResult KJ_UNUSED = webstreams::invokeMethod(
        js, writer, "write"_kj, jsg::JsUint8Array::create(js, kData.asBytes()));
    auto releaseResult KJ_UNUSED = webstreams::invokeMethod(js, writer, "releaseLock"_kj);

    // A KJ roundtrip drains the microtask queue, so by the continuation the write has
    // reached the gated sink and is in flight. The pipe starts there, and must neither
    // reject (the native sink refuses pipeFrom() with a write in flight) nor consume the
    // endpoints.
    auto promise = env.context.awaitIo(js, kj::Promise<void>(kj::READY_NOW),
        JSG_VISITABLE_LAMBDA(
            (&state, &gate, source = kj::mv(source), destination = kj::mv(destination)),
            (source, destination), (jsg::Lock & js) mutable {
              KJ_EXPECT(state.written.asPtr() == kData.asBytes());
              auto pipe = source.pipeTo(js, destination);
              KJ_ASSERT_NONNULL(gate)->fulfill();
              return pipe.then(js,
                  [source = source.addRef(js), destination = destination.addRef(js)](
                      jsg::Lock& js) mutable {
                KJ_EXPECT(!source.isLocked(js));
                KJ_EXPECT(!destination.isLocked(js));
              });
            }));
    return env.context.awaitJs(js, kj::mv(promise));
  });
  auto expected = kj::str(kData, kMoreData);
  KJ_EXPECT(state.written.asPtr() == expected.asBytes());
  KJ_EXPECT(state.ended);
  KJ_EXPECT(!state.aborted);
}

KJ_TEST("WritableStreamNativeSink pipeFrom rejects while a close is in flight") {
  auto fixture = makeTsStreamsActorFixture("test-actor-ts-pipefrom-close");
  kj::Pin<SinkState> state;
  // Owned at test scope: continuations observe these after the body returns.
  kj::Maybe<kj::Promise<void>> blocker;
  fixture.runInIoContext(kj::Function<kj::Promise<void>(const TestFixture::Environment&)>(
                             [&](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto& js = env.js;
    auto& actor = env.context.getActorOrThrow();

    // Park the close's end() on the output gate.
    auto paf = kj::newPromiseAndFulfiller<void>();
    blocker = actor.getOutputGate().lockWhile(kj::mv(paf.promise), nullptr);
    auto destination = JsWritableStream::create(js, env.context, state->makeSink(), kj::none);
    auto handle = KJ_ASSERT_NONNULL(destination.tryGetTs(js));
    auto writer = KJ_ASSERT_NONNULL(
        webstreams::invokeMethod(js, handle, "getWriter"_kj).tryCast<jsg::JsObject>());
    auto closeResult KJ_UNUSED = webstreams::invokeMethod(js, writer, "close"_kj);
    auto releaseResult KJ_UNUSED = webstreams::invokeMethod(js, writer, "releaseLock"_kj);

    auto sequence =
        env.context
            .awaitIo(js, settleTurns(10),
                [state = state.addWeak()](jsg::Lock& js) {
      KJ_EXPECT(!KJ_REQUIRE_NONNULL(state.tryGet(), "test state destroyed").ended,
          "close must be parked");
    })
            .then(js,
                JSG_VISITABLE_LAMBDA((destination = kj::mv(destination),
                                         fulfiller = env.context.addObject(kj::mv(paf.fulfiller)),
                                         &context = env.context),
                    (destination),
                    (jsg::Lock & js) mutable {
                      // Extract the sink the way the pipe dispatch would (extraction checks
                      // only the lock, which releaseLock cleared) and call pipeFrom
                      // directly, bypassing the TS dispatch gate: the sink's own
                      // close-in-flight precondition must reject -- the parked end() still
                      // references the sink, so moving it into a pump would be a
                      // use-after-free.
                      auto handle = KJ_ASSERT_NONNULL(destination.tryGetTs(js));
                      auto extractor =
                          KJ_ASSERT_NONNULL(handle.getPrivate(js, "kExtractNativeSink"_kj)
                                                .tryCast<jsg::JsFunction>());
                      auto sinkObj =
                          KJ_ASSERT_NONNULL(extractor.call(js, handle).tryCast<jsg::JsObject>());
                      auto& sinkHandler = KJ_ASSERT_NONNULL(
                          js.tryGetTypeHandler<jsg::Ref<WritableStreamNativeSink>>());
                      auto sink =
                          KJ_ASSERT_NONNULL(sinkHandler.tryUnwrap(js, jsg::JsValue(sinkObj)));

                      auto& sourceHandler = KJ_ASSERT_NONNULL(
                          js.tryGetTypeHandler<jsg::Ref<ReadableStreamNativeSource>>());
                      auto sourceObj = KJ_ASSERT_NONNULL(
                          jsg::JsValue(sourceHandler.wrap(js,
                                           js.alloc<ReadableStreamNativeSource>(
                                               context, kj::heap<ContentSource>("x"_kj))))
                              .tryCast<jsg::JsObject>());

                      bool threw = false;
                      js.tryCatch([&]() {
                        auto p KJ_UNUSED = sink->pipeFrom(js, sourceObj, js.obj());
                      }, [&](jsg::Value exception) {
                        threw = true;
                        auto e = js.exceptionToKj(kj::mv(exception));
                        KJ_EXPECT(e.getDescription().contains("close() is in flight"),
                            e.getDescription());
                      });
                      KJ_EXPECT(threw, "expected pipeFrom() with a close in flight to throw");

                      // Unpark; the close must complete cleanly against the still-owned
                      // sink.
                      fulfiller->fulfill();
                    }))
            .then(js, [](jsg::Lock& js) {
      return IoContext::current().awaitIo(js, settleTurns(10), [](jsg::Lock& js) {});
    }).then(js, [state = state.addWeak()](jsg::Lock& js) {
      KJ_EXPECT(KJ_REQUIRE_NONNULL(state.tryGet(), "test state destroyed").ended);
    });
    return env.context.awaitJs(js, kj::mv(sequence));
  }),
      kActorErrorsToIgnore);
}

KJ_TEST("WritableStreamNativeSink pipeFrom waits for the actor output gate") {
  auto fixture = makeTsStreamsActorFixture("test-actor-ts-pipe-gate");
  SinkState state;
  fixture.runInIoContext(kj::Function<kj::Promise<void>(const TestFixture::Environment&)>(
                             [&](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto& actor = env.context.getActorOrThrow();

    auto paf = kj::newPromiseAndFulfiller<void>();
    auto blocker = actor.getOutputGate().lockWhile(kj::mv(paf.promise), nullptr);

    // A native+native pipe routes through the pipeFrom fast path: the C++ pump must not
    // start while the gate is locked.
    auto source =
        JsReadableStream::create(env.js, env.context, kj::heap<ContentSource>("hello world"_kj));
    auto destination = JsWritableStream::create(env.js, env.context, state.makeSink(), kj::none);
    source.pipeTo(env.js, destination).markAsHandled(env.js);

    co_await settleTurns(20);
    KJ_EXPECT(state.written.size() == 0, "the pump must not run while gated");
    KJ_EXPECT(!state.ended);

    paf.fulfiller->fulfill();
    co_await settleTurns(20);
    KJ_EXPECT(state.written.asPtr() == "hello world"_kj.asBytes());
    KJ_EXPECT(state.ended);
  }),
      kActorErrorsToIgnore);
}

KJ_TEST("JsWritableStream setPendingClosure gates writes but not the teardown operations") {
  auto fixture = makeTsStreamsFixture();
  SinkState state;
  fixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto& js = env.js;

    auto stream = JsWritableStream::create(js, env.context, state.makeSink(), kj::none);
    stream.setPendingClosure(js);
    // Pending closure is separate state, not closed-or-closing.
    KJ_EXPECT(!stream.isClosedOrClosing(js));

    // New writes fail fast with the legacy text (legacy internal-controller parity: only
    // write() is gated)...
    auto handle = KJ_ASSERT_NONNULL(stream.tryGetTs(js));
    auto writer = KJ_ASSERT_NONNULL(
        webstreams::invokeMethod(js, handle, "getWriter"_kj).tryCast<jsg::JsObject>());
    auto writePromise = js.toPromise(v8::Local<v8::Value>(KJ_ASSERT_NONNULL(JSG_TRY_CAST_PROMISE(
        webstreams::invokeMethod(js, writer, "write"_kj, js.str("data"_kj))))));

    auto promise =
        writePromise
            .then(js, [](jsg::Lock& js, jsg::Value) -> void {
      KJ_FAIL_REQUIRE("expected write() after setPendingClosure to reject");
    }, [](jsg::Lock& js, jsg::Value exception) -> void {
      auto e = js.exceptionToKj(kj::mv(exception));
      KJ_EXPECT(
          e.getDescription().contains("This WritableStream belongs to an object that is closing"),
          e.getDescription());
    }).then(js, JSG_VISITABLE_LAMBDA((stream = kj::mv(stream)), (stream), (jsg::Lock & js) mutable {
              // ...while the teardown's own operations stay open: forceFlush and forceClose
              // proceed (they bypass the writer lock and the pending-closure gate by design).
              auto flushed = stream.forceFlush(js);
              return flushed.then(js,
                  JSG_VISITABLE_LAMBDA((stream = kj::mv(stream)), (stream),
                      (jsg::Lock & js) mutable { return stream.forceClose(js); }));
            }));
    return env.context.awaitJs(js, kj::mv(promise));
  });
  KJ_EXPECT(state.ended);
}

KJ_TEST("JsWritableStream create TS arm honors the closure waitable") {
  auto fixture = makeTsStreamsFixture();
  SinkState state;
  fixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto& js = env.js;

    auto prp = js.newPromiseAndResolver<void>();
    auto stream = JsWritableStream::create(
        js, env.context, state.makeSink(), kj::none, kj::none, kj::mv(prp.promise));

    auto closePromise = stream.forceClose(js);
    // The closure waitable has not resolved, so the close must not have completed (the
    // native sink's close hook is gated on the waitable and cannot have run yet).
    KJ_EXPECT(!state.ended);

    prp.resolver.resolve(js);
    return env.context.awaitJs(js, kj::mv(closePromise));
  });
  KJ_EXPECT(state.ended);
}

KJ_TEST("JsWritableStream create TS arm: closure waitable rejection skips the sink end") {
  auto fixture = makeTsStreamsFixture();
  SinkState state;
  fixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto& js = env.js;

    auto prp = js.newPromiseAndResolver<void>();
    auto stream = JsWritableStream::create(
        js, env.context, state.makeSink(), kj::none, kj::none, kj::mv(prp.promise));

    auto closePromise = stream.forceClose(js);
    // A rejected closure waitable resolves the close WITHOUT
    // ending the sink (the failure is reported through the owning object's own promises).
    prp.resolver.reject(js, js.error("connect failed"));
    return env.context.awaitJs(js, kj::mv(closePromise));
  });
  KJ_EXPECT(!state.ended);
  KJ_EXPECT(!state.aborted);
}

KJ_TEST("The cpp_exports table has a null prototype and is frozen") {
  // getCppExport() reads the table with an ordinary property get, so a name missing from
  // it must not resolve through Object.prototype, where user code can put a function.
  auto fixture = makeTsStreamsFixture();
  fixture.runInIoContext([&](const TestFixture::Environment& env) {
    auto& js = env.js;

    auto cppExports = KJ_ASSERT_NONNULL(tryGetBootstrapExport(js, "webstreams/cpp_exports"));
    auto exportsObj = KJ_ASSERT_NONNULL(cppExports.tryCast<jsg::JsObject>());
    KJ_EXPECT(exportsObj.getPrototype(js).isNull());

    auto objectPrototype = KJ_ASSERT_NONNULL(js.obj().getPrototype(js).tryCast<jsg::JsObject>());
    auto planted = exportsObj.get(js, "WritableStream"_kj);
    objectPrototype.set(js, "plantedCppExport"_kj, planted);
    KJ_EXPECT_THROW(FAILED, webstreams::getCppExport(js, "plantedCppExport"_kj));
    objectPrototype.delete_(js, "plantedCppExport"_kj);

    // Frozen: a new property does not stick.
    js.tryCatch([&] { exportsObj.set(js, "addedCppExport"_kj, planted); }, [](jsg::Value) {});
    KJ_EXPECT(!exportsObj.has(js, "addedCppExport"_kj, jsg::JsObject::HasOption::OWN));
  });
}

KJ_TEST("JsWritableStream serialize of a TypeScript-backed stream requires an RPC serializer") {
  auto fixture = makeTsStreamsFixture();
  fixture.runInIoContext([&](const TestFixture::Environment& env) {
    auto& js = env.js;

    auto cppExports = KJ_ASSERT_NONNULL(tryGetBootstrapExport(js, "webstreams/cpp_exports"));
    auto exportsObj = KJ_ASSERT_NONNULL(cppExports.tryCast<jsg::JsObject>());
    auto constructor =
        KJ_ASSERT_NONNULL(exportsObj.get(js, "WritableStream"_kj).tryCast<jsg::JsFunction>());
    auto streamObj = constructor.newInstance(js, jsg::JsValue(js.obj()));
    auto stream = KJ_ASSERT_NONNULL(JsWritableStream::tryUnwrapTs(js, jsg::JsValue(streamObj)));

    // Parity with WritableStream::serialize(): a serializer without an RPC external handler
    // must be rejected with DOMDataCloneError before the stream is touched -- in particular,
    // before getWriter() locks it.
    jsg::Serializer serializer(js);
    KJ_EXPECT_THROW_MESSAGE(
        "WritableStream can only be serialized for RPC", stream.serialize(js, serializer));
    KJ_EXPECT(!stream.isLocked(js));
  });
}

KJ_TEST("JsWritableStream::tryUnwrapTs adopts TypeScript streams and rejects impostors") {
  auto fixture = makeTsStreamsFixture();
  SinkState state;
  fixture.runInIoContext([&](const TestFixture::Environment& env) {
    auto& js = env.js;

    auto cppExports = KJ_ASSERT_NONNULL(tryGetBootstrapExport(js, "webstreams/cpp_exports"));
    auto exportsObj = KJ_ASSERT_NONNULL(cppExports.tryCast<jsg::JsObject>());
    auto constructor =
        KJ_ASSERT_NONNULL(exportsObj.get(js, "WritableStream"_kj).tryCast<jsg::JsFunction>());
    auto streamObj = constructor.newInstance(js, jsg::JsValue(js.obj()));

    // A genuine TypeScript stream unwraps; unwrap ADOPTS the same underlying stream.
    auto unwrapped = KJ_ASSERT_NONNULL(JsWritableStream::tryUnwrapTs(js, jsg::JsValue(streamObj)));
    KJ_EXPECT(!unwrapped.isNull());
    KJ_EXPECT(!unwrapped.isLocked(js));
    auto writer KJ_UNUSED = webstreams::invokeMethod(js, streamObj, "getWriter"_kj);
    KJ_EXPECT(unwrapped.isLocked(js));

    // Unwrap has no locked precondition (legacy parity): a locked stream still unwraps.
    auto unwrappedWhileLocked =
        KJ_ASSERT_NONNULL(JsWritableStream::tryUnwrapTs(js, jsg::JsValue(streamObj)));
    KJ_EXPECT(unwrappedWhileLocked.isLocked(js));

    // Impostors do not unwrap: plain objects, primitives, and JSG resource objects that
    // are not streams all fail the brand check.
    KJ_EXPECT(JsWritableStream::tryUnwrapTs(js, jsg::JsValue(js.obj())) == kj::none);
    KJ_EXPECT(JsWritableStream::tryUnwrapTs(js, js.str("stream"_kj)) == kj::none);
    KJ_EXPECT(JsWritableStream::tryUnwrapTs(js, js.num(42.0)) == kj::none);
    auto& handler = KJ_ASSERT_NONNULL(js.tryGetTypeHandler<jsg::Ref<WritableStreamNativeSink>>());
    auto sinkObj = jsg::JsValue(handler.wrap(
        js, js.alloc<WritableStreamNativeSink>(env.context, state.makeSink(), kj::none, kj::none)));
    KJ_EXPECT(JsWritableStream::tryUnwrapTs(js, sinkObj) == kj::none);

    // An ordinary API symbol cannot forge the constructor's private brand.
    auto impostorObj = js.obj();
    impostorObj.setNonEnumerable(js, js.symbolInternal("kWritableStreamBrand"), js.boolean(true));
    KJ_EXPECT(JsWritableStream::tryUnwrapTs(js, jsg::JsValue(impostorObj)) == kj::none);
    {
      v8::Isolate::DisallowJavascriptExecutionScope noJs(
          js.v8Isolate, v8::Isolate::DisallowJavascriptExecutionScope::CRASH_ON_FAILURE);
      KJ_EXPECT(JsWritableStream::tryUnwrapTs(js, jsg::JsValue(streamObj)) != kj::none);
      KJ_EXPECT(JsWritableStream::tryUnwrapTs(js, jsg::JsValue(impostorObj)) == kj::none);
    }
  });
}

KJ_TEST("JsWritableStream::tryUnwrapTs is inert without the compat flag") {
  TestFixture testFixture;
  testFixture.runInIoContext([&](const TestFixture::Environment& env) {
    auto& js = env.js;
    // Without the flag there is no TypeScript implementation and no bootstrap export;
    // the guard must return none rather than reaching for the absent export.
    KJ_EXPECT(JsWritableStream::tryUnwrapTs(js, jsg::JsValue(js.obj())) == kj::none);
  });
}

KJ_TEST("JsReadableStream pipeTo runs a native+native TypeScript pipe at the C++ layer") {
  auto fixture = makeTsStreamsFixture();
  SinkState state;
  fixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto& js = env.js;

    // Both ends are TS-backed native streams, so the TS pipeTo's dispatch extracts both
    // and runs the pump through WritableStreamNativeSink::pipeFrom.
    auto source = JsReadableStream::create(js, env.context, kj::heap<ContentSource>(kData));
    auto destination = JsWritableStream::create(js, env.context, state.makeSink(), kj::none);
    auto promise =
        source.pipeTo(js, destination).then(js, [destination = kj::mv(destination)](jsg::Lock& js) {
    });
    return env.context.awaitJs(js, kj::mv(promise));
  });
  KJ_EXPECT(state.written.asPtr() == kData.asBytes());
  KJ_EXPECT(state.ended);
  KJ_EXPECT(!state.aborted);
}

KJ_TEST(
    "JsReadableStream pipeTo preventClose leaves the destination usable (socket concatenation)") {
  auto fixture = makeTsStreamsFixture();
  SinkState state;
  fixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto& js = env.js;

    auto source = JsReadableStream::create(js, env.context, kj::heap<ContentSource>(kData));
    auto source2 = JsReadableStream::create(js, env.context, kj::heap<ContentSource>(kMoreData));
    auto destination = JsWritableStream::create(js, env.context, state.makeSink(), kj::none);

    // A prevent* option routes the pipe through the JS pump: extraction would consume
    // both endpoints permanently, but the legacy pipe contract leaves the un-prevented
    // endpoint usable after the pipe settles.
    auto promise = source.pipeTo(js, destination, PipeToOptions{.preventClose = true})
                       .then(js,
                           [destination = destination.addRef(js), source2 = kj::mv(source2)](
                               jsg::Lock& js) mutable {
      // The destination is unlocked and still writable after the pipe...
      KJ_EXPECT(!destination.isLocked(js));
      KJ_EXPECT(!destination.isClosedOrClosing(js));
      // ...so a second pipe can append onto the same sink (the socket-concatenation
      // pattern). Without options this one takes the native+native fast path and ends
      // the sink.
      return source2.pipeTo(js, destination);
    });
    return env.context.awaitJs(js, kj::mv(promise));
  });
  auto expected = kj::str(kData, kMoreData);
  KJ_EXPECT(state.written.asPtr() == expected.asBytes());
  KJ_EXPECT(state.ended);
}

// A source whose reads never finish until it is cancelled.
class HangingSource final: public ReadableStreamSource {
 public:
  HangingSource(bool& cancelled, bool& destroyed): cancelled(cancelled), destroyed(destroyed) {}
  ~HangingSource() noexcept(false) {
    destroyed = true;
  }

  kj::Promise<size_t> tryRead(void* buffer, size_t minBytes, size_t maxBytes) override {
    return canceler.wrap(kj::Promise<size_t>(kj::NEVER_DONE));
  }

  void cancel(kj::Exception reason) override {
    cancelled = true;
    canceler.cancel(kj::mv(reason));
  }

 private:
  bool& cancelled;
  bool& destroyed;
  kj::Canceler canceler;
};

struct FailedPipeSource {
  bool cancelled = false;
  // Whether the source had been destroyed when the pipe rejected.
  bool destroyed = false;
};

// Pipes a native source into a sink that fails its write. `options` has to hold a prevent* option,
// which routes the pipe through the JS pump.
FailedPipeSource pipeIntoFailingSink(bool specCompliantStreams, PipeToOptions options) {
  auto fixture = makeTsStreamsFixture({.specCompliantStreams = specCompliantStreams});
  bool cancelled = false;
  bool destroyed = false;
  FailedPipeSource result;
  fixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto& js = env.js;

    auto source = JsReadableStream::create(js, env.context,
        kj::heap<CancelRecordingSource>(kData, cancelled).attach(kj::defer([&destroyed]() {
      destroyed = true;
    })));
    auto destination = JsWritableStream::create(js, env.context, kj::heap<FailingSink>(), kj::none);

    auto promise = source.pipeTo(js, destination, kj::mv(options)).then(js, [](jsg::Lock& js) {
      KJ_FAIL_REQUIRE("expected pipeTo() into a failing sink to reject");
    }, [&, source = source.addRef(js)](jsg::Lock& js, jsg::Value exception) mutable {
      KJ_EXPECT(!source.isLocked(js));
      result.cancelled = cancelled;
      result.destroyed = destroyed;
    });
    return env.context.awaitJs(js, kj::mv(promise));
  });
  return result;
}

KJ_TEST("JsReadableStream pipeTo with preventCancel does not cancel the source of a failed pipe") {
  // With spec_compliant_streams, the source stays usable. Without it, the pipe errors the source,
  // as the C++ streams' pipe does, which drops the source without cancelling it.
  auto compat = pipeIntoFailingSink(false, {.preventCancel = true});
  KJ_EXPECT(!compat.cancelled);
  KJ_EXPECT(compat.destroyed);

  auto spec = pipeIntoFailingSink(true, {.preventCancel = true});
  KJ_EXPECT(!spec.cancelled);
  KJ_EXPECT(!spec.destroyed);
}

KJ_TEST("JsReadableStream pipeTo through the JS pump drops or cancels a failed pipe's source") {
  auto compat = pipeIntoFailingSink(false, {.preventAbort = true});
  KJ_EXPECT(!compat.cancelled);
  KJ_EXPECT(compat.destroyed);

  auto spec = pipeIntoFailingSink(true, {.preventAbort = true});
  KJ_EXPECT(spec.cancelled);
  KJ_EXPECT(spec.destroyed);
}

KJ_TEST("JsReadableStream pipeTo aborted during a read ends the read and drops the source") {
  auto fixture = makeTsStreamsFixture();
  bool cancelled = false;
  bool destroyed = false;
  SinkState state;
  fixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto& js = env.js;

    auto source =
        JsReadableStream::create(js, env.context, kj::heap<HangingSource>(cancelled, destroyed));
    auto destination = JsWritableStream::create(js, env.context, state.makeSink(), kj::none);
    auto abortSignal = JsAbortSignal::create(js);
    auto pipePromise = source.pipeTo(
        js, destination, PipeToOptions{.preventCancel = true, .signal = abortSignal.addRef(js)});

    auto promise = env.context.awaitIo(js, settleTurns(10))
                       .then(js,
                           JSG_VISITABLE_LAMBDA((abortSignal = kj::mv(abortSignal), &destroyed),
                               (abortSignal),
                               (jsg::Lock & js) mutable {
                                 // The pipe's read is in flight now.
                                 KJ_EXPECT(!destroyed);
                                 abortSignal.triggerAbort(js, kj::none);
                               }))
                       .then(js,
                           [pipePromise = kj::mv(pipePromise)](
                               jsg::Lock& js) mutable { return kj::mv(pipePromise); })
                       .then(js,
                           [](jsg::Lock& js) -> void {
      KJ_FAIL_REQUIRE("expected pipeTo() to reject when the signal fires");
    }, [](jsg::Lock& js, jsg::Value exception) -> void {})
                       .then(js, [&context = env.context](jsg::Lock& js) {
      // The source is dropped once the read has ended.
      return context.awaitIo(js, settleTurns(10));
    }).then(js, [&, source = source.addRef(js)](jsg::Lock& js) {
      KJ_EXPECT(cancelled);
      KJ_EXPECT(destroyed);
    });
    return env.context.awaitJs(js, kj::mv(promise));
  });
}

KJ_TEST("JsReadableStream pipeTo without preventCancel cancels the source on a failed pipe") {
  auto fixture = makeTsStreamsFixture();
  bool cancelled = false;
  fixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto& js = env.js;

    auto source = JsReadableStream::create(
        js, env.context, kj::heap<CancelRecordingSource>(kData, cancelled));
    auto destination = JsWritableStream::create(js, env.context, kj::heap<FailingSink>(), kj::none);

    // Control leg: with no options this is the native+native fast path; on failure the
    // pump cancels the source and the pipe rejects with the write error.
    auto promise = source.pipeTo(js, destination).then(js, [](jsg::Lock& js) {
      KJ_FAIL_REQUIRE("expected pipeTo() into a failing sink to reject");
    }, [](jsg::Lock& js, jsg::Value exception) {
      auto e = js.exceptionToKj(kj::mv(exception));
      KJ_EXPECT(e.getDescription().contains("write failed"), e.getDescription());
    });
    return env.context.awaitJs(js, kj::mv(promise));
  });
  KJ_EXPECT(cancelled);
}

KJ_TEST("JsReadableStream pipeTo validates options before consuming the endpoints") {
  auto fixture = makeTsStreamsFixture();
  SinkState state;
  fixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto& js = env.js;

    // A bogus signal cannot be expressed through the typed C++ PipeToOptions, so build
    // the native-backed TS stream the same way create()'s TypeScript arm does -- keeping
    // the raw handle -- and invoke its pipeTo the way user code would.
    auto& sourceHandler =
        KJ_ASSERT_NONNULL(js.tryGetTypeHandler<jsg::Ref<ReadableStreamNativeSource>>());
    auto sourceObj = jsg::JsValue(sourceHandler.wrap(
        js, js.alloc<ReadableStreamNativeSource>(env.context, kj::heap<ContentSource>(kData))));
    auto constructor = webstreams::getCppExport(js, "ReadableStream");
    auto sourceHandle = constructor.newInstance(js, sourceObj);
    auto source = JsReadableStream(js, sourceHandle.addRef(js));
    auto destination = JsWritableStream::create(js, env.context, state.makeSink(), kj::none);
    auto destHandle = KJ_ASSERT_NONNULL(destination.tryGetTs(js));
    auto badOptions = js.obj();
    badOptions.set(js, "signal"_kj, js.num(42));
    auto rejected = KJ_ASSERT_NONNULL(
        webstreams::invokeMethod(js, sourceHandle, "pipeTo"_kj, destHandle, badOptions)
            .tryCast<jsg::JsPromise>());

    auto promise = js.toVoidPromise(rejected).then(js,
        [](jsg::Lock& js) -> jsg::Promise<void> {
      KJ_FAIL_REQUIRE("expected pipeTo() with a non-AbortSignal signal to reject");
    },
        [source = source.addRef(js), destination = destination.addRef(js)](
            jsg::Lock& js, jsg::Value exception) mutable -> jsg::Promise<void> {
      auto e = js.exceptionToKj(kj::mv(exception));
      KJ_EXPECT(
          e.getDescription().contains("options.signal must be an AbortSignal"), e.getDescription());
      // Validation ran BEFORE extraction: both endpoints are untouched (not locked, not
      // disturbed) and the pipe can be retried successfully.
      KJ_EXPECT(!source.isLocked(js));
      KJ_EXPECT(!source.isDisturbed(js));
      KJ_EXPECT(!destination.isLocked(js));
      return source.pipeTo(js, destination);
    });
    return env.context.awaitJs(js, kj::mv(promise));
  });
  KJ_EXPECT(state.written.asPtr() == kData.asBytes());
  KJ_EXPECT(state.ended);
}

KJ_TEST("JsReadableStream pipeTo into an errored destination rejects with the stored error") {
  auto fixture = makeTsStreamsFixture();
  SinkState state;
  fixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto& js = env.js;

    auto source = JsReadableStream::create(js, env.context, kj::heap<ContentSource>(kData));
    auto destination = JsWritableStream::create(js, env.context, state.makeSink(), kj::none);

    // Error the destination, then pipe into it. The fast-path gate requires a 'writable'
    // destination, so this routes to the JS pump, which rejects with the destination's
    // STORED error (spec behavior) rather than a generic closed-stream TypeError.
    auto promise = destination.forceAbort(js, js.error("boom"))
                       .then(js,
                           [source = kj::mv(source), destination = destination.addRef(js)](
                               jsg::Lock& js) mutable {
      return source.pipeTo(js, destination);
    }).then(js, [](jsg::Lock& js) {
      KJ_FAIL_REQUIRE("expected pipeTo() into an errored destination to reject");
    }, [](jsg::Lock& js, jsg::Value exception) {
      auto e = js.exceptionToKj(kj::mv(exception));
      KJ_EXPECT(e.getDescription().contains("boom"), e.getDescription());
    });
    return env.context.awaitJs(js, kj::mv(promise));
  });
  KJ_EXPECT(state.aborted);
  KJ_EXPECT(!state.ended);
}

KJ_TEST("WritableStreamNativeSink abort during an in-flight write defers the release") {
  auto fixture = makeTsStreamsFixture();
  kj::Vector<kj::byte> written;
  kj::Pin<kj::Maybe<kj::Own<kj::PromiseFulfiller<void>>>> gate;
  fixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto& js = env.js;

    // Drive the sink hooks directly: the TS machinery serializes write/abort, so the
    // overlap is only reachable at the hook level (the pendingAbort path is defensive).
    auto sink = js.alloc<WritableStreamNativeSink>(
        env.context, kj::heap<GatedSink>(written, *gate), kj::none, kj::none);

    // The sink's write() is invoked synchronously inside the hook, so the gate is armed
    // before the hook returns; the I/O is parked on it.
    auto writePromise = sink->write(js, jsg::JsValue(jsg::JsUint8Array::create(js, "hi"_kjb)));
    KJ_EXPECT(*gate != kj::none);

    // Abort with the write in flight: the release is deferred to the write's settlement.
    auto abortPromise = sink->abort(js, jsg::JsValue(js.str("stop"_kj)));
    KJ_ASSERT_NONNULL(*gate)->fulfill();
    *gate = kj::none;

    auto promise =
        writePromise
            .then(js, [abortPromise = kj::mv(abortPromise)](jsg::Lock& js) mutable {
      return kj::mv(abortPromise);
    }).then(js, JSG_VISITABLE_LAMBDA((sink = kj::mv(sink), &gate), (sink), (jsg::Lock & js) mutable {
              // The deferred release completed at the write's settlement: a subsequent write
              // resolves as a tolerated no-op without reaching the (released) sink.
              return sink->write(js, jsg::JsValue(jsg::JsUint8Array::create(js, "xx"_kjb)))
                  .then(js, [gate = gate.addWeak()](jsg::Lock& js) {
                KJ_EXPECT(KJ_REQUIRE_NONNULL(gate.tryGet(), "test state destroyed") == kj::none);
              });
            }));
    return env.context.awaitJs(js, kj::mv(promise));
  });
  KJ_EXPECT(written.asPtr() == "hi"_kjb);
}

KJ_TEST("WritableStreamNativeSink write accepts SharedArrayBuffer chunks") {
  auto fixture = makeTsStreamsFixture();
  SinkState state;
  fixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto& js = env.js;

    auto sink =
        js.alloc<WritableStreamNativeSink>(env.context, state.makeSink(), kj::none, kj::none);
    auto sab = v8::SharedArrayBuffer::New(js.v8Isolate, 2);
    auto backing = static_cast<kj::byte*>(sab->Data());
    backing[0] = 'h';
    backing[1] = 'i';
    auto promise = sink->write(js, jsg::JsValue(sab));
    return env.context.awaitJs(js, kj::mv(promise));
  });
  KJ_EXPECT(state.written.asPtr() == "hi"_kjb);
}

KJ_TEST("JsWritableStream create with a highWaterMark applies byte-based sizing") {
  auto fixture = makeTsStreamsFixture();
  kj::Vector<kj::byte> written;
  kj::Maybe<kj::Own<kj::PromiseFulfiller<void>>> gate;
  fixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto& js = env.js;

    // highWaterMark 8 with the byte-based strategy: a queued 6-byte chunk leaves
    // desiredSize == 2. (The spec-default count-based strategy would report 7.)
    auto stream = JsWritableStream::create(
        js, env.context, kj::heap<GatedSink>(written, gate), kj::none, static_cast<uint64_t>(8));
    auto handle = KJ_ASSERT_NONNULL(stream.tryGetTs(js));
    auto writer = KJ_ASSERT_NONNULL(
        webstreams::invokeMethod(js, handle, "getWriter"_kj).tryCast<jsg::JsObject>());
    auto writeResult KJ_UNUSED = webstreams::invokeMethod(
        js, writer, "write"_kj, jsg::JsValue(jsg::JsUint8Array::create(js, "sixsix"_kjb)));
    // The chunk is queued (dispatch to the sink waits for the start algorithm's
    // microtask), so the byte-based accounting is observable immediately.
    KJ_EXPECT(js.toString(writer.get(js, "desiredSize"_kj)) == "2"_kj);

    // Let the dispatch reach the (gated) sink, then release its I/O so teardown is clean.
    auto promise = env.context.awaitIo(js, settleTurns(5)).then(js, [&gate](jsg::Lock& js) {
      KJ_ASSERT_NONNULL(gate)->fulfill();
    });
    return env.context.awaitJs(js, kj::mv(promise));
  });
  KJ_EXPECT(written.asPtr() == "sixsix"_kjb);
}

KJ_TEST("JsReadableStream pipeTo native+native aborts mid-pump when the signal fires") {
  auto fixture = makeTsStreamsFixture();
  kj::Vector<kj::byte> written;
  kj::Maybe<kj::Own<kj::PromiseFulfiller<void>>> gate;
  bool cancelled = false;
  fixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto& js = env.js;

    // The destination's first write parks on the gate, holding the pump mid-flight; the
    // signal then fires, destroying the pump at its suspension point and running the
    // option-gated shutdown (source cancel + sink abort).
    auto source = JsReadableStream::create(
        js, env.context, kj::heap<CancelRecordingSource>(kData, cancelled));
    auto destination =
        JsWritableStream::create(js, env.context, kj::heap<GatedSink>(written, gate), kj::none);
    auto abortSignal = JsAbortSignal::create(js);

    auto pipePromise =
        source.pipeTo(js, destination, PipeToOptions{.signal = abortSignal.addRef(js)});

    auto promise = env.context.awaitIo(js, settleTurns(10))
                       .then(js,
                           JSG_VISITABLE_LAMBDA((abortSignal = kj::mv(abortSignal)), (abortSignal),
                               (jsg::Lock & js) mutable {
                                 // The pump is parked on the gated write now; fire the signal.
                                 abortSignal.triggerAbort(js, kj::none);
                               }))
                       .then(js, [pipePromise = kj::mv(pipePromise)](jsg::Lock& js) mutable {
      return kj::mv(pipePromise);
    }).then(js, [](jsg::Lock& js) -> void {
      KJ_FAIL_REQUIRE("expected pipeTo() to reject when the signal fires mid-pump");
    }, [](jsg::Lock& js, jsg::Value exception) -> void {
      auto e = js.exceptionToKj(kj::mv(exception));
      KJ_EXPECT(e.getDescription().contains("abort"), e.getDescription());
    });
    return env.context.awaitJs(js, kj::mv(promise));
  });
  // The shutdown canceled the source (preventCancel was not set).
  KJ_EXPECT(cancelled);
  KJ_EXPECT(written.asPtr() == kData.asBytes());
}

// A stand-in for the JSG type wrapper accepted by JsReadableWritablePair::jsgTryUnwrap:
// tier 1 (the C++ TransformStream brand) always misses, and the member unwraps delegate
// to the abstractions' TypeScript brand checks -- mirroring the real wrapper's
// fallthrough for TypeScript-implemented streams, which have no JSG wrapper.
struct TsOnlyPairWrapper {
  kj::Maybe<jsg::Ref<TransformStream>> tryUnwrap(jsg::Lock&,
      v8::Local<v8::Context>,
      v8::Local<v8::Value>,
      jsg::Ref<TransformStream>*,
      kj::Maybe<v8::Local<v8::Object>>) {
    return kj::none;
  }
  kj::Maybe<JsReadableStream> tryUnwrap(jsg::Lock& js,
      v8::Local<v8::Context>,
      v8::Local<v8::Value> handle,
      JsReadableStream*,
      kj::Maybe<v8::Local<v8::Object>>) {
    return JsReadableStream::tryUnwrapTs(js, handle);
  }
  kj::Maybe<JsWritableStream> tryUnwrap(jsg::Lock& js,
      v8::Local<v8::Context>,
      v8::Local<v8::Value> handle,
      JsWritableStream*,
      kj::Maybe<v8::Local<v8::Object>>) {
    return JsWritableStream::tryUnwrapTs(js, handle);
  }
};

KJ_TEST("JsReadableWritablePair unwraps a dictionary-shaped pair of TypeScript streams") {
  auto fixture = makeTsStreamsFixture();
  SinkState state;
  fixture.runInIoContext([&](const TestFixture::Environment& env) {
    auto& js = env.js;

    // A TS readable (queued, constructed through the bootstrap export so we hold its
    // handle) and a TS writable (via create + tryGetTs).
    auto cppExports = KJ_ASSERT_NONNULL(tryGetBootstrapExport(js, "webstreams/cpp_exports"));
    auto exportsObj = KJ_ASSERT_NONNULL(cppExports.tryCast<jsg::JsObject>());
    auto constructor =
        KJ_ASSERT_NONNULL(exportsObj.get(js, "ReadableStream"_kj).tryCast<jsg::JsFunction>());
    auto readableObj = constructor.newInstance(js, jsg::JsValue(js.obj()));
    auto writable = JsWritableStream::create(js, env.context, state.makeSink(), kj::none);
    auto writableObj = KJ_ASSERT_NONNULL(writable.tryGetTs(js));

    auto pairObj = js.obj();
    pairObj.set(js, "readable"_kj, jsg::JsValue(readableObj));
    pairObj.set(js, "writable"_kj, jsg::JsValue(writableObj));

    // Tier 2 (dictionary-shaped fallback) adopts both TS members.
    TsOnlyPairWrapper wrapper;
    auto pair = KJ_ASSERT_NONNULL(JsReadableWritablePair::jsgTryUnwrap(
        wrapper, js, js.v8Context(), jsg::JsValue(pairObj), kj::none));
    KJ_EXPECT(!pair.readable.isNull());
    KJ_EXPECT(!pair.writable.isNull());
    // The unwrap ADOPTS (does not copy): state through the pair is the same stream.
    KJ_EXPECT(!pair.writable.isLocked(js));
    auto writer KJ_UNUSED = webstreams::invokeMethod(js, writableObj, "getWriter"_kj);
    KJ_EXPECT(pair.writable.isLocked(js));

    // Either member failing fails the whole unwrap: a pair whose writable is a plain
    // object does not unwrap...
    auto badPair = js.obj();
    badPair.set(js, "readable"_kj, jsg::JsValue(readableObj));
    badPair.set(js, "writable"_kj, jsg::JsValue(js.obj()));
    KJ_EXPECT(JsReadableWritablePair::jsgTryUnwrap(
                  wrapper, js, js.v8Context(), jsg::JsValue(badPair), kj::none) == kj::none);
    // ...and a non-object never unwraps.
    KJ_EXPECT(JsReadableWritablePair::jsgTryUnwrap(
                  wrapper, js, js.v8Context(), js.str("pair"_kj), kj::none) == kj::none);
  });
}

// With spec_compliant_streams, a native-to-native pipe with an aborted signal shuts both ends
// down, as the spec's pipe does. Without it, the pipe rejects before it takes either end, as the
// C++ streams' pipe into an internal stream does, so the sink is not aborted.
void testNativePipeWithPreAbortedSignal(bool specCompliantStreams) {
  auto fixture = makeTsStreamsFixture({.specCompliantStreams = specCompliantStreams});
  SinkState state;
  fixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto& js = env.js;

    auto source = JsReadableStream::create(js, env.context, kj::heap<ContentSource>(kData));
    auto destination = JsWritableStream::create(js, env.context, state.makeSink(), kj::none);
    auto abortSignal = JsAbortSignal::create(js);
    abortSignal.triggerAbort(js, kj::none);

    auto promise = source.pipeTo(js, destination, PipeToOptions{.signal = abortSignal.addRef(js)})
                       .then(js, [](jsg::Lock& js) {
      KJ_FAIL_REQUIRE("expected pipeTo() with a pre-aborted signal to reject");
    }, [destination = kj::mv(destination)](jsg::Lock& js, jsg::Value exception) {});
    return env.context.awaitJs(js, kj::mv(promise));
  });
  KJ_EXPECT(state.written.size() == 0);
  KJ_EXPECT(state.aborted == specCompliantStreams);
  KJ_EXPECT(!state.ended);
}

KJ_TEST("JsReadableStream pipeTo native+native with a pre-aborted signal") {
  testNativePipeWithPreAbortedSignal(false);
  testNativePipeWithPreAbortedSignal(true);
}

KJ_TEST("JsReadableStream pipeTo drives a queued TypeScript source into a native sink") {
  auto fixture = makeTsStreamsFixture();
  SinkState state;
  fixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto& js = env.js;

    // A plain JS underlying source (the queued backend) piped into a native-backed
    // writable: no extraction fast path, so the TS JS pump drives the native sink's
    // write hook chunk by chunk -- the socket-response shape.
    auto cppExports = KJ_ASSERT_NONNULL(tryGetBootstrapExport(js, "webstreams/cpp_exports"));
    auto exportsObj = KJ_ASSERT_NONNULL(cppExports.tryCast<jsg::JsObject>());
    auto constructor =
        KJ_ASSERT_NONNULL(exportsObj.get(js, "ReadableStream"_kj).tryCast<jsg::JsFunction>());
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
    auto source =
        JsReadableStream(js, constructor.newInstance(js, jsg::JsValue(underlying)).addRef(js));

    auto destination = JsWritableStream::create(js, env.context, state.makeSink(), kj::none);
    auto promise =
        source.pipeTo(js, destination).then(js, [destination = kj::mv(destination)](jsg::Lock& js) {
    });
    return env.context.awaitJs(js, kj::mv(promise));
  });
  KJ_EXPECT(state.written.asPtr() == kData.asBytes());
  KJ_EXPECT(state.ended);
}

KJ_TEST("WritableStreamNativeSink abort handles reentrant abort and detach") {
  TestFixture testFixture;
  for (bool detachInGetter: {false, true}) {
    SinkState state;
    testFixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
      auto& js = env.js;
      auto& handler = KJ_ASSERT_NONNULL(js.tryGetTypeHandler<jsg::Ref<WritableStreamNativeSink>>());
      auto sinkVal = jsg::JsValue(handler.wrap(js,
          js.alloc<WritableStreamNativeSink>(env.context, state.makeSink(), kj::none, kj::none)));
      auto script = jsg::NonModuleScript::compile(js, R"js(
        (async (sink, detachInGetter) => {
          let reentered = false;
          await sink.abort({
            get overloaded() {
              if (!reentered) {
                reentered = true;
                if (detachInGetter) {
                  sink.detach();
                } else {
                  sink.abort('nested');
                }
              }
              return false;
            },
          });
          if (!reentered) throw new Error('expected getter reentry');
        })
      )js"_kj,
          "native-sink-abort-reentry.js"_kj);
      auto fn = KJ_ASSERT_NONNULL(script.runAndReturn(js).tryCast<jsg::JsFunction>());
      return env.context
          .awaitJs(
              js, js.toPromise(fn.call(js, js.undefined(), sinkVal, js.boolean(detachInGetter))))
          .ignoreResult();
    });
    KJ_EXPECT(state.aborted == !detachInGetter, detachInGetter, state.aborted);
  }
}

}  // namespace
}  // namespace workerd::api
