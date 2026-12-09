// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#include "compilation.h"

#include "jsg.h"
#include "setup.h"

#include <workerd/util/sentry.h>

#include <algorithm>
#include <memory>

namespace workerd::jsg {
namespace {

// Cache selection is independent of the V8 operation. Returning none leaves ordinary source
// compilation (or a definition-local fallback) to the caller. An engaged empty handle means
// V8 was called and compilation failed, so callers must propagate its pending exception.
template <typename T>
kj::Maybe<v8::MaybeLocal<T>> tryCompileWithCache(Lock& js,
    v8::Local<v8::String> source,
    const v8::ScriptOrigin& origin,
    const CompilationObserver& observer,
    kj::FunctionParam<kj::Maybe<CodeCacheKey>(IsolateCodeCache&)> getCacheKey,
    IsolateCodeCache::CompileCallback<T> compile,
    kj::ArrayPtr<const kj::byte> embeddedCache = nullptr) {
  if (embeddedCache.size() > 0) {
    auto data = std::make_unique<v8::ScriptCompiler::CachedData>(
        embeddedCache.begin(), embeddedCache.size());
    v8::ScriptCompiler::Source compileSource(source, origin, data.release());
    auto result = compile(&compileSource, v8::ScriptCompiler::kConsumeCodeCache);
    if (result.IsEmpty()) return result;
    if (compileSource.GetCachedData()->rejected) {
      observer.onCompileCacheRejected(js.v8Isolate);
    } else {
      observer.onCompileCacheFound(js.v8Isolate);
    }
    return result;
  }
  KJ_IF_SOME(cache, IsolateBase::from(js.v8Isolate).tryGetCodeCache()) {
    KJ_IF_SOME(key, getCacheKey(cache)) {
      return cache.compile<T>(js.v8Isolate, key, source, origin, observer, compile);
    }
  }
  return kj::none;
}

// Answers V8's per-function compile hint queries from a sorted list of function positions.
// V8 asks once for each function it would otherwise compile lazily, while compiling the module.
struct CompileHintsLookup {
  kj::ArrayPtr<const int> positions;
  size_t eagerFunctionCount = 0;

  // A v8::CompileHintCallback. Must not throw: V8 calls it from inside its parser.
  static bool shouldCompileEagerly(int position, void* data) {
    auto& lookup = *static_cast<CompileHintsLookup*>(data);
    bool hinted = std::binary_search(lookup.positions.begin(), lookup.positions.end(), position);
    if (hinted) ++lookup.eagerFunctionCount;
    return hinted;
  }
};

bool spanStartLess(const FunctionSpan& a, const FunctionSpan& b) {
  return a.start_position < b.start_position;
}

// Answers V8's per-function skip span queries from a list of spans sorted by `start_position`.
struct FunctionSpansLookup {
  kj::ArrayPtr<const FunctionSpan> spans;

