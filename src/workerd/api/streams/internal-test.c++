// Copyright (c) 2017-2022 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#include "identity-transform-stream.h"
#include "internal.h"
#include "readable.h"
#include "standard.h"
#include "transform.h"
#include "writable.h"

#include <workerd/api/system-streams.h>
#include <workerd/jsg/jsg-test.h>
#include <workerd/jsg/jsg.h>
#include <workerd/jsg/script.h>
#include <workerd/tests/test-fixture.h>
#include <workerd/util/autogate.h>

#include <openssl/rand.h>

#include <capnp/compat/byte-stream.h>

// These tests exercise the legacy C++ streams implementation directly, so they allocate the
// legacy ReadableStream / WritableStream rather than going through the JsReadableStream /
// JsWritableStream implementation dispatch.
// NOLINTBEGIN(workerd-legacy-stream-alloc)

namespace workerd::api {
namespace {

// ======================================================================================
// Shared test helpers

// Simple source that returns EOF immediately
class EofSource final: public ReadableStreamSource {
 public:
  kj::Promise<size_t> tryRead(void*, size_t, size_t) override {
    return static_cast<size_t>(0);
  }
};

// Simple sink that accepts all writes
class NoopSink final: public WritableStreamSink {
 public:
  kj::Promise<void> write(kj::ArrayPtr<const byte>) override {
    return kj::READY_NOW;
  }
  kj::Promise<void> write(kj::ArrayPtr<const kj::ArrayPtr<const byte>>) override {
    return kj::READY_NOW;
  }
  kj::Promise<void> end() override {
    return kj::READY_NOW;
  }
  void abort(kj::Exception) override {}
};

KJ_TEST("IdentityTransformStream records cancellation before a later readable cancel") {
  kj::EventLoop loop;
  kj::WaitScope ws(loop);

  auto pipe = newIdentityPipe();
  auto buffer = kj::heapArray<kj::byte>(64);
  buffer.asPtr().fill('x');

  {
    auto writePromise = pipe.out->write(buffer.asPtr());
    KJ_EXPECT(!writePromise.poll(ws));
  }

  // Destroying the pending write promise cancels it. That cancellation must synchronously become
  // the stream's terminal state rather than allowing a later readable-side cancellation to win.
  pipe.in->cancel(KJ_EXCEPTION(FAILED, "later readable cancel"));
  KJ_EXPECT_THROW(DISCONNECTED, pipe.out->write("y"_kjb).wait(ws));
}

KJ_TEST("IdentityTransformStream records read cancellation before a later writable abort") {
  kj::EventLoop loop;
  kj::WaitScope ws(loop);

  auto pipe = newIdentityPipe();
  auto buffer = kj::heapArray<kj::byte>(64);

  {
    auto readPromise = pipe.in->tryRead(buffer.begin(), 1, buffer.size());
    KJ_EXPECT(!readPromise.poll(ws));
  }

  // Destroying the pending read promise cancels it. A later writable-side abort must not replace
  // that terminal disconnection state.
  pipe.out->abort(KJ_EXCEPTION(FAILED, "later writable abort"));
  KJ_EXPECT_THROW(DISCONNECTED, pipe.in->tryRead(buffer.begin(), 1, buffer.size()).wait(ws));
}

KJ_TEST("IdentityTransformStream releases a pending read buffer when its promise is canceled") {
  kj::EventLoop loop;
  kj::WaitScope ws(loop);

  auto pipe = newIdentityPipe();
  auto buffer = kj::heapArray<kj::byte>(64);

  {
    auto readPromise = pipe.in->tryRead(buffer.begin(), 1, buffer.size());
    KJ_EXPECT(!readPromise.poll(ws));
  }

  // The transform must leave ReadRequest synchronously when the promise is canceled, before the
  // storage backing its borrowed destination is released.
  buffer = nullptr;
}

KJ_TEST("IdentityTransformStream releases a pending write buffer when its promise is canceled") {
  kj::EventLoop loop;
  kj::WaitScope ws(loop);

  auto pipe = newIdentityPipe();
  auto buffer = kj::heapArray<kj::byte>(64);
  buffer.asPtr().fill('x');

  {
    auto writePromise = pipe.out->write(buffer.asPtr());
    KJ_EXPECT(!writePromise.poll(ws));
  }

  // Destroying the pending promise cancels the write. The transform must synchronously leave the
  // WriteRequest state so that it no longer borrows buffer when the owner is destroyed.
  buffer = nullptr;
}

KJ_TEST("IdentityTransformStream releases a partially-consumed write buffer on cancellation") {
  kj::EventLoop loop;
  kj::WaitScope ws(loop);

  auto pipe = newIdentityPipe();
  kj::byte destination[2]{};
  auto readPromise = pipe.in->tryRead(destination, 1, sizeof(destination));

  auto buffer = kj::heapArray<kj::byte>(4);
  buffer.asPtr().fill('x');
  {
    auto writePromise = pipe.out->write(buffer.asPtr());
    KJ_EXPECT(readPromise.wait(ws) == sizeof(destination));
    KJ_EXPECT(!writePromise.poll(ws));
  }

  // The first two bytes completed the pending read, leaving the rest as a pending WriteRequest.
  // Canceling that write must release the remaining view before its owner is destroyed.
  buffer = nullptr;
}

KJ_TEST("memory reads share the unread suffix across synchronous and asynchronous consumers") {
  kj::EventLoop loop;
  kj::WaitScope ws(loop);
  auto source = newMemorySource("abcdef"_kj.asBytes());
  kj::byte buf[3]{};
  KJ_EXPECT(KJ_ASSERT_NONNULL(source->tryReadSync(kj::arrayPtr(buf), 1)) == 3);
  KJ_EXPECT(kj::arrayPtr(buf).asChars() == "abc"_kj.asArray());
  KJ_EXPECT(KJ_ASSERT_NONNULL(source->tryGetBufferedBody()).asChars() == "def"_kj.asArray());
  KJ_EXPECT(source->tryRead(buf, 1, 1).wait(ws) == 1);
  KJ_EXPECT(buf[0] == 'd');
  KJ_EXPECT(KJ_ASSERT_NONNULL(source->tryReadSync(kj::arrayPtr(buf), 3)) == 2);
  KJ_EXPECT(kj::arrayPtr(buf).first(2).asChars() == "ef"_kj.asArray());
  KJ_EXPECT(KJ_ASSERT_NONNULL(source->tryReadSync(kj::arrayPtr(buf), 1)) == 0);
  KJ_EXPECT(KJ_ASSERT_NONNULL(source->tryGetBufferedBody()).size() == 0);
}

KJ_TEST("memory tees share the unread bytes but have independent positions and lifetimes") {
  auto source = newMemorySource("abcdef"_kj.asBytes());
  kj::byte buf[2]{};
  KJ_REQUIRE(KJ_ASSERT_NONNULL(source->tryReadSync(kj::arrayPtr(buf), 1)) == 2);
  auto tee = KJ_ASSERT_NONNULL(source->tryTee(0));
  source = nullptr;

  auto& left = tee.branches[0];
  auto& right = tee.branches[1];
  KJ_EXPECT(KJ_ASSERT_NONNULL(left->tryGetBufferedBody()).begin() ==
      KJ_ASSERT_NONNULL(right->tryGetBufferedBody()).begin());
  KJ_REQUIRE(KJ_ASSERT_NONNULL(left->tryReadSync(kj::arrayPtr(buf), 1)) == 2);
  KJ_EXPECT(kj::arrayPtr(buf).asChars() == "cd"_kj.asArray());
  KJ_EXPECT(KJ_ASSERT_NONNULL(right->tryGetBufferedBody()).asChars() == "cdef"_kj.asArray());

  auto nested = KJ_ASSERT_NONNULL(left->tryTee(5));
  left = nullptr;
  right->cancel(KJ_EXCEPTION(FAILED, "cancel sibling"));
  right = nullptr;
  nested.branches[0] = nullptr;
  KJ_EXPECT(
      KJ_ASSERT_NONNULL(nested.branches[1]->tryGetBufferedBody()).asChars() == "ef"_kj.asArray());
}

KJ_TEST("declining a large buffered body leaves the source intact") {
  auto data = kj::heapArray<kj::byte>(kMaxSyncBytes + 1);
  data.asPtr().fill(42);
  auto source = newMemorySource(data);
  KJ_EXPECT(source->tryGetBufferedBody() == kj::none);
  kj::byte first;
  KJ_EXPECT(KJ_ASSERT_NONNULL(source->tryReadSync(kj::arrayPtr(first), 1)) == 1);
  KJ_EXPECT(first == 42);
  KJ_EXPECT(KJ_ASSERT_NONNULL(source->tryGetBufferedBody()) == data.slice(1));
}

KJ_TEST("memory reads yield between sync budgets but not before EOF") {
  kj::EventLoop loop;
  kj::WaitScope ws(loop);
  auto data = kj::heapArray<kj::byte>(2 * kMaxSyncBytes + 1);
  data.asPtr().fill(42);
  data[kMaxSyncBytes] = 17;
  auto source = newMemorySource(data);
  auto buf = kj::heapArray<kj::byte>(kMaxSyncBytes);
  KJ_REQUIRE(KJ_ASSERT_NONNULL(source->tryReadSync(buf, 1)) == kMaxSyncBytes);
  KJ_EXPECT(source->tryReadSync(buf, 1) == kj::none);
  KJ_REQUIRE(source->tryRead(buf.begin(), 1, 1).wait(ws) == 1);
  KJ_EXPECT(buf[0] == 17);
  KJ_REQUIRE(KJ_ASSERT_NONNULL(source->tryReadSync(buf, 1)) == kMaxSyncBytes);
  KJ_EXPECT(KJ_ASSERT_NONNULL(source->tryReadSync(buf, 1)) == 0);
}

KJ_TEST("IdentityTransformStream declines tryReadSync/tryWriteSync") {
  // IdentityTransformStreamImpl deliberately does not implement the synchronous fast paths:
  // serving the read/write rendezvous synchronously would make the result observable to
  // JavaScript ahead of the counterpart's controller-level completion bookkeeping (write
  // promise resolution and highWaterMark accounting), inverting the ordering guaranteed by
  // the asynchronous path. See the note in identity-transform-stream.c++ and
  // identitytransformstream-backpressure-test.js. This test guards against the fast path
  // being added without preserving that ordering, and verifies that declining has no
  // side effects.
  kj::EventLoop loop;
  kj::WaitScope ws(loop);

  auto pipe = newIdentityPipe();

  kj::byte buf[16]{};

  // Nothing pending: declined.
  KJ_EXPECT(pipe.in->tryReadSync(kj::arrayPtr(buf), 1) == kj::none);
  KJ_EXPECT(!pipe.out->tryWriteSync("abc"_kjb));

  {
    // A pending write is not served synchronously, and declining has no side effects: the
    // async path then completes normally with the same arguments.
    auto writePromise = pipe.out->write("foobar"_kjb);
    KJ_EXPECT(pipe.in->tryReadSync(kj::arrayPtr(buf), 1) == kj::none);
    KJ_EXPECT(!writePromise.poll(ws));
    KJ_EXPECT(pipe.in->tryRead(buf, 1, sizeof(buf)).wait(ws) == 6);
    KJ_EXPECT(kj::arrayPtr(buf).first(6) == "foobar"_kjb);
    writePromise.wait(ws);
  }

  {
    // A pending read is not served synchronously, and declining has no side effects.
    auto readPromise = pipe.in->tryRead(buf, 1, sizeof(buf));
    KJ_EXPECT(!pipe.out->tryWriteSync("abc"_kjb));
    KJ_EXPECT(!readPromise.poll(ws));
    pipe.out->write("abc"_kjb).wait(ws);
    KJ_EXPECT(readPromise.wait(ws) == 3);
    KJ_EXPECT(kj::arrayPtr(buf).first(3) == "abc"_kjb);
  }

  // EOF is likewise reported only via the async path.
  pipe.out->end().wait(ws);
  KJ_EXPECT(pipe.in->tryReadSync(kj::arrayPtr(buf), 1) == kj::none);
}

// Creates a TestFixture with common flags for stream tests
TestFixture makeStreamTestFixture() {
  capnp::MallocMessageBuilder message;
  auto flags = message.initRoot<CompatibilityFlags>();
  flags.setStreamsJavaScriptControllers(true);
  return TestFixture({.featureFlags = flags.asReader()});
}

// Creates a TestFixture with the abortClearsQueue flag for testing abort behavior
TestFixture makeAbortClearsQueueTestFixture() {
  capnp::MallocMessageBuilder message;
  auto flags = message.initRoot<CompatibilityFlags>();
  flags.setStreamsJavaScriptControllers(true);
  flags.setInternalWritableStreamAbortClearsQueue(true);
  return TestFixture({.featureFlags = flags.asReader()});
}

// Creates a BYOB-capable ReadableStream
jsg::Ref<ReadableStream> makeByteStream(jsg::Lock& js) {
  auto rs = js.alloc<ReadableStream>(newReadableStreamJsController());
  rs->getController().setup(
      js, UnderlyingSource{.type = kj::str("bytes")}, StreamQueuingStrategy{});
  return rs;
}

// ======================================================================================
// ReadableStreamSource test implementations

template <int size>
class FooStream: public ReadableStreamSource {
 public:
  FooStream(): ptr(&data[0]), remaining_(size) {
    KJ_ASSERT(RAND_bytes(data, size) == 1);
  }
  kj::Promise<size_t> tryRead(void* buffer, size_t minBytes, size_t maxBytes) override {
    maxMaxBytesSeen_ = kj::max(maxMaxBytesSeen_, maxBytes);
    numreads_++;
    if (remaining_ == 0) return static_cast<size_t>(0);
    KJ_ASSERT(minBytes == maxBytes);
    auto amount = kj::min(remaining_, maxBytes);
    memcpy(buffer, ptr, amount);
    ptr += amount;
    remaining_ -= amount;
    return amount;
  }

