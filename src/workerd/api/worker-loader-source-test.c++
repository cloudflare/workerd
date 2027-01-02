// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0
//
// Tests of how WorkerLoader::get() hands the DynamicWorkerSource that getCode() describes to the
// runtime that loads the Worker.

#include <workerd/api/http.h>
#include <workerd/api/worker-loader.h>
#include <workerd/io/bundle-fs.h>
#include <workerd/io/io-context.h>
#include <workerd/jsg/jsg.h>
#include <workerd/tests/test-fixture.h>

#include <kj/test.h>
#include <kj/thread.h>

namespace workerd::api {
namespace {

// Records its destruction. WorkerLoader makes it the loaded Worker's global outbound, so it lives
// exactly as long as the DynamicWorkerSource that holds it.
class TrackedChannel final: public IoChannelFactory::SubrequestChannel {
 public:
  explicit TrackedChannel(bool& destroyed): destroyed(destroyed) {}
  ~TrackedChannel() noexcept(false) {
    destroyed = true;
  }

  kj::Own<WorkerInterface> startRequest(IoChannelFactory::SubrequestMetadata) override {
    KJ_UNREACHABLE;
  }
  void requireAllowsTransfer() override {}
  kj::OneOf<kj::Array<byte>, kj::Promise<kj::Array<byte>>> getTokenMaybeSync(
      IoChannelFactory::ChannelTokenUsage) override {
    KJ_UNREACHABLE;
  }

 private:
  bool& destroyed;
};

class NeverUsedStubChannel final: public WorkerStubChannel {
 public:
  kj::Rc<IoChannelFactory::SubrequestChannel> getEntrypointResolved(
      kj::Maybe<kj::String>, Frankenvalue, kj::Maybe<ResourceLimits>) override {
    KJ_UNREACHABLE;
  }
  kj::Rc<IoChannelFactory::ActorClassChannel> getActorClassResolved(
      kj::Maybe<kj::String>, Frankenvalue, kj::Maybe<ResourceLimits>) override {
    KJ_UNREACHABLE;
  }
};

// What the loader channel factory shares with the test.
struct LoaderState {
  bool channelDestroyed = false;
  kj::Maybe<kj::Function<kj::Promise<DynamicWorkerSource>()>> fetchSource;
};

// Keeps the source callback that WorkerLoader::get() passes to loadIsolate(), so the test can
// call it as the runtime would when it first needs the Worker.
struct LoaderChannelFactory final: public TestFixture::DummyIoChannelFactory {
  LoaderChannelFactory(TimerChannel& timer, LoaderState& state)
      : DummyIoChannelFactory(timer),
        state(state) {}

  kj::Rc<SubrequestChannel> getSubrequestChannelResolved(
      uint channel, kj::Maybe<Frankenvalue>, kj::Maybe<VersionRequest>, Persistent) override {
    KJ_ASSERT(channel == IoContext::NULL_CLIENT_CHANNEL);
    return kj::rc<TrackedChannel>(state.channelDestroyed);
  }

  kj::Own<WorkerStubChannel> loadIsolate(uint,
      kj::Maybe<kj::String>,
      kj::Function<kj::Promise<DynamicWorkerSource>()> fetchSource) override {
    state.fetchSource = kj::mv(fetchSource);
    return kj::refcounted<NeverUsedStubChannel>();
  }

