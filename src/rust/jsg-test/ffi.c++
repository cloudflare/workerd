// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#include "ffi.h"

#include "cpp-interop.h"

#include <workerd/io/features.h>
#include <workerd/io/worker-interface.capnp.h>
#include <workerd/jsg/async-context.h>
#include <workerd/jsg/ser.h>
#include <workerd/jsg/setup.h>
#include <workerd/jsg/snapshot.h>
#include <workerd/jsg/util.h>
#include <workerd/rust/jsg-test/lib.rs.h>
#include <workerd/rust/jsg/ffi-inl.h>
#include <workerd/rust/jsg/ffi.h>
#include <workerd/rust/jsg/lib.rs.h>
#include <workerd/rust/jsg/v8.rs.h>
#include <workerd/util/autogate.h>

#include <cppgc/common.h>
#include <v8-cppgc.h>
#include <v8.h>

#include <capnp/message.h>
#include <kj/common.h>
#include <kj/exception.h>
#include <kj/map.h>

using namespace kj_rs;

namespace {
// Enable predictable mode so RequestGarbageCollectionForTesting actually triggers GC.
// Without this, V8 may defer or skip the requested collection.
bool initPredictableMode = (workerd::setPredictableModeForTest(), true);
}  // namespace

namespace workerd {

struct TestContext: public jsg::Object, public jsg::ContextGlobal {
  JSG_RESOURCE_TYPE(TestContext) {}
};
JSG_DECLARE_ISOLATE_TYPE(TestIsolate,
    TestContext,
    cpp_interop_test::TestCppGreeter,
    cpp_interop_test::TestCppBase,
    cpp_interop_test::TestCppDerived,
    cpp_interop_test::TestCppHolder,
    cpp_interop_test::TestCppFinisher,
    cpp_interop_test::TestCppGetter,
    cpp_interop_test::ParityCppProbe,
    cpp_interop_test::ParityName,
    cpp_interop_test::ParityFields,
    cpp_interop_test::ParityCallbackHolder,
    jsg::TypeWrapperExtension<rust::jsg_cpp::RustResourceWrapper>);

namespace rust::jsg_test {

namespace {
// Constructed during static initialization so that V8 starts up on the main thread, before the
// Rust test harness spawns any test thread, and is torn down on that same thread at exit. On
// Linux x86-64 V8 protects JIT memory, such as the WebAssembly code pointer table, with a memory
// protection key that it allocates as the platform is created. Only the allocating thread gets
// access to the key, and threads inherit their access from the thread that creates them, so V8
// must start before any thread that will use it. `--allow-natives-syntax` lets tests optimize
// functions on demand to reach fast callbacks, and `--js-immutable-arraybuffer`, which V8 stages
// and workerd does not set, lets tests make immutable buffers, which C++ JSG handles.
::workerd::jsg::V8System v8System({"--allow-natives-syntax", "--js-immutable-arraybuffer"});
}  // namespace

TestHarness::TestHarness(
    ::workerd::jsg::V8StackScope&, ::rust::Slice<const uint8_t> flags, FastApi fastApi)
    : isolate(kj::heap<TestIsolate>(v8System, kj::heap<::workerd::jsg::IsolateObserver>())),
      locker(isolate->getIsolate()),
      isolateScope(isolate->getIsolate()),
      realm(::workerd::rust::jsg::realm_create(isolate->getIsolate(), flags)) {
  if (fastApi == FastApi::Enabled) {
    isolate->setFastApiEnabledForTest();
  }

  KJ_REQUIRE(
      flags.size() % sizeof(capnp::word) == 0, "flags size must be a multiple of the word size");
  auto words = kj::heapArray<capnp::word>(flags.size() / sizeof(capnp::word));
  words.asBytes().copyFrom(kj::arrayPtr(flags.data(), flags.size()));
  // A canonical message is a single segment with no segment table.
  kj::ArrayPtr<const capnp::word> segments[1] = {words};
  capnp::SegmentArrayMessageReader reader(segments);
  isolate->runInLockScope([&](TestIsolate::Lock& lock) {
    configureJsgIsolate(lock, reader.getRoot<CompatibilityFlags>());
  });
}

kj::Own<TestHarness> create_test_harness(::rust::Slice<const uint8_t> flags, FastApi fast_api) {
  return ::workerd::jsg::runInV8Stack([flags, fast_api](::workerd::jsg::V8StackScope& stackScope) {
    return kj::heap<TestHarness>(stackScope, flags, fast_api);
  });
}

// Stands in for the per-isolate bootstrap's modules, as the exports of loaded modules.
class TestBootstrapModules final: public ::workerd::jsg::BootstrapModules {
 public:
  kj::Maybe<::workerd::jsg::JsValue> tryGetLoadedExports(
      ::workerd::jsg::Lock& js, kj::StringPtr specifier) override {
    KJ_IF_SOME(exports, modules.find(specifier)) {
      return ::workerd::jsg::JsValue(exports.Get(js.v8Isolate));
    }
    return kj::none;
  }

