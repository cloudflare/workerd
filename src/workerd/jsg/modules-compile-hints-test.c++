// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#include "jsg-test.h"

#include <workerd/jsg/modules-new.h>

#include <v8-inspector.h>

#include <kj/encoding.h>

#include <cstdint>
#include <memory>

namespace workerd::jsg::test {
namespace {

V8System v8System;
WD_STRONG_BOOL(CollectCompileHints);

struct HintsContext: public Object, public ContextGlobal {
  JSG_RESOURCE_TYPE(HintsContext) {}
};
JSG_DECLARE_ISOLATE_TYPE(HintsIsolate, HintsContext);

constexpr kj::StringPtr SOURCE = "function used() { return 42; }\n"
                                 "function unused() { return 0; }\n"
                                 "export function handler() { return used() + 1; }\n"
                                 "export const result = used();\n"_kj;

// Two modules, one importing the other, for the module registry tests.
constexpr kj::StringPtr LIB_SOURCE = "export function square(x) { return x * x; }\n"
                                     "export function cube(x) { return x * x * x; }\n"_kj;
constexpr kj::StringPtr MAIN_SOURCE = "import { square } from './lib.js';\n"
                                      "function unused() { return 0; }\n"
                                      "export function handler() { return square(3) + 1; }\n"
                                      "export const result = square(6);\n"_kj;

// V8 reports a function's start as the opening parenthesis of its parameter list.
int startPosition(kj::StringPtr source, kj::StringPtr functionName) {
  auto nameStart = KJ_ASSERT_NONNULL(source.find(kj::str(functionName, "(")));
  return static_cast<int>(nameStart + functionName.size());
}

int startPosition(kj::StringPtr functionName) {
  return startPosition(SOURCE, functionName);
}

v8::MaybeLocal<v8::Module> resolveNothing(v8::Local<v8::Context> context,
    v8::Local<v8::String> specifier,
    v8::Local<v8::FixedArray> importAttributes,
    v8::Local<v8::Module> referrer) {
  // The test module has no imports.
  return {};
}

v8::Local<v8::Object> getNamespace(jsg::Lock& js, v8::Local<v8::Module> module) {
  return check(module->GetModuleNamespace()->ToObject(js.v8Context()));
}

class HintsObserver final: public CompilationObserver {
 public:
  void onCompileHintsConsumed(
      v8::Isolate* isolate, size_t hintCount, size_t eagerFunctionCount) const override {
    ++calls;
    lastHintCount = hintCount;
    lastEagerFunctionCount = eagerFunctionCount;
    totalEagerFunctionCount += eagerFunctionCount;
  }

  void onFunctionSpansConsumed(v8::Isolate* isolate,
      size_t spanCount,
      size_t skippedFunctionCount,
      size_t skippedChars) const override {
    ++spanCalls;
    lastSpanCount = spanCount;
    lastSkippedFunctionCount = skippedFunctionCount;
    lastSkippedChars = skippedChars;
    totalSkippedFunctionCount += skippedFunctionCount;
    totalSkippedChars += skippedChars;
  }

  mutable uint calls = 0;
  mutable size_t lastHintCount = 0;
  mutable size_t lastEagerFunctionCount = 0;
  mutable size_t totalEagerFunctionCount = 0;
  mutable uint spanCalls = 0;
  mutable size_t lastSpanCount = 0;
  mutable size_t lastSkippedFunctionCount = 0;
  mutable size_t lastSkippedChars = 0;
  mutable size_t totalSkippedFunctionCount = 0;
  mutable size_t totalSkippedChars = 0;
  mutable uint cachesFound = 0;
  mutable uint cachesGenerated = 0;

