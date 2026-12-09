// Copyright (c) 2017-2022 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#include "compilation.h"
#include "jsg.h"
#include "setup.h"
#include "util.h"

#include <v8-wasm.h>

#include <kj/mutex.h>

#include <algorithm>
#include <span>

namespace workerd::jsg {

namespace {

// Generalized module resolution callback that handles both evaluation and source phase imports
template <bool IsSourcePhase>
v8::MaybeLocal<std::conditional_t<IsSourcePhase, v8::Object, v8::Module>> resolveModuleCallback(
    v8::Local<v8::Context> context,
    v8::Local<v8::String> specifier,
    v8::Local<v8::FixedArray> import_attributes,
    v8::Local<v8::Module> referrer) {
  // Exceptions must not unwind through V8's Module::Instantiate(), which would leave the graph
  // half-linked.
  using ReturnType = std::conditional_t<IsSourcePhase, v8::Object, v8::Module>;
  return liftKj<v8::MaybeLocal<ReturnType>>(
      Lock::current().v8Isolate, [&]() -> v8::MaybeLocal<ReturnType> {
    auto& js = Lock::current();
    v8::MaybeLocal<ReturnType> result;

    // The specification for import attributes strongly recommends that embedders
    // reject import attributes and types they do not understand/implement. This
    // is because import attributes can alter the interpretation of a module and
    // are considered to be part of the unique key for caching a module.
    // Throwing an error for things we do not understand is the safest thing to do.
    // However, historically we have not followed this guideline in the spec
    // and unfortunately there are applications deployed that will break if we
    // started enforcing that guideline without a compat flag.
    if (!import_attributes.IsEmpty() && import_attributes->Length() > 0) {
      JSG_REQUIRE(!js.getThrowOnUnrecognizedImportAssertion(), Error,
          "Unrecognized import attributes specified");
    }

    js.tryCatch([&] {
      auto registry = getModulesForResolveCallback(js.v8Isolate);
      KJ_REQUIRE(registry != nullptr, "didn't expect resolveCallback() now");

      auto ref = KJ_ASSERT_NONNULL(registry->resolve(js, referrer),
          "referrer passed to resolveCallback isn't in modules table");

      auto spec = kj::str(specifier);

      if (isNodeJsCompatEnabled(js)) {
        KJ_IF_SOME(nodeSpec, checkNodeSpecifier(spec)) {
          spec = kj::mv(nodeSpec);
        }
      }

      // Handle process module redirection based on enable_nodejs_process_v2 flag
      if constexpr (!IsSourcePhase) {
        if (spec == "node:process") {
          auto specifierPath =
              kj::Path::parse(isNodeJsProcessV2Enabled(js) ? "node-internal:process_exports"_kj
                                                           : "node-internal:legacy_process"_kj);
          KJ_IF_SOME(info,
              registry->resolve(
                  js, specifierPath, kj::none, ModuleRegistry::ResolveOption::INTERNAL_ONLY)) {
            result = info.module.getHandle(js.v8Isolate);
            return;
          }
        }
      }

      // If the referrer module is a built-in, it is only permitted to resolve
      // internal modules. If the worker bundle provided an override for a builtin,
      // then internalOnly will be false.
      bool internalOnly =
          ref.type == ModuleRegistry::Type::BUILTIN || ref.type == ModuleRegistry::Type::INTERNAL;

      kj::Path targetPath = ([&] {
        KJ_TRY {
          // If the specifier begins with one of our known prefixes, let's not resolve
          // it against the referrer.
          if (internalOnly || spec.startsWith("node:") || spec.startsWith("cloudflare:") ||
              spec.startsWith("workerd:")) {
            return kj::Path::parse(spec);
          }
          return ref.specifier.parent().eval(spec);
        }
        KJ_CATCH(_) {
          JSG_FAIL_REQUIRE(TypeError, "Invalid module specifier \"", spec,
              "\".\n  imported from \"", ref.specifier.toString(), "\".");
        }
      })();

      KJ_IF_SOME(resolved,
          registry->resolve(js, targetPath, ref.specifier,
              internalOnly ? ModuleRegistry::ResolveOption::INTERNAL_ONLY
                           : ModuleRegistry::ResolveOption::DEFAULT,
              ModuleRegistry::ResolveMethod::IMPORT, spec.asPtr())) {
        if constexpr (!IsSourcePhase) {
          result = resolved.module.getHandle(js);
        } else {
          KJ_IF_SOME(sourceObject, resolved.getModuleSourceObject(js)) {
            result = sourceObject;
          } else {
            js.throwException(js.v8Ref(v8::Exception::SyntaxError(js.strIntern(
                kj::str("Source phase import not available for module: ", targetPath.toString(),
                    ".\n  imported from \"", ref.specifier.toString(), "\"")))));
            return;
          }
        }
      } else {
        // This is a bit annoying. If the module was not found, then
        // we need to check to see if it is a prefixed specifier. If it is,
        // we'll try again with only the specifier and not the ref.specifier
        // as parent. We have to do it this way just in case the worker bundle
        // is using the prefix itself. (which isn't likely but is possible).
        // We only need to do this if internalOnly is false.
        if (!internalOnly && (spec.startsWith("node:") || spec.startsWith("cloudflare:"))) {
          KJ_IF_SOME(resolve,
              registry->resolve(js, kj::Path::parse(spec), ref.specifier,
                  ModuleRegistry::ResolveOption::DEFAULT, ModuleRegistry::ResolveMethod::IMPORT,
                  spec.asPtr())) {
            if constexpr (!IsSourcePhase) {
              result = resolve.module.getHandle(js);
            } else {
              js.throwException(js.v8Ref(v8::Exception::SyntaxError(js.strIntern(
                  kj::str("Source phase import not available for module: ", targetPath.toString(),
                      ".\n  imported from \"", ref.specifier.toString(), "\"")))));
              return;
            }
            return;
          }
        }
        JSG_FAIL_REQUIRE(Error, "No such module \"", targetPath.toString(),
            "\".\n  imported from \"", ref.specifier.toString(), "\"");
      }
    }, [&](Value value) {
      // We do not call js.throwException here since that will throw a JsExceptionThrown,
      // which we do not want here. Instead, we'll schedule an exception on the isolate
      // directly and set the result to an empty v8::MaybeLocal.
      js.v8Isolate->ThrowException(value.getHandle(js));
      result = v8::MaybeLocal<ReturnType>();
    });

    // V8 aborts the process if asked to link a graph that reaches a module which is still
    // kEvaluating. That happens when a graph linked during a module's evaluation (a nested
    // require() or dynamic import) imports that module back. Fail the link instead.
    if constexpr (!IsSourcePhase) {
      v8::Local<v8::Module> resolved;
      if (result.ToLocal(&resolved) && resolved->GetStatus() == v8::Module::Status::kEvaluating) {
        js.v8Isolate->ThrowException(
            js.v8Error(kj::str("Circular dependency when resolving module: ", specifier)));
        return {};
      }
    }

    return result;
  });
}

// Implementation of `v8::Module::SyntheticModuleEvaluationSteps`, which is called to initialize
// the exports on a synthetic module. Obnoxiously, you can only initialize the exports in this
// callback; V8 will crash if you try to call `SetSyntheticModuleExport()` from anywhere else.
v8::MaybeLocal<v8::Promise> evaluateSyntheticModuleCallback(
    v8::Local<v8::Context> context, v8::Local<v8::Module> module) {
  auto& js = Lock::current();
  v8::EscapableHandleScope scope(js.v8Isolate);
  v8::MaybeLocal<v8::Promise> result;

  KJ_IF_SOME(exception, kj::runCatchingExceptions([&]() {
    auto registry = getModulesForResolveCallback(js.v8Isolate);
    auto ref = KJ_ASSERT_NONNULL(registry->resolve(js, module),
        "module passed to evaluateSyntheticModuleCallback isn't in modules table");

    // V8 doc comments say this callback must always return an already-resolved promise... I don't
    // know what the point of that is but I guess we'd better do what it says.
    const auto makeResolvedPromise = [&]() {
      v8::Local<v8::Promise::Resolver> resolver;
      if (!v8::Promise::Resolver::New(context).ToLocal(&resolver)) {
        // Return empty local and allow error to propagate.
        return v8::Local<v8::Promise>();
      }
      if (!resolver->Resolve(context, js.v8Undefined()).IsJust()) {
        // Return empty local and allow error to propagate.
        return v8::Local<v8::Promise>();
      }
      return resolver->GetPromise();
    };

    auto& synthetic = KJ_REQUIRE_NONNULL(ref.module.maybeSynthetic, "Not a synthetic module.");
    auto defaultStr = js.strIntern("default"_kj);

    KJ_SWITCH_ONEOF(synthetic) {
      KJ_CASE_ONEOF(info, ModuleRegistry::CapnpModuleInfo) {
        bool success = true;
        success = success &&
            module->SetSyntheticModuleExport(js.v8Isolate, defaultStr, info.fileScope.getHandle(js))
                .IsJust();
        for (auto& decl: info.topLevelDecls) {
          success = success &&
              module
                  ->SetSyntheticModuleExport(
                      js.v8Isolate, v8StrIntern(js.v8Isolate, decl.key), decl.value.getHandle(js))
                  .IsJust();
        }

        if (success) {
          result = makeResolvedPromise();
        } else {
          // leave `result` empty to propagate the JS exception
        }
      }
      KJ_CASE_ONEOF(info, ModuleRegistry::CommonJsModuleInfo) {
        // NOLINTNEXTLINE(custom-raw-v8-trycatch): only rejects with what it caught.
        v8::TryCatch catcher(js.v8Isolate);
        // const_cast is safe here because we're protected by the isolate js.
        auto& commonjs = const_cast<ModuleRegistry::CommonJsModuleInfo&>(info);
        try {
          commonjs.evalFunc(js);
          auto exports = commonjs.getExports(js);
          if (module->SetSyntheticModuleExport(js.v8Isolate, defaultStr, exports).IsJust()) {
            KJ_IF_SOME(obj, exports.tryCast<JsObject>()) {
              KJ_IF_SOME(exports, ref.module.maybeNamedExports) {
                for (auto& name: exports) {
                  // Ignore default... just in case someone was silly enough to include it.
                  if (name == "default"_kj) continue;
                  auto val = obj.get(js, name);
                  if (!module->SetSyntheticModuleExport(js.v8Isolate, js.strIntern(name), val)
                           .IsJust()) {
                    break;
                  }
                }
              }
            }
            result = makeResolvedPromise();
          }
        } catch (const JsExceptionThrown&) {
          if (catcher.CanContinue()) catcher.ReThrow();
          // leave `result` empty to propagate the JS exception
        }
      }
      KJ_CASE_ONEOF(info, ModuleRegistry::TextModuleInfo) {
        if (module->SetSyntheticModuleExport(js.v8Isolate, defaultStr, info.value.getHandle(js))
                .IsJust()) {
          result = makeResolvedPromise();
        } else {
          // leave 'result' empty to propagate the JS exception
        }
      }
      KJ_CASE_ONEOF(info, ModuleRegistry::DataModuleInfo) {
        if (module->SetSyntheticModuleExport(js.v8Isolate, defaultStr, info.value.getHandle(js))
                .IsJust()) {
          result = makeResolvedPromise();
        } else {
          // leave 'result' empty to propagate the JS exception
        }
      }
      KJ_CASE_ONEOF(info, ModuleRegistry::WasmModuleInfo) {
        if (module->SetSyntheticModuleExport(js.v8Isolate, defaultStr, info.value.getHandle(js))
                .IsJust()) {
          result = makeResolvedPromise();
        } else {
          // leave 'result' empty to propagate the JS exception
        }
      }
      KJ_CASE_ONEOF(info, ModuleRegistry::JsonModuleInfo) {
        if (module->SetSyntheticModuleExport(js.v8Isolate, defaultStr, info.value.getHandle(js))
                .IsJust()) {
          result = makeResolvedPromise();
        } else {
          // leave 'result' empty to propagate the JS exception
        }
      }
      KJ_CASE_ONEOF(info, ModuleRegistry::ObjectModuleInfo) {
        if (module->SetSyntheticModuleExport(js.v8Isolate, defaultStr, info.value.getHandle(js))
                .IsJust()) {
          result = makeResolvedPromise();
        } else {
          // leave 'result' empty to propagate the JS exception
        }
      }
    }
  })) {
    // V8 doc comments say in the case of an error, throw the error and return an empty Maybe.
    // I.e. NOT a rejected promise. OK...
    js.v8Isolate->ThrowException(js.exceptionToJsValue(kj::mv(exception)).getHandle(js));
    result = v8::Local<v8::Promise>();
  }

  return scope.EscapeMaybe(result);
}

// Returns false, with no exception pending, if `module`'s graph cannot be linked.
bool tryInstantiate(Lock& js, v8::Local<v8::Module> module) {
  return js.tryCatch([&] {
    jsg::check(module->InstantiateModule(
        js.v8Context(), resolveModuleCallback<false>, resolveModuleCallback<true>));
    return true;
  }, [](Value) { return false; });
}

// Links and evaluates `module` from a microtask. Nested evaluation never drains the queue, so it
// runs once the evaluation in progress has unwound to depth 0, when no module that `module`
// imports is still kEvaluating.
v8::Local<v8::Promise> deferInstantiation(Lock& js, v8::Local<v8::Module> module) {
  return js.resolvedPromise()
      .then(js, [module = js.v8Ref(module)](Lock& js) mutable -> Value {
    auto handle = module.getHandle(js);
    if (handle->GetStatus() == v8::Module::Status::kUninstantiated) {
      jsg::check(handle->InstantiateModule(
          js.v8Context(), resolveModuleCallback<false>, resolveModuleCallback<true>));
    }
    // A microtask cannot drain the queue it runs from, so evaluate as if nested: a top-level
    // await hands back its pending promise, which the ongoing drain then settles.
    Lock::ModuleEvaluationScope nested(js);
    KJ_IF_SOME(pending,
        instantiateModule(js, handle, InstantiateModuleOptions::ALLOW_PENDING_EVALUATION)) {
      return js.v8Ref<v8::Value>(pending);
    }
    return js.v8Ref<v8::Value>(js.v8Undefined());
  }).consumeHandle(js);
}

}  // namespace

v8::MaybeLocal<v8::Promise> rejectDynamicImportWithPhase(
    v8::Local<v8::Context> context, v8::ModuleImportPhase phase) {
  auto& js = Lock::current();
  // As V8 rejects import.source() when the embedder registers no phase callback.
  auto error = phase == v8::ModuleImportPhase::kDefer ? importDeferNotEnabledError(js)
                                                      : js.v8Error("Not supported"_kj);
  v8::Local<v8::Promise::Resolver> resolver;
  if (!v8::Promise::Resolver::New(context).ToLocal(&resolver) ||
      resolver->Reject(context, error).IsNothing()) {
    return {};
  }
  return resolver->GetPromise();
}

ModuleRegistry* getModulesForResolveCallback(v8::Isolate* isolate) {
  return &KJ_ASSERT_NONNULL(jsg::getAlignedPointerFromEmbedderData<ModuleRegistry>(
      isolate->GetCurrentContext(), jsg::ContextPointerSlot::MODULE_REGISTRY));
}

kj::Maybe<v8::Local<v8::Promise>> instantiateModule(
    jsg::Lock& js, v8::Local<v8::Module>& module, InstantiateModuleOptions options) {
  KJ_ASSERT(!module.IsEmpty());
  auto isolate = js.v8Isolate;
  auto context = js.v8Context();

  auto status = module->GetStatus();

  // If the previous instantiation failed, throw the exception.
  if (status == v8::Module::Status::kErrored) {
    isolate->ThrowException(module->GetException());
    throw jsg::JsExceptionThrown();
  }

  // Nothing to do if the module is already evaluated.
  if (status == v8::Module::Status::kEvaluated || status == v8::Module::Status::kEvaluating) {
    return kj::none;
  }

  if (status == v8::Module::Status::kUninstantiated) {
    // A nested dynamic import may reach a module that is still kEvaluating, and so cannot be
    // linked until that evaluation finishes. Its caller accepts a promise, so link it later
    // rather than fail. A link that fails for any other reason fails again then, rejecting the
    // import.
    if (js.isEvaluatingModule() && options == InstantiateModuleOptions::ALLOW_PENDING_EVALUATION) {
      if (!tryInstantiate(js, module)) {
        return deferInstantiation(js, module);
      }
    } else {
      jsg::check(module->InstantiateModule(
          context, resolveModuleCallback<false>, resolveModuleCallback<true>));
    }
  }

  v8::Local<v8::Promise> prom;
  {
    Lock::ModuleEvaluationScope moduleEvaluationScope(js);
    prom = jsg::check(module->Evaluate(context)).As<v8::Promise>();
  }

  if (module->IsGraphAsync() && prom->State() == v8::Promise::kPending) {
    // If top level await has been disable, error.
    JSG_REQUIRE(options != InstantiateModuleOptions::NO_TOP_LEVEL_AWAIT, Error,
        "Top-level await in module is not permitted at this time.");
  }

  // Draining while an ancestor module is still kEvaluating can fire an async module's
  // fulfillment callback early and trip a fatal V8 CHECK (status() >= kEvaluatingAsync), so
  // when nested we must never drain. A synchronous graph is already settled and needs no drain
  // (this covers every internal builtin).
  if (js.isEvaluatingModule()) {
    switch (prom->State()) {
      case v8::Promise::kFulfilled:
        return kj::none;
      case v8::Promise::kRejected:
        isolate->ThrowException(module->GetException());
        throw jsg::JsExceptionThrown();
      case v8::Promise::kPending:
        // Callers that cannot chain on the promise (require(), the main module) have no way to
        // settle this, so for them it is an error.
        JSG_REQUIRE(options == InstantiateModuleOptions::ALLOW_PENDING_EVALUATION, Error,
            "Top-level await in module is unsettled.");
        return prom;
    }
    KJ_UNREACHABLE;
  }

  // At depth 0 draining is safe, and we do it unconditionally so that any promises scheduled
  // during top-level evaluation are settled even if not directly awaited. Worker code depends
  // on this, e.g. a bare `import(...).catch(...)` in the entrypoint.
  js.runMicrotasks();

  switch (prom->State()) {
    case v8::Promise::kPending:
      // Let's make sure nobody is depending on modules awaiting on pending promises.
      JSG_FAIL_REQUIRE(Error, "Top-level await in module is unsettled.");
    case v8::Promise::kRejected:
      // Since we don't actually support I/O when instantiating a worker, we don't return the
      // promise from module->Evaluate, which means we lose any errors that happen during
      // instantiation if we don't throw the rejection exception here.
      isolate->ThrowException(module->GetException());
      throw jsg::JsExceptionThrown();
    case v8::Promise::kFulfilled:
      break;
  }
  return kj::none;
}

// ===================================================================================

namespace {

static CompilationObserver::Option convertOption(ModuleInfoCompileOption option) {
  switch (option) {
    case ModuleInfoCompileOption::BUILTIN:
      return CompilationObserver::Option::BUILTIN;
    case ModuleInfoCompileOption::BUNDLE:
      return CompilationObserver::Option::BUNDLE;
  }
  KJ_UNREACHABLE;
}

// Compiles an ES module named `name`. `compile` receives the module's origin and does the
// actual compilation.
template <typename Compile>
v8::Local<v8::Module> compileEsmModule(jsg::Lock& js,
    kj::StringPtr name,
    ModuleInfoCompileOption option,
    const CompilationObserver& observer,
    Compile&& compile) {
  // destroy the observer after compilation finished to indicate the end of the process.
  auto compilationObserver =
      observer.onEsmCompilationStart(js.v8Isolate, name, convertOption(option));

  // Must pass true for `is_module`, but we can skip everything else.
  constexpr int resourceLineOffset = 0;
  constexpr int resourceColumnOffset = 0;
  constexpr bool resourceIsSharedCrossOrigin = false;
  constexpr int scriptId = -1;
  constexpr bool resourceIsOpaque = false;
  constexpr bool isWasm = false;
  constexpr bool isModule = true;
  v8::ScriptOrigin origin(v8StrIntern(js.v8Isolate, name), resourceLineOffset, resourceColumnOffset,
      resourceIsSharedCrossOrigin, scriptId, {}, resourceIsOpaque, isWasm, isModule);
  return jsg::check(compile(origin));
}

v8::Local<v8::Module> createSyntheticModule(
    jsg::Lock& js, kj::StringPtr name, kj::Maybe<kj::ArrayPtr<const kj::StringPtr>> maybeExports) {
  v8::LocalVector<v8::String> exportNames(js.v8Isolate);
  exportNames.push_back(v8StrIntern(js.v8Isolate, "default"_kj));
  KJ_IF_SOME(exports, maybeExports) {
    exportNames.reserve(exports.size());
    for (auto& name: exports) {
      exportNames.push_back(v8StrIntern(js.v8Isolate, name));
    }
  }
  return v8::Module::CreateSyntheticModule(js.v8Isolate, v8StrIntern(js.v8Isolate, name),
      std::span<const v8::Local<v8::String>>(exportNames.data(), exportNames.size()),
      &evaluateSyntheticModuleCallback);
}
}  // namespace

intptr_t getSyntheticModuleEvalRef() {
  return reinterpret_cast<intptr_t>(&evaluateSyntheticModuleCallback);
}

ModuleRegistry::ModuleInfo::ModuleInfo(
    jsg::Lock& js, v8::Local<v8::Module> module, kj::Maybe<SyntheticModuleInfo> maybeSynthetic)
    : module(js.v8Isolate, module),
      maybeSynthetic(kj::mv(maybeSynthetic)) {}

ModuleRegistry::ModuleInfo::ModuleInfo(jsg::Lock& js,
    kj::StringPtr name,
    kj::ArrayPtr<const char> content,
    const CompilationObserver& observer,
    ConsumedCompileHints compileHints)
    : ModuleInfo(js, name, content, nullptr, observer, compileHints) {}

ModuleRegistry::ModuleInfo::ModuleInfo(jsg::Lock& js,
    kj::StringPtr name,
    kj::ArrayPtr<const char> content,
    kj::ArrayPtr<const kj::byte> compileCache,
    const CompilationObserver& observer,
    ConsumedCompileHints compileHints)
    : ModuleInfo(js,
          compileEsmModule(js,
              name,
              ModuleInfoCompileOption::BUNDLE,
              observer,
              [&](const v8::ScriptOrigin& origin) {
                return compileModule(js, jsg::v8Str(js.v8Isolate, content), origin, observer,
                    [&](IsolateCodeCache& cache) -> kj::Maybe<CodeCacheKey> {
                  return cache.keyFor(CodeCacheKey::Unit::LEGACY_REGISTRY_ESM, content);
                },
                    {.embeddedCache = compileCache,
                      .compileHints = compileHints,
                      .bundleModuleName = name});
              })) {}

ModuleRegistry::ModuleInfo::ModuleInfo(jsg::Lock& js,
    kj::StringPtr name,
    StaticExternalStringSource content,
    kj::ArrayPtr<const kj::byte> compileCache,
    const CompilationObserver& observer)
    : ModuleInfo(js,
          compileEsmModule(js,
              name,
              ModuleInfoCompileOption::BUILTIN,
              observer,
              [&](const v8::ScriptOrigin& origin) {
                return compileModule(js, jsg::newExternalString(js, content), origin, observer,
                    [&](IsolateCodeCache& cache) -> kj::Maybe<CodeCacheKey> {
                  if (!cache.cachesBuiltins()) return kj::none;
                  return codeCacheKeyForModule(content);
                }, {.embeddedCache = compileCache});
              })) {}

ModuleRegistry::ModuleInfo::ModuleInfo(jsg::Lock& js,
    kj::StringPtr name,
    kj::Arc<OwnedAscii> content,
    kj::ArrayPtr<const kj::byte> compileCache,
    const CompilationObserver& observer)
    : ModuleInfo(js,
          compileEsmModule(js,
              name,
              ModuleInfoCompileOption::BUILTIN,
              observer,
              [&](const v8::ScriptOrigin& origin) {
                auto source = content->asPtr();
                return compileModule(js, jsg::newExternalOneByteString(js, kj::mv(content)), origin,
                    observer, [&](IsolateCodeCache& cache) -> kj::Maybe<CodeCacheKey> {
                  if (!cache.cachesBuiltins()) return kj::none;
                  return CodeCacheKey::compute(CodeCacheKey::Unit::ONE_BYTE_ESM, source);
                }, {.embeddedCache = compileCache});
              })) {}

ModuleRegistry::ModuleInfo::ModuleInfo(jsg::Lock& js,
    kj::StringPtr name,
    kj::Maybe<kj::ArrayPtr<const kj::StringPtr>> maybeExports,
    SyntheticModuleInfo synthetic)
    : ModuleInfo(js, createSyntheticModule(js, name, maybeExports), kj::mv(synthetic)) {
  KJ_IF_SOME(exports, maybeExports) {
    maybeNamedExports = KJ_MAP(name, exports) { return kj::str(name); };
  }
}

v8::Local<v8::Function> ModuleRegistry::CommonJsModuleInfo::compileEvalFunc(
    Lock& js, CommonJsModuleProvider& provider, kj::StringPtr name, kj::StringPtr content) {
  v8::ScriptOrigin origin(v8StrIntern(js.v8Isolate, name));
  v8::Local<v8::Object> extension = provider.getContext(js);
  return jsg::check(compileFunction(
      js, content, origin, extension, IsolateBase::from(js.v8Isolate).getObserver()));
}

jsg::JsValue ModuleRegistry::CommonJsModuleInfo::getExports(jsg::Lock& js) {
  return provider->getExports(js);
}

ModuleRegistry::CapnpModuleInfo::CapnpModuleInfo(
    Value fileScope, kj::HashMap<kj::StringPtr, jsg::Value> topLevelDecls)
    : fileScope(kj::mv(fileScope)),
      topLevelDecls(kj::mv(topLevelDecls)) {}

v8::Local<v8::WasmModuleObject> compileWasmModule(jsg::Lock& js,
    kj::ArrayPtr<const uint8_t> code,
    const CompilationObserver& observer,
    kj::Maybe<kj::ArrayPtr<const char>> sourceUrl) {
  js.requireWasmObjectAllowed();
  // destroy the observer after compilation finishes to indicate the end of the process.
  auto compilationObserver = observer.onWasmCompilationStart(js.v8Isolate, code.size());

  v8::WasmModuleObject::CompileOptions options;
  if (js.isWasmEsmIntegrationBuiltinsEnabled()) {
    options.builtins = v8::WasmModuleObject::CompileOptions::Builtins::kJsString;
    options.imported_string_constants_module = "wasm:js/string-constants";
  }
  KJ_IF_SOME(url, sourceUrl) {
    if (js.isWasmSourceUrlSupportEnabled()) {
      options.source_url = std::string_view(url.begin(), url.size());
    }
  }
  return jsg::check(v8::WasmModuleObject::Compile(
      js.v8Isolate, std::span<const uint8_t>(code.begin(), code.size()), options));
}

v8::Local<v8::WasmModuleObject> wasmModuleFromCompiled(
    jsg::Lock& js, const v8::CompiledWasmModule& compiled) {
  js.requireWasmObjectAllowed();
  return jsg::check(v8::WasmModuleObject::FromCompiledModule(js.v8Isolate, compiled));
}

v8::Local<v8::WasmModuleObject> CompiledWasmModuleHolder::getOrCompile(jsg::Lock& js,
    kj::ArrayPtr<const kj::byte> wireBytes,
    const CompilationObserver& observer) const {
  auto& slot = compiled[js.isWasmEsmIntegrationBuiltinsEnabled() ? 1 : 0];
  {
    auto lock = slot.lockShared();
    KJ_IF_SOME(module, *lock) {
      auto metrics = observer.onWasmCompilationFromCacheStart(js.v8Isolate);
      return wasmModuleFromCompiled(js, module);
    }
  }

  // Compile without holding the lock, so a thread that finds the holder empty never blocks on
  // another thread's compile. Concurrent first loads then each compile once.
  auto module = compileWasmModule(js, wireBytes, observer);
  auto lock = slot.lockExclusive();
  if (*lock == kj::none) {
    *lock = module->GetCompiledModule();
  }
  return module;
}

// ======================================================================================

kj::Maybe<kj::OneOf<kj::String, ModuleRegistry::ModuleInfo>> tryResolveFromFallbackService(Lock& js,
    const kj::Path& specifier,
    kj::Maybe<const kj::Path&>& referrer,
    CompilationObserver& observer,
    ModuleRegistry::ResolveMethod method,
    kj::Maybe<kj::StringPtr> rawSpecifier) {
  auto& isolateBase = IsolateBase::from(js.v8Isolate);
  KJ_IF_SOME(fallback, isolateBase.tryGetModuleFallback()) {
    kj::Maybe<kj::String> maybeRef;
    KJ_IF_SOME(ref, referrer) {
      maybeRef = ref.toString(true);
    }
    return fallback(js, specifier.toString(true), kj::mv(maybeRef), observer, method, rawSpecifier);
  }
  return kj::none;
}

JsValue ModuleRegistry::requireImpl(Lock& js, ModuleInfo& info, RequireImplOptions options) {
  auto module = info.module.getHandle(js);

  // If the module status is evaluating or instantiating then the module is likely
  // has a circular dependency on itself. If the module is a CommonJS or NodeJS
  // module, we can return the exports object directly here.
  if (module->GetStatus() == v8::Module::Status::kEvaluating ||
      module->GetStatus() == v8::Module::Status::kInstantiating) {
    KJ_IF_SOME(synth, info.maybeSynthetic) {
      KJ_IF_SOME(cjs, synth.tryGet<ModuleRegistry::CommonJsModuleInfo>()) {
        return cjs.getExports(js);
      }
    }
  }

  // When using require(...) we previously allowed the required modules to use
  // top-level await. With a compat flag we disable use of top-level await but
  // ONLY when the module is synchronously required. The same module being imported
  // either statically or dynamically can still use TLA. This aligns with behavior
  // being implemented in other JS runtimes.
  auto& isolateBase = IsolateBase::from(js.v8Isolate);
  jsg::InstantiateModuleOptions opts = jsg::InstantiateModuleOptions::DEFAULT;
  if (!isolateBase.isTopLevelAwaitEnabled()) {
    opts = jsg::InstantiateModuleOptions::NO_TOP_LEVEL_AWAIT;

    // If the module was already evaluated, let's check if it is async.
    // If it is, we will throw an error. This case can happen if a previous
    // attempt to require the module failed because the module was async.
    if (module->GetStatus() == v8::Module::kEvaluated) {
      JSG_REQUIRE(!module->IsGraphAsync(), Error,
          "Top-level await in module is not permitted at this time.");
    }
  }

  jsg::instantiateModule(js, module, opts);

  if (info.maybeSynthetic == kj::none) {
    // If the module is an ESM and the __cjsUnwrapDefault flag is set to true, we will
    // always return the default export regardless of the options.
    // Otherwise fallback to the options. This is an early version of the "module.exports"
    // convention that Node.js finally adopted for require(esm) that was not officially
    // adopted but there are a handful of modules in the ecosystem that supported it
    // early. It's trivial for us to support here so let's just do so.
    JsObject obj(module->GetModuleNamespace().As<v8::Object>());
    if (obj.get(js, "__cjsUnwrapDefault"_kj) == js.boolean(true)) {
      return obj.get(js, "default"_kj);
    }
    // If the ES Module namespace exports a "module.exports" key then that will be the
    // export that is returned by the require(...) call per Node.js' recently added
    // require(esm) support.
    // See: https://nodejs.org/docs/latest/api/modules.html#loading-ecmascript-modules-using-require
    if (obj.has(js, "module.exports"_kj)) {
      // We only want to return the value if it is explicitly specified, otherwise we'll
      // always be returning undefined.
      return obj.get(js, "module.exports"_kj);
    }
  }

  // Originally, require returned an object like `{default: module.exports}` when we really
  // intended to return the module exports raw. We should be extracting `default` here.
  // When Node.js recently finally adopted require(esm), they adopted the default behavior
  // of exporting the module namespace, which is fun. We'll stick with our default here for
  // now but users can get Node.js-like behavior by switching off the
  // exportCommonJsDefaultNamespace compat flag.
  if (options == RequireImplOptions::EXPORT_DEFAULT) {
    return JsValue(check(module->GetModuleNamespace().As<v8::Object>()->Get(
        js.v8Context(), v8StrIntern(js.v8Isolate, "default"))));
  }

  // When the flag is disabled, return the original module namespace
  // to maintain backward compatibility (same object as ESM import returns).
  if (!isRequireReturnsDefaultExportEnabled(js)) {
    return JsValue(module->GetModuleNamespace());
  }

  // When require_returns_default_export flag is enabled:
  // 1. If module has default export: return it directly (it should be mutable)
  // 2. If no default export: return a mutable copy of the namespace
  // This matches Node.js require(esm) behavior and allows monkey-patching.
  // See: https://github.com/cloudflare/workerd/issues/5844

  JsObject moduleNamespace(module->GetModuleNamespace().As<v8::Object>());
  if (moduleNamespace.has(js, "default"_kj)) {
    // Default export should be a regular mutable object, return it directly.
    // No caching needed here since we're returning the module's own default export.
    // Note: Modules should NOT re-export namespace objects as their default.
    // If they do, the default export will be read-only which breaks monkey-patching.
    return moduleNamespace.get(js, "default"_kj);
  }

  // No default export - return a cached mutable copy of the namespace, or create one.
  KJ_IF_SOME(cached, info.maybeMutableExports) {
    return JsValue(cached.getHandle(js));
  }
  auto mutableExports = createMutableModuleExports(js, moduleNamespace);
  info.maybeMutableExports = V8Ref<v8::Object>(js.v8Isolate, mutableExports);
  return mutableExports;
}

}  // namespace workerd::jsg