  kj::HashMap<kj::String, v8::Global<v8::Value>> modules;
};

EvalContext::EvalContext(v8::Isolate* isolate, v8::Local<v8::Context> context)
    : v8Isolate(isolate),
      v8Context(isolate, context) {}

EvalContext::~EvalContext() noexcept(false) {
  if (bootstrapModules != kj::none) {
    ::workerd::jsg::setAlignedPointerInEmbedderData(
        v8Context.Get(v8Isolate), ::workerd::jsg::ContextPointerSlot::BOOTSTRAP_STATE, nullptr);
  }
}

void EvalContext::set_global(::rust::Str name, ::workerd::rust::jsg::Local value) const {
  auto ctx = v8Context.Get(v8Isolate);
  auto key = ::workerd::jsg::check(v8::String::NewFromUtf8(
      v8Isolate, name.data(), v8::NewStringType::kNormal, static_cast<int>(name.size())));
  auto v8Value = ::workerd::rust::jsg::local_from_ffi<v8::Value>(kj::mv(value));
  ::workerd::jsg::check(ctx->Global()->Set(ctx, key, v8Value));
}

void EvalContext::set_bootstrap_module(
    ::rust::Str specifier, ::workerd::rust::jsg::Local exports) const {
  if (bootstrapModules == kj::none) {
    auto& created = bootstrapModules.emplace(kj::heap<TestBootstrapModules>());
    ::workerd::jsg::setAlignedPointerInEmbedderData(v8Context.Get(v8Isolate),
        ::workerd::jsg::ContextPointerSlot::BOOTSTRAP_STATE,
        static_cast<::workerd::jsg::BootstrapModules*>(created.get()));
  }
  auto& modules = KJ_ASSERT_NONNULL(bootstrapModules)->modules;
  v8::Global<v8::Value> handle(
      v8Isolate, ::workerd::rust::jsg::local_from_ffi<v8::Value>(kj::mv(exports)));
  modules.upsert(kj::str(specifier), kj::mv(handle),
      [](v8::Global<v8::Value>& existing, v8::Global<v8::Value>&& replacement) {
    existing = kj::mv(replacement);
  });
}

namespace {
EvalResult runScript(
    v8::Isolate* v8Isolate, v8::Local<v8::Context> ctx, v8::Local<v8::Script> script) {
  // NOLINTNEXTLINE(custom-raw-v8-trycatch): test harness: only returns what was thrown.
  v8::TryCatch catcher(v8Isolate);

  v8::MaybeLocal<v8::Value> value = script->Run(ctx);
  bool success = !value.IsEmpty();
  if (!success && catcher.HasCaught()) {
    value = catcher.Exception();
  }

  return EvalResult{
    .success = success,
    .value = ::workerd::rust::jsg::maybe_local_to_ffi(value),
  };
}
}  // namespace

EvalResult EvalContext::eval(::rust::Str code, kj::Maybe<::rust::Str> maybeResourceName) const {
  // Entered again so the code can be evaluated while another isolate is entered.
  v8::Isolate::Scope isolateScope(v8Isolate);
  v8::Local<v8::Context> ctx = v8Context.Get(v8Isolate);
  v8::Context::Scope contextScope(ctx);

  v8::Local<v8::String> source = ::workerd::jsg::check(v8::String::NewFromUtf8(
      v8Isolate, code.data(), v8::NewStringType::kNormal, static_cast<int>(code.size())));

  v8::Local<v8::Script> script;
  KJ_IF_SOME(resourceName, maybeResourceName) {
    auto resourceNameStr = ::workerd::jsg::check(v8::String::NewFromUtf8(v8Isolate,
        resourceName.data(), v8::NewStringType::kNormal, static_cast<int>(resourceName.size())));
    v8::ScriptOrigin origin(resourceNameStr);
    v8::ScriptCompiler::Source scriptSource(source, origin);
    script = ::workerd::jsg::check(v8::ScriptCompiler::Compile(ctx, &scriptSource));
  } else {
    script = ::workerd::jsg::check(v8::Script::Compile(ctx, source));
  }

  return runScript(v8Isolate, ctx, script);
}

EvalResult EvalContext::eval_with_caught_exception(::rust::Str code) const {
  v8::Isolate::Scope isolateScope(v8Isolate);
  v8::Local<v8::Context> ctx = v8Context.Get(v8Isolate);
  v8::Context::Scope contextScope(ctx);

  // NOLINTNEXTLINE(custom-raw-v8-trycatch): holds what it caught, for a test.
  v8::TryCatch catcher(v8Isolate);
  auto thrower = ::workerd::jsg::check(
      v8::Script::Compile(ctx, v8::String::NewFromUtf8Literal(v8Isolate, "throw new Error()")));
  KJ_ASSERT(thrower->Run(ctx).IsEmpty());
  KJ_ASSERT(catcher.HasCaught());

  v8::Local<v8::String> source = ::workerd::jsg::check(v8::String::NewFromUtf8(
      v8Isolate, code.data(), v8::NewStringType::kNormal, static_cast<int>(code.size())));
  auto script = ::workerd::jsg::check(v8::Script::Compile(ctx, source));
  v8::MaybeLocal<v8::Value> value = script->Run(ctx);
  return EvalResult{
    .success = !value.IsEmpty(),
    .value = ::workerd::rust::jsg::maybe_local_to_ffi(value),
  };
}

namespace {
// Keeps the callbacks of the builtin modules Rust registers.
struct RecordingModuleRegistry final: public ::workerd::rust::jsg::ModuleRegistry {
  ~RecordingModuleRegistry() noexcept override = default;