  void onCompileCacheFound(v8::Isolate*) const override {
    ++cachesFound;
  }
  void onCompileCacheGenerated(v8::Isolate*) const override {
    ++cachesGenerated;
  }
};

template <typename Func>
void withContext(HintsIsolate& isolate, Func&& func) {
  isolate.runInLockScope([&](HintsIsolate::Lock& lock) {
    JSG_WITHIN_CONTEXT_SCOPE(lock, lock.newContext<HintsContext>().getHandle(lock.v8Isolate),
        [&](jsg::Lock& js) { func(js); });
  });
}

void evaluateModule(jsg::Lock& js, v8::Local<v8::Module> module) {
  jsg::Lock::ModuleEvaluationScope evalScope(js);
  check(module->Evaluate(js.v8Context()));
}

// Compiles SOURCE as a module with kProduceCompileHints, evaluates it, then calls `handler`, as a
// first request would. Returns the positions of the functions V8 compiled lazily meanwhile.
kj::Array<int> produceHints() {
  HintsIsolate isolate(v8System, newIsolateGroup(), nullptr, kj::heap<IsolateObserver>());
  kj::Array<int> result;
  withContext(isolate, [&](jsg::Lock& js) {
    constexpr bool isModule = true;
    v8::ScriptOrigin origin(
        v8StrIntern(js.v8Isolate, "producer.js"_kj), 0, 0, false, -1, {}, false, false, isModule);
    v8::ScriptCompiler::Source source(v8Str(js.v8Isolate, SOURCE), origin);
    auto module = check(v8::ScriptCompiler::CompileModule(
        js.v8Isolate, &source, v8::ScriptCompiler::kProduceCompileHints));
    // Obtained before evaluation; it keeps collecting while the module's functions run.
    auto collector = module->GetUnboundModuleScript()->GetCompileHintsCollector();
    check(module->InstantiateModule(js.v8Context(), &resolveNothing));
    evaluateModule(js, module);

    auto handler = check(
        getNamespace(js, module)->Get(js.v8Context(), v8StrIntern(js.v8Isolate, "handler"_kj)));
    check(handler.As<v8::Function>()->Call(js.v8Context(), js.v8Undefined(), 0, nullptr));

    auto positions = collector->GetCompileHints(js.v8Isolate);
    result = kj::heapArray<int>(positions.data(), positions.size());
  });
  return result;
}

kj::Array<kj::byte> produceCodeCache() {
  HintsIsolate isolate(v8System, newIsolateGroup(), nullptr, kj::heap<IsolateObserver>());
  kj::Array<kj::byte> result;
  withContext(isolate, [&](jsg::Lock& js) {
    CompilationObserver observer;
    ModuleRegistry::ModuleInfo info(js, "main.js", SOURCE.asArray(), nullptr, observer);
    std::unique_ptr<v8::ScriptCompiler::CachedData> cache(
        v8::ScriptCompiler::CreateCodeCache(info.module.getHandle(js)->GetUnboundModuleScript()));
    KJ_ASSERT(cache != nullptr);
    result = kj::heapArray<kj::byte>(cache->data, cache->length);
  });
  return result;
}

// Compiles SOURCE as a module in a fresh isolate, evaluates it, and checks that it ran.
void compileAndEvaluateModule(kj::ArrayPtr<const kj::byte> compileCache,
    kj::ArrayPtr<const int> compileHints,
    const CompilationObserver& observer) {
  HintsIsolate isolate(v8System, newIsolateGroup(), nullptr, kj::heap<IsolateObserver>());
  withContext(isolate, [&](jsg::Lock& js) {
    ModuleRegistry::ModuleInfo info(js, "main.js", SOURCE.asArray(), compileCache, observer,
        ConsumedCompileHints{.positions = compileHints});
    auto module = info.module.getHandle(js);
    check(module->InstantiateModule(js.v8Context(), &resolveNothing));
    evaluateModule(js, module);
    auto result = check(
        getNamespace(js, module)->Get(js.v8Context(), v8StrIntern(js.v8Isolate, "result"_kj)));
    KJ_EXPECT(check(result->Int32Value(js.v8Context())) == 42);
  });
}

// Adds lib.js and main.js to the context's module registry, evaluates main.js, and returns its
// namespace.
v8::Local<v8::Object> addAndEvaluateModules(jsg::Lock& js,
    const CompilationObserver& observer,
    kj::ArrayPtr<const int> libHints,
    kj::ArrayPtr<const int> mainHints) {
  auto registry = ModuleRegistryImpl<HintsIsolate_TypeWrapper>::from(js);
  auto libPath = kj::Path::parse("lib.js");
  registry->add(libPath,
      ModuleRegistry::ModuleInfo(js, "lib.js", LIB_SOURCE.asArray(), observer,
          ConsumedCompileHints{.positions = libHints}));
  auto mainPath = kj::Path::parse("main.js");
  registry->add(mainPath,
      ModuleRegistry::ModuleInfo(js, "main.js", MAIN_SOURCE.asArray(), observer,
          ConsumedCompileHints{.positions = mainHints}));

  auto module = KJ_ASSERT_NONNULL(registry->resolve(js, mainPath)).module.getHandle(js);
  instantiateModule(js, module);
  return getNamespace(js, module);
}

void callHandler(jsg::Lock& js, v8::Local<v8::Object> ns) {
  auto handler = check(ns->Get(js.v8Context(), v8StrIntern(js.v8Isolate, "handler"_kj)));
  check(handler.As<v8::Function>()->Call(js.v8Context(), js.v8Undefined(), 0, nullptr));
}

using NewRegistry = modules::ModuleRegistry;

kj::Arc<NewRegistry> newHintsRegistry() {
  const auto base = "file:///bundle/"_url;
  modules::ModuleBundle::BundleBuilder bundle(base);
  bundle.addEsmModule("./nested/../lib.js", LIB_SOURCE.asArray());
  bundle.addEsmModule("main.js", MAIN_SOURCE.asArray());
  bundle.addEsmModule("unresolved.js", SOURCE.asArray());
  bundle.addSyntheticModule("text", modules::Module::newTextModuleHandler("text"_kj.asArray()));
  modules::ModuleBundle::BuiltinBuilder builtins;
  builtins.addEsm("test:builtin"_url, SOURCE.asArray());
  return NewRegistry::Builder(base).add(bundle.finish()).add(builtins.finish()).finish();
}

template <typename Func>
void withNewRegistry(const NewRegistry& registry,
    Func&& func,
    CollectCompileHints collect = CollectCompileHints::YES,
    const CompilationObserver& observer = CompilationObserver()) {
  HintsIsolate isolate(v8System, newIsolateGroup(), nullptr, kj::heap<IsolateObserver>());
  isolate.runInLockScope([&](HintsIsolate::Lock& lock) {
    IsolateBase::from(lock.v8Isolate).setUsingNewModuleRegistry();
    if (collect) IsolateBase::from(lock.v8Isolate).enableCompileHints();
    JSG_WITHIN_CONTEXT_SCOPE(
        lock, lock.newContext<HintsContext>().getHandle(lock), [&](jsg::Lock& js) {
      auto attached = registry.attachToIsolate(js, observer);
      func(js);
    });
  });
}

v8::Local<v8::Object> resolveNewNamespace(jsg::Lock& js, kj::StringPtr name) {
  auto ns = KJ_ASSERT_NONNULL(NewRegistry::tryResolveModuleNamespace(js, name));
  return KJ_ASSERT_NONNULL(ns.tryCast<JsObject>());
}

kj::Array<int>& findHints(kj::Array<ProducedCompileHints>& hints, kj::StringPtr name) {
  for (auto& module: hints) {
    if (module.name == name) return module.functionPositions;
  }
  KJ_FAIL_ASSERT("missing hints", name);
}

KJ_TEST("the new registry consumes copied hints and prefers its shared code cache afterwards") {
  const auto base = "file:///bundle/"_url;
  for (bool ownedSource: {false, true}) {
    modules::ModuleBundle::BundleBuilder bundle(base);
    {
      auto hints = kj::arr(startPosition("handler"), startPosition("used"), -1);
      if (ownedSource) {
        bundle.addEsmModule("main.js", copyToArc(SOURCE), modules::Module::Flags::ESM, kj::none,
            ConsumedCompileHints{.positions = hints});
      } else {
        bundle.addEsmModule("main.js", SOURCE.asArray(), modules::Module::Flags::ESM,
            ConsumedCompileHints{.positions = hints});
      }
      // Lazy resolution must not retain the caller's hint storage.
      hints = nullptr;
    }
    auto registry = NewRegistry::Builder(base).add(bundle.finish()).finish();
    HintsObserver observer;
    auto evaluate = [&](jsg::Lock& js) { callHandler(js, resolveNewNamespace(js, "main.js")); };
    withNewRegistry(*registry, evaluate, CollectCompileHints::NO, observer);
    KJ_EXPECT(observer.calls == 1);
    KJ_EXPECT(observer.lastHintCount == 3);
    KJ_EXPECT(observer.lastEagerFunctionCount == 2);
    KJ_EXPECT(observer.cachesGenerated == 0);

    // A second isolate also compiles with the hints, and generates bytecode for later replicas.
    withNewRegistry(*registry, evaluate, CollectCompileHints::NO, observer);
    KJ_EXPECT(observer.calls == 2);
    KJ_EXPECT(observer.cachesGenerated == 1);

    // A third isolate consumes the bytecode generated by the hinted compilation.
    withNewRegistry(*registry, evaluate, CollectCompileHints::NO, observer);
    KJ_EXPECT(observer.calls == 2);
    KJ_EXPECT(observer.cachesFound == 1);
    KJ_EXPECT(observer.cachesGenerated == 1);
  }
}

KJ_TEST("new registry hint production takes precedence over supplied hints") {
  const auto base = "file:///bundle/"_url;
  modules::ModuleBundle::BundleBuilder bundle(base);
  int hints[] = {startPosition("unused")};
  bundle.addEsmModule("main.js", SOURCE.asArray(), modules::Module::Flags::ESM,
      ConsumedCompileHints{.positions = hints});
  auto registry = NewRegistry::Builder(base).add(bundle.finish()).finish();
  HintsObserver observer;
  withNewRegistry(*registry, [&](jsg::Lock& js) {
    resolveNewNamespace(js, "main.js");
    auto produced = getProducedCompileHints(js);
    KJ_ASSERT(produced.size() == 1);
    KJ_EXPECT(produced[0].functionPositions == kj::arr(startPosition("used")).asPtr());
  }, CollectCompileHints::YES, observer);
  KJ_EXPECT(observer.calls == 0);
  KJ_EXPECT(observer.cachesGenerated == 0);
}

KJ_TEST("the new registry merges compile hints across instances of a bundle module") {
  auto registry = newHintsRegistry();
  kj::Array<ProducedCompileHints> hints;
  withNewRegistry(*registry, [&](jsg::Lock& js) {
    auto main = resolveNewNamespace(js, "main.js");
    auto initial = getProducedCompileHints(js);
    KJ_EXPECT(findHints(initial, "main.js").size() == 0);
    KJ_EXPECT(findHints(initial, "./nested/../lib.js").size() == 1);
    callHandler(js, main);
    auto lib = resolveNewNamespace(js, "lib.js?copy#fragment");
    auto cube = check(lib->Get(js.v8Context(), js.str("cube"_kj)));
    check(cube.As<v8::Function>()->Call(js.v8Context(), js.v8Undefined(), 0, nullptr));
    // These resolved modules must not appear in the result.
    resolveNewNamespace(js, "text");
    resolveNewNamespace(js, "test:builtin");
    hints = getProducedCompileHints(js);
  });
  KJ_ASSERT(hints.size() == 2, hints.size());
  auto& libHints = findHints(hints, "./nested/../lib.js"_kj);
  auto& mainHints = findHints(hints, "main.js"_kj);
  KJ_ASSERT(libHints.size() == 2, libHints.size());
  KJ_EXPECT(libHints[0] == startPosition(LIB_SOURCE, "square"));
  KJ_EXPECT(libHints[1] == startPosition(LIB_SOURCE, "cube"));
  KJ_ASSERT(mainHints.size() == 1, mainHints.size());
  KJ_EXPECT(mainHints[0] == startPosition(MAIN_SOURCE, "handler"));

  // Both registries return V8 positions in the same format.
  HintsIsolate isolate(v8System, newIsolateGroup(), nullptr, kj::heap<IsolateObserver>());
  withContext(isolate, [&](jsg::Lock& js) {
    HintsObserver observer;
    addAndEvaluateModules(js, observer, libHints, mainHints);
    KJ_EXPECT(observer.totalEagerFunctionCount == 3, observer.totalEagerFunctionCount);
  });
}

KJ_TEST("a shared new registry records compile hints separately for each isolate") {
  auto registry = newHintsRegistry();
  withNewRegistry(*registry, [&](jsg::Lock& js) {
    callHandler(js, resolveNewNamespace(js, "main.js"));
    auto hints = getProducedCompileHints(js);
    KJ_EXPECT(findHints(hints, "main.js"_kj).size() == 1);
  });
  withNewRegistry(*registry, [&](jsg::Lock& js) {
    KJ_EXPECT(getProducedCompileHints(js).size() == 0);
    resolveNewNamespace(js, "test:builtin");
    KJ_EXPECT(getProducedCompileHints(js).size() == 0);
    resolveNewNamespace(js, "main.js");
    auto hints = getProducedCompileHints(js);
    KJ_ASSERT(hints.size() == 2, hints.size());
    KJ_EXPECT(findHints(hints, "main.js"_kj).size() == 0);
    auto& libHints = findHints(hints, "./nested/../lib.js"_kj);
    KJ_ASSERT(libHints.size() == 1, libHints.size());
    KJ_EXPECT(libHints[0] == startPosition(LIB_SOURCE, "square"));
  });
}

KJ_TEST("a shared registry uses the receiving isolate's compile hint policy") {
  auto registry = newHintsRegistry();
  for (auto collect: {CollectCompileHints::NO, CollectCompileHints::YES, CollectCompileHints::NO,
         CollectCompileHints::YES}) {
    withNewRegistry(*registry, [&](jsg::Lock& js) {
      resolveNewNamespace(js, "main.js");
      auto hints = getProducedCompileHints(js);
      KJ_EXPECT(hints.size() == (collect ? 2 : 0), collect);
    }, collect);
  }
}

KJ_TEST("a failed compilation does not register a module in the hint session") {
  HintsIsolate isolate(v8System, newIsolateGroup(), nullptr, kj::heap<IsolateObserver>());
  withContext(isolate, [&](jsg::Lock& js) {
    IsolateBase::from(js.v8Isolate).enableCompileHints();
    CompilationObserver observer;
    bool failed = false;
    js.tryCatch([&] {
      ModuleRegistry::ModuleInfo info(js, "invalid.js", "export const = ;"_kj.asArray(), observer);
    }, [&](Value exception) {
      failed = true;
      KJ_EXPECT(exception.getHandle(js)->IsNativeError());
    });
    KJ_EXPECT(failed);
    KJ_EXPECT(getProducedCompileHints(js).size() == 0);
  });
}

KJ_TEST("the module registry produces hints per module, which make V8 compile eagerly") {
  kj::Array<int> libHints;
  kj::Array<int> mainHints;
  {
    HintsIsolate isolate(v8System, newIsolateGroup(), nullptr, kj::heap<IsolateObserver>());
    withContext(isolate, [&](jsg::Lock& js) {
      CompilationObserver observer;
      IsolateBase::from(js.v8Isolate).enableCompileHints();
      auto ns = addAndEvaluateModules(js, observer, nullptr, nullptr);
      // As a first request would.
      callHandler(js, ns);

      auto produced = getProducedCompileHints(js);
      KJ_ASSERT(produced.size() == 2, produced.size());
      for (auto& module: produced) {
        if (module.name == "lib.js") {
          libHints = kj::mv(module.functionPositions);
        } else if (module.name == "main.js") {
          mainHints = kj::mv(module.functionPositions);
        } else {
          KJ_FAIL_EXPECT("unexpected module", module.name);
        }
      }
    });
  }

  // `square` ran during evaluation, `cube` never ran.
  KJ_ASSERT(libHints.size() == 1, libHints.size());
  KJ_EXPECT(libHints[0] == startPosition(LIB_SOURCE, "square"));
  // `handler` ran after evaluation, `unused` never ran.
  KJ_ASSERT(mainHints.size() == 1, mainHints.size());
  KJ_EXPECT(mainHints[0] == startPosition(MAIN_SOURCE, "handler"));

  HintsIsolate isolate(v8System, newIsolateGroup(), nullptr, kj::heap<IsolateObserver>());
  withContext(isolate, [&](jsg::Lock& js) {
    HintsObserver observer;
    auto ns = addAndEvaluateModules(js, observer, libHints, mainHints);
    KJ_EXPECT(observer.calls == 2);
    // `square` and `handler`.
    KJ_EXPECT(observer.totalEagerFunctionCount == 2, observer.totalEagerFunctionCount);
    auto result = check(ns->Get(js.v8Context(), v8StrIntern(js.v8Isolate, "result"_kj)));
    KJ_EXPECT(check(result->Int32Value(js.v8Context())) == 36);
    // Modules compiled without production report nothing.
    KJ_EXPECT(getProducedCompileHints(js).size() == 0);
  });
}

KJ_TEST("modules compiled without hint production return no hints") {
  HintsIsolate isolate(v8System, newIsolateGroup(), nullptr, kj::heap<IsolateObserver>());
  withContext(isolate, [&](jsg::Lock& js) {
    CompilationObserver observer;
    ModuleRegistry::ModuleInfo info(js, "normal.js", SOURCE.asArray(), observer);
    auto module = info.module.getHandle(js);
    instantiateModule(js, module);
    callHandler(js, getNamespace(js, module));

    KJ_EXPECT(getProducedCompileHints(js, module).size() == 0);
  });
}

KJ_TEST("producing hints ignores a code cache and hints to consume") {
  auto cache = produceCodeCache();
  const int hints[] = {startPosition("used")};

  HintsIsolate isolate(v8System, newIsolateGroup(), nullptr, kj::heap<IsolateObserver>());
  withContext(isolate, [&](jsg::Lock& js) {
    HintsObserver observer;
    IsolateBase::from(js.v8Isolate).enableCompileHints();
    ModuleRegistry::ModuleInfo info(
        js, "main.js", SOURCE.asArray(), cache, observer, ConsumedCompileHints{.positions = hints});
    KJ_EXPECT(observer.calls == 0);
    auto module = info.module.getHandle(js);
    check(module->InstantiateModule(js.v8Context(), &resolveNothing));
    evaluateModule(js, module);
    callHandler(js, getNamespace(js, module));

    auto produced = getProducedCompileHints(js, module);
    KJ_ASSERT(produced.size() == 2, produced.size());
    KJ_EXPECT(produced[0] == startPosition("used"));
    KJ_EXPECT(produced[1] == startPosition("handler"));
  });
}

KJ_TEST("hints produced by a module make V8 compile those functions with the module") {
  auto hints = produceHints();
  // `used` ran during evaluation and `handler` afterwards; `unused` never ran.
  KJ_ASSERT(hints.size() == 2, hints.size());
  KJ_EXPECT(hints[0] == startPosition("used"), hints[0], startPosition("used"));
  KJ_EXPECT(hints[1] == startPosition("handler"), hints[1], startPosition("handler"));

  HintsObserver observer;
  compileAndEvaluateModule(nullptr, hints, observer);
  KJ_EXPECT(observer.calls == 1);
  KJ_EXPECT(observer.lastHintCount == 2);
  // V8 asked about all three functions and compiled the two hinted ones eagerly.
  KJ_EXPECT(observer.lastEagerFunctionCount == 2, observer.lastEagerFunctionCount);
}

KJ_TEST("unsorted hints and positions that start no function are tolerated") {
  // Without normalization, binary search skips `used` after comparing the smaller midpoint.
  const int hints[] = {startPosition("used"), 3, 9999};

  HintsObserver observer;
  compileAndEvaluateModule(nullptr, hints, observer);
  KJ_EXPECT(observer.calls == 1);
  KJ_EXPECT(observer.lastHintCount == 3);
  KJ_EXPECT(observer.lastEagerFunctionCount == 1, observer.lastEagerFunctionCount);
}

KJ_TEST("a code cache takes precedence over compile hints") {
  // V8 rejects combining the two options; CompileModule() would abort.
  KJ_EXPECT(
      !v8::ScriptCompiler::CompileOptionsIsValid(static_cast<v8::ScriptCompiler::CompileOptions>(
          v8::ScriptCompiler::kConsumeCodeCache | v8::ScriptCompiler::kConsumeCompileHints)));

  auto cache = produceCodeCache();
  const int hints[] = {startPosition("used")};

  HintsObserver observer;
  compileAndEvaluateModule(cache, hints, observer);
  KJ_EXPECT(observer.calls == 0);
}

KJ_TEST("modules compile without hints") {
  HintsObserver observer;
  compileAndEvaluateModule(nullptr, nullptr, observer);
  KJ_EXPECT(observer.calls == 0);
}

KJ_TEST("function spans skip cold top-level functions and preserve full JS semantics") {
  constexpr kj::StringPtr SPAN_SOURCE = R"JS(
let counter = 10;
const base = 100;
function hot() { return base + 1; }
function coldWithNested(a, b = 5, ...rest) {
  function innerA(x) {
    return () => x + counter + rest.length;
  }
  function innerB(y) {
    counter += y;
    return innerA(a + b)();
  }
  return innerB(3);
}
function coldSecondWithNested(z) {
  function siblingInner(k) { return k * 2 + base; }
  return siblingInner(z);
}
function coldEval() {
  return eval('counter + base');
}
const proto = { greet() { return 'hi'; } };
export const obj = {
  __proto__: proto,
  coldSuper() { return super.greet() + '!'; },
  nested: {
    coldDeep(x) {
      function inner(v) { return v + 7; }
      return inner(x);
    }
  }
};
export const hotResult = hot();
export { coldWithNested, coldSecondWithNested, coldEval };
)JS"_kj;

