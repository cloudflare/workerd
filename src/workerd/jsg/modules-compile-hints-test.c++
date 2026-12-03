// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#include "jsg-test.h"

#include <workerd/jsg/modules-new.h>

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
    check(module->Evaluate(js.v8Context()));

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
    ModuleRegistry::ModuleInfo info(
        js, "main.js", SOURCE.asArray(), compileCache, observer, compileHints);
    auto module = info.module.getHandle(js);
    check(module->InstantiateModule(js.v8Context(), &resolveNothing));
    check(module->Evaluate(js.v8Context()));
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
  registry->add(
      libPath, ModuleRegistry::ModuleInfo(js, "lib.js", LIB_SOURCE.asArray(), observer, libHints));
  auto mainPath = kj::Path::parse("main.js");
  registry->add(mainPath,
      ModuleRegistry::ModuleInfo(js, "main.js", MAIN_SOURCE.asArray(), observer, mainHints));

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
        bundle.addEsmModule(
            "main.js", copyToArc(SOURCE), modules::Module::Flags::ESM, kj::none, hints);
      } else {
        bundle.addEsmModule("main.js", SOURCE.asArray(), modules::Module::Flags::ESM, hints);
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
  bundle.addEsmModule("main.js", SOURCE.asArray(), modules::Module::Flags::ESM, hints);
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
    ModuleRegistry::ModuleInfo info(js, "main.js", SOURCE.asArray(), cache, observer, hints);
    KJ_EXPECT(observer.calls == 0);
    auto module = info.module.getHandle(js);
    check(module->InstantiateModule(js.v8Context(), &resolveNothing));
    check(module->Evaluate(js.v8Context()));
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
      check(module->Evaluate(js.v8Context()));

      auto produced = getProducedCompileHints(js);
      KJ_ASSERT(produced.size() == 1);
      producedHints = kj::mv(produced[0].functionPositions);
      producedSpans = kj::mv(produced[0].functionSpans);
      KJ_EXPECT(produced[0].parseStats.top_level_skippable_chars > 0);
    });
  }

  // `hot` is in `producedHints` and must be excluded from `producedSpans`.
  int hotPos = startPosition(SPAN_SOURCE, "hot");
  KJ_EXPECT(producedHints.size() == 1);
  KJ_EXPECT(producedHints[0] == hotPos);
  // Cold skippable functions: coldWithNested, coldSecondWithNested, coldEval, greet, coldSuper,
  // coldDeep (6 total).
  KJ_ASSERT(producedSpans.size() == 6, producedSpans.size());
  for (const auto& span: producedSpans) {
    KJ_EXPECT(span.start_position != hotPos);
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
  KJ_EXPECT((findSpan("coldEval").flags & FunctionSpan::kCallsEval) != 0);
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
      ModuleRegistry::ModuleInfo info(
          js, "span.js", SPAN_SOURCE.asArray(), nullptr, observer, producedHints, producedSpans);
      KJ_EXPECT(observer.calls == 1);
      KJ_EXPECT(observer.lastEagerFunctionCount == 1);
      KJ_EXPECT(observer.spanCalls == 1);
      KJ_EXPECT(observer.lastSpanCount == 6);
      KJ_EXPECT(observer.lastSkippedFunctionCount == 6);
      KJ_EXPECT(observer.lastSkippedChars > 0);
      auto module = info.module.getHandle(js);
      check(module->InstantiateModule(js.v8Context(), &resolveNothing));
      check(module->Evaluate(js.v8Context()));
      verifyExecution(js, getNamespace(js, module));
    });
  }

  // New registry (including shared code-cache generation + deserialization with skipped functions):
  {
    const auto base = "file:///bundle/"_url;
    modules::ModuleBundle::BundleBuilder bundle(base);
    bundle.addEsmModule("span.js", SPAN_SOURCE.asArray(), modules::Module::Flags::ESM,
        producedHints, producedSpans);
    auto registry = NewRegistry::Builder(base).add(bundle.finish()).finish();
    HintsObserver observer;
    // Isolate 1: compiles with hints + spans, calls all skipped functions.
    withNewRegistry(*registry, [&](jsg::Lock& js) {
      verifyExecution(js, resolveNewNamespace(js, "span.js"));
    }, CollectCompileHints::NO, observer);
    KJ_EXPECT(observer.spanCalls == 1);
    KJ_EXPECT(observer.lastSkippedFunctionCount == 6);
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
class TopClass {
  method(x) { return x * 2; }
}
const nested = (function() {
  function nestedFunc() { return 42; }
  return nestedFunc;
})();
export const keep = [topSkippable, topArrow, TopClass, nested];
)JS"_kj;

  HintsIsolate isolate(v8System, newIsolateGroup(), nullptr, kj::heap<IsolateObserver>());
  withContext(isolate, [&](jsg::Lock& js) {
    CompilationObserver observer;
    IsolateBase::from(js.v8Isolate).enableCompileHints();
    ModuleRegistry::ModuleInfo info(js, "stats.js", STATS_SOURCE.asArray(), observer);
    auto module = info.module.getHandle(js);
    check(module->InstantiateModule(js.v8Context(), &resolveNothing));
    check(module->Evaluate(js.v8Context()));

    auto produced = getProducedCompileHints(js);
    KJ_ASSERT(produced.size() == 1);
    const auto& stats = produced[0].parseStats;
    KJ_EXPECT(stats.top_level_skippable_chars > 0, stats.top_level_skippable_chars);
    KJ_EXPECT(stats.top_level_arrow_chars > 0, stats.top_level_arrow_chars);
    KJ_EXPECT(stats.top_level_class_method_chars > 0, stats.top_level_class_method_chars);
    KJ_EXPECT(stats.nested_lazy_chars > 0, stats.nested_lazy_chars);
    KJ_EXPECT(produced[0].functionSpans.size() == 1, produced[0].functionSpans.size());
  });
}

KJ_TEST("malformed function spans fall back safely to preparsing") {
  constexpr kj::StringPtr FALLBACK_SOURCE = R"JS(
export function good(a, b) { return a + b; }
export function badEnd(x) { return x * 3; }
export function badLen(x) { return x + 10; }
export function badFlags(x) { return x - 1; }
)JS"_kj;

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

  HintsIsolate isolate(v8System, newIsolateGroup(), nullptr, kj::heap<IsolateObserver>());
  withContext(isolate, [&](jsg::Lock& js) {
    HintsObserver observer;
    ModuleRegistry::ModuleInfo info(
        js, "fallback.js", FALLBACK_SOURCE.asArray(), nullptr, observer, nullptr, malformed);
    auto module = info.module.getHandle(js);
    check(module->InstantiateModule(js.v8Context(), &resolveNothing));
    check(module->Evaluate(js.v8Context()));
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

}  // namespace
}  // namespace workerd::jsg::test