  void addBuiltinModule(::rust::Str specifier,
      ::workerd::rust::jsg::ModuleCallback callback,
      ::workerd::rust::jsg::ModuleDescribeCallback,
      ::workerd::rust::jsg::ModuleType) override {
    modules.insert(kj::str(specifier), callback);
  }

  kj::HashMap<kj::String, ::workerd::rust::jsg::ModuleCallback> modules;
};
}  // namespace

EvalResult EvalContext::call_builtin_module(
    ::rust::Fn<void(::workerd::rust::jsg::ModuleRegistry&)> registerModules,
    ::rust::Str specifier) const {
  RecordingModuleRegistry registry;
  registerModules(registry);
  auto name = kj::str(specifier);
  auto& callback = KJ_REQUIRE_NONNULL(registry.modules.find(name), "no such builtin module", name);

  v8::Isolate::Scope isolateScope(v8Isolate);
  v8::Context::Scope contextScope(v8Context.Get(v8Isolate));
  // NOLINTNEXTLINE(custom-raw-v8-trycatch): test harness: only returns what was thrown.
  v8::TryCatch catcher(v8Isolate);
  auto value = ::workerd::rust::jsg::maybe_local_from_ffi<v8::Value>(callback(v8Isolate));
  bool success = !value.IsEmpty();
  if (!success && catcher.HasCaught()) {
    value = catcher.Exception();
  }
  return EvalResult{
    .success = success,
    .value = ::workerd::rust::jsg::maybe_local_to_ffi(value),
  };
}

namespace {
// Describes the types Rust registers, as the RTTI encoder does.
struct DescribingModuleRegistry final: public ::workerd::rust::jsg::ModuleRegistry {
  explicit DescribingModuleRegistry(::rust::Box<::workerd::rust::jsg::RttiContext> types)
      : types(kj::mv(types)) {}
  ~DescribingModuleRegistry() noexcept override = default;

  void addBuiltinModule(::rust::Str,
      ::workerd::rust::jsg::ModuleCallback,
      ::workerd::rust::jsg::ModuleDescribeCallback,
      ::workerd::rust::jsg::ModuleType) override {}

  void addType(::workerd::rust::jsg::TypeDescribeCallback describe) override {
    describe(*types);
  }