  // Step 1: Produce compile hints and function spans (evaluating only top-level, so `hot` is hot
  // and all other top-level functions are cold).
  kj::Array<int> producedHints;
  kj::Array<FunctionSpan> producedSpans;
  {
    HintsIsolate isolate(v8System, newIsolateGroup(), nullptr, kj::heap<IsolateObserver>());
    withContext(isolate, [&](jsg::Lock& js) {
      CompilationObserver observer;
      IsolateBase::from(js.v8Isolate).enableCompileHints();
      ModuleRegistry::ModuleInfo info(js, "span.js", SPAN_SOURCE.asArray(), observer);
      auto module = info.module.getHandle(js);
      check(module->InstantiateModule(js.v8Context(), &resolveNothing));
      evaluateModule(js, module);

      auto produced = getProducedCompileHints(js);
      KJ_ASSERT(produced.size() == 1);
      producedHints = kj::mv(produced[0].functionPositions);
      producedSpans = kj::mv(produced[0].functionSpans);
      KJ_EXPECT(produced[0].parseStats.top_level_skippable_chars > 0);

      // Collecting with CollectFunctionSpans::NO skips copying spans while keeping positions and
      // parse stats.
      auto withoutSpans = getProducedCompileHints(js, CollectFunctionSpans::NO);
      KJ_ASSERT(withoutSpans.size() == 1);
      KJ_EXPECT(withoutSpans[0].functionPositions.size() == producedHints.size());
      KJ_EXPECT(withoutSpans[0].functionSpans.size() == 0);
      KJ_EXPECT(withoutSpans[0].parseStats.top_level_skippable_chars ==
          produced[0].parseStats.top_level_skippable_chars);
    });
  }

