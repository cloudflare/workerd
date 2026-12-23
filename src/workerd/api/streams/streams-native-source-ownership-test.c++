// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#include "internal.h"
#include "standard.h"

#include <workerd/api/js-readable-stream.h>
#include <workerd/api/js-writable-stream.h>
#include <workerd/tests/test-fixture.h>

#include <kj/sticky-flag.h>

namespace workerd::api {
namespace {

KJ_TEST("native source ownership stays flat across repeated transfers") {
  struct State {
    size_t canceled = 0;
    size_t destroyed = 0;
  } state;
  class CountingSource final: public ReadableStreamSource {
   public:
    explicit CountingSource(State& state): state(state) {}
    ~CountingSource() noexcept(false) {
      ++state.destroyed;
    }
    kj::Promise<size_t> tryRead(void*, size_t, size_t) override {
      return static_cast<size_t>(0);
    }
    kj::Maybe<uint64_t> tryGetLength(StreamEncoding) override {
      return static_cast<uint64_t>(1);
    }
    void cancel(kj::Exception) override {
      ++state.canceled;
    }

   private:
    State& state;
  };

  TestFixture fixture;
  fixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto controller =
        newReadableStreamInternalController(env.context, kj::heap<CountingSource>(state));
    for (size_t i = 0; i < 100000; ++i) {
      controller = controller->detach(env.js, false);
    }
    KJ_ASSERT(KJ_ASSERT_NONNULL(controller->tryGetLength(StreamEncoding::IDENTITY)) == 1);
    KJ_ASSERT(state.canceled == 0 && state.destroyed == 0);
    auto canceled = controller->cancel(env.js, kj::none);
    KJ_ASSERT(state.canceled == 1 && state.destroyed == 1);
    return env.context.awaitJs(env.js, kj::mv(canceled));
  });
}

KJ_TEST("native pipe read retains its source until the read is destroyed") {
  struct State {
    bool readPending = false;
    bool sourceCanceled = false;
    bool sourceDestroyed = false;
    bool destroyedDuringRead = false;
  };
  auto state = kj::rc<State>();
  class PendingReadSource final: public ReadableStreamSource {
   public:
    PendingReadSource(kj::Rc<State> state,
        kj::Promise<size_t> readPromise,
        kj::Own<kj::PromiseFulfiller<void>> destroyed)
        : state(kj::mv(state)),
          readPromise(kj::mv(readPromise)),
          destroyed(kj::mv(destroyed)) {}
    ~PendingReadSource() noexcept(false) {
      state->sourceDestroyed = true;
      state->destroyedDuringRead = state->readPending;
      destroyed->fulfill();
    }
    kj::Promise<size_t> tryRead(void* buffer, size_t minBytes, size_t maxBytes) override {
      KJ_ASSERT(minBytes <= 1 && maxBytes >= 1);
      static_cast<kj::byte*>(buffer)[0] = 1;
      state->readPending = true;
      return kj::mv(readPromise).attach(kj::defer([state = state.addRef()]() mutable {
        state->readPending = false;
      }));
    }
    void cancel(kj::Exception) override {
      state->sourceCanceled = true;
    }

   private:
    kj::Rc<State> state;
    kj::Promise<size_t> readPromise;
    kj::Own<kj::PromiseFulfiller<void>> destroyed;
  };

  capnp::MallocMessageBuilder message;
  auto flags = message.initRoot<CompatibilityFlags>();
  flags.setStreamsJavaScriptControllers(true);
  // Pipes C++ streams, so not under the @all-autogates variant's TS_WEB_STREAMS.
  TestFixture fixture({
    .featureFlags = flags.asReader(),
    .excludedFromAllAutogates = kj::arr(util::AutogateKey::TS_WEB_STREAMS),
  });
  fixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto read = kj::newPromiseAndFulfiller<size_t>();
    auto destroyed = kj::newPromiseAndFulfiller<void>();
    auto source = JsReadableStream::create(env.js, env.context,
        kj::heap<PendingReadSource>(
            state.addRef(), kj::mv(read.promise), kj::mv(destroyed.fulfiller)));
    kj::Maybe<jsg::Ref<WritableStreamDefaultController>> sinkController;
    UnderlyingSink sink;
    sink.start = [&](jsg::Lock& js, UnderlyingSink::Controller controller) {
      sinkController = controller.addRef();
      return js.resolvedPromise();
    };
    auto destination = WritableStream::constructor(env.js, kj::mv(sink), kj::none);
    JsWritableStream writable(destination.addRef());
    env.js.runMicrotasks();

    auto pipe = source.pipeTo(env.js, writable).catch_(env.js, [](jsg::Lock&, jsg::Value) {});
    KJ_ASSERT(state->readPending);
    KJ_ASSERT_NONNULL(sinkController)->error(env.js, env.js.typeError("destination failed"_kj));
    KJ_ASSERT(state->sourceCanceled);
    KJ_ASSERT(!state->destroyedDuringRead);

    read.fulfiller->fulfill(1);
    auto pipeDone = env.context.awaitJs(env.js, kj::mv(pipe));
    return destroyed.promise.then([pipeDone = kj::mv(pipeDone), state = state.addRef()]() mutable {
      KJ_ASSERT(state->sourceDestroyed && !state->readPending && !state->destroyedDuringRead);
      return kj::mv(pipeDone);
    });
  });
}