  ::rust::Box<::workerd::rust::jsg::RttiContext> types;
};
}  // namespace

::rust::Vec<uint8_t> describe_registered_types(::rust::Slice<const uint8_t> flags,
    ::rust::Fn<void(::workerd::rust::jsg::ModuleRegistry&)> registerTypes) {
  DescribingModuleRegistry registry(::workerd::rust::jsg::new_rtti_context(flags));
  registerTypes(registry);
  return registry.types->encode("test");
}

void TestHarness::run_in_context(
    size_t data, ::rust::Fn<void(size_t, Isolate*, EvalContext&)> callback) const {
  isolate->runInLockScope([&](TestIsolate::Lock& lock) {
    auto context = lock.newContext<TestContext>();
    v8::Local<v8::Context> v8Context = context.getHandle(lock.v8Isolate);
    v8::Context::Scope contextScope(v8Context);

    EvalContext evalContext(lock.v8Isolate, v8Context);
    callback(data, lock.v8Isolate, evalContext);
  });
}

::rust::String snapshot_round_trip(::rust::Slice<const uint8_t> flags,
    size_t topLevelData,
    ::rust::Fn<void(size_t, Isolate*, EvalContext&)> topLevel,
    size_t restoredData,
    ::rust::Fn<void(size_t, Isolate*, EvalContext&)> restored) {
  using ::workerd::jsg::IsolateBase;
  return ::workerd::jsg::runInV8Stack([&](::workerd::jsg::V8StackScope&) -> ::rust::String {
    kj::Own<::workerd::jsg::SnapshotArtifact> artifact;
    {
      // As Worker::Worker does in the zygote: the serializer callbacks are registered with the
      // context, the top level runs, and the context handle and the Rust realm's templates are
      // handed to createSnapshotBlob().
      auto zygote = kj::heap<TestIsolate>(v8System, ::workerd::jsg::newIsolateGroup(), nullptr,
          kj::heap<::workerd::jsg::IsolateObserver>(),
          ::workerd::jsg::defaultExternalStringAllocator(), v8::Isolate::CreateParams{}, true,
          ::workerd::jsg::SnapshotConfig(::workerd::jsg::MutableSnapshot{
            .artifact = kj::atomicRefcounted<::workerd::jsg::SnapshotArtifact>()}));
      kj::Maybe<kj::Exception> failure;
      zygote->runInLockScope([&](TestIsolate::Lock& lock) {
        auto realm = ::workerd::rust::jsg::realm_create(lock.v8Isolate, flags);
        ::workerd::jsg::WrappablesSerializeMetadata metadata;
        uint32_t unexpectedFieldsCount = 0;
        auto& isolateBase = IsolateBase::from(lock.v8Isolate);
        failure = kj::runCatchingExceptions([&] {
          v8::Global<v8::Context> contextHandle;
          lock.withinHandleScope([&] {
            auto jsContext = lock.newContext<TestContext>();
            auto context = jsContext.getHandle(lock);
            v8::Context::Scope contextScope(context);
            isolateBase.setSnapshotDefaultContext(context, &unexpectedFieldsCount, &metadata);
            {
              EvalContext evalContext(lock.v8Isolate, context);
              topLevel(topLevelData, lock.v8Isolate, evalContext);
            }
            isolateBase.settleFinalizationRegistriesForSnapshot(lock);
            contextHandle = jsContext.extractContextGlobalForSnapshot();
          });
          auto rustTemplates =
              ::workerd::rust::jsg::pinResourceTemplatesIntoSnapshot(lock.v8Isolate);
          isolateBase.createSnapshotBlob(
              kj::mv(contextHandle), kj::mv(rustTemplates), &unexpectedFieldsCount, &metadata);
        });
      });
      KJ_IF_SOME(e, failure) {
        return ::rust::String(e.getDescription().cStr());
      }
      artifact = zygote->extractSnapshotArtifact();
    }

    auto isolate = kj::heap<TestIsolate>(v8System, ::workerd::jsg::newIsolateGroup(), nullptr,
        kj::heap<::workerd::jsg::IsolateObserver>(),
        ::workerd::jsg::defaultExternalStringAllocator(), v8::Isolate::CreateParams{}, true,
        ::workerd::jsg::SnapshotConfig(
            ::workerd::jsg::FinalizedSnapshot{.artifact = artifact->addRef()}));
    isolate->runInLockScope([&](TestIsolate::Lock& lock) {
      // As Worker::Isolate does: the realm takes the snapshot's templates before anything wraps
      // a Rust resource.
      auto realm = ::workerd::rust::jsg::realm_create(lock.v8Isolate, flags);
      ::workerd::rust::jsg::restoreResourceTemplatesFromSnapshot(lock.v8Isolate);
      lock.withinHandleScope([&] {
        auto jsContext = lock.newContext<TestContext>();
        auto context = jsContext.getHandle(lock);
        v8::Context::Scope contextScope(context);
        EvalContext evalContext(lock.v8Isolate, context);
        restored(restoredData, lock.v8Isolate, evalContext);
      });
    });
    return ::rust::String();
  });
}

void TestHarness::drop_realm_then_gc(size_t data, ::rust::Fn<void(size_t)> callback) const {
  isolate->runInLockScope([&](TestIsolate::Lock& lock) {
    realm = kj::none;
    callback(data);
    request_gc(lock.v8Isolate, GcType::Full);
  });
}

void TestHarness::take_realm_templates() const {
  isolate->runInLockScope([&](TestIsolate::Lock& lock) {
    for (auto& entry:
        ::workerd::rust::jsg::realm_take_resource_templates(*KJ_ASSERT_NONNULL(realm))) {
      ::workerd::rust::jsg::global_from_ffi<v8::FunctionTemplate>(kj::mv(entry.handle)).Reset();
    }
  });
}

void terminate_and_deliver(Isolate* isolate) {
  isolate->TerminateExecution();
  // The loop's stack check delivers the termination: V8 throws the termination exception and
  // the script returns empty. No TryCatch here, so the exception stays pending for the caller.
  auto context = isolate->GetCurrentContext();
  auto source = v8::String::NewFromUtf8Literal(isolate, "(() => { for (;;) {} })()");
  auto script = v8::Script::Compile(context, source).ToLocalChecked();
  KJ_ASSERT(script->Run(context).IsEmpty());
  KJ_ASSERT(isolate->IsExecutionTerminating());
}

void request_gc(Isolate* isolate, GcType gc_type) {
  switch (gc_type) {
    case GcType::Full:
      isolate->RequestGarbageCollectionForTesting(
          v8::Isolate::GarbageCollectionType::kFullGarbageCollection);
      if (auto* cppHeap = isolate->GetCppHeap()) {
        cppHeap->CollectGarbageForTesting(cppgc::EmbedderStackState::kNoHeapPointers);
      }
      break;
    case GcType::Minor:
      isolate->RequestGarbageCollectionForTesting(
          v8::Isolate::GarbageCollectionType::kMinorGarbageCollection);
      // V8's minor GC (scavenge) only collects V8's young generation heap.
      // CppgcShim objects live on the cppgc heap, so we must also trigger
      // cppgc's young generation collection to actually reclaim them.
      if (auto* cppHeap = isolate->GetCppHeap()) {
        cppHeap->CollectGarbageInYoungGenerationForTesting(
            cppgc::EmbedderStackState::kNoHeapPointers);
      }
      break;
  }
}

void run_microtasks(Isolate* isolate) {
  isolate->PerformMicrotaskCheckpoint();
}

void run_unlocked(Isolate* isolate, size_t data, ::rust::Fn<void(size_t)> callback) {
  v8::Unlocker unlocker(isolate);
  callback(data);
}

namespace {
// Records what is logged on this thread while it lives, as kj::_::LogExpectation does for
// KJ_EXPECT_LOG.
class LogCapture final: public kj::ExceptionCallback {
 public:
  void logMessage(kj::LogSeverity severity,
      const char* file,
      int line,
      int contextDepth,
      kj::String&& text) override {
    auto entry = kj::str(severity, ": ", text);
    messages.push_back(::rust::String::lossy(entry.begin(), entry.size()));
  }