  kj::ArrayPtr<uint8_t> buf() {
    return data;
  }

  size_t remaining() {
    return remaining_;
  }

  size_t numreads() {
    return numreads_;
  }

  size_t maxMaxBytesSeen() {
    return maxMaxBytesSeen_;
  }

 private:
  uint8_t data[size];
  uint8_t* ptr;
  size_t remaining_;
  size_t numreads_ = 0;
  size_t maxMaxBytesSeen_ = 0;
};

template <int size>
class BarStream: public FooStream<size> {
 public:
  kj::Maybe<uint64_t> tryGetLength(StreamEncoding encoding) override {
    return size;
  }
};

KJ_TEST("test") {
  kj::EventLoop loop;
  kj::WaitScope waitScope(loop);

  // In this first case, the stream does not report a length. The read size
  // is min(limit, DEFAULT_BUFFER_CHUNK) = min(10001, 131072) = 10001, so the
  // entire stream is consumed in a single read that returns a short read (10000 < 10001).
  FooStream<10000> stream;

  stream.readAllBytes(10001)
      .then([&](auto bytes) {
    KJ_ASSERT(bytes.size() == 10000);
    KJ_ASSERT(bytes == stream.buf().first(10000));
  }).wait(waitScope);

  KJ_ASSERT(stream.numreads() == 1);
  KJ_ASSERT(stream.maxMaxBytesSeen() == 10001);
}

KJ_TEST("test (text)") {
  kj::EventLoop loop;
  kj::WaitScope waitScope(loop);

  // In this first case, the stream does not report a length. The read size
  // is min(limit, DEFAULT_BUFFER_CHUNK) = min(10001, 131072) = 10001, so the
  // entire stream is consumed in a single read that returns a short read (10000 < 10001).
  FooStream<10000> stream;

  stream.readAllText(10001)
      .then([&](auto bytes) {
    KJ_ASSERT(bytes.size() == 10000);
    KJ_ASSERT(bytes.asBytes() == stream.buf().first(10000));
  }).wait(waitScope);

  KJ_ASSERT(stream.numreads() == 1);
  KJ_ASSERT(stream.maxMaxBytesSeen() == 10001);
}

KJ_TEST("test2") {
  kj::EventLoop loop;
  kj::WaitScope waitScope(loop);

  // In this second case, the stream does report a size, so we should see
  // only one read.
  BarStream<10000> stream;

  stream.readAllBytes(10001)
      .then([&](auto bytes) {
    KJ_ASSERT(bytes.size() == 10000);
    KJ_ASSERT(bytes == stream.buf().first(10000));
  }).wait(waitScope);

  KJ_ASSERT(stream.numreads() == 2);
  KJ_ASSERT(stream.maxMaxBytesSeen() == 10000);
}

KJ_TEST("test2 (text)") {
  kj::EventLoop loop;
  kj::WaitScope waitScope(loop);

  // In this second case, the stream does report a size, so we should see
  // only one read.
  BarStream<10000> stream;

  stream.readAllText(10001)
      .then([&](auto bytes) {
    KJ_ASSERT(bytes.size() == 10000);
    KJ_ASSERT(bytes.asBytes() == stream.buf().first(10000));
  }).wait(waitScope);

  KJ_ASSERT(stream.numreads() == 2);
  KJ_ASSERT(stream.maxMaxBytesSeen() == 10000);
}

KJ_TEST("zero-length stream") {
  kj::EventLoop loop;
  kj::WaitScope waitScope(loop);

  class Zero: public ReadableStreamSource {
   public:
    kj::Promise<size_t> tryRead(void*, size_t, size_t) override {
      return static_cast<size_t>(0);
    }
    kj::Maybe<uint64_t> tryGetLength(StreamEncoding encoding) override {
      return static_cast<size_t>(0);
    }
  };

  Zero zero;
  zero.readAllBytes(10).then([&](kj::Array<kj::byte> bytes) {
    KJ_ASSERT(bytes.size() == 0);
  }).wait(waitScope);
}

KJ_TEST("lying stream") {
  kj::EventLoop loop;
  kj::WaitScope waitScope(loop);

  class Dishonest: public FooStream<10000> {
   public:
    kj::Maybe<uint64_t> tryGetLength(StreamEncoding encoding) override {
      return static_cast<size_t>(10);
    }
  };

  Dishonest stream;
  stream.readAllBytes(10001)
      .then([&](kj::Array<kj::byte> bytes) {
    // The stream lies! it says there are only 10 bytes but there are more.
    // oh well, we at least make sure we get the right result.
    KJ_ASSERT(bytes.size() == 10000);
  }).wait(waitScope);

  KJ_ASSERT(stream.numreads() == 1001);
  KJ_ASSERT(stream.maxMaxBytesSeen() == 10);
}

KJ_TEST("honest small stream") {
  kj::EventLoop loop;
  kj::WaitScope waitScope(loop);

  class HonestSmall: public FooStream<100> {
   public:
    kj::Maybe<uint64_t> tryGetLength(StreamEncoding encoding) override {
      return static_cast<size_t>(100);
    }
  };

  HonestSmall stream;
  stream.readAllBytes(1001).then([&](kj::Array<kj::byte> bytes) {
    KJ_ASSERT(bytes.size() == 100);
  }).wait(waitScope);

  KJ_ASSERT(stream.numreads() == 2);
  KJ_ASSERT(stream.maxMaxBytesSeen(), 100);
}

KJ_TEST("WritableStreamInternalController queue size assertion") {
  auto fixture = makeStreamTestFixture();
  fixture.runInIoContext([&](const TestFixture::Environment& env) {
    // Make sure that while an internal sink is being piped into, no other writes are
    // allowed to be queued.

    jsg::Ref<ReadableStream> source = ReadableStream::constructor(env.js, kj::none, kj::none);
    jsg::Ref<WritableStream> sink =
        env.js.alloc<WritableStream>(env.context, kj::heap<NoopSink>(), kj::none);

    auto pipeTo = source->pipeTo(env.js, sink.addRef(), PipeToOptions{.preventClose = true});

    KJ_ASSERT(sink->isLocked());
    try {
      sink->getWriter(env.js);
      KJ_FAIL_ASSERT("Expected getWriter to throw");
    } catch (...) {
      auto ex = kj::getCaughtExceptionAsKj();
      KJ_ASSERT(ex.getDescription() ==
          "expected !stream->isLocked(); jsg.TypeError: This WritableStream "
          "is currently locked to a writer.");
    }

    jsg::JsValue buffersource = jsg::JsUint8Array::create(env.js, 10);

    bool writeFailed = false;

    auto write = sink->getController()
                     .write(env.js, buffersource)
                     .catch_(env.js, [&](jsg::Lock& js, jsg::Value value) {
      writeFailed = true;
      auto ex = js.exceptionToKj(kj::mv(value));
      KJ_ASSERT(
          ex.getDescription() == "jsg.TypeError: This WritableStream is currently being piped to.");
    });

    source->getController().cancel(env.js, kj::none);

    env.js.runMicrotasks();

    KJ_ASSERT(!sink->isLocked());
    KJ_ASSERT(!sink->getController().isClosedOrClosing());
    KJ_ASSERT(!sink->getController().isErrored());
    KJ_ASSERT(sink->getController().isErroring(env.js) == kj::none);

    // Getting a writer at this point does not throw...
    sink->getWriter(env.js);
  });
}

KJ_TEST("WritableStreamInternalController operations reject when piped to") {
  // Tests that close/flush/tryPipeFrom reject with "currently being piped to"
  // during an active pipe operation.
  auto fixture = makeStreamTestFixture();

  fixture.runInIoContext([&](const TestFixture::Environment& env) {
    auto source = ReadableStream::constructor(env.js, kj::none, kj::none);
    auto source2 = ReadableStream::constructor(env.js, kj::none, kj::none);
    auto sink = env.js.alloc<WritableStream>(env.context, kj::heap<NoopSink>(), kj::none);

    auto pipeTo = source->pipeTo(env.js, sink.addRef(), PipeToOptions{.preventClose = true});
    KJ_ASSERT(sink->isLocked());

    constexpr auto expectedError =
        "jsg.TypeError: This WritableStream is currently being piped to."_kj;

    auto expectReject = [&](jsg::Promise<void> promise, bool& flag) {
      promise.catch_(env.js, [&](jsg::Lock& js, jsg::Value value) {
        flag = true;
        auto exception = js.exceptionToKj(kj::mv(value));
        KJ_ASSERT(exception.getDescription() == expectedError);
      });
    };

    bool closeFailed = false, flushFailed = false, pipeFailed = false;

    expectReject(sink->getController().close(env.js), closeFailed);
    expectReject(sink->getController().flush(env.js), flushFailed);

    KJ_IF_SOME(secondPipe,
        sink->getController().tryPipeFrom(
            env.js, source2.addRef(), PipeToOptions{.preventClose = true})) {
      expectReject(kj::mv(secondPipe), pipeFailed);
    } else {
      KJ_FAIL_ASSERT("Expected tryPipeFrom to return a promise");
    }

    source->getController().cancel(env.js, kj::none);
    env.js.runMicrotasks();

    KJ_ASSERT(closeFailed);
    KJ_ASSERT(flushFailed);
    KJ_ASSERT(pipeFailed);
  });
}

KJ_TEST("WritableStreamInternalController observability") {
  auto fixture = makeStreamTestFixture();

  class MyObserver final: public ByteStreamObserver {
   public:
    void onChunkEnqueued(size_t bytes) override {
      ++queueSize;
      queueSizeBytes += bytes;
    };
    void onChunkDequeued(size_t bytes) override {
      queueSizeBytes -= bytes;
      --queueSize;
    };
    uint64_t queueSize = 0;
    uint64_t queueSizeBytes = 0;
  };

  auto myObserver = kj::heap<MyObserver>();
  auto& observer = *myObserver;
  kj::Maybe<jsg::Ref<WritableStream>> stream;
  fixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
    stream = env.js.alloc<WritableStream>(env.context, kj::heap<NoopSink>(), kj::mv(myObserver));

    auto write = [&](size_t size) {
      jsg::JsValue buffersource = jsg::JsUint8Array::create(env.js, size);
      return env.context.awaitJs(
          env.js, KJ_ASSERT_NONNULL(stream)->getController().write(env.js, buffersource));
    };

    KJ_ASSERT(observer.queueSize == 0);
    KJ_ASSERT(observer.queueSizeBytes == 0);

    auto builder = kj::heapArrayBuilder<kj::Promise<void>>(2);
    builder.add(write(1));

    KJ_ASSERT(observer.queueSize == 1);
    KJ_ASSERT(observer.queueSizeBytes == 1);

    builder.add(write(10));

    KJ_ASSERT(observer.queueSize == 2);
    KJ_ASSERT(observer.queueSizeBytes == 11);

    return kj::joinPromises(builder.finish());
  });