  // `hot` is in `producedHints` and must be excluded from `producedSpans`. `coldEval` contains a
  // direct `eval()` call and must also be excluded so it stays on the normal preparser path.
  int hotPos = startPosition(SPAN_SOURCE, "hot");
  int evalPos = startPosition(SPAN_SOURCE, "coldEval");
  KJ_EXPECT(producedHints.size() == 1);
  KJ_EXPECT(producedHints[0] == hotPos);
  // Cold skippable functions: coldWithNested, coldSecondWithNested, greet, coldSuper, coldDeep (5).
  KJ_ASSERT(producedSpans.size() == 5, producedSpans.size());
  for (const auto& span: producedSpans) {
    KJ_EXPECT(span.start_position != hotPos);
    KJ_EXPECT(span.start_position != evalPos);
    KJ_EXPECT(span.end_position > span.start_position);
  }

  // Verify `.length` / flags on specific spans.
  auto findSpan = [&](kj::StringPtr name) -> const FunctionSpan& {
    int pos = startPosition(SPAN_SOURCE, name);
    for (const auto& span: producedSpans) {
      if (span.start_position == pos) return span;
    }
    KJ_FAIL_ASSERT("missing span", name);
  };
  KJ_EXPECT(findSpan("coldWithNested").function_length == 1);
  KJ_EXPECT(findSpan("coldWithNested").num_parameters == 2);
  KJ_EXPECT((findSpan("coldSuper").flags & FunctionSpan::kUsesSuperProperty) != 0);

  // Step 2: Consume both hints and spans in fresh isolates (legacy and new registry), and also
  // test code-cache round-trip after skipping.
  auto verifyExecution = [&](jsg::Lock& js, v8::Local<v8::Object> ns) {
    js.v8Context()->AllowCodeGenerationFromStrings(true);
    auto hotRes = check(ns->Get(js.v8Context(), js.str("hotResult"_kj)));
    KJ_EXPECT(check(hotRes->Int32Value(js.v8Context())) == 101);

    auto fn1 = check(ns->Get(js.v8Context(), js.str("coldWithNested"_kj))).As<v8::Function>();
    auto fn1Len = check(fn1->Get(js.v8Context(), js.str("length"_kj)));
    KJ_EXPECT(check(fn1Len->Int32Value(js.v8Context())) == 1);

    // Call coldSecondWithNested BEFORE coldWithNested to verify out-of-order dynamic info ID
    // allocation.
    auto fn2 = check(ns->Get(js.v8Context(), js.str("coldSecondWithNested"_kj))).As<v8::Function>();
    v8::Local<v8::Value> arg2 = v8::Integer::New(js.v8Isolate, 5);
    auto r2 = check(fn2->Call(js.v8Context(), js.v8Undefined(), 1, &arg2));
    KJ_EXPECT(check(r2->Int32Value(js.v8Context())) == 110);

    v8::Local<v8::Value> args1[] = {
      v8::Integer::New(js.v8Isolate, 2),
      v8::Undefined(js.v8Isolate),
      v8::Integer::New(js.v8Isolate, 99),
      v8::Integer::New(js.v8Isolate, 100),
    };
    auto r1 = check(fn1->Call(js.v8Context(), js.v8Undefined(), 4, args1));
    // a=2, b=5, counter becomes 10+3=13, rest.length=2 => (2+5) + 13 + 2 = 22
    KJ_EXPECT(check(r1->Int32Value(js.v8Context())) == 22);

    // Flush bytecode via low-memory GC and call again to verify recompilation reuses the recorded
    // `inner_info_id_base` and ScopeInfos cleanly.
    js.v8Isolate->LowMemoryNotification();
    auto r1Again = check(fn1->Call(js.v8Context(), js.v8Undefined(), 4, args1));
    // counter becomes 13+3=16 => (2+5) + 16 + 2 = 25
    KJ_EXPECT(check(r1Again->Int32Value(js.v8Context())) == 25);

    auto fnEval = check(ns->Get(js.v8Context(), js.str("coldEval"_kj))).As<v8::Function>();
    auto rEval = check(fnEval->Call(js.v8Context(), js.v8Undefined(), 0, nullptr));
    // counter=16, base=100 => 116
    KJ_EXPECT(check(rEval->Int32Value(js.v8Context())) == 116);

    auto obj = check(ns->Get(js.v8Context(), js.str("obj"_kj))).As<v8::Object>();
    auto fnSuper = check(obj->Get(js.v8Context(), js.str("coldSuper"_kj))).As<v8::Function>();
    auto rSuper = check(fnSuper->Call(js.v8Context(), obj, 0, nullptr));
    KJ_EXPECT(JsString(rSuper.As<v8::String>()).toString(js) == "hi!"_kj);

    auto nested = check(obj->Get(js.v8Context(), js.str("nested"_kj))).As<v8::Object>();
    auto fnDeep = check(nested->Get(js.v8Context(), js.str("coldDeep"_kj))).As<v8::Function>();
    v8::Local<v8::Value> argDeep = v8::Integer::New(js.v8Isolate, 4);
    auto rDeep = check(fnDeep->Call(js.v8Context(), nested, 1, &argDeep));
    KJ_EXPECT(check(rDeep->Int32Value(js.v8Context())) == 11);
  };

  // Legacy registry:
  {
    HintsIsolate isolate(v8System, newIsolateGroup(), nullptr, kj::heap<IsolateObserver>());
    withContext(isolate, [&](jsg::Lock& js) {
      HintsObserver observer;
      ModuleRegistry::ModuleInfo info(js, "span.js", SPAN_SOURCE.asArray(), nullptr, observer,
          ConsumedCompileHints{.positions = producedHints, .spans = producedSpans});
      KJ_EXPECT(observer.calls == 1);
      KJ_EXPECT(observer.lastEagerFunctionCount == 1);
      KJ_EXPECT(observer.spanCalls == 1);
      KJ_EXPECT(observer.lastSpanCount == 5);
      KJ_EXPECT(observer.lastSkippedFunctionCount == 5);
      KJ_EXPECT(observer.lastSkippedChars > 0);
      auto module = info.module.getHandle(js);
      check(module->InstantiateModule(js.v8Context(), &resolveNothing));
      evaluateModule(js, module);
      verifyExecution(js, getNamespace(js, module));
    });
  }