  ::rust::Vec<::rust::String> messages;
};
}  // namespace

::rust::Vec<::rust::String> capture_kj_logs(size_t data, ::rust::Fn<void(size_t)> callback) {
  // kj::_::Debug has no getter for the severity, so the lowest one that is logged is found.
  auto previous = kj::LogSeverity::DBG;
  for (auto severity: {kj::LogSeverity::INFO, kj::LogSeverity::WARNING, kj::LogSeverity::ERROR,
         kj::LogSeverity::FATAL}) {
    if (kj::_::Debug::shouldLog(severity)) {
      previous = severity;
      break;
    }
  }
  kj::_::Debug::setLogLevel(kj::LogSeverity::INFO);
  KJ_DEFER(kj::_::Debug::setLogLevel(previous));
  LogCapture capture;
  callback(data);
  return kj::mv(capture.messages);
}

void fail_with_kj_exception(::rust::Str description) {
  kj::throwFatalException(kj::Exception(kj::Exception::Type::FAILED, __FILE__, __LINE__,
      kj::heapString(description.data(), description.size())));
}

namespace {

// `description` as a kj::String, which the jsg functions take: a kj::StringPtr needs a NUL
// terminator.
kj::String descriptionString(::rust::Slice<const uint8_t> description) {
  return kj::str(kj::arrayPtr(description.data(), description.size()).asChars());
}

}  // namespace

bool cpp_is_tunneled_exception(::rust::Slice<const uint8_t> description) {
  return ::workerd::jsg::isTunneledException(descriptionString(description));
}

::rust::Vec<uint8_t> cpp_strip_remote_exception_prefix(::rust::Slice<const uint8_t> description) {
  auto string = descriptionString(description);
  ::rust::Vec<uint8_t> stripped;
  for (auto byte: ::workerd::jsg::stripRemoteExceptionPrefix(string).asBytes()) {
    stripped.push_back(byte);
  }
  return stripped;
}

bool cpp_is_exception_from_input_gate_broken(::rust::Slice<const uint8_t> description) {
  return ::workerd::jsg::isExceptionFromInputGateBroken(descriptionString(description));
}

kj::Exception cpp_add_remote_exception_prefix_if_tunneled(kj::Exception exception) {
  ::workerd::jsg::addRemoteExceptionPrefixIfTunneled(exception);
  return exception;
}

kj::Exception cpp_maybe_add_durable_object_id(
    kj::Exception exception, bool hasId, ::rust::Str durableObjectId) {
  auto idString = kj::str(kj::arrayPtr(durableObjectId.data(), durableObjectId.size()));
  kj::Maybe<kj::StringPtr> id;
  if (hasId) id = idString.asPtr();
  ::workerd::jsg::maybeAddDurableObjectId(exception, id);
  return exception;
}

::rust::String cpp_durable_object_id(kj::Exception exception) {
  KJ_IF_SOME(id, ::workerd::jsg::getDurableObjectId(exception)) {
    return ::rust::String(id.cStr(), id.size());
  }
  return ::rust::String();
}

size_t used_global_handles_size(Isolate* isolate) {
  v8::HeapStatistics stats;
  isolate->GetHeapStatistics(&stats);
  return stats.used_global_handles_size();
}

int number_of_handles(Isolate* isolate) {
  return v8::HandleScope::NumberOfHandles(isolate);
}

int64_t external_memory(Isolate* isolate) {
  return isolate->GetExternalMemory();
}

::rust::String take_heap_snapshot(Isolate* isolate) {
  kj::Vector<char> serialized;
  ::workerd::jsg::HeapSnapshotActivity activity([](auto, auto) { return true; });
  ::workerd::jsg::HeapSnapshotWriter writer([&](kj::Maybe<kj::ArrayPtr<char>> maybeChunk) {
    KJ_IF_SOME(chunk, maybeChunk) {
      serialized.addAll(chunk);
    }
    return true;
  });
  ::workerd::jsg::HeapSnapshotDeleter deleter;
  auto snapshot = kj::Own<const v8::HeapSnapshot>(
      isolate->GetHeapProfiler()->TakeHeapSnapshot(&activity, nullptr, true, true), deleter);
  snapshot->Serialize(&writer, v8::HeapSnapshot::kJSON);
  return ::rust::String(serialized.begin(), serialized.size());
}

kj::Own<TestAsyncObject> new_test_async_object() {
  return kj::heap<TestAsyncObject>();
}

void print_stack_trace_on_crash() {
  kj::printStackTraceOnCrash();
}

size_t rust_wrappable_size() {
  return sizeof(::workerd::rust::jsg::Wrappable);
}

::workerd::rust::jsg::Local create_cpp_wrapped_object(Isolate* isolate) {
  return ::workerd::rust::jsg::to_ffi(
      ::workerd::jsg::wrapOpaque(isolate->GetCurrentContext(), kj::str("a C++ value")));
}

bool cpp_wrapped_function_data_is_rust_wrappable(Isolate* isolate) {
  auto& js = ::workerd::jsg::Lock::from(isolate);
  auto context = isolate->GetCurrentContext();
  bool found = false;
  auto function = js.wrapReturningFunction(context,
      [&found](::workerd::jsg::Lock& js,
          const v8::FunctionCallbackInfo<v8::Value>& info) -> v8::Local<v8::Value> {
    auto& args = const_cast<v8::FunctionCallbackInfo<v8::Value>&>(info);
    found = ::workerd::rust::jsg::fci_get_data_wrappable(&args) != kj::none;
    return js.v8Undefined();
  });
  ::workerd::jsg::check(function->Call(context, v8::Undefined(isolate), 0, nullptr));
  return found;
}

::workerd::rust::jsg::MaybeLocal empty_maybe_local() {
  return ::workerd::rust::jsg::maybe_local_to_ffi(v8::MaybeLocal<v8::Value>());
}

bool cpp_sees_empty_maybe_local(::workerd::rust::jsg::MaybeLocal value) {
  return ::workerd::rust::jsg::maybe_local_from_ffi<v8::Value>(kj::mv(value)).IsEmpty();
}

bool cpp_serialize(
    Isolate* isolate, ::workerd::rust::jsg::Local value, ::rust::Vec<uint8_t>& result) {
  auto& js = ::workerd::jsg::Lock::from(isolate);
  try {
    ::workerd::jsg::Serializer serializer(js);
    serializer.write(js,
        ::workerd::jsg::JsValue(::workerd::rust::jsg::local_from_ffi<v8::Value>(kj::mv(value))));
    for (auto byte: serializer.release().data) {
      result.push_back(byte);
    }
    return true;
  } catch (::workerd::jsg::JsExceptionThrown&) {
    return false;
  }
}

namespace {
// Writes a marker for every function and Proxy, as an RPC ExternalHandler writes a stub for one.
class AcceptingExternalHandler final: public ::workerd::jsg::Serializer::ExternalHandler {
 public:
  void serializeFunction(::workerd::jsg::Lock& js,
      ::workerd::jsg::Serializer& serializer,
      v8::Local<v8::Function> func) override {
    serializer.writeRawUint32(MARKER);
  }
  void serializeProxy(::workerd::jsg::Lock& js,
      ::workerd::jsg::Serializer& serializer,
      v8::Local<v8::Proxy> proxy) override {
    serializer.writeRawUint32(MARKER);
  }