  KJ_ASSERT(observer.queueSize == 0);
  KJ_ASSERT(observer.queueSizeBytes == 0);
}

// Test for use-after-free fix in pipeLoop when abort is called during pending read.
// The fix ensures the Pipe::State is ref-counted and survives until all callbacks complete.
KJ_TEST("WritableStreamInternalController pipeLoop abort during pending read") {
  auto fixture = makeAbortClearsQueueTestFixture();
  fixture.runInIoContext([&](const TestFixture::Environment& env) {
    // Create a JavaScript-backed ReadableStream.
    // The pull function will be called when the pipe tries to read.
    // We use a JS-backed stream so that pipeLoop is used (not the kj pipe path).
    //
    // We need to simulate:
    // 1. First read succeeds with some data
    // 2. Second read is pending (the promise from pull is not resolved)
    // 3. While pending, we abort the writable stream
    //
    // Using an UnderlyingSource with a pull callback that enqueues data once,
    // then on the second call returns without enqueuing (leaving the read pending).

    int pullCount = 0;
    jsg::Ref<ReadableStream> source = ReadableStream::constructor(env.js,
        UnderlyingSource{.pull =
                             [&pullCount](jsg::Lock& js, UnderlyingSource::Controller controller) {
      pullCount++;
      auto& c = KJ_ASSERT_NONNULL(controller.tryGet<jsg::Ref<ReadableStreamDefaultController>>());
      if (pullCount == 1) {
        // First pull: enqueue some data so the pipe loop can make progress
        jsg::JsValue data = jsg::JsUint8Array::create(js, {1, 2, 3, 4});
        c->enqueue(js, data);
      }
      // Second pull onwards: don't enqueue anything, leaving the read pending.
      // This simulates an async data source that hasn't received data yet.
      // The promise returned by read() will be pending.
      return js.resolvedPromise();
    }},
        kj::none);

    jsg::Ref<WritableStream> sink =
        env.js.alloc<WritableStream>(env.context, kj::heap<NoopSink>(), kj::none);

    auto pipeTo = source->pipeTo(env.js, sink.addRef(), PipeToOptions{});
    pipeTo.markAsHandled(env.js);
    env.js.runMicrotasks();

    // Abort while pipeLoop is waiting for a pending read
    auto abortPromise = sink->getController().abort(env.js, env.js.typeError("Test abort"_kj));
    abortPromise.markAsHandled(env.js);
    env.js.runMicrotasks();

    // If we get here without crashing, the test passes
    KJ_ASSERT(pullCount >= 1);
  });
}