  // New registry (including shared code-cache generation + deserialization with skipped functions):
  {
    const auto base = "file:///bundle/"_url;
    modules::ModuleBundle::BundleBuilder bundle(base);
    bundle.addEsmModule("span.js", SPAN_SOURCE.asArray(), modules::Module::Flags::ESM,
        ConsumedCompileHints{.positions = producedHints, .spans = producedSpans});
    auto registry = NewRegistry::Builder(base).add(bundle.finish()).finish();
    HintsObserver observer;
    // Isolate 1: compiles with hints + spans, calls all skipped functions.
    withNewRegistry(*registry, [&](jsg::Lock& js) {
      verifyExecution(js, resolveNewNamespace(js, "span.js"));
    }, CollectCompileHints::NO, observer);
    KJ_EXPECT(observer.spanCalls == 1);
    KJ_EXPECT(observer.lastSkippedFunctionCount == 5);
    // Isolate 2: compiles with hints + spans, generates shared code cache BEFORE calling skipped
    // functions, then calls them.
    withNewRegistry(*registry, [&](jsg::Lock& js) {
      verifyExecution(js, resolveNewNamespace(js, "span.js"));
    }, CollectCompileHints::NO, observer);
    KJ_EXPECT(observer.spanCalls == 2);
    KJ_EXPECT(observer.cachesGenerated == 1);
    // Isolate 3: deserializes code cache containing skipped_function_inner_info_bases and lazily
    // compiles skipped functions with nested inner functions.
    withNewRegistry(*registry, [&](jsg::Lock& js) {
      verifyExecution(js, resolveNewNamespace(js, "span.js"));
    }, CollectCompileHints::NO, observer);
    KJ_EXPECT(observer.spanCalls == 2);
    KJ_EXPECT(observer.cachesFound == 1);
  }
}

KJ_TEST(
    "function spans parse stats categorize top-level arrows, class methods, and nested functions") {
  constexpr kj::StringPtr STATS_SOURCE = R"JS(
function topSkippable() { return 1; }
const topArrow = (x) => { return x + 1; };
const topExprArrow = (x) => x + 1;
const eagerArrowIife = (() => {
  const nestedArrow = (y) => { return y + 2; };
  const nestedExprArrow = (y) => y + 2;
  return [nestedArrow, nestedExprArrow];
})();
class TopClass {
  method(x) { return x * 2; }
}
const nested = (function() {
  function nestedFunc() { return 42; }
  return nestedFunc;
})();
export const keep = [topSkippable, topArrow, topExprArrow, eagerArrowIife, TopClass, nested];
)JS"_kj;

  HintsIsolate isolate(v8System, newIsolateGroup(), nullptr, kj::heap<IsolateObserver>());
  withContext(isolate, [&](jsg::Lock& js) {
    CompilationObserver observer;
    IsolateBase::from(js.v8Isolate).enableCompileHints();
    ModuleRegistry::ModuleInfo info(js, "stats.js", STATS_SOURCE.asArray(), observer);
    auto module = info.module.getHandle(js);
    check(module->InstantiateModule(js.v8Context(), &resolveNothing));
    evaluateModule(js, module);

    auto produced = getProducedCompileHints(js);
    KJ_ASSERT(produced.size() == 1);
    const auto& stats = produced[0].parseStats;
    KJ_EXPECT(stats.top_level_skippable_chars > 0, stats.top_level_skippable_chars);
    // Only the block-bodied lazy top-level arrow is counted (not the expression-bodied arrow or
    // the eagerly-parsed arrow IIFE).
    KJ_EXPECT(stats.top_level_arrow_chars == kj::StringPtr("(x) => { return x + 1; }").size(),
        stats.top_level_arrow_chars);
    KJ_EXPECT(stats.top_level_class_method_chars > 0, stats.top_level_class_method_chars);
    // Includes `nestedFunc` and block-bodied `nestedArrow`, excluding `nestedExprArrow`.
    KJ_EXPECT(stats.nested_lazy_chars ==
            kj::StringPtr("() { return 42; }").size() +
                kj::StringPtr("(y) => { return y + 2; }").size(),
        stats.nested_lazy_chars);
    KJ_EXPECT(produced[0].functionSpans.size() == 1, produced[0].functionSpans.size());
  });
}

KJ_TEST("malformed function spans fall back safely to preparsing and are not counted as skipped") {
  constexpr kj::StringPtr FALLBACK_SOURCE = R"JS(
export function good(a, b) { return a + b; }
export function badEnd(x) { return x * 3; }
export function badLen(x) { return x + 10; }
export function badFlags(x) { return x - 1; }
)JS"_kj;

  int goodPos = startPosition(FALLBACK_SOURCE, "good");
  int badEndPos = startPosition(FALLBACK_SOURCE, "badEnd");
  int badLenPos = startPosition(FALLBACK_SOURCE, "badLen");
  int badFlagsPos = startPosition(FALLBACK_SOURCE, "badFlags");

  FunctionSpan malformed[] = {
    // Points to inside the function body, not a closing '}'.
    {.start_position = badEndPos,
      .end_position = badEndPos + 8,
      .num_parameters = 1,
      .function_length = 1},
    // function_length > num_parameters.
    {.start_position = badLenPos,
      .end_position = badLenPos + 20,
      .num_parameters = 1,
      .function_length = 5},
    // Unknown flag bit set.
    {.start_position = badFlagsPos,
      .end_position = badFlagsPos + 20,
      .num_parameters = 1,
      .function_length = 1,
      .flags = 0x80},
  };

  {
    HintsIsolate isolate(v8System, newIsolateGroup(), nullptr, kj::heap<IsolateObserver>());
    withContext(isolate, [&](jsg::Lock& js) {
      HintsObserver observer;
      ModuleRegistry::ModuleInfo info(js, "fallback.js", FALLBACK_SOURCE.asArray(), nullptr,
          observer, ConsumedCompileHints{.spans = malformed});
      KJ_EXPECT(observer.spanCalls == 1);
      KJ_EXPECT(observer.lastSpanCount == 3);
      // Every span was rejected by V8, so none may be reported as skipped.
      KJ_EXPECT(observer.lastSkippedFunctionCount == 0, observer.lastSkippedFunctionCount);
      KJ_EXPECT(observer.lastSkippedChars == 0, observer.lastSkippedChars);

      auto module = info.module.getHandle(js);
      check(module->InstantiateModule(js.v8Context(), &resolveNothing));
      evaluateModule(js, module);
      auto ns = getNamespace(js, module);

      v8::Local<v8::Value> arg = v8::Integer::New(js.v8Isolate, 4);
      auto fnBadEnd = check(ns->Get(js.v8Context(), js.str("badEnd"_kj))).As<v8::Function>();
      KJ_EXPECT(check(check(fnBadEnd->Call(js.v8Context(), js.v8Undefined(), 1, &arg))
                          ->Int32Value(js.v8Context())) == 12);
      auto fnBadLen = check(ns->Get(js.v8Context(), js.str("badLen"_kj))).As<v8::Function>();
      KJ_EXPECT(check(check(fnBadLen->Call(js.v8Context(), js.v8Undefined(), 1, &arg))
                          ->Int32Value(js.v8Context())) == 14);
      auto fnBadFlags = check(ns->Get(js.v8Context(), js.str("badFlags"_kj))).As<v8::Function>();
      KJ_EXPECT(check(check(fnBadFlags->Call(js.v8Context(), js.v8Undefined(), 1, &arg))
                          ->Int32Value(js.v8Context())) == 3);
    });
  }

  // Mixing one valid span with malformed spans counts only the accepted skip.
  const int goodEnd = goodPos + static_cast<int>(kj::StringPtr("(a, b) { return a + b; }").size());
  FunctionSpan mixed[] = {
    {.start_position = goodPos, .end_position = goodEnd, .num_parameters = 2, .function_length = 2},
    malformed[0],
    malformed[1],
  };
  {
    HintsIsolate isolate(v8System, newIsolateGroup(), nullptr, kj::heap<IsolateObserver>());
    withContext(isolate, [&](jsg::Lock& js) {
      HintsObserver observer;
      ModuleRegistry::ModuleInfo info(js, "fallback-mixed.js", FALLBACK_SOURCE.asArray(), nullptr,
          observer, ConsumedCompileHints{.spans = mixed});
      KJ_EXPECT(observer.lastSpanCount == 3);
      KJ_EXPECT(observer.lastSkippedFunctionCount == 1, observer.lastSkippedFunctionCount);
      KJ_EXPECT(observer.lastSkippedChars == static_cast<size_t>(goodEnd - goodPos),
          observer.lastSkippedChars);
      auto module = info.module.getHandle(js);
      check(module->InstantiateModule(js.v8Context(), &resolveNothing));
      evaluateModule(js, module);
    });
  }
}