  LoaderState& state;
};

WorkerLoader::WorkerCode makeWorkerCode() {
  auto modules = kj::heapArrayBuilder<jsg::Dict<
      kj::OneOf<jsg::V8Ref<v8::WasmModuleObject>, WorkerLoader::Module, kj::String>>::Field>(1);
  modules.add(kj::str("main.js"), kj::str("export default {}"));
  return {
    .compatibilityDate = kj::str("2024-01-01"),
    .mainModule = kj::str("main.js"),
    .modules = {.fields = modules.finish()},
  };
}

KJ_TEST("WorkerLoader::get() hands the source to KJ in the microtask that converts it") {
  // A limit can terminate execution between two microtasks, discarding the rest of the queue. The
  // microtask that converts the WorkerCode into a DynamicWorkerSource must also hand the source to
  // the KJ promise returned to the runtime. Were the handoff left to another microtask, it would
  // be discarded: the runtime's wait would never settle, and the source, with the KJ channels it
  // holds, would stay parked in the V8 heap.
  LoaderState state;
  TestFixture fixture(TestFixture::SetupParams{
    .ioChannelFactory = kj::Function<kj::Rc<IoChannelFactory>(TimerChannel&)>(
        [&state](TimerChannel& timer) -> kj::Rc<IoChannelFactory> {
    return kj::rc<LoaderChannelFactory>(timer, state);
  }),
  });
  auto request = fixture.newIncomingRequest();
  auto& context = request->getContext();

  context
      .run([&](Worker::Lock& lock) {
    auto& js = jsg::Lock::from(lock.getIsolate());
    auto loader = js.alloc<WorkerLoader>(0, CompatibilityDateValidation::CODE_VERSION);
    loader->get(
        js, kj::none, jsg::Function<jsg::Promise<WorkerLoader::WorkerCode>()>([](jsg::Lock& js) {
      // Terminates execution in the second round of microtasks: after the microtask that the
      // WorkerCode's resolution schedules, and before any microtask that one schedules in turn.
      js.resolvedPromise().then(js, [](jsg::Lock&) {}).then(js, [](jsg::Lock& js) {
        js.terminateExecutionNow();
      });
      return js.resolvedPromise(makeWorkerCode());
    }));
  }).wait(fixture.getWaitScope());

  auto promise = KJ_ASSERT_NONNULL(state.fetchSource)();
  fixture.pollEventLoop();
  // Were the handoff left to a discarded microtask, the wait would never settle, and the source
  // would stay in the V8 heap.
  KJ_ASSERT(promise.poll(fixture.getWaitScope()), "the termination discarded the source");
  {
    auto source = promise.wait(fixture.getWaitScope());
    KJ_EXPECT(source.globalOutbound != kj::none);
    KJ_EXPECT(!state.channelDestroyed);
  }
  KJ_EXPECT(state.channelDestroyed);

  state.fetchSource = kj::none;
  fixture.drainAndDestroy(kj::mv(request));
}

enum class WasmInput { BYTES, DIRECT, WRAPPED };

void checkWasmContentLifetime(WasmInput input) {
  constexpr kj::byte wasmBytes[] = {0, 97, 115, 109, 1, 0, 0, 0, 0, 6, 5, 'o', 'w', 'n', 'e', 'd'};
  kj::Own<void> ownContent;
  kj::Maybe<kj::Rc<Directory>> directory;
  {
    LoaderState state;
    TestFixture fixture(TestFixture::SetupParams{
      .ioChannelFactory = kj::Function<kj::Rc<IoChannelFactory>(TimerChannel&)>(
          [&state](TimerChannel& timer) -> kj::Rc<IoChannelFactory> {
      return kj::rc<LoaderChannelFactory>(timer, state);
    }),
    });
    auto request = fixture.newIncomingRequest();
    request->getContext()
        .run([&](Worker::Lock& lock) {
      auto& js = jsg::Lock::from(lock.getIsolate());
      auto loader = js.alloc<WorkerLoader>(0, CompatibilityDateValidation::CODE_VERSION);
      loader->get(js, kj::str("owned-wasm"),
          jsg::Function<jsg::Promise<WorkerLoader::WorkerCode>()>(
              [input, &wasmBytes](jsg::Lock& js) {
        auto code = makeWorkerCode();
        using Content =
            kj::OneOf<jsg::V8Ref<v8::WasmModuleObject>, WorkerLoader::Module, kj::String>;
        auto fields = kj::heapArrayBuilder<jsg::Dict<Content>::Field>(2);
        fields.add(kj::mv(code.modules.fields[0]));
        if (input == WasmInput::BYTES) {
          WorkerLoader::Module module;
          module.wasm = kj::OneOf<kj::Array<const kj::byte>, jsg::V8Ref<v8::WasmModuleObject>>(
              kj::heapArray<const kj::byte>(kj::arrayPtr(wasmBytes)));
          fields.add(kj::str("owned.wasm"), kj::mv(module));
        } else {
          jsg::Lock::AllowEvalScope allowEval(js, true);
          auto compiled = v8::WasmModuleObject::Compile(js.v8Isolate, wasmBytes).ToLocalChecked();
          auto ref = js.v8Ref(compiled);
          if (input == WasmInput::WRAPPED) {
            WorkerLoader::Module module;
            module.wasm =
                kj::OneOf<kj::Array<const kj::byte>, jsg::V8Ref<v8::WasmModuleObject>>(kj::mv(ref));
            fields.add(kj::str("owned.wasm"), kj::mv(module));
          } else {
            fields.add(kj::str("owned.wasm"), kj::mv(ref));
          }
        }
        code.modules.fields = fields.finish();
        return js.resolvedPromise(kj::mv(code));
      }));
    }).wait(fixture.getWaitScope());

    {
      auto source = KJ_ASSERT_NONNULL(state.fetchSource)().wait(fixture.getWaitScope());
      directory = getBundleDirectory(source.source);
      ownContent = kj::mv(source.ownContent);
    }
    state.fetchSource = kj::none;
    fixture.drainAndDestroy(kj::mv(request));
  }

  // The source and its parent isolate are gone; only ownContent backs the directory.
  TestFixture child;
  child.runInIoContext([&](const TestFixture::Environment& env) {
    auto item = KJ_ASSERT_NONNULL(directory)->tryOpen(env.js, kj::Path({"owned.wasm"}));
    auto& file = KJ_ASSERT_NONNULL(item).get<kj::Rc<workerd::File>>();
    kj::byte actual[sizeof(wasmBytes)]{};
    KJ_EXPECT(file->read(env.js, 0, actual) == sizeof(wasmBytes));
    KJ_EXPECT(kj::arrayPtr(actual) == kj::arrayPtr(wasmBytes));
  });
}

KJ_TEST("WorkerLoader ownContent keeps byte-input Wasm alive after parent disposal") {
  checkWasmContentLifetime(WasmInput::BYTES);
}

KJ_TEST("WorkerLoader ownContent keeps direct compiled Wasm alive after parent disposal") {
  checkWasmContentLifetime(WasmInput::DIRECT);
}

KJ_TEST("WorkerLoader ownContent keeps wrapped compiled Wasm alive after parent disposal") {
  checkWasmContentLifetime(WasmInput::WRAPPED);
}

// Dropping DynamicWorkerSource::ownContent on another thread while the parent isolate is tearing
// down (during IsolateBase::dropWrappers(), when the deferred-destruction queue is closed) must
// not touch the parent isolate. Previously, extractWasmModuleContent() left live parent-isolate
// jsg::V8Ref<v8::WasmModuleObject> handles inside code.modules in ownContent, whose destructors
// tried to enqueue deferred destruction on the shutting-down parent isolate.
void checkWasmOwnContentDropDuringParentTeardown(WasmInput input) {
  constexpr kj::byte wasmBytes[] = {0, 97, 115, 109, 1, 0, 0, 0, 0, 6, 5, 'o', 'w', 'n', 'e', 'd'};
  kj::Own<void> ownContent;
  bool hookRan = false;
  {
    LoaderState state;
    TestFixture fixture(TestFixture::SetupParams{
      .ioChannelFactory = kj::Function<kj::Rc<IoChannelFactory>(TimerChannel&)>(
          [&state](TimerChannel& timer) -> kj::Rc<IoChannelFactory> {
      return kj::rc<LoaderChannelFactory>(timer, state);
    }),
    });
    auto request = fixture.newIncomingRequest();
    request->getContext()
        .run([&](Worker::Lock& lock) {
      auto& js = jsg::Lock::from(lock.getIsolate());

      // Install a wrapped C++ object on the global so its destructor runs inside
      // IsolateBase::dropWrappers() (while queueState == DROPPING and the parent isolate is still
      // alive), and drop ownContent from a separate thread at that exact point.
      struct DropOwnContentOffThread {
        kj::Own<void>& ownContent;
        bool& hookRan;
        ~DropOwnContentOffThread() noexcept(false) {
          hookRan = true;
          kj::Thread([&ownContent = ownContent]() { ownContent = nullptr; });
        }
      };
      auto hook = js.wrapSimpleFunction(js.v8Context(),
          [dropper = kj::heap<DropOwnContentOffThread>(ownContent, hookRan)](
              jsg::Lock&, const v8::FunctionCallbackInfo<v8::Value>&) {});
      js.v8Set(js.v8Context()->Global(), "__teardownHook"_kj, hook);

      auto loader = js.alloc<WorkerLoader>(0, CompatibilityDateValidation::CODE_VERSION);
      loader->get(js, kj::str("owned-wasm"),
          jsg::Function<jsg::Promise<WorkerLoader::WorkerCode>()>(
              [input, &wasmBytes](jsg::Lock& js) {
        auto code = makeWorkerCode();
        using Content =
            kj::OneOf<jsg::V8Ref<v8::WasmModuleObject>, WorkerLoader::Module, kj::String>;
        auto fields = kj::heapArrayBuilder<jsg::Dict<Content>::Field>(2);
        fields.add(kj::mv(code.modules.fields[0]));
        jsg::Lock::AllowEvalScope allowEval(js, true);
        auto compiled = v8::WasmModuleObject::Compile(js.v8Isolate, wasmBytes).ToLocalChecked();
        auto ref = js.v8Ref(compiled);
        if (input == WasmInput::WRAPPED) {
          WorkerLoader::Module module;
          module.wasm =
              kj::OneOf<kj::Array<const kj::byte>, jsg::V8Ref<v8::WasmModuleObject>>(kj::mv(ref));
          fields.add(kj::str("owned.wasm"), kj::mv(module));
        } else {
          fields.add(kj::str("owned.wasm"), kj::mv(ref));
        }
        code.modules.fields = fields.finish();
        return js.resolvedPromise(kj::mv(code));
      }));
    }).wait(fixture.getWaitScope());

    {
      auto source = KJ_ASSERT_NONNULL(state.fetchSource)().wait(fixture.getWaitScope());
      ownContent = kj::mv(source.ownContent);
    }
    state.fetchSource = kj::none;
    fixture.drainAndDestroy(kj::mv(request));
  }
  KJ_EXPECT(hookRan);
  KJ_EXPECT(ownContent.get() == nullptr);
}

KJ_TEST("WorkerLoader ownContent drops direct Wasm off-thread during parent teardown") {
  checkWasmOwnContentDropDuringParentTeardown(WasmInput::DIRECT);
}

KJ_TEST("WorkerLoader ownContent drops wrapped Wasm off-thread during parent teardown") {
  checkWasmOwnContentDropDuringParentTeardown(WasmInput::WRAPPED);
}

}  // namespace
}  // namespace workerd::api