KJ_TEST("WritableStreamInternalController pipe keeps its source alive across its read") {
  auto fixture = makeAbortClearsQueueTestFixture();
  struct Streams {
    kj::Maybe<jsg::Ref<ReadableStream>> source;
    kj::Maybe<jsg::Ref<WritableStream>> sink;
  };
  Streams streams;
  int pullCount = 0;
  bool pipeRejected = false;
  fixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
    // The pipe loop's second read runs the source's pull() synchronously. pull() aborts the
    // destination, which tears the pipe down and drops its reference to the source, and drops
    // the last other reference too. The source must survive until its read returns.
    streams.sink = env.js.alloc<WritableStream>(env.context, kj::heap<NoopSink>(), kj::none);
    streams.source = ReadableStream::constructor(env.js,
        UnderlyingSource{.pull =
                             [&](jsg::Lock& js, UnderlyingSource::Controller controller) {
      auto& c = KJ_ASSERT_NONNULL(controller.tryGet<jsg::Ref<ReadableStreamDefaultController>>());
      if (++pullCount == 1) {
        c->enqueue(js, jsg::JsUint8Array::create(js, {1, 2, 3, 4}));
        return js.resolvedPromise();
      }
      // Aborting cancels the source, which destroys this lambda, so take what we need first.
      auto& state = streams;
      auto sink = kj::mv(KJ_ASSERT_NONNULL(state.sink));
      state.sink = kj::none;
      sink->getController().abort(js, js.typeError("abort"_kj)).markAsHandled(js);
      state.source = kj::none;
      js.v8Isolate->LowMemoryNotification();
      return js.resolvedPromise();
    }},
        StreamQueuingStrategy{.highWaterMark = 0});

    auto pipe = KJ_ASSERT_NONNULL(streams.source)
                    ->pipeTo(env.js, KJ_ASSERT_NONNULL(streams.sink).addRef(), PipeToOptions{})
                    .catch_(env.js, [&](jsg::Lock&, jsg::Value) { pipeRejected = true; });
    return env.context.awaitJs(env.js, kj::mv(pipe));
  });
  KJ_ASSERT(pullCount == 2);
  KJ_ASSERT(pipeRejected);
}

// ======================================================================================
// DrainingReader tests for internal streams
//
// The internal stream implementation's drainingRead() behaves like a normal read() -
// it returns at most one chunk at a time rather than draining all buffered data.
// This is because internal streams are backed by kj I/O which is inherently async
// and doesn't have internal JS-side buffering.

KJ_TEST("DrainingReader basic creation and locking (internal stream)") {
  auto fixture = makeStreamTestFixture();
  fixture.runInIoContext([&](const TestFixture::Environment& env) {
    auto rs = env.js.alloc<ReadableStream>(env.context, kj::heap<EofSource>());
    KJ_ASSERT(!rs->isLocked());

    KJ_IF_SOME(reader, DrainingReader::create(env.js, *rs)) {
      KJ_ASSERT(rs->isLocked());
      KJ_ASSERT(reader->isAttached());

      reader->releaseLock(env.js);
      KJ_ASSERT(!rs->isLocked());
      KJ_ASSERT(!reader->isAttached());
    } else {
      KJ_FAIL_ASSERT("Failed to create DrainingReader");
    }
  });
}

KJ_TEST("DrainingReader cannot be created on locked internal stream") {
  auto fixture = makeStreamTestFixture();
  fixture.runInIoContext([&](const TestFixture::Environment& env) {
    auto rs = env.js.alloc<ReadableStream>(env.context, kj::heap<EofSource>());

    KJ_IF_SOME(reader1, DrainingReader::create(env.js, *rs)) {
      KJ_ASSERT(rs->isLocked());
      KJ_ASSERT(DrainingReader::create(env.js, *rs) == kj::none);
      reader1->releaseLock(env.js);
    } else {
      KJ_FAIL_ASSERT("Failed to create first DrainingReader");
    }
  });
}

KJ_TEST("DrainingReader read after releaseLock rejects (internal stream)") {
  auto fixture = makeStreamTestFixture();
  fixture.runInIoContext([&](const TestFixture::Environment& env) {
    auto rs = env.js.alloc<ReadableStream>(env.context, kj::heap<EofSource>());

    KJ_IF_SOME(reader, DrainingReader::create(env.js, *rs)) {
      reader->releaseLock(env.js);

      bool rejected = false;
      reader->read(env.js).catch_(env.js, [&](jsg::Lock&, jsg::Value) -> DrainingReadResult {
        rejected = true;
        return {.done = true};
      });
      env.js.runMicrotasks();
      KJ_ASSERT(rejected);
    } else {
      KJ_FAIL_ASSERT("Failed to create DrainingReader");
    }
  });
}

KJ_TEST("DrainingReader with maxRead parameter (internal stream)") {
  // Test that the maxRead parameter is respected for internal streams
  capnp::MallocMessageBuilder message;
  auto flags = message.initRoot<CompatibilityFlags>();
  flags.setStreamsJavaScriptControllers(true);

  TestFixture fixture({.featureFlags = flags.asReader()});

  bool testCompleted = false;
  size_t lastMaxBytes = 0;

  fixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
    class TestSource final: public ReadableStreamSource {
     public:
      explicit TestSource(size_t& maxBytesOut): lastMaxBytesOut(maxBytesOut) {}
      kj::Promise<size_t> tryRead(void* buffer, size_t minBytes, size_t maxBytes) override {
        readCount++;
        // Note: maxBytes should be limited by the maxRead parameter
        lastMaxBytesOut = maxBytes;
        if (readCount == 1) {
          // Return less than maxBytes
          auto toWrite = kj::min(maxBytes, static_cast<size_t>(100));
          kj::arrayPtr(static_cast<kj::byte*>(buffer), toWrite).fill('x');
          return toWrite;
        }
        return static_cast<size_t>(0);  // EOF
      }
      uint readCount = 0;
      size_t& lastMaxBytesOut;
    };

    auto rs = env.js.alloc<ReadableStream>(env.context, kj::heap<TestSource>(lastMaxBytes));

    auto maybeReader = DrainingReader::create(env.js, *rs);
    KJ_ASSERT(maybeReader != kj::none, "Failed to create DrainingReader");
    auto reader = kj::mv(KJ_ASSERT_NONNULL(maybeReader));

    // Pass a small maxRead value
    auto readPromise = reader->read(env.js, 50);

    return env.context.awaitJs(env.js,
        kj::mv(readPromise)
            .then(env.js,
                [&testCompleted, reader = kj::mv(reader)](
                    jsg::Lock& js, DrainingReadResult&& result) mutable {
      KJ_ASSERT(result.chunks.size() == 1);
      // The internal implementation uses maxRead to allocate the buffer
      KJ_ASSERT(result.chunks[0].size() <= 50);
      KJ_ASSERT(!result.done);
      reader->releaseLock(js);
      testCompleted = true;
    }));
  });

  KJ_ASSERT(testCompleted);
  // Verify maxBytes was limited
  KJ_ASSERT(lastMaxBytes == 50);
}