kj::String inspectorViewToString(const v8_inspector::StringView& view) {
  if (view.is8Bit()) {
    return kj::heapString(reinterpret_cast<const char*>(view.characters8()), view.length());
  }
  return kj::decodeUtf16(
      kj::arrayPtr(reinterpret_cast<const char16_t*>(view.characters16()), view.length()));
}

kj::Maybe<kj::String> extractJsonStringField(kj::StringPtr json, kj::StringPtr key) {
  auto needle = kj::str("\"", key, "\":\"");
  KJ_IF_SOME(pos, json.find(needle)) {
    auto rest = json.slice(pos + needle.size());
    KJ_IF_SOME(end, rest.findFirst('"')) {
      return kj::str(rest.slice(0, end));
    }
  }
  return kj::none;
}

// Minimal synchronous V8 inspector harness for testing debugger reparses and scope inspection.
class TestInspector final: public v8_inspector::V8InspectorClient,
                           public v8_inspector::V8Inspector::Channel {
 public:
  TestInspector(v8::Isolate* isolate, v8::Local<v8::Context> context)
      : inspector(v8_inspector::V8Inspector::create(isolate, this)),
        session(inspector->connect(
            1, this, v8_inspector::StringView(), v8_inspector::V8Inspector::kFullyTrusted)) {
    v8_inspector::V8ContextInfo info(context, 1, v8_inspector::StringView());
    inspector->contextCreated(info);
  }
  ~TestInspector() noexcept override {}

  kj::String sendCommand(kj::StringPtr method, kj::StringPtr paramsJson = "{}"_kj) {
    int id = ++nextId;
    auto msg = kj::str("{\"id\":", id, ",\"method\":\"", method, "\",\"params\":", paramsJson, "}");
    lastResponse = nullptr;
    session->dispatchProtocolMessage(
        v8_inspector::StringView(reinterpret_cast<const uint8_t*>(msg.begin()), msg.size()));
    return kj::mv(lastResponse);
  }

  void sendResponse(int callId, std::unique_ptr<v8_inspector::StringBuffer> message) override {
    lastResponse = inspectorViewToString(message->string());
  }

  void sendNotification(std::unique_ptr<v8_inspector::StringBuffer> message) override {
    auto text = inspectorViewToString(message->string());
    if (text.find("\"Debugger.scriptParsed\""_kj) != kj::none) {
      KJ_IF_SOME(url, extractJsonStringField(text, "url"_kj)) {
        if (url == targetUrl) {
          scriptId = extractJsonStringField(text, "scriptId"_kj);
        }
      }
    } else if (text.find("\"Debugger.paused\""_kj) != kj::none) {
      lastPausedNotification = kj::mv(text);
    }
  }

  void flushProtocolNotifications() override {}

  void runMessageLoopOnPause(int contextGroupId) override {
    KJ_IF_SOME(cb, onPause) {
      cb(*this, lastPausedNotification);
    }
    sendCommand("Debugger.resume"_kj);
  }

  kj::StringPtr targetUrl;
  kj::Maybe<kj::String> scriptId;
  kj::String lastPausedNotification;
  kj::Maybe<kj::Function<void(TestInspector&, kj::StringPtr)>> onPause;

 private:
  std::unique_ptr<v8_inspector::V8Inspector> inspector;
  std::unique_ptr<v8_inspector::V8InspectorSession> session;
  int nextId = 0;
  kj::String lastResponse;
};

kj::Array<FunctionSpan> produceModuleSpans(kj::StringPtr name, kj::StringPtr source) {
  kj::Array<FunctionSpan> spans;
  HintsIsolate isolate(v8System, newIsolateGroup(), nullptr, kj::heap<IsolateObserver>());
  withContext(isolate, [&](jsg::Lock& js) {
    CompilationObserver observer;
    IsolateBase::from(js.v8Isolate).enableCompileHints();
    ModuleRegistry::ModuleInfo info(js, name, source.asArray(), observer);
    auto module = info.module.getHandle(js);
    check(module->InstantiateModule(js.v8Context(), &resolveNothing));
    evaluateModule(js, module);
    auto produced = getProducedCompileHints(js);
    KJ_ASSERT(produced.size() == 1);
    spans = kj::mv(produced[0].functionSpans);
  });
  return spans;
}

KJ_TEST("debugger whole-module reparse preserves function IDs after skipping functions") {
  constexpr kj::StringPtr DEBUG_SOURCE = R"JS(
export function firstSkipped(x) {
  function innerA(v) { return v + 1; }
  function innerB(v) { return innerA(v) * 2; }
  return innerB(x);
}
export function siblingAfterSkipped(x) {
  return x + 100;
}
export function secondSkipped(x) {
  const innerC = (v) => v + 7;
  return innerC(x);
}
)JS"_kj;

  auto spans = produceModuleSpans("debug-reparse.js"_kj, DEBUG_SOURCE);
  KJ_ASSERT(spans.size() == 3, spans.size());
  // Only skip `firstSkipped` and `secondSkipped`, leaving `siblingAfterSkipped` preparsed so its
  // SFI sits between two skipped functions with inner closures.
  int siblingPos = startPosition(DEBUG_SOURCE, "siblingAfterSkipped");
  kj::Vector<FunctionSpan> subset;
  for (const auto& span: spans) {
    if (span.start_position != siblingPos) subset.add(span);
  }
  KJ_ASSERT(subset.size() == 2);

  HintsIsolate isolate(v8System, newIsolateGroup(), nullptr, kj::heap<IsolateObserver>());
  withContext(isolate, [&](jsg::Lock& js) {
    TestInspector inspector(js.v8Isolate, js.v8Context());
    inspector.targetUrl = "debug-reparse.js"_kj;
    inspector.sendCommand("Debugger.enable"_kj);

    HintsObserver observer;
    ModuleRegistry::ModuleInfo info(js, "debug-reparse.js", DEBUG_SOURCE.asArray(), nullptr,
        observer, ConsumedCompileHints{.spans = subset});
    KJ_EXPECT(observer.lastSkippedFunctionCount == 2);
    auto module = info.module.getHandle(js);
    check(module->InstantiateModule(js.v8Context(), &resolveNothing));
    evaluateModule(js, module);
    auto ns = getNamespace(js, module);

    auto& scriptId = KJ_ASSERT_NONNULL(inspector.scriptId);
    auto params = kj::str("{\"start\":{\"scriptId\":\"", scriptId, "\",\"lineNumber\":0}}");

    // 1. Trigger Debug::CompileTopLevel BEFORE lazily compiling any skipped function.
    // Verify real breakable locations exist in `firstSkipped` (line 4), `siblingAfterSkipped`
    // (line 7), and `secondSkipped` (line 11).
    auto respBefore = inspector.sendCommand("Debugger.getPossibleBreakpoints"_kj, params);
    KJ_EXPECT(respBefore.find("\"error\""_kj) == kj::none, respBefore);
    KJ_EXPECT(respBefore.find("\"lineNumber\":4"_kj) != kj::none, respBefore);
    KJ_EXPECT(respBefore.find("\"lineNumber\":7"_kj) != kj::none, respBefore);
    KJ_EXPECT(respBefore.find("\"lineNumber\":11"_kj) != kj::none, respBefore);

    // 2. Lazily compile skipped functions out of order (growing Script::infos()).
    v8::Local<v8::Value> arg = v8::Integer::New(js.v8Isolate, 5);
    auto fn2 = check(ns->Get(js.v8Context(), js.str("secondSkipped"_kj))).As<v8::Function>();
    KJ_EXPECT(check(check(fn2->Call(js.v8Context(), js.v8Undefined(), 1, &arg))
                        ->Int32Value(js.v8Context())) == 12);
    auto fn1 = check(ns->Get(js.v8Context(), js.str("firstSkipped"_kj))).As<v8::Function>();
    KJ_EXPECT(check(check(fn1->Call(js.v8Context(), js.v8Undefined(), 1, &arg))
                        ->Int32Value(js.v8Context())) == 12);

    // 3. Trigger Debug::CompileTopLevel AGAIN after Script::infos() has grown.
    auto respAfter = inspector.sendCommand("Debugger.getPossibleBreakpoints"_kj, params);
    KJ_EXPECT(respAfter.find("\"error\""_kj) == kj::none, respAfter);
    KJ_EXPECT(respAfter.find("\"lineNumber\":4"_kj) != kj::none, respAfter);
    KJ_EXPECT(respAfter.find("\"lineNumber\":7"_kj) != kj::none, respAfter);
    KJ_EXPECT(respAfter.find("\"lineNumber\":11"_kj) != kj::none, respAfter);

    auto fnSib =
        check(ns->Get(js.v8Context(), js.str("siblingAfterSkipped"_kj))).As<v8::Function>();
    KJ_EXPECT(check(check(fnSib->Call(js.v8Context(), js.v8Undefined(), 1, &arg))
                        ->Int32Value(js.v8Context())) == 105);
  });
}