  // A v8::FunctionSpanCallback. Must not throw: V8 calls it from inside its parser.
  static bool findSpan(int position, FunctionSpan* outSpan, void* data) {
    auto& lookup = *static_cast<FunctionSpansLookup*>(data);
    auto it = std::lower_bound(lookup.spans.begin(), lookup.spans.end(), position,
        [](const FunctionSpan& span, int pos) { return span.start_position < pos; });
    if (it == lookup.spans.end() || it->start_position != position) {
      return false;
    }
    *outSpan = *it;
    return true;
  }
};

v8::MaybeLocal<v8::Module> compileModuleWithHints(jsg::Lock& js,
    v8::Local<v8::String> content,
    const v8::ScriptOrigin& origin,
    ConsumedCompileHints hints,
    const CompilationObserver& observer) {
  kj::Array<int> sortedHints;
  if (hints.positions.size() > 1 &&
      !std::is_sorted(hints.positions.begin(), hints.positions.end())) {
    sortedHints = kj::heapArray(hints.positions);
    std::sort(sortedHints.begin(), sortedHints.end());
    hints.positions = sortedHints;
  }

  kj::Array<FunctionSpan> sortedSpans;
  if (hints.spans.size() > 1 &&
      !std::is_sorted(hints.spans.begin(), hints.spans.end(), spanStartLess)) {
    sortedSpans = kj::heapArray(hints.spans);
    std::sort(sortedSpans.begin(), sortedSpans.end(), spanStartLess);
    hints.spans = sortedSpans;
  }

  // V8 only calls these callbacks and writes stats during CompileModule(), so they can live on
  // the stack.
  CompileHintsLookup hintsLookup{.positions = hints.positions};
  FunctionSpansLookup spansLookup{.spans = hints.spans};
  v8::FunctionSpanConsumeStats spanStats;
  int rawOptions = v8::ScriptCompiler::kNoCompileOptions;
  if (hints.positions.size() > 0) {
    rawOptions |= v8::ScriptCompiler::kConsumeCompileHints;
  }
  if (hints.spans.size() > 0) {
    rawOptions |= v8::ScriptCompiler::kConsumeFunctionSpans;
  }

  kj::Maybe<v8::ScriptCompiler::Source> source;
  if (hints.positions.size() > 0) {
    source.emplace(content, origin, &CompileHintsLookup::shouldCompileEagerly, &hintsLookup);
  } else {
    source.emplace(content, origin);
  }
  auto& compileSource = KJ_ASSERT_NONNULL(source);
  if (hints.spans.size() > 0) {
    compileSource.SetFunctionSpanCallback(&FunctionSpansLookup::findSpan, &spansLookup, &spanStats);
  }

  v8::Local<v8::Module> module;
  if (!v8::ScriptCompiler::CompileModule(
          js.v8Isolate, &compileSource, static_cast<v8::ScriptCompiler::CompileOptions>(rawOptions))
           .ToLocal(&module)) {
    return {};
  }
  if (hints.positions.size() > 0) {
    observer.onCompileHintsConsumed(
        js.v8Isolate, hints.positions.size(), hintsLookup.eagerFunctionCount);
  }
  if (hints.spans.size() > 0) {
    observer.onFunctionSpansConsumed(js.v8Isolate, hints.spans.size(),
        spanStats.skipped_function_count, spanStats.skipped_chars);
  }
  return module;
}

// V8's defer flag is process-wide, so a Worker without import_defer rejects the syntax here.
bool checkImportDeferAllowed(Lock& js, v8::Local<v8::Module> module) {
  if (js.isImportDeferEnabled()) return true;
  auto requests = module->GetModuleRequests();
  for (int i = 0; i < requests->Length(); i++) {
    auto request = requests->Get(i).As<v8::ModuleRequest>();
    if (request->GetPhase() == v8::ModuleImportPhase::kDefer) {
      js.v8Isolate->ThrowException(importDeferNotEnabledError(js));
      return false;
    }
  }
  return true;
}

}  // namespace

void IsolateCompileHints::record(Lock& js, kj::StringPtr name, v8::Local<v8::Module> module) {
  auto& instances =
      modules.findOrCreate(name, [&]() -> decltype(modules)::Entry { return {kj::str(name), {}}; });
  instances.add(v8::Global<v8::Module>(js.v8Isolate, module));
}

kj::Array<ProducedCompileHints> IsolateCompileHints::collect(
    Lock& js, CollectFunctionSpans collectSpans) const {
  kj::Vector<ProducedCompileHints> result;
  for (auto& entry: modules) {
    kj::Vector<int> positions;
    kj::Vector<FunctionSpan> allSpans;
    CompileHintsParseStats stats;
    bool hasStats = false;
    for (auto& module: entry.value) {
      auto local = module.Get(js.v8Isolate);
      auto collector = local->GetUnboundModuleScript()->GetCompileHintsCollector();
      auto modulePositions = collector->GetCompileHints(js.v8Isolate);
      positions.addAll(kj::arrayPtr(modulePositions.data(), modulePositions.size()));
      if (!hasStats) {
        stats = collector->GetParseStats(js.v8Isolate);
        if (collectSpans) {
          auto moduleSpans = collector->GetFunctionSpans(js.v8Isolate);
          allSpans.addAll(kj::arrayPtr(moduleSpans.data(), moduleSpans.size()));
        }
        hasStats = true;
      }
    }
    if (positions.size() > 1) {
      std::sort(positions.begin(), positions.end());
      positions.truncate(std::unique(positions.begin(), positions.end()) - positions.begin());
    }
    // Sort spans by start_position, deduplicate, and exclude functions that ran during validation
    // (those belong in `functionPositions` for eager compilation instead of being skipped).
    if (allSpans.size() > 1) {
      std::sort(allSpans.begin(), allSpans.end(), spanStartLess);
      allSpans.truncate(std::unique(allSpans.begin(), allSpans.end(),
                            [](const FunctionSpan& a, const FunctionSpan& b) {
        return a.start_position == b.start_position;
      }) - allSpans.begin());
    }
    kj::Vector<FunctionSpan> coldSpans;
    if (allSpans.size() > 0) {
      coldSpans.reserve(allSpans.size());
      size_t posIdx = 0;
      for (const auto& span: allSpans) {
        while (posIdx < positions.size() && positions[posIdx] < span.start_position) {
          ++posIdx;
        }
        if (posIdx < positions.size() && positions[posIdx] == span.start_position) {
          continue;
        }
        coldSpans.add(span);
      }
    }
    result.add(ProducedCompileHints{
      .name = kj::str(entry.key),
      .functionPositions = positions.releaseAsArray(),
      .functionSpans = coldSpans.releaseAsArray(),
      .parseStats = stats,
    });
  }
  return result.releaseAsArray();
}

void IsolateCompileHints::discard() {
  modules.clear();
}

v8::Local<v8::Value> importDeferNotEnabledError(Lock& js) {
  return v8::Exception::SyntaxError(
      js.str("import defer requires the \"import_defer\" compatibility flag and the new module "
             "registry"_kj));
}

kj::Array<ProducedCompileHints> getProducedCompileHints(
    Lock& js, CollectFunctionSpans collectSpans) {
  KJ_IF_SOME(hints, IsolateBase::from(js.v8Isolate).tryGetCompileHints()) {
    return js.withinHandleScope([&]() { return hints.collect(js, collectSpans); });
  }
  return {};
}

kj::Array<int> getProducedCompileHints(Lock& js, v8::Local<v8::Module> module) {
  auto positions =
      module->GetUnboundModuleScript()->GetCompileHintsCollector()->GetCompileHints(js.v8Isolate);
  std::sort(positions.begin(), positions.end());
  positions.erase(std::unique(positions.begin(), positions.end()), positions.end());
  return kj::heapArray<int>(positions.data(), positions.size());
}

namespace {

v8::MaybeLocal<v8::Module> compileModuleImpl(Lock& js,
    v8::Local<v8::String> source,
    const v8::ScriptOrigin& origin,
    const CompilationObserver& observer,
    kj::FunctionParam<kj::Maybe<CodeCacheKey>(IsolateCodeCache&)> getCacheKey,
    const ModuleCompilationOptions& options) {
  KJ_IF_SOME(name, options.bundleModuleName) {
    KJ_IF_SOME(hints, IsolateBase::from(js.v8Isolate).tryGetCompileHints()) {
      v8::ScriptCompiler::Source compileSource(source, origin);
      v8::Local<v8::Module> module;
      if (!v8::ScriptCompiler::CompileModule(
              js.v8Isolate, &compileSource, v8::ScriptCompiler::kProduceCompileHints)
               .ToLocal(&module)) {
        return {};
      }
      hints.record(js, name, module);
      return module;
    }
  }
  auto compile = [&](v8::ScriptCompiler::Source* compileSource,
                     v8::ScriptCompiler::CompileOptions compileOptions) {
    // A store miss compiles as it would without a store, with the module's hints. V8 cannot
    // consume hints together with a code cache, so a hit ignores them.
    if (compileOptions == v8::ScriptCompiler::kNoCompileOptions && !options.compileHints.empty()) {
      return compileModuleWithHints(js, source, origin, options.compileHints, observer);
    }
    return v8::ScriptCompiler::CompileModule(js.v8Isolate, compileSource, compileOptions);
  };
  KJ_IF_SOME(result,
      tryCompileWithCache<v8::Module>(
          js, source, origin, observer, getCacheKey, compile, options.embeddedCache)) {
    return result;
  }
  KJ_IF_SOME(cache, options.sharedCache) {
    return cache.compile(js, source, origin, observer, options.compileHints);
  }
  if (!options.compileHints.empty()) {
    return compileModuleWithHints(js, source, origin, options.compileHints, observer);
  }
  v8::ScriptCompiler::Source compileSource(source, origin);
  return v8::ScriptCompiler::CompileModule(js.v8Isolate, &compileSource);
}

}  // namespace

v8::MaybeLocal<v8::Module> compileModule(Lock& js,
    v8::Local<v8::String> source,
    const v8::ScriptOrigin& origin,
    const CompilationObserver& observer,
    kj::FunctionParam<kj::Maybe<CodeCacheKey>(IsolateCodeCache&)> getCacheKey,
    const ModuleCompilationOptions& options) {
  v8::Local<v8::Module> module;
  if (!compileModuleImpl(js, source, origin, observer, getCacheKey, options).ToLocal(&module) ||
      !checkImportDeferAllowed(js, module)) {
    return {};
  }
  return module;
}

v8::MaybeLocal<v8::Module> SharedModuleCompilationCache::compile(Lock& js,
    v8::Local<v8::String> source,
    const v8::ScriptOrigin& origin,
    const CompilationObserver& observer,
    ConsumedCompileHints compileHints) const {
  v8::Local<v8::Module> module;
  bool needsCache = true;
  kj::Maybe<uint64_t> rejectedGeneration;
  {
    // Retain the shared lock while V8 reads the slot's borrowed bytes. Other replicas may
    // consume the same entry concurrently, but cannot replace it until compilation finishes.
    auto lock = cachedData.lockShared();
    std::unique_ptr<v8::ScriptCompiler::CachedData> data;
    KJ_IF_SOME(cached, lock->data) {
      data = std::make_unique<v8::ScriptCompiler::CachedData>(cached->data, cached->length);
      if (data->CompatibilityCheck(js.v8Isolate) != v8::ScriptCompiler::CachedData::kSuccess) {
        rejectedGeneration = lock->generation;
        data.reset();
        LOG_WARNING_ONCE("NOSENTRY Cached data for an ESM module failed its compatibility check");
      }
    }
    if (data == nullptr && !compileHints.empty()) {
      if (!compileModuleWithHints(js, source, origin, compileHints, observer).ToLocal(&module)) {
        return {};
      }
    } else {
      auto options = data == nullptr ? v8::ScriptCompiler::kNoCompileOptions
                                     : v8::ScriptCompiler::kConsumeCodeCache;
      v8::ScriptCompiler::Source compileSource(source, origin, data.release());
      if (!v8::ScriptCompiler::CompileModule(js.v8Isolate, &compileSource, options)
               .ToLocal(&module)) {
        return {};
      }
      if (options == v8::ScriptCompiler::kConsumeCodeCache) {
        if (compileSource.GetCachedData()->rejected) {
          rejectedGeneration = lock->generation;
          LOG_WARNING_ONCE("NOSENTRY Cached data for an ESM module was rejected");
        } else {
          needsCache = false;
          observer.onCompileCacheFound(js.v8Isolate);
        }
      }
    }
  }
  if (rejectedGeneration != kj::none) observer.onCompileCacheRejected(js.v8Isolate);
  if (needsCache) {
    auto lock = cachedData.lockExclusive();
    // Another replica may already have replaced the rejected entry while we changed locks.
    KJ_IF_SOME(generation, rejectedGeneration) {
      if (lock->generation == generation) lock->data = kj::none;
    }
    if (lock->data == kj::none && !js.isPreparingSnapshot()) {
      if (!lock->compiled) {
        // Serializing is wasted work unless another replica compiles this definition, so the
        // first one only marks the slot.
        lock->compiled = true;
      } else if (auto ptr = v8::ScriptCompiler::CreateCodeCache(module->GetUnboundModuleScript())) {
        lock->data = kj::Own<v8::ScriptCompiler::CachedData>(
            ptr, kj::_::HeapDisposer<v8::ScriptCompiler::CachedData>::instance);
        ++lock->generation;
        observer.onCompileCacheGenerated(js.v8Isolate);
      } else {
        observer.onCompileCacheGenerationFailed(js.v8Isolate);
      }
    }
  }
  return module;
}

v8::MaybeLocal<v8::Function> compileFunction(Lock& js,
    kj::StringPtr source,
    const v8::ScriptOrigin& origin,
    kj::Maybe<v8::Local<v8::Object>> contextExtension,
    const CompilationObserver& observer) {
  auto content = js.str(source);
  auto compile = [&](v8::ScriptCompiler::Source* source,
                     v8::ScriptCompiler::CompileOptions options) {
    KJ_IF_SOME(extension, contextExtension) {
      return v8::ScriptCompiler::CompileFunction(
          js.v8Context(), source, 0, nullptr, 1, &extension, options);
    }
    return v8::ScriptCompiler::CompileFunction(
        js.v8Context(), source, 0, nullptr, 0, nullptr, options);
  };
  KJ_IF_SOME(result,
      tryCompileWithCache<v8::Function>(
          js, content, origin, observer, [&](IsolateCodeCache& cache) -> kj::Maybe<CodeCacheKey> {
    auto unit = contextExtension == kj::none ? CodeCacheKey::Unit::FUNCTION
                                             : CodeCacheKey::Unit::FUNCTION_WITH_CONTEXT;
    return cache.keyFor(unit, source);
  }, compile)) {
    return result;
  }
  v8::ScriptCompiler::Source compileSource(content, origin);
  return compile(&compileSource, v8::ScriptCompiler::kNoCompileOptions);
}

v8::MaybeLocal<v8::UnboundScript> compileScript(Lock& js,
    kj::StringPtr source,
    const v8::ScriptOrigin& origin,
    ScriptCompilationMode mode,
    const CompilationObserver& observer) {
  auto content = js.str(source);
  auto compile = [&](v8::ScriptCompiler::Source* source,
                     v8::ScriptCompiler::CompileOptions options) {
    return v8::ScriptCompiler::CompileUnboundScript(js.v8Isolate, source, options);
  };
  KJ_IF_SOME(result,
      tryCompileWithCache<v8::UnboundScript>(
          js, content, origin, observer, [&](IsolateCodeCache& cache) -> kj::Maybe<CodeCacheKey> {
    if (mode == ScriptCompilationMode::INTERNAL) return kj::none;
    return cache.keyFor(CodeCacheKey::Unit::CLASSIC_SCRIPT, source);
  }, compile)) {
    return result;
  }
  v8::ScriptCompiler::Source compileSource(content, origin);
  return compile(&compileSource, v8::ScriptCompiler::kNoCompileOptions);
}

}  // namespace workerd::jsg