KJ_TEST("DrainingReader with maxRead = 0 (internal stream)") {
  // Test that the maxRead = 0 parameter is respected for internal streams
  capnp::MallocMessageBuilder message;
  auto flags = message.initRoot<CompatibilityFlags>();
  flags.setStreamsJavaScriptControllers(true);

  TestFixture fixture({.featureFlags = flags.asReader()});

  bool testCompleted = false;

  fixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
    class TestSource final: public ReadableStreamSource {
     public:
      explicit TestSource() = default;
      kj::Promise<size_t> tryRead(void* buffer, size_t minBytes, size_t maxBytes) override {
        KJ_FAIL_ASSERT("tryRead should not be called when maxRead = 0");
      }
    };

    auto rs = env.js.alloc<ReadableStream>(env.context, kj::heap<TestSource>());

    auto maybeReader = DrainingReader::create(env.js, *rs);
    KJ_ASSERT(maybeReader != kj::none, "Failed to create DrainingReader");
    auto reader = kj::mv(KJ_ASSERT_NONNULL(maybeReader));

    auto readPromise = reader->read(env.js, 0);

    return env.context.awaitJs(env.js,
        kj::mv(readPromise)
            .then(env.js,
                [&testCompleted, reader = kj::mv(reader)](
                    jsg::Lock& js, DrainingReadResult&& result) mutable {
      KJ_ASSERT(result.chunks.size() == 0);
      KJ_ASSERT(!result.done);
      reader->releaseLock(js);
      testCompleted = true;
    }));
  });

  KJ_ASSERT(testCompleted);
}

KJ_TEST("DrainingReader on stream with pending closure (internal stream)") {
  auto fixture = makeStreamTestFixture();
  fixture.runInIoContext([&](const TestFixture::Environment& env) {
    auto rs = env.js.alloc<ReadableStream>(env.context, kj::heap<EofSource>());
    rs->getController().setPendingClosure();

    KJ_IF_SOME(reader, DrainingReader::create(env.js, *rs)) {
      bool rejected = false;
      reader->read(env.js).catch_(
          env.js, [&](jsg::Lock& js, jsg::Value reason) -> DrainingReadResult {
        rejected = true;
        auto msg = kj::str(reason.getHandle(js));
        KJ_ASSERT(msg.contains("closing"), msg);
        return {.done = true};
      });
      env.js.runMicrotasks();
      KJ_ASSERT(rejected);
    } else {
      KJ_FAIL_ASSERT("Failed to create DrainingReader");
    }
  });
}

KJ_TEST("DrainingReader on closed stream (internal stream)") {
  auto fixture = makeStreamTestFixture();

  fixture.runInIoContext([&](const TestFixture::Environment& env) {
    auto rs = env.js.alloc<ReadableStream>(env.context, kj::heap<EofSource>());
    rs->getController().cancel(env.js, kj::none);

    KJ_IF_SOME(reader, DrainingReader::create(env.js, *rs)) {
      bool done = false;
      reader->read(env.js).then(env.js, [&](jsg::Lock&, DrainingReadResult&& result) {
        done = true;
        KJ_ASSERT(result.done);
        KJ_ASSERT(result.chunks.size() == 0);
      });
      env.js.runMicrotasks();
      KJ_ASSERT(done);
    } else {
      KJ_FAIL_ASSERT("Failed to create DrainingReader");
    }
  });
}

KJ_TEST("DrainingReader error propagation (internal stream)") {
  // Tests that I/O errors from tryRead are propagated and put the stream in errored state.
  auto fixture = makeStreamTestFixture();

  bool testCompleted = false;
  KJ_EXPECT_LOG(ERROR, "Simulated I/O error");

  fixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
    class TestSource final: public ReadableStreamSource {
     public:
      kj::Promise<size_t> tryRead(void*, size_t, size_t) override {
        return KJ_EXCEPTION(FAILED, "Simulated I/O error");
      }
    };

    auto rs = env.js.alloc<ReadableStream>(env.context, kj::heap<TestSource>());
    auto maybeReader = DrainingReader::create(env.js, *rs);
    auto reader = kj::mv(KJ_ASSERT_NONNULL(maybeReader));

    return env.context.awaitJs(env.js,
        reader->read(env.js)
            .catch_(env.js,
                [&, reader = kj::mv(reader)](
                    jsg::Lock& js, jsg::Value) mutable -> DrainingReadResult {
      reader->releaseLock(js);
      testCompleted = true;
      return {.done = true};
    }).then(env.js, [](jsg::Lock&, DrainingReadResult&&) {}));
  });

  KJ_ASSERT(testCompleted);
}

KJ_TEST("DrainingReader concurrent read rejection (internal stream)") {
  auto fixture = makeStreamTestFixture();
  bool testCompleted = false;

  fixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto paf = kj::newPromiseAndFulfiller<size_t>();

    class TestSource final: public ReadableStreamSource {
     public:
      explicit TestSource(kj::Promise<size_t> p): promise(kj::mv(p)) {}
      kj::Promise<size_t> tryRead(void*, size_t, size_t) override {
        return kj::mv(promise);
      }
      kj::Promise<size_t> promise;
    };

    auto rs = env.js.alloc<ReadableStream>(env.context, kj::heap<TestSource>(kj::mv(paf.promise)));
    auto maybeReader = DrainingReader::create(env.js, *rs);
    auto reader = kj::mv(KJ_ASSERT_NONNULL(maybeReader));

    auto firstRead = reader->read(env.js);

    // Second read while first is pending should reject synchronously
    bool rejected = false;
    reader->read(env.js).catch_(
        env.js, [&](jsg::Lock& js, jsg::Value reason) -> DrainingReadResult {
      rejected = true;
      auto msg = kj::str(reason.getHandle(js));
      KJ_ASSERT(msg.contains("single pending read"), msg);
      return {.done = true};
    });
    env.js.runMicrotasks();
    KJ_ASSERT(rejected);

    paf.fulfiller->fulfill(0);  // Complete first read with EOF

    return env.context.awaitJs(env.js,
        kj::mv(firstRead).then(
            env.js, [&, reader = kj::mv(reader)](jsg::Lock& js, DrainingReadResult&&) mutable {
      reader->releaseLock(js);
      testCompleted = true;
    }));
  });

  KJ_ASSERT(testCompleted);
}

// ======================================================================================
// ReadableStreamBYOBReader validation tests

KJ_TEST("ReadableStreamBYOBReader rejects read with zero-sized buffer") {
  KJ_EXPECT_LOG(ERROR, "read() on a BYOB reader requires a positive-sized TypedArray");
  auto fixture = makeStreamTestFixture();
  fixture.runInIoContext([&](const TestFixture::Environment& env) {
    auto rs = makeByteStream(env.js);
    auto reader = ReadableStreamBYOBReader::constructor(env.js, rs.addRef());

    auto view = jsg::JsArrayBufferView(jsg::JsUint8Array::create(env.js, 0));

    bool rejected = false;
    reader->read(env.js, view, kj::none)
        .catch_(env.js, [&](jsg::Lock& js, jsg::Value reason) -> ReadResult {
      rejected = true;
      auto ex = js.exceptionToKj(kj::mv(reason));
      KJ_ASSERT(ex.getDescription().contains(
                    "read() on a BYOB reader requires a positive-sized TypedArray"),
          ex);
      return {.done = true};
    });
    env.js.runMicrotasks();
    KJ_ASSERT(rejected, "Expected read() to reject with zero-sized buffer");
  });
}

KJ_TEST("ReadableStreamBYOBReader rejects read with atLeast=0") {
  auto fixture = makeStreamTestFixture();
  fixture.runInIoContext([&](const TestFixture::Environment& env) {
    auto rs = makeByteStream(env.js);
    auto reader = ReadableStreamBYOBReader::constructor(env.js, rs.addRef());

    auto view = jsg::JsArrayBufferView(jsg::JsUint8Array::create(env.js, 10));

    bool rejected = false;
    reader->readAtLeast(env.js, 0, view)
        .catch_(env.js, [&](jsg::Lock& js, jsg::Value reason) -> ReadResult {
      rejected = true;
      auto ex = js.exceptionToKj(kj::mv(reason));
      KJ_ASSERT(
          ex.getDescription().contains("Requested invalid minimum number of bytes to read (0)"),
          ex);
      return {.done = true};
    });
    env.js.runMicrotasks();
    KJ_ASSERT(rejected, "Expected readAtLeast() to reject with atLeast=0");
  });
}

KJ_TEST("ReadableStreamBYOBReader rejects read when atLeast exceeds buffer size") {
  auto fixture = makeStreamTestFixture();
  fixture.runInIoContext([&](const TestFixture::Environment& env) {
    auto rs = makeByteStream(env.js);
    auto reader = ReadableStreamBYOBReader::constructor(env.js, rs.addRef());

    auto view = jsg::JsArrayBufferView(jsg::JsUint8Array::create(env.js, 10));

    bool rejected = false;
    reader->readAtLeast(env.js, 20, view)
        .catch_(env.js, [&](jsg::Lock& js, jsg::Value reason) -> ReadResult {
      rejected = true;
      auto ex = js.exceptionToKj(kj::mv(reason));
      KJ_ASSERT(
          ex.getDescription().contains("Minimum bytes to read (20) exceeds size of buffer (10)"),
          ex);
      return {.done = true};
    });
    env.js.runMicrotasks();
    KJ_ASSERT(rejected, "Expected readAtLeast() to reject when atLeast exceeds buffer size");
  });
}