KJ_TEST("native pipe pump retains its source across controller terminal transitions") {
  struct State {
    bool emittedChunk = false;
    bool readAfterControllerTerminal = false;
    bool controllerTerminal = false;
    bool sinkEnded = false;
    bool sourceDestroyed = false;
  };

  class OneChunkSource final: public ReadableStreamSource {
   public:
    explicit OneChunkSource(State& state): state(state) {}
    ~OneChunkSource() noexcept(false) {
      state.sourceDestroyed = true;
    }

    kj::Maybe<size_t> tryReadSync(kj::ArrayPtr<kj::byte> buffer, size_t minBytes) override {
      if (!state.emittedChunk) {
        return kj::none;
      }
      if (state.controllerTerminal) {
        state.readAfterControllerTerminal = true;
      }
      return static_cast<size_t>(0);
    }

    kj::Promise<size_t> tryRead(void* buffer, size_t minBytes, size_t maxBytes) override {
      KJ_ASSERT(minBytes <= 1 && maxBytes >= 1);
      if (!state.emittedChunk) {
        state.emittedChunk = true;
        static_cast<kj::byte*>(buffer)[0] = 0x42;
        return static_cast<size_t>(1);
      }
      if (state.controllerTerminal) {
        state.readAfterControllerTerminal = true;
      }
      return static_cast<size_t>(0);
    }

   private:
    State& state;
  };

  class GatedSink final: public WritableStreamSink {
   public:
    GatedSink(State& state, kj::StickyFlag& writeStarted, kj::StickyFlag& releaseWrite)
        : state(state),
          writeStarted(writeStarted),
          releaseWrite(releaseWrite) {}

    kj::Promise<void> write(kj::ArrayPtr<const byte> buffer) override {
      KJ_ASSERT(buffer.size() == 1 && buffer[0] == 0x42);
      writeStarted.signal();
      return releaseWrite.whenSignaled();
    }

    kj::Promise<void> write(kj::ArrayPtr<const kj::ArrayPtr<const byte>>) override {
      KJ_UNREACHABLE;
    }

    kj::Promise<void> end() override {
      state.sinkEnded = true;
      return kj::READY_NOW;
    }

    void abort(kj::Exception) override {}

   private:
    State& state;
    kj::StickyFlag& writeStarted;
    kj::StickyFlag& releaseWrite;
  };

  // Free-standing coroutine so parameters live in the coroutine frame across suspension points
  // after runInIoContext()'s setup callback returns.
  auto runCase = +[](IoContext& context, State& state, kj::StickyFlag& writeStarted,
                      kj::StickyFlag& releaseWrite, bool errorController) -> kj::Promise<void> {
    auto controller = newReadableStreamInternalController(context, kj::heap<OneChunkSource>(state));
    auto sink = kj::heap<GatedSink>(state, writeStarted, releaseWrite);
    auto pipeLock = KJ_ASSERT_NONNULL(controller->tryPipeLock());
    auto pump = KJ_ASSERT_NONNULL(pipeLock->tryPumpTo(sink->getPtr(), true));

    // Wait until pumpTo() has read the first chunk and is suspended at co_await output->write().
    co_await writeStarted.whenSignaled();

    // Transition the controller out of Readable while pumpTo() is suspended on the sink write.
    // Without tryPumpTo() holding its own Rc<ReadableStreamSource>, this frees OneChunkSource
    // while pumpTo()'s coroutine frame still holds a raw Ptr to it.
    co_await context.run([&](Worker::Lock& lock) {
      jsg::Lock& js = lock;
      if (errorController) {
        pipeLock->error(js, js.typeError("source errored"_kj));
      } else {
        pipeLock->close(js);
      }
      state.controllerTerminal = true;
      KJ_ASSERT(controller->isClosedOrErrored());
      KJ_ASSERT(!state.sourceDestroyed);
    });

    // Resuming the sink write makes pumpTo() loop back and call input->tryReadSync(ptr, 1).
    releaseWrite.signal();
    co_await kj::mv(pump);
    KJ_ASSERT(state.readAfterControllerTerminal);
    KJ_ASSERT(state.sinkEnded);
    KJ_ASSERT(state.sourceDestroyed);

    co_await context.run([&](Worker::Lock& lock) {
      pipeLock = nullptr;
      controller->releasePipeLock(lock);
    });
  };

  for (bool errorController: {true, false}) {
    State state;
    kj::StickyFlag writeStarted;
    kj::StickyFlag releaseWrite;

    TestFixture fixture;
    fixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
      return runCase(env.context, state, writeStarted, releaseWrite, errorController);
    });
  }
}

}  // namespace
}  // namespace workerd::api