KJ_TEST("debugger scope inspection and top-level stack traces match module locals after skipping") {
  constexpr kj::StringPtr SCOPE_SOURCE = R"JS(
export function coldUnused() { return 7; }
let initOnly = 42;
const initConst = 99;
let stackTrace = '';
if (globalThis.__enableDebuggerPause) {
  debugger;
}
try {
  throw new Error('top-level-boom');
} catch (e) {
  stackTrace = String(e.stack);
}
export const finalSum = initOnly + initConst;
export const capturedStack = stackTrace;
)JS"_kj;

  auto spans = produceModuleSpans("scope-debug.js"_kj, SCOPE_SOURCE);
  KJ_ASSERT(spans.size() == 1, spans.size());

  HintsIsolate isolate(v8System, newIsolateGroup(), nullptr, kj::heap<IsolateObserver>());
  withContext(isolate, [&](jsg::Lock& js) {
    check(js.v8Context()->Global()->Set(
        js.v8Context(), js.str("__enableDebuggerPause"_kj), v8::Boolean::New(js.v8Isolate, true)));

    TestInspector inspector(js.v8Isolate, js.v8Context());
    inspector.targetUrl = "scope-debug.js"_kj;
    bool paused = false;
    bool sawInitOnly = false;
    bool sawInitConst = false;
    inspector.onPause = [&](TestInspector& insp, kj::StringPtr pausedJson) {
      paused = true;
      // Locate the module scope's objectId inside `scopeChain`.
      KJ_IF_SOME(modPos, pausedJson.find("\"type\":\"module\""_kj)) {
        auto tail = pausedJson.slice(modPos);
        auto objectId = KJ_ASSERT_NONNULL(extractJsonStringField(tail, "objectId"_kj));
        auto props = insp.sendCommand("Runtime.getProperties"_kj,
            kj::str("{\"objectId\":\"", objectId, "\",\"ownProperties\":true}"));
        KJ_EXPECT(props.find("\"error\""_kj) == kj::none, props);
        sawInitOnly = props.find("\"name\":\"initOnly\""_kj) != kj::none &&
            props.find("\"value\":42"_kj) != kj::none;
        sawInitConst = props.find("\"name\":\"initConst\""_kj) != kj::none &&
            props.find("\"value\":99"_kj) != kj::none;
      }
    };
    inspector.sendCommand("Debugger.enable"_kj);

    HintsObserver observer;
    ModuleRegistry::ModuleInfo info(js, "scope-debug.js", SCOPE_SOURCE.asArray(), nullptr, observer,
        ConsumedCompileHints{.spans = spans});
    KJ_EXPECT(observer.lastSkippedFunctionCount == 1);
    auto module = info.module.getHandle(js);
    check(module->InstantiateModule(js.v8Context(), &resolveNothing));
    evaluateModule(js, module);
    auto ns = getNamespace(js, module);

    KJ_EXPECT(paused);
    KJ_EXPECT(sawInitOnly);
    KJ_EXPECT(sawInitConst);
    auto finalSum = check(ns->Get(js.v8Context(), js.str("finalSum"_kj)));
    KJ_EXPECT(check(finalSum->Int32Value(js.v8Context())) == 141);
    auto capturedStack = check(ns->Get(js.v8Context(), js.str("capturedStack"_kj)));
    auto stackStr = JsString(capturedStack.As<v8::String>()).toString(js);
    KJ_EXPECT(stackStr.find("scope-debug.js"_kj) != kj::none, stackStr);
  });
}

KJ_TEST("functions containing debug magic comments are not emitted as skip spans") {
  constexpr kj::StringPtr MAGIC_SOURCE = R"JS(
export function plainCold() { return 1; }
export function withSourceUrl() {
  //# sourceURL=virtual-from-cold.js
  return 2;
}
export function withSourceMappingUrl() {
  //# sourceMappingURL=virtual-from-cold.js.map
  return 3;
}
export function withDebugId() {
  //# debugId=11111111-2222-3333-4444-555555555555
  return 4;
}
export const stack = String(new Error('check-url').stack);
)JS"_kj;

  auto spans = produceModuleSpans("magic.js"_kj, MAGIC_SOURCE);
  // Only `plainCold` is eligible; the three functions with magic comments must be excluded.
  KJ_ASSERT(spans.size() == 1, spans.size());
  KJ_EXPECT(spans[0].start_position == startPosition(MAGIC_SOURCE, "plainCold"));

  HintsIsolate isolate(v8System, newIsolateGroup(), nullptr, kj::heap<IsolateObserver>());
  withContext(isolate, [&](jsg::Lock& js) {
    HintsObserver observer;
    ModuleRegistry::ModuleInfo info(js, "magic.js", MAGIC_SOURCE.asArray(), nullptr, observer,
        ConsumedCompileHints{.spans = spans});
    KJ_EXPECT(observer.lastSkippedFunctionCount == 1);
    auto module = info.module.getHandle(js);
    check(module->InstantiateModule(js.v8Context(), &resolveNothing));
    evaluateModule(js, module);
    auto ns = getNamespace(js, module);
    auto stackVal = check(ns->Get(js.v8Context(), js.str("stack"_kj)));
    auto stackStr = JsString(stackVal.As<v8::String>()).toString(js);
    KJ_EXPECT(stackStr.find("virtual-from-cold.js"_kj) != kj::none, stackStr);
  });
}

KJ_TEST("many skipped functions with inner closures grow Script::infos() cleanly across cache") {
  constexpr int kCount = 30;
  kj::Vector<kj::String> parts;
  for (int i = 0; i < kCount; ++i) {
    parts.add(kj::str("export function fn", i,
        "(x) {\n"
        "  function a(v) { return v + ",
        i,
        "; }\n"
        "  function b(v) { return a(v) * 2; }\n"
        "  return b(x);\n"
        "}\n"));
  }
  auto source = kj::strArray(parts, "");
  auto spans = produceModuleSpans("many.js"_kj, source);
  KJ_ASSERT(spans.size() == kCount, spans.size());

  const auto base = "file:///bundle/"_url;
  modules::ModuleBundle::BundleBuilder bundle(base);
  bundle.addEsmModule("many.js", copyToArc(source), modules::Module::Flags::ESM, kj::none,
      ConsumedCompileHints{.spans = spans});
  auto registry = NewRegistry::Builder(base).add(bundle.finish()).finish();

  auto callRange = [&](jsg::Lock& js, v8::Local<v8::Object> ns, int start, int end) {
    v8::Local<v8::Value> arg = v8::Integer::New(js.v8Isolate, 3);
    for (int i = end - 1; i >= start; --i) {
      auto fn = check(ns->Get(js.v8Context(), js.str(kj::str("fn", i)))).As<v8::Function>();
      auto res = check(fn->Call(js.v8Context(), js.v8Undefined(), 1, &arg));
      KJ_EXPECT(check(res->Int32Value(js.v8Context())) == (3 + i) * 2, i);
    }
  };

  HintsObserver observer;
  // Isolate 1: compiles with spans, marks shared slot, calls all 30 functions in reverse order.
  withNewRegistry(*registry, [&](jsg::Lock& js) {
    callRange(js, resolveNewNamespace(js, "many.js"), 0, kCount);
  }, CollectCompileHints::NO, observer);
  KJ_EXPECT(observer.lastSkippedFunctionCount == kCount);

  // Isolate 2: compiles with spans, generates shared code cache, then calls all 30 functions.
  withNewRegistry(*registry, [&](jsg::Lock& js) {
    callRange(js, resolveNewNamespace(js, "many.js"), 0, kCount);
  }, CollectCompileHints::NO, observer);
  KJ_EXPECT(observer.cachesGenerated == 1);

  // Isolate 3: deserializes code cache and calls all 30 functions (forcing multiple geometric
  // growths of Script::infos() from the deserialized state).
  withNewRegistry(*registry, [&](jsg::Lock& js) {
    callRange(js, resolveNewNamespace(js, "many.js"), 0, kCount);
  }, CollectCompileHints::NO, observer);
  KJ_EXPECT(observer.cachesFound == 1);
}