KJ_TEST("ReadableStreamBYOBReader readAtLeast with element count within capacity succeeds") {
  // readAtLeast() treats its first argument as an element count.
  // readAtLeast(10, Uint32Array(10)) → 10 elements * 4 bytes = 40 bytes, buffer is 40 → OK.
  auto fixture = makeStreamTestFixture();
  fixture.runInIoContext([&](const TestFixture::Environment& env) {
    auto rs = makeByteStream(env.js);
    auto reader = ReadableStreamBYOBReader::constructor(env.js, rs.addRef());

    // Uint32Array: element size 4, byteLength 40, length 10
    auto buffer = v8::ArrayBuffer::New(env.js.v8Isolate, 40);
    auto view = jsg::JsArrayBufferView(v8::Uint32Array::New(buffer, 0, 10));

    bool rejected = false;
    reader->readAtLeast(env.js, 10, view)
        .catch_(env.js, [&](jsg::Lock& js, jsg::Value reason) -> ReadResult {
      rejected = true;
      auto ex = js.exceptionToKj(kj::mv(reason));
      KJ_FAIL_ASSERT("readAtLeast(10) on 10-element Uint32Array should not reject", ex);
      return {.done = true};
    });
    env.js.runMicrotasks();
    KJ_ASSERT(!rejected);
  });
}

KJ_TEST("ReadableStreamBYOBReader readAtLeast rejects when element count exceeds capacity") {
  // Regression test for the bug: before the fix, validation compared
  // the raw element count against byteLength (mixed units), so large element
  // counts slipped through and produced an impossible (minBytes > maxBytes) pair
  // that caused stack overflow in decoders like brotli.
  // readAtLeast(11, Uint32Array(10)) → 11 * 4 = 44 bytes > 40 byte buffer → reject.
  auto fixture = makeStreamTestFixture();
  fixture.runInIoContext([&](const TestFixture::Environment& env) {
    auto rs = makeByteStream(env.js);
    auto reader = ReadableStreamBYOBReader::constructor(env.js, rs.addRef());

    auto buffer = v8::ArrayBuffer::New(env.js.v8Isolate, 40);
    auto view = jsg::JsArrayBufferView(v8::Uint32Array::New(buffer, 0, 10));

    bool rejected = false;
    reader->readAtLeast(env.js, 11, view)
        .catch_(env.js, [&](jsg::Lock& js, jsg::Value reason) -> ReadResult {
      rejected = true;
      auto ex = js.exceptionToKj(kj::mv(reason));
      KJ_ASSERT(ex.getDescription().contains("exceeds size of buffer"), ex);
      return {.done = true};
    });
    env.js.runMicrotasks();
    KJ_ASSERT(rejected, "readAtLeast(11) on 10-element Uint32Array should reject");
  });
}

KJ_TEST("ReadableStreamBYOBReader readAtLeast rejects byteLength as element count") {
  // readAtLeast(view.byteLength, view) with a Uint32Array.
  // byteLength=4096, element count interpretation → 4096 * 4 = 16384 > 4096 → must reject.
  auto fixture = makeStreamTestFixture();
  fixture.runInIoContext([&](const TestFixture::Environment& env) {
    auto rs = makeByteStream(env.js);
    auto reader = ReadableStreamBYOBReader::constructor(env.js, rs.addRef());

    auto buffer = v8::ArrayBuffer::New(env.js.v8Isolate, 4096);
    auto view = jsg::JsArrayBufferView(v8::Uint32Array::New(buffer, 0, 1024));

    bool rejected = false;
    reader->readAtLeast(env.js, 4096, view)
        .catch_(env.js, [&](jsg::Lock& js, jsg::Value reason) -> ReadResult {
      rejected = true;
      auto ex = js.exceptionToKj(kj::mv(reason));
      KJ_ASSERT(ex.getDescription().contains("exceeds size of buffer"), ex);
      return {.done = true};
    });
    env.js.runMicrotasks();
    KJ_ASSERT(rejected, "readAtLeast(4096) on 1024-element Uint32Array must reject");
  });
}

KJ_TEST("ReadableStreamBYOBReader read() with min exceeding element capacity rejects") {
  // read(view, {min: N}) where N is in elements. Before the fix, validation
  // compared element count against byte length (mixed units), so large values
  // slipped through.
  // min=11 elements on Uint32Array(10) → 44 bytes > 40 → reject.
  auto fixture = makeStreamTestFixture();
  fixture.runInIoContext([&](const TestFixture::Environment& env) {
    auto rs = makeByteStream(env.js);
    auto reader = ReadableStreamBYOBReader::constructor(env.js, rs.addRef());

    auto buffer = v8::ArrayBuffer::New(env.js.v8Isolate, 40);
    auto view = jsg::JsArrayBufferView(v8::Uint32Array::New(buffer, 0, 10));

    ReadableStreamBYOBReader::ReadableStreamBYOBReaderReadOptions opts;
    opts.min = 11;
    bool rejected = false;
    reader->read(env.js, view, kj::mv(opts))
        .catch_(env.js, [&](jsg::Lock& js, jsg::Value reason) -> ReadResult {
      rejected = true;
      auto ex = js.exceptionToKj(kj::mv(reason));
      KJ_ASSERT(ex.getDescription().contains("exceeds size of buffer"), ex);
      return {.done = true};
    });
    env.js.runMicrotasks();
    KJ_ASSERT(rejected, "read() with min=11 on 10-element Uint32Array should reject");
  });
}

KJ_TEST("ReadableStreamBYOBReader rejects read after releaseLock") {
  auto fixture = makeStreamTestFixture();
  fixture.runInIoContext([&](const TestFixture::Environment& env) {
    auto rs = makeByteStream(env.js);
    auto reader = ReadableStreamBYOBReader::constructor(env.js, rs.addRef());
    reader->releaseLock(env.js);

    auto view = jsg::JsArrayBufferView(jsg::JsUint8Array::create(env.js, 10));

    bool rejected = false;
    reader->read(env.js, view, kj::none)
        .catch_(env.js, [&](jsg::Lock& js, jsg::Value reason) -> ReadResult {
      rejected = true;
      auto ex = js.exceptionToKj(kj::mv(reason));
      KJ_ASSERT(ex.getDescription().contains("This ReadableStream reader has been released"), ex);
      return {.done = true};
    });
    env.js.runMicrotasks();
    KJ_ASSERT(rejected, "Expected read() to reject after releaseLock");
  });
}

// ======================================================================================
// BYOB read destination placement
//
// ReadableStreamInternalController::read() derives the tryRead() destination from the
// live view's byteOffset/byteLength at the time the read is issued; there is no separately
// cached copy of those values that could disagree with the view. Out-of-bounds destinations
// therefore cannot be produced through any API; the controller's check against the
// BackingStore's out-of-cage length exists purely as sandbox hardening against corrupted
// in-cage view metadata, and jsg::JsArrayBufferView::asArrayPtr() independently validates
// the same bounds when the destination pointer is derived.

// Fills the entire destination it is handed with a recognizable pattern, so a test can
// verify exactly where read data lands in the caller's buffer.
class PatternSource final: public ReadableStreamSource {
 public:
  kj::Promise<size_t> tryRead(void* buffer, size_t minBytes, size_t maxBytes) override {
    auto bytes = kj::arrayPtr(static_cast<kj::byte*>(buffer), maxBytes);
    for (auto i: kj::indices(bytes)) {
      bytes[i] = static_cast<kj::byte>('A' + (i % 26));
    }
    return maxBytes;
  }
};