 private:
  static constexpr uint32_t MARKER = 0xe7e7;
};
}  // namespace

bool cpp_serialize_with_external_handler(
    Isolate* isolate, ::workerd::rust::jsg::Local value, ::rust::Vec<uint8_t>& result) {
  auto& js = ::workerd::jsg::Lock::from(isolate);
  try {
    AcceptingExternalHandler handler;
    ::workerd::jsg::Serializer serializer(js, {.externalHandler = handler});
    serializer.write(js,
        ::workerd::jsg::JsValue(::workerd::rust::jsg::local_from_ffi<v8::Value>(kj::mv(value))));
    for (auto byte: serializer.release().data) {
      result.push_back(byte);
    }
    return true;
  } catch (::workerd::jsg::JsExceptionThrown&) {
    return false;
  }
}

::rust::Vec<uint32_t> cpp_reserved_serialization_tags() {
  using Tag = ::workerd::rpc::SerializationTag;
  static_assert(::workerd::jsg::SERIALIZATION_TAG_JS_SERIALIZABLE ==
      static_cast<uint32_t>(Tag::JS_SERIALIZABLE));
  static_assert(::workerd::jsg::SERIALIZATION_TAG_DOM_EXCEPTION_V3 ==
      static_cast<uint32_t>(Tag::DOM_EXCEPTION_V3));
  static_assert(::workerd::jsg::SERIALIZATION_TAG_QUOTA_EXCEEDED_ERROR ==
      static_cast<uint32_t>(Tag::QUOTA_EXCEEDED_ERROR));
  ::rust::Vec<uint32_t> tags;
  for (auto tag: {Tag::INVALID, Tag::NATIVE_ERROR, Tag::JS_SERIALIZABLE, Tag::DOM_EXCEPTION_V3,
         Tag::QUOTA_EXCEEDED_ERROR}) {
    tags.push_back(static_cast<uint32_t>(tag));
  }
  return tags;
}

::workerd::rust::jsg::MaybeLocal cpp_deserialize(
    Isolate* isolate, ::rust::Slice<const uint8_t> data) {
  auto& js = ::workerd::jsg::Lock::from(isolate);
  try {
    JSG_TRY(js) {
      ::workerd::jsg::Deserializer deserializer(js, kj::arrayPtr(data.data(), data.size()));
      v8::Local<v8::Value> result = deserializer.readValue(js);
      return ::workerd::rust::jsg::maybe_local_to_ffi(v8::MaybeLocal<v8::Value>(result));
    }
    JSG_CATCH(exception) {
      // Throws a KJ exception as a JSG method's glue does, such as the DataCloneError that
      // readValue() throws once V8's reader has returned.
      js.throwException(kj::mv(exception));
    }
  } catch (::workerd::jsg::JsExceptionThrown&) {
    return ::workerd::rust::jsg::maybe_local_to_ffi(v8::MaybeLocal<v8::Value>());
  }
}

bool cpp_exception_to_kj(Isolate* isolate, ::workerd::rust::jsg::Local value) {
  auto& js = ::workerd::jsg::Lock::from(isolate);
  auto handle = ::workerd::rust::jsg::local_from_ffi<v8::Value>(kj::mv(value));
  try {
    kj::throwFatalException(js.exceptionToKj(::workerd::jsg::JsValue(handle)));
  } catch (::workerd::jsg::JsExceptionThrown&) {
    return false;
  }
}

::workerd::rust::jsg::MaybeLocal cpp_tunnel_exception(
    Isolate* isolate, ::workerd::rust::jsg::Local exception) {
  auto& js = ::workerd::jsg::Lock::from(isolate);
  try {
    auto tunneled = js.exceptionToKj(::workerd::jsg::JsValue(
        ::workerd::rust::jsg::local_from_ffi<v8::Value>(kj::mv(exception))));
    v8::Local<v8::Value> result = js.exceptionToJsValue(kj::mv(tunneled)).getHandle(js);
    return ::workerd::rust::jsg::maybe_local_to_ffi(v8::MaybeLocal<v8::Value>(result));
  } catch (::workerd::jsg::JsExceptionThrown&) {
    return ::workerd::rust::jsg::maybe_local_to_ffi(v8::MaybeLocal<v8::Value>());
  }
}

::workerd::rust::jsg::Local private_symbol(Isolate* isolate, ::rust::Str name) {
  auto& js = ::workerd::jsg::Lock::from(isolate);
  // A template's property may be a private symbol, which reading it gives as a symbol value.
  v8::Local<v8::String> slot = js.strIntern("key"_kj);
  auto holder = v8::ObjectTemplate::New(isolate);
  holder->Set(slot,
      v8::Private::ForApi(isolate, js.str(kj::ArrayPtr<const char>(name.data(), name.size()))));
  auto context = js.v8Context();
  v8::Local<v8::Value> key = ::workerd::jsg::check(
      ::workerd::jsg::check(holder->NewInstance(context))->Get(context, slot));
  return ::workerd::rust::jsg::to_ffi(kj::mv(key));
}

void set_javascript_execution_disallowed(Isolate* isolate, bool disallowed) {
  ::workerd::jsg::Lock::from(isolate).setDisallowJavascriptExecution(disallowed);
}

void set_allow_eval(Isolate* isolate, bool allow) {
  ::workerd::jsg::Lock::from(isolate).setAllowEval(allow);
}

::workerd::rust::jsg::Local wasm_module_object_from_compiled_module(
    Isolate* isolate, kj::Own<::workerd::rust::jsg::CompiledWasmModule> module) {
  return ::workerd::rust::jsg::to_ffi(
      ::workerd::jsg::check(v8::WasmModuleObject::FromCompiledModule(isolate, *module)));
}

bool isolates_share_group(Isolate* a, Isolate* b) {
  return a->GetGroup() == b->GetGroup();
}

void set_autogates_for_test(::rust::Slice<const ::rust::Str> names) {
  auto owned = KJ_MAP(name, names) { return kj::str(name); };
  auto ptrs = KJ_MAP(name, owned) -> kj::StringPtr { return name; };
  util::Autogate::initAutogateNamesForTest(ptrs.asPtr(), util::IgnoreAllAutogatesEnv::YES);
}

void deinit_autogates_for_test() {
  util::Autogate::deinitAutogate();
}

void hold_across_gc(Isolate* isolate,
    ::rust::Fn<::workerd::rust::jsg::MaybeLocal(Isolate*)> create,
    ::rust::Fn<void(Isolate*, ::workerd::rust::jsg::Local)> check) {
  v8::Global<v8::Value> held;
  {
    v8::HandleScope scope(isolate);
    v8::Local<v8::Value> value;
    KJ_ASSERT(
        ::workerd::rust::jsg::maybe_local_from_ffi<v8::Value>(create(isolate)).ToLocal(&value));
    held.Reset(isolate, value);
  }
  request_gc(isolate, GcType::Full);
  {
    v8::HandleScope scope(isolate);
    check(isolate, ::workerd::rust::jsg::to_ffi(held.Get(isolate)));
  }
  held.Reset();
  request_gc(isolate, GcType::Full);
}

namespace {
// The storage key of the async context frames the tests create, like the key of one
// AsyncLocalStorage.
const kj::Arc<::workerd::jsg::AsyncContextFrame::StorageKey>& testStorageKey() {
  static const auto key = kj::arc<::workerd::jsg::AsyncContextFrame::StorageKey>();
  return key;
}
}  // namespace

void run_in_async_context(Isolate* isolate,
    ::workerd::rust::jsg::Local value,
    size_t data,
    ::rust::Fn<void(size_t)> callback) {
  auto& js = ::workerd::jsg::Lock::from(isolate);
  ::workerd::jsg::AsyncContextFrame::StorageScope scope(js, testStorageKey().addRef(),
      js.v8Ref(::workerd::rust::jsg::local_from_ffi<v8::Value>(kj::mv(value))));
  callback(data);
}

::workerd::rust::jsg::MaybeLocal async_context_value(Isolate* isolate) {
  KJ_IF_SOME(frame, ::workerd::jsg::AsyncContextFrame::current(isolate)) {
    KJ_IF_SOME(value, frame.get(*testStorageKey())) {
      return ::workerd::rust::jsg::maybe_local_to_ffi(
          v8::MaybeLocal<v8::Value>(value.getHandle(isolate)));
    }
  }
  return ::workerd::rust::jsg::maybe_local_to_ffi(v8::MaybeLocal<v8::Value>());
}

bool cpp_sees_root_frame(Isolate* isolate) {
  return ::workerd::jsg::AsyncContextFrame::current(isolate) == kj::none;
}

void set_array_buffer_detach_key(
    ::workerd::rust::jsg::Local buffer, ::workerd::rust::jsg::Local key) {
  ::workerd::rust::jsg::local_from_ffi<v8::ArrayBuffer>(kj::mv(buffer))
      ->SetDetachKey(::workerd::rust::jsg::local_from_ffi<v8::Value>(kj::mv(key)));
}

}  // namespace rust::jsg_test

}  // namespace workerd