KJ_TEST(
    "deserializing cached bytecode in same isolate after Script::infos() growth does not crash") {
  constexpr kj::StringPtr MERGE_SOURCE = R"JS(
export function firstSkipped(x) {
  function innerA(v) { return v + 1; }
  function innerB(v) { return innerA(v) * 2; }
  return innerB(x);
}
export function secondSkipped(x) {
  function innerC(v) { return v + 10; }
  function innerD(v) { return innerC(v) * 3; }
  return innerD(x);
}
)JS"_kj;

  auto spans = produceModuleSpans("same-isolate-merge.js"_kj, MERGE_SOURCE);
  KJ_ASSERT(spans.size() == 2, spans.size());

  HintsIsolate isolate(v8System, newIsolateGroup(), nullptr, kj::heap<IsolateObserver>());
  withContext(isolate, [&](jsg::Lock& js) {
    HintsObserver observer;
    ModuleRegistry::ModuleInfo info1(js, "same-isolate-merge.js", MERGE_SOURCE.asArray(), nullptr,
        observer, ConsumedCompileHints{.spans = spans});
    KJ_EXPECT(observer.lastSkippedFunctionCount == 2);
    auto module1 = info1.module.getHandle(js);

    // Serialize bytecode BEFORE calling any skipped function (initial Script::infos() length).
    std::unique_ptr<v8::ScriptCompiler::CachedData> rawCache(
        v8::ScriptCompiler::CreateCodeCache(module1->GetUnboundModuleScript()));
    KJ_ASSERT(rawCache != nullptr);
    auto cachedBytes = kj::heapArray<kj::byte>(rawCache->data, rawCache->length);

    check(module1->InstantiateModule(js.v8Context(), &resolveNothing));
    evaluateModule(js, module1);
    auto ns1 = getNamespace(js, module1);

    // Call `firstSkipped` to lazily allocate inner info IDs and grow `module1`'s Script::infos().
    v8::Local<v8::Value> arg = v8::Integer::New(js.v8Isolate, 5);
    auto fn1First = check(ns1->Get(js.v8Context(), js.str("firstSkipped"_kj))).As<v8::Function>();
    KJ_EXPECT(check(check(fn1First->Call(js.v8Context(), js.v8Undefined(), 1, &arg))
                        ->Int32Value(js.v8Context())) == 12);

    // Flush top-level bytecode while `fn1First` keeps `module1`'s Script alive in V8's per-isolate
    // compilation cache.
    js.v8Isolate->LowMemoryNotification();
    js.v8Isolate->LowMemoryNotification();

    // Deserialize cached bytecode in the SAME isolate while `module1`'s Script (with grown
    // Script::infos()) is still cached. Previously this crashed in
    // BackgroundMergeTask::BeginMergeInBackground's CHECK_EQ on infos lengths; with merging
    // skipped for scripts with skipped functions, V8 keeps the newly deserialized Script.
    ModuleRegistry::ModuleInfo info2(
        js, "same-isolate-merge.js", MERGE_SOURCE.asArray(), cachedBytes, observer);
    auto module2 = info2.module.getHandle(js);
    KJ_EXPECT(module2->ScriptId() != module1->ScriptId());
    check(module2->InstantiateModule(js.v8Context(), &resolveNothing));
    evaluateModule(js, module2);
    auto ns2 = getNamespace(js, module2);

    // Call skipped functions in the opposite order on `module2`, then call `fn1First` again.
    auto fn2Second = check(ns2->Get(js.v8Context(), js.str("secondSkipped"_kj))).As<v8::Function>();
    KJ_EXPECT(check(check(fn2Second->Call(js.v8Context(), js.v8Undefined(), 1, &arg))
                        ->Int32Value(js.v8Context())) == 45);
    auto fn2First = check(ns2->Get(js.v8Context(), js.str("firstSkipped"_kj))).As<v8::Function>();
    KJ_EXPECT(check(check(fn2First->Call(js.v8Context(), js.v8Undefined(), 1, &arg))
                        ->Int32Value(js.v8Context())) == 12);
    v8::Local<v8::Value> arg6 = v8::Integer::New(js.v8Isolate, 6);
    KJ_EXPECT(check(check(fn1First->Call(js.v8Context(), js.v8Undefined(), 1, &arg6))
                        ->Int32Value(js.v8Context())) == 14);
  });
}

KJ_TEST(
    "recompiling flushed module in same isolate with eager hints does not reuse skipped Script") {
  constexpr kj::StringPtr RECOMPILE_SOURCE = R"JS(
export function firstSkipped(x) {
  function innerA(v) { return v + 1; }
  function innerB(v) { return innerA(v) * 2; }
  return innerB(x);
}
export function secondSkipped(x) {
  function innerC(v) { return v + 10; }
  function innerD(v) { return innerC(v) * 3; }
  return innerD(x);
}
)JS"_kj;

  auto spans = produceModuleSpans("same-isolate-recompile.js"_kj, RECOMPILE_SOURCE);
  KJ_ASSERT(spans.size() == 2, spans.size());
  int firstPos = startPosition(RECOMPILE_SOURCE, "firstSkipped");
  int eagerPositions[] = {firstPos};

  HintsIsolate isolate(v8System, newIsolateGroup(), nullptr, kj::heap<IsolateObserver>());
  withContext(isolate, [&](jsg::Lock& js) {
    HintsObserver observer;
    ModuleRegistry::ModuleInfo info1(js, "same-isolate-recompile.js", RECOMPILE_SOURCE.asArray(),
        nullptr, observer, ConsumedCompileHints{.spans = spans});
    KJ_EXPECT(observer.lastSkippedFunctionCount == 2);
    auto module1 = info1.module.getHandle(js);
    check(module1->InstantiateModule(js.v8Context(), &resolveNothing));
    evaluateModule(js, module1);
    auto ns1 = getNamespace(js, module1);

    // Keep `module1`'s Script alive in V8's per-isolate compilation cache while flushing top-level
    // bytecode.
    v8::Local<v8::Value> arg = v8::Integer::New(js.v8Isolate, 5);
    auto fn1First = check(ns1->Get(js.v8Context(), js.str("firstSkipped"_kj))).As<v8::Function>();
    KJ_EXPECT(check(check(fn1First->Call(js.v8Context(), js.v8Undefined(), 1, &arg))
                        ->Int32Value(js.v8Context())) == 12);
    js.v8Isolate->LowMemoryNotification();
    js.v8Isolate->LowMemoryNotification();

    // Recompile the same source in the SAME isolate, now eagerly compiling `firstSkipped`.
    // Previously `CompileScriptOnMainThread` reused `module1`'s Script (whose `firstSkipped` had
    // reserved 0 inner infos), causing `secondSkipped` to get a shifted function_literal_id and
    // crash in `Script::FindSharedFunctionInfo`.
    ModuleRegistry::ModuleInfo info2(js, "same-isolate-recompile.js", RECOMPILE_SOURCE.asArray(),
        nullptr, observer, ConsumedCompileHints{.positions = eagerPositions});
    auto module2 = info2.module.getHandle(js);
    KJ_EXPECT(module2->ScriptId() != module1->ScriptId());
    check(module2->InstantiateModule(js.v8Context(), &resolveNothing));
    evaluateModule(js, module2);
    auto ns2 = getNamespace(js, module2);

    auto fn2Second = check(ns2->Get(js.v8Context(), js.str("secondSkipped"_kj))).As<v8::Function>();
    KJ_EXPECT(check(check(fn2Second->Call(js.v8Context(), js.v8Undefined(), 1, &arg))
                        ->Int32Value(js.v8Context())) == 45);
    auto fn2First = check(ns2->Get(js.v8Context(), js.str("firstSkipped"_kj))).As<v8::Function>();
    KJ_EXPECT(check(check(fn2First->Call(js.v8Context(), js.v8Undefined(), 1, &arg))
                        ->Int32Value(js.v8Context())) == 12);
  });
}

}  // namespace
}  // namespace workerd::jsg::test