KJ_TEST("BYOB read into an offset view fills only the view's region, returns a Uint8Array") {
  static constexpr size_t kBufferSize = 64;
  static constexpr size_t kViewOffset = 16;
  static constexpr size_t kViewLength = 32;

  auto fixture = makeStreamTestFixture();
  fixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto& js = env.js;
    auto rs = js.alloc<ReadableStream>(env.context, kj::heap<PatternSource>());

    auto buffer = jsg::JsArrayBuffer::create(js, kBufferSize);
    // A non-Uint8Array view type verifies that the result type does not depend on the
    // view type passed in.
    auto view =
        jsg::JsArrayBufferView(buffer.newUint32View(kViewOffset, kViewLength / sizeof(uint32_t)));

    auto options = ReadableStreamController::ByobOptions{
      .bufferView = view.addRef(js),
      .atLeast = 1,
      .detachBuffer = false,
    };

    auto maybePromise = rs->getController().read(js, kj::mv(options));
    auto promise = kj::mv(KJ_ASSERT_NONNULL(maybePromise));

    return env.context.awaitJs(js, kj::mv(promise).then(js, JSG_VISITABLE_LAMBDA((bufferRef = buffer.addRef(js), rs = rs.addRef()), (bufferRef, rs), (jsg::Lock& js, ReadResult result) {
      KJ_ASSERT(!result.done);
      auto& value = KJ_REQUIRE_NONNULL(result.value);
      auto handle = value.getHandle(js);

      // The result is a Uint8Array over the same buffer, covering the view's region.
      v8::Local<v8::Uint8Array> u8 = KJ_ASSERT_NONNULL(handle.tryCast<jsg::JsUint8Array>());
      auto buffer = bufferRef.getHandle(js);
      KJ_ASSERT(u8->GetBuffer() == static_cast<v8::Local<v8::ArrayBuffer>>(buffer));
      KJ_ASSERT(u8->ByteOffset() == kViewOffset);
      KJ_ASSERT(u8->ByteLength() == kViewLength);

      // The data landed exactly in [kViewOffset, kViewOffset + kViewLength); the rest of
      // the buffer is untouched (v8::ArrayBuffer allocations are zero-initialized).
      auto data = buffer.asArrayPtr();
      for (size_t i: kj::zeroTo(kBufferSize)) {
      if (i >= kViewOffset && i < kViewOffset + kViewLength) {
      KJ_ASSERT(data[i] == static_cast<kj::byte>('A' + ((i - kViewOffset) % 26)), i);
      } else {
      KJ_ASSERT(data[i] == 0, i);
      }
      }
    })));
  });
}

KJ_TEST("Writing strings works") {
  auto fixture = makeStreamTestFixture();
  fixture.runInIoContext([&](const TestFixture::Environment& env) {
    auto sink = env.js.alloc<WritableStream>(env.context, kj::heap<NoopSink>(), kj::none);
    auto writer = sink->getWriter(env.js);
    // Previously this would throw synchronously when a string was passed.
    auto writePromise = writer->write(env.js, env.js.str("works"_kj));
    env.js.runMicrotasks();
  });
}

KJ_TEST("Writing SharedArrayBuffer works") {
  auto fixture = makeStreamTestFixture();
  fixture.runInIoContext([&](const TestFixture::Environment& env) {
    auto sink = env.js.alloc<WritableStream>(env.context, kj::heap<NoopSink>(), kj::none);
    auto writer = sink->getWriter(env.js);
    // Previously this would throw synchronously when a SAB was passed.
    auto sab = v8::SharedArrayBuffer::New(env.js.v8Isolate, 5);
    auto writePromise = writer->write(env.js, jsg::JsSharedArrayBuffer(sab));
    env.js.runMicrotasks();
  });
}

KJ_TEST("tee branch survives reentrant transform cancellation until read unwinds") {
  class OneByteSource final: public ReadableStreamSource {
   public:
    kj::Promise<size_t> tryRead(void* buffer, size_t minBytes, size_t maxBytes) override {
      KJ_ASSERT(minBytes <= 1);
      KJ_ASSERT(maxBytes >= 1);
      if (done) return static_cast<size_t>(0);

      static_cast<kj::byte*>(buffer)[0] = 1;
      done = true;
      return static_cast<size_t>(1);
    }

   private:
    bool done = false;
  };

  class FailingSink final: public WritableStreamSink {
   public:
    explicit FailingSink(bool& writeStarted): writeStarted(writeStarted) {}

    kj::Promise<void> write(kj::ArrayPtr<const byte>) override {
      return failWrite();
    }

    kj::Promise<void> write(kj::ArrayPtr<const kj::ArrayPtr<const byte>>) override {
      return failWrite();
    }

    kj::Promise<void> end() override {
      return kj::READY_NOW;
    }

    void abort(kj::Exception) override {}

   private:
    kj::Promise<void> failWrite() {
      writeStarted = true;
      return KJ_EXCEPTION(FAILED, "downstream write failed");
    }

    bool& writeStarted;
  };

  capnp::MallocMessageBuilder message;
  auto flags = message.initRoot<CompatibilityFlags>();
  flags.setStreamsJavaScriptControllers(true);
  flags.setTransformStreamJavaScriptControllers(true);
  TestFixture fixture({.featureFlags = flags.asReader()});

  bool writeStarted = false;
  bool downstreamRejected = false;
  KJ_EXPECT_LOG(ERROR, "downstream write failed");

  fixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto source = env.js.alloc<ReadableStream>(env.context, kj::heap<OneByteSource>());
    auto branches = source->tee(env.js);
    auto transform = TransformStream::constructor(env.js, kj::none, kj::none, kj::none);
    auto destination =
        env.js.alloc<WritableStream>(env.context, kj::heap<FailingSink>(writeStarted), kj::none);

    auto upstreamPipe = branches[0]
                            ->pipeTo(env.js, transform->getWritable(), PipeToOptions{})
                            .catch_(env.js, [&](jsg::Lock& js, jsg::Value reason) {
      auto exception = js.exceptionToKj(kj::mv(reason));
      KJ_ASSERT(!exception.getDescription().contains(
                    "destroying tee branch with operation still in-progress"),
          exception);
    });
    auto downstreamPipe =
        transform->getReadable()
            ->pipeTo(env.js, destination.addRef(), PipeToOptions{})
            .catch_(env.js, [&](jsg::Lock&, jsg::Value) { downstreamRejected = true; });

    auto upstream = env.context.awaitJs(env.js, kj::mv(upstreamPipe));
    auto downstream = env.context.awaitJs(env.js, kj::mv(downstreamPipe));

    // The downstream failure makes pumpToImpl cancel the transform's readable side. That errors
    // its writable side and reentrantly releases the upstream tee pipe, matching the production
    // destruction trace. Before the fix, the task later unwinds a ReadSink whose backlink points
    // into the freed AsyncTee::Branch, which ASAN reports as an invalid access.
    return downstream.then([upstream = kj::mv(upstream)]() mutable {
      return kj::mv(upstream);
    }).then([&] {
      KJ_ASSERT(writeStarted);
      KJ_ASSERT(downstreamRejected);
    });
  });
}

KJ_TEST("internal pipe force-cancel drops pending read before destroying source") {
  class PendingReadSource final: public ReadableStreamSource {
   public:
    PendingReadSource(kj::Promise<size_t> readPromise, kj::Vector<kj::String>& events)
        : readPromise(kj::mv(readPromise)),
          events(events) {}

    ~PendingReadSource() noexcept(false) {
      events.add(kj::str("source destroyed"));
    }

    kj::Promise<size_t> tryRead(void* buffer, size_t minBytes, size_t maxBytes) override {
      KJ_ASSERT(minBytes <= 1);
      KJ_ASSERT(maxBytes >= 1);

      static_cast<kj::byte*>(buffer)[0] = 1;
      events.add(kj::str("read started"));

      return kj::mv(readPromise).attach(kj::defer([&events = events] {
        events.add(kj::str("read promise dropped"));
      }));
    }

    void cancel(kj::Exception reason) override {
      events.add(kj::str("source canceled"));
    }

   private:
    kj::Promise<size_t> readPromise;
    kj::Vector<kj::String>& events;
  };

  auto fixture = makeStreamTestFixture();
  kj::Vector<kj::String> events;
  bool pipeRejected = false;

  fixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto read = kj::newPromiseAndFulfiller<size_t>();

    auto source = env.js.alloc<ReadableStream>(
        env.context, kj::heap<PendingReadSource>(kj::mv(read.promise), events));
    auto destination = env.js.alloc<WritableStream>(env.context, kj::heap<NoopSink>(), kj::none);

    auto pipe = source->pipeTo(env.js, destination.addRef(), PipeToOptions{})
                    .catch_(env.js, [&](jsg::Lock&, jsg::Value) { pipeRejected = true; });

    KJ_ASSERT(events.size() == 1);
    KJ_ASSERT(events[0] == "read started");

    // Bypass the pipe lock like JsReadableStream::forceCancel().
    source->getController().cancel(env.js, kj::none);

    // The fix must synchronously cancel the pending read before freeing its source.
    KJ_ASSERT(events.size() == 4);
    KJ_ASSERT(events[1] == "read promise dropped");
    KJ_ASSERT(events[2] == "source canceled");
    KJ_ASSERT(events[3] == "source destroyed");

    // Without the fix, this resumes pumpTo() with a dangling source pointer.
    read.fulfiller->fulfill(1);

    return env.context.awaitJs(env.js, kj::mv(pipe)).then([&] { KJ_ASSERT(pipeRejected); });
  });
}

// Produces `length` zero bytes, as fast as the caller will read them.
class ZeroFillSource final: public ReadableStreamSource {
 public:
  explicit ZeroFillSource(size_t length): length(length) {}

  kj::Promise<size_t> tryRead(void* buffer, size_t minBytes, size_t maxBytes) override {
    auto amount = kj::min(maxBytes, length);
    kj::arrayPtr(static_cast<kj::byte*>(buffer), amount).fill(0);
    length -= amount;
    return amount;
  }

 private:
  size_t length;
};

KJ_TEST("deeply nested tee() chains do not overflow the stack") {
  static constexpr size_t teeDepth = 200 * 1024 / sizeof(void*);
  TestFixture testFixture;
  testFixture.runInIoContext([](const TestFixture::Environment& env) {
    auto& js = env.js;
    auto s = js.alloc<ReadableStream>(env.context, kj::heap<ZeroFillSource>(10 * 1024 * 1024));
    auto readableStreams = s->tee(js);
    for (size_t i = 0; i < teeDepth; i++) {
      readableStreams = readableStreams[0]->tee(js);
    }
  });
}

KJ_TEST("default reader read() auto-allocates a chunk-sized buffer") {
  static constexpr size_t streamLength = 10 * 1024;
  TestFixture testFixture;

  testFixture.runInIoContext([](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto& js = env.js;
    auto stream = js.alloc<ReadableStream>(env.context, kj::heap<ZeroFillSource>(streamLength));
    auto reader = stream->getReader(js, {});
    KJ_REQUIRE(reader.is<jsg::Ref<ReadableStreamDefaultReader>>());
    auto& defaultReader = reader.get<jsg::Ref<ReadableStreamDefaultReader>>();

    return env.context.awaitJs(js, defaultReader->read(js).then(js,
            JSG_VISITABLE_LAMBDA((reader = defaultReader.addRef(), stream = stream.addRef()),
                (reader, stream), (jsg::Lock& js, ReadResult readResult) {
      KJ_ASSERT(!readResult.done);
      auto& value = KJ_REQUIRE_NONNULL(readResult.value);
      auto u8 = KJ_ASSERT_NONNULL(value.getHandle(js).tryCast<jsg::JsUint8Array>());
      KJ_ASSERT(u8.size() == 4 * 1024);
    })));
  });
}

// Counts end() calls and, like a capnp ByteStream reached over RPC, rejects all but the first.
class EndCountingOutputStream final: public capnp::ExplicitEndOutputStream {
 public:
  explicit EndCountingOutputStream(uint& endCount): endCount(endCount) {}

  kj::Promise<void> write(kj::ArrayPtr<const byte>) override {
    return kj::READY_NOW;
  }

  kj::Promise<void> write(kj::ArrayPtr<const kj::ArrayPtr<const byte>>) override {
    return kj::READY_NOW;
  }

  kj::Promise<void> whenWriteDisconnected() override {
    return kj::NEVER_DONE;
  }

  kj::Promise<void> end() override {
    if (endCount++ > 0) {
      return KJ_EXCEPTION(FAILED, "already called end()");
    }
    return kj::READY_NOW;
  }

 private:
  uint& endCount;
};

// The native pump ends the destination itself, after which the pipe closes the destination's
// controller. That close must not reach the underlying stream a second time.
KJ_TEST("pipeTo() between system streams ends the destination stream once") {
  TestFixture testFixture;
  for (bool preventClose: {false, true}) {
    uint endCount = 0;
    testFixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
      auto& js = env.js;
      auto in = kj::newOneWayPipe();
      auto source = js.alloc<ReadableStream>(
          env.context, newSystemStream(kj::mv(in.in), StreamEncoding::IDENTITY, env.context));
      auto destination = js.alloc<WritableStream>(env.context,
          newSystemStream(
              kj::heap<EndCountingOutputStream>(endCount), StreamEncoding::IDENTITY, env.context),
          kj::none);

      auto pipe = env.context.awaitJs(js,
          source->pipeTo(js, destination.addRef(), PipeToOptions{.preventClose = preventClose}));
      auto& out = *in.out;
      auto write = out.write("foobar"_kjb).attach(kj::mv(in.out));
      return write.then([pipe = kj::mv(pipe)]() mutable { return kj::mv(pipe); });
    });
    KJ_EXPECT(endCount == (preventClose ? 0 : 1), preventClose, endCount);
  }
}

class SyncThrowingAbortCountingSink final: public WritableStreamSink {
 public:
  explicit SyncThrowingAbortCountingSink(uint& abortCount): abortCount(abortCount) {}

  kj::Promise<void> write(kj::ArrayPtr<const byte>) override {
    return KJ_EXCEPTION(FAILED, "jsg.Error: async write failed");
  }
  kj::Promise<void> write(kj::ArrayPtr<const kj::ArrayPtr<const byte>>) override {
    return KJ_EXCEPTION(FAILED, "jsg.Error: async write failed");
  }
  bool tryWriteSync(kj::ArrayPtr<const byte>) override {
    kj::throwException(KJ_EXCEPTION(FAILED, "jsg.Error: sync write failed"));
  }
  kj::Promise<void> end() override {
    return kj::READY_NOW;
  }
  void abort(kj::Exception) override {
    ++abortCount;
  }

 private:
  uint& abortCount;
};

KJ_TEST("WritableStreamInternalController handles reentrant abort during error conversion") {
  TestFixture testFixture({.excludedFromAllAutogates = kj::arr(util::AutogateKey::TS_WEB_STREAMS)});
  for (bool queuedPath: {false, true}) {
    uint abortCount = 0;
    testFixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
      auto& js = env.js;
      kj::Maybe<uint64_t> hwm;
      if (queuedPath) hwm = 16;
      auto stream = js.alloc<WritableStream>(
          env.context, kj::heap<SyncThrowingAbortCountingSink>(abortCount), kj::none, hwm);
      auto& handler = KJ_ASSERT_NONNULL(js.tryGetTypeHandler<jsg::Ref<WritableStream>>());
      auto streamVal = jsg::JsValue(handler.wrap(js, stream.addRef()));
      auto script = jsg::NonModuleScript::compile(js, R"js(
        (async (stream) => {
          const writer = stream.getWriter();
          let reentered = false;
          Object.defineProperty(Error.prototype, 'overloaded', {
            configurable: true,
            get() {
              if (!reentered) {
                reentered = true;
                writer.abort('inner abort');
              }
              return false;
            },
          });
          try {
            let rejected = false;
            try {
              await writer.write(new Uint8Array([1, 2]));
            } catch {
              rejected = true;
            }
            if (!rejected || !reentered) {
              throw new Error('expected write rejection after reentrant abort');
            }
          } finally {
            delete Error.prototype.overloaded;
          }
        })
      )js"_kj,
          "writable-sync-error-reentry.js"_kj);
      auto fn = KJ_ASSERT_NONNULL(script.runAndReturn(js).tryCast<jsg::JsFunction>());
      return env.context.awaitJs(js, js.toPromise(fn.call(js, js.undefined(), streamVal)))
          .ignoreResult();
    });
    KJ_EXPECT(abortCount == 1, queuedPath, abortCount);
  }
}

KJ_TEST("WritableStreamInternalController doAbort handles reentrant abort") {
  TestFixture testFixture({.excludedFromAllAutogates = kj::arr(util::AutogateKey::TS_WEB_STREAMS)});
  uint abortCount = 0;
  testFixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto& js = env.js;
    auto stream = js.alloc<WritableStream>(
        env.context, kj::heap<SyncThrowingAbortCountingSink>(abortCount), kj::none);
    auto& handler = KJ_ASSERT_NONNULL(js.tryGetTypeHandler<jsg::Ref<WritableStream>>());
    auto streamVal = jsg::JsValue(handler.wrap(js, stream.addRef()));
    auto script = jsg::NonModuleScript::compile(js, R"js(
      (async (stream) => {
        const writer = stream.getWriter();
        let reentered = false;
        await writer.abort({
          get overloaded() {
            if (!reentered) {
              reentered = true;
              writer.abort('nested');
            }
            return false;
          },
        });
        if (!reentered) throw new Error('expected getter reentry');
      })
    )js"_kj,
        "writable-abort-reentry.js"_kj);
    auto fn = KJ_ASSERT_NONNULL(script.runAndReturn(js).tryCast<jsg::JsFunction>());
    return env.context.awaitJs(js, js.toPromise(fn.call(js, js.undefined(), streamVal)))
        .ignoreResult();
  });
  KJ_EXPECT(abortCount == 1, abortCount);
}

}  // namespace
}  // namespace workerd::api

// NOLINTEND(workerd-legacy-stream-alloc)
