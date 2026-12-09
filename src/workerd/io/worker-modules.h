#pragma once

#include <workerd/api/commonjs.h>
#include <workerd/api/modules.h>
#include <workerd/api/pyodide/pyodide.h>
#include <workerd/io/io-context.h>
#include <workerd/io/worker.h>
#include <workerd/jsg/modules-new.h>
#include <workerd/util/strong-bool.h>

#include <pyodide/pyodide_static.capnp.h>
#include <pyodide/python-entrypoint.embed.h>

#include <capnp/blob.h>
#include <capnp/schema-loader.h>
#include <capnp/schema.h>

// This header provides utilities for setting up the ModuleRegistry for a worker.
// It is meant to be included in only two places; workerd-api.c++ and the equivalent
// file in the internal repo. It is templated on the TypeWrapper and JsgIsolate types.

namespace workerd {
namespace api {
class ServiceWorkerGlobalScope;
}  // namespace api

WD_STRONG_BOOL(IsPythonWorker);

namespace modules::capnp {
// Helper to iterate over the nested nodes of a schema for capnp modules, filtering
// out the kinds we don't care about.
void filterNestedNodes(const auto& schemaLoader, const auto& schema, auto fn) {
  for (auto nested: schema.getProto().getNestedNodes()) {
    auto child = schemaLoader.get(nested.getId());
    switch (child.getProto().which()) {
      case ::capnp::schema::Node::FILE:
      case ::capnp::schema::Node::STRUCT:
      case ::capnp::schema::Node::INTERFACE: {
        fn(nested.getName(), child);
        break;
      }
      case ::capnp::schema::Node::ENUM:
      case ::capnp::schema::Node::CONST:
      case ::capnp::schema::Node::ANNOTATION:
        // These kinds are not implemented and cannot contain further nested scopes, so
        // don't generate anything at all for now.
        break;
    }
  }
}

// This is used only by the original module registry implementation in both workerd
// and the internal project. It collects the exports and instantiates the exports of
// a capnp module at the same time and returns a ModuleInfo for the original registry.
// The new module registry variation uses a different approach where the exports are
// collected up front by the exports are instantiated lazily when the module is actually
// resolved.
template <typename JsgIsolate>
jsg::ModuleRegistry::ModuleInfo addCapnpModule(
    typename JsgIsolate::Lock& lock, uint64_t typeId, kj::StringPtr name) {
  const auto& schemaLoader = lock.template getCapnpSchemaLoader<api::ServiceWorkerGlobalScope>();
  auto schema = schemaLoader.get(typeId);
  auto fileScope = lock.v8Ref(lock.wrap(lock.v8Context(), schema).template As<v8::Value>());
  kj::Vector<kj::StringPtr> exports;
  kj::HashMap<kj::StringPtr, jsg::Value> topLevelDecls;

  filterNestedNodes(schemaLoader, schema, [&](auto name, const auto& child) {
    // topLevelDecls are the actual exported values...
    topLevelDecls.insert(
        name, lock.v8Ref(lock.wrap(lock.v8Context(), child).template As<v8::Value>()));
    // ... while exports is just the list of names
    exports.add(name);
  });

  return jsg::ModuleRegistry::ModuleInfo(lock, name, exports.asPtr().asConst(),
      jsg::ModuleRegistry::CapnpModuleInfo(kj::mv(fileScope), kj::mv(topLevelDecls)));
}
}  // namespace modules::capnp

// The compiled code of a Wasm module provided by another isolate, if that isolate compiled it
// with the same compile options this one would use.
//
// A compiled module keeps the source URL it was compiled with. With wasm_source_url_support, that
// URL must be the module's name in this isolate's bundle, which the other isolate can't know, so
// the module is recompiled. If the other isolate had the flag, the module may carry that isolate's
// module name, so an isolate without the flag recompiles too, to get V8's hash URL.
inline kj::Maybe<v8::CompiledWasmModule> sharedCompiledWasmModule(
    const Worker::Script::WasmModule& content, const CompatibilityFlags::Reader& featureFlags) {
  if (featureFlags.getWasmSourceUrlSupport() || content.compiledWithWasmSourceUrlSupport) {
    return kj::none;
  }
  KJ_IF_SOME(compiled, content.compiledModule) {
    if (content.compiledWithEsmIntegrationBuiltins ==
        featureFlags.getWasmEsmIntegrationBuiltins()) {
      return compiled;
    }
  }
  return kj::none;
}

// Creates an instance of the (new) ModuleRegistry. This method provides the
// initialization logic that is agnostic to the Worker::Api implementation,
// but accepts a callback parameter to handle the Worker::Api-specific details.
//
// Note: this is a big template but it will only be called from two places in
// the codebase, one for workerd and one for the internal project. It depends
// on the TypeWrapper specific to each project.
template <typename TypeWrapper>
kj::Arc<jsg::modules::ModuleRegistry> newWorkerModuleRegistry(
    kj::Maybe<const Worker::Script::ModulesSource&> maybeSource,
    const CompatibilityFlags::Reader& featureFlags,
    const jsg::Url& bundleBase,
    auto setupForApi,
    jsg::modules::ModuleRegistry::Builder::Options options =
        jsg::modules::ModuleRegistry::Builder::Options::NONE,
    const jsg::ModuleSource* moduleSource = nullptr) {
  jsg::modules::ModuleRegistry::Builder builder(bundleBase, options);

  // This callback is used when a module is being loaded to arrange evaluating the
  // module outside of the current IoContext.
  builder.setEvalCallback(
      [](jsg::Lock& js, const auto& module, auto v8Module, const auto& observer) -> jsg::JsPromise {
    // Creating the SuppressIoContextScope here ensures that the current IoContext,
    // if any, is moved out of the way while we are evaluating.
    SuppressIoContextScope suppressIoContextScope;
    KJ_DASSERT(!IoContext::hasCurrent(), "Module evaluation must not be in an IoContext");
    // Evaluation runs outside of any IoContext, so without a TmpDirStoreScope
    // getCurrentWorkingDirectory() has nothing to read and process.cwd() falls
    // back to "/" (and chdir() fails with EPERM). Provide the same isolate-vfs
    // scope the top-level bootstrap (worker.c++) and the legacy dynamic import
    // path use, so cwd is /bundle while evaluating. The bootstrap already
    // provides one while the main module is evaluated, so only create one when
    // none is current — the scope asserts against nesting. Temporary files
    // created during evaluation are discarded with the scope, matching the
    // top-level behavior.
    auto evaluate = [&]() -> jsg::JsPromise {
      JSG_TRY(js) {
        auto ret = jsg::check(v8Module->Evaluate(js.v8Context()));
        KJ_ASSERT(ret->IsPromise());
        return jsg::JsPromise(ret.template As<v8::Promise>());
      }
      JSG_CATCH(exception) {
        return js.rejectedJsPromise(jsg::JsValue(exception.getHandle(js)));
      }
    };
    if (TmpDirStoreScope::hasCurrent()) {
      return evaluate();
    }
    TmpDirStoreScope tmpDirStoreScope;
    return evaluate();
  });

  // Add the module bundles that are built into the runtime.
  api::registerBuiltinModules<TypeWrapper>(builder, featureFlags, moduleSource);

  bool hasPythonModules = false;

  // Add the module bundles that are configured by the worker (if any)
  // The only case where maybeSource is none is when the worker is using
  // the old service worker script format or "inherit", in which case
  // we will initialize a module registry with the built-ins, extensions,
  // etc but no worker bundle modules will be added.
  KJ_IF_SOME(source, maybeSource) {
    // Register any capnp schemas contained in the source bundle
    auto& schemaLoader = builder.getSchemaLoader();
    for (auto schema: source.capnpSchemas) {
      schemaLoader.load(schema);
    }

    jsg::modules::ModuleBundle::BundleBuilder bundleBuilder(bundleBase);
    using namespace workerd::api::pyodide;

    for (auto& def: source.modules) {
      KJ_SWITCH_ONEOF(def.content) {
        KJ_CASE_ONEOF(content, Worker::Script::EsModule) {
          jsg::modules::Module::Flags flags = jsg::modules::Module::Flags::ESM;
          // The configured entry-point module gets the MAIN flag (import.meta.main).
          // Entry points are required to be ESM (enforced at resolution via
          // RequireOption::REQUIRE_ESM), so a non-ESM main module never receives
          // the flag here; the worker fails at startup instead.
          if (def.name == source.mainModule) {
            flags = flags | jsg::modules::Module::Flags::MAIN;
          }
          // Worker bundle storage is not necessarily static: transpiled source
          // can be backed by a temporary rust::String, and an embedder's source
          // may be backed by a fetched response. Copy it once into shared storage
          // so V8 external strings can safely outlive the registry.
          bundleBuilder.addEsmModule(def.name, jsg::copyToArc(content.body), flags,
              builder.newCodeCacheKey(content.body), content.compileHints);
          break;
        }
        KJ_CASE_ONEOF(content, Worker::Script::TextModule) {
          // The content.body resides in memory that outlives the module registry
          // (see the ESM comment above for the ownership details). It will not be
          // copied into a JS string until the module is actually evaluated.
          bundleBuilder.addSyntheticModule(def.name,
              jsg::modules::Module::newTextModuleHandler(content.body), nullptr,
              jsg::modules::Module::ContentType::TEXT);
          break;
        }
        KJ_CASE_ONEOF(content, Worker::Script::DataModule) {
          // The content.body resides in memory that outlives the module registry
          // (see the ESM comment above for the ownership details). It will not be
          // copied into a JS array buffer until the module is actually evaluated.
          bundleBuilder.addSyntheticModule(def.name,
              jsg::modules::Module::newDataModuleHandler(content.body), nullptr,
              jsg::modules::Module::ContentType::DATA);
          break;
        }
        KJ_CASE_ONEOF(content, Worker::Script::WasmModule) {
          // The content.body resides in memory that outlives the module registry
          // (see the ESM comment above for the ownership details). If the module was
          // already compiled in another isolate, the compiled code is passed along to
          // avoid recompilation.
          bundleBuilder.addWasmModule(
              def.name, content.body, sharedCompiledWasmModule(content, featureFlags));
          break;
        }
        KJ_CASE_ONEOF(content, Worker::Script::JsonModule) {
          // The content.body resides in memory that outlives the module registry
          // (see the ESM comment above for the ownership details). It will not be
          // parsed into a JS value until the module is actually evaluated.
          bundleBuilder.addSyntheticModule(def.name,
              jsg::modules::Module::newJsonModuleHandler(content.body), nullptr,
              jsg::modules::Module::ContentType::JSON);
          break;
        }
        KJ_CASE_ONEOF(content, Worker::Script::CommonJsModule) {
          kj::ArrayPtr<const kj::StringPtr> named;
          KJ_IF_SOME(n, content.namedExports) {
            named = n;
          }
          bundleBuilder.addSyntheticModule(def.name,
              jsg::modules::Module::newCjsStyleModuleHandler<api::CommonJsModuleContext,
                  TypeWrapper>(content.body),
              KJ_MAP(name, named) { return kj::str(name); });
          break;
        }
        KJ_CASE_ONEOF(content, Worker::Script::PythonModule) {
          // Python workers always use the original module registry:
          // isNewModuleRegistryEnabled() returns false whenever python_workers
          // is set. Python modules can therefore only reach this point when
          // the bundle contains python modules without the python_workers
          // compatibility flag, which is a user configuration error (matching
          // the error the legacy path reports for the same mistake).
          if (!featureFlags.getPythonWorkers()) {
            KJ_FAIL_REQUIRE("The python_workers compatibility flag is required to use Python.");
          }
          KJ_FAIL_REQUIRE("Python modules are not supported with the new module registry");
          // TODO(later): When the new module registry supports python workers,
          // the entrypoint module is registered here:
          // hasPythonModules = true;
          // bundleBuilder.addEsmModule(def.name, kj::StringPtr(PYTHON_ENTRYPOINT));
        }
        KJ_CASE_ONEOF(content, Worker::Script::ObsoletePythonRequirement) {
          // Handled separately
          break;
        }
        KJ_CASE_ONEOF(content, Worker::Script::CapnpModule) {
          // For the new module registry, the implementation is a bit different than
          // the original. Up front we collect only the names of the exports since we
          // need to know those when we create the synthetic module. The actual exports
          // themselves, however, are instantiated lazily when the module is actually
          // resolved and evaluated.
          auto& schemaLoader = builder.getSchemaLoader();
          auto schema = schemaLoader.get(content.typeId);
          kj::Vector<kj::String> exports;
          modules::capnp::filterNestedNodes(schemaLoader, schema,
              [&](auto name, const capnp::Schema& child) { exports.add(kj::str(name)); });

          bundleBuilder.addSyntheticModule(def.name,
              [typeId = content.typeId, &schemaLoader](jsg::Lock& js, const jsg::Url&,
                  const jsg::modules::Module::ModuleNamespace& ns,
                  const jsg::CompilationObserver& observer) {
            auto& typeWrapper = TypeWrapper::from(js.v8Isolate);
            KJ_IF_SOME(schema, schemaLoader.tryGet(typeId)) {
              return js.tryCatch([&] {
                // Set the default export...
                ns.setDefault(js,
                    jsg::JsValue(typeWrapper.wrap(js, js.v8Context(), kj::none, schema)
                                     .template As<v8::Value>()));
                // Set each of the named exports...
                // The names must match what we collected when the bundle was built.
                modules::capnp::filterNestedNodes(
                    schemaLoader, schema, [&](auto name, const auto& child) {
                  ns.set(js, name,
                      jsg::JsValue(typeWrapper.wrap(js, js.v8Context(), kj::none, child)));
                });
                return true;
              }, [&](jsg::Value exception) {
                js.v8Isolate->ThrowException(exception.getHandle(js));
                return false;
              });
            } else {
              // The schema should have been loaded when the Worker::Script was created.
              // This likely indicates an internal error of some kind.
              js.v8Isolate->ThrowException(
                  js.typeError("Invalid or unknown capnp module type identifier"));
              return false;
            }
          },
              exports.releaseAsArray());
        }
      }
    }

    builder.add(bundleBuilder.finish());
  }

  // Now perform any Worker::Api-specific setup.
  setupForApi(builder, hasPythonModules ? IsPythonWorker::YES : IsPythonWorker::NO);

  // All done!
  return builder.finish();
}

// ======================================================================================
// Legacy module registry support

namespace modules::legacy {

template <typename JsgIsolate>
v8::Local<v8::String> compileTextGlobal(
    typename JsgIsolate::Lock& lock, ::capnp::Text::Reader reader) {
  return lock.wrapNoContext(reader);
};

template <typename JsgIsolate>
v8::Local<v8::ArrayBuffer> compileDataGlobal(
    typename JsgIsolate::Lock& lock, ::capnp::Data::Reader reader) {
  return lock.wrapNoContext(kj::heapArray(reader));
};

template <typename JsgIsolate>
v8::Local<v8::WasmModuleObject> compileWasmGlobal(typename JsgIsolate::Lock& lock,
    ::capnp::Data::Reader reader,
    const jsg::CompilationObserver& observer,
    kj::Maybe<kj::ArrayPtr<const char>> sourceUrl = kj::none) {
  // Wasm compilation requires code-generation permission. The scope restores
  // the prior setting on exit: this helper also runs lazily (e.g. for modules
  // served by the fallback service), potentially inside a window where eval is
  // already permitted, and that permission must survive the compilation.
  jsg::Lock::AllowEvalScope allowEvalScope(lock, true);

  // Allow Wasm compilation to spawn a background thread for tier-up, i.e. recompiling
  // Wasm with optimizations in the background. Otherwise Wasm startup is way too slow.
  // Until tier-up finishes, requests will be handled using Liftoff-generated code, which
  // compiles fast but runs slower.
  AllowV8BackgroundThreadsScope scope;

  return jsg::compileWasmModule(lock, reader, observer, sourceUrl);
};

template <typename JsgIsolate>
v8::Local<v8::Value> compileJsonGlobal(
    typename JsgIsolate::Lock& lock, ::capnp::Text::Reader reader) {
  return jsg::check(v8::JSON::Parse(lock.v8Context(), lock.wrapNoContext(reader)));
};

// Compiles a module for the legacy module registry, returning kj::none if the module
// is a Python module or Python requirement, which are handled elsewhere.
template <typename JsgIsolate>
kj::Maybe<jsg::ModuleRegistry::ModuleInfo> tryCompileLegacyModule(jsg::Lock& js,
    kj::StringPtr name,
    const Worker::Script::ModuleContent& moduleContent,
    const jsg::CompilationObserver& observer,
    CompatibilityFlags::Reader featureFlags) {
  auto& lock = kj::downcast<typename JsgIsolate::Lock>(js);
  KJ_SWITCH_ONEOF(moduleContent) {
    KJ_CASE_ONEOF(content, Worker::Script::TextModule) {
      return jsg::ModuleRegistry::ModuleInfo(js, name, kj::none,
          jsg::ModuleRegistry::TextModuleInfo(
              js, modules::legacy::compileTextGlobal<JsgIsolate>(lock, content.body)));
    }
    KJ_CASE_ONEOF(content, Worker::Script::DataModule) {
      return jsg::ModuleRegistry::ModuleInfo(js, name, kj::none,
          jsg::ModuleRegistry::DataModuleInfo(
              js, modules::legacy::compileDataGlobal<JsgIsolate>(lock, content.body)));
    }
    KJ_CASE_ONEOF(content, Worker::Script::WasmModule) {
      v8::Local<v8::WasmModuleObject> wasmModule;
      KJ_IF_SOME(compiled, sharedCompiledWasmModule(content, featureFlags)) {
        // The module was already compiled in another isolate; share the compiled code rather
        // than recompiling the wire bytes.
        auto metrics = observer.onWasmCompilationFromCacheStart(js.v8Isolate);
        wasmModule = jsg::check(v8::WasmModuleObject::FromCompiledModule(js.v8Isolate, compiled));
      } else {
        wasmModule = modules::legacy::compileWasmGlobal<JsgIsolate>(
            lock, content.body, observer, name.asArray());
      }
      auto moduleInfo = jsg::ModuleRegistry::ModuleInfo(
          js, name, kj::none, jsg::ModuleRegistry::WasmModuleInfo(js, wasmModule));
      moduleInfo.setModuleSourceObject(lock, wasmModule.template As<v8::Object>());
      return moduleInfo;
    }
    KJ_CASE_ONEOF(content, Worker::Script::JsonModule) {
      return jsg::ModuleRegistry::ModuleInfo(js, name, kj::none,
          jsg::ModuleRegistry::JsonModuleInfo(
              js, modules::legacy::compileJsonGlobal<JsgIsolate>(lock, content.body)));
    }
    KJ_CASE_ONEOF(content, Worker::Script::EsModule) {
      return jsg::ModuleRegistry::ModuleInfo(
          js, name, content.body, observer, content.compileHints);
    }
    KJ_CASE_ONEOF(content, Worker::Script::CommonJsModule) {
      return jsg::ModuleRegistry::ModuleInfo(js, name, content.namedExports,
          jsg::ModuleRegistry::CommonJsModuleInfo(lock, name, content.body,
              kj::heap<api::CommonJsImpl<typename JsgIsolate::Lock>>(js, kj::Path::parse(name))));
    }
    KJ_CASE_ONEOF(content, Worker::Script::PythonModule) {
      // Nothing to do. Handled elsewhere.
      return kj::none;
    }
    KJ_CASE_ONEOF(content, Worker::Script::ObsoletePythonRequirement) {
      // Nothing to do. Handled elsewhere.
      return kj::none;
    }
    KJ_CASE_ONEOF(content, Worker::Script::CapnpModule) {
      return workerd::modules::capnp::addCapnpModule<JsgIsolate>(lock, content.typeId, name);
    }
  }
  KJ_UNREACHABLE;
}

template <typename JsgIsolate>
kj::Array<Worker::Script::CompiledGlobal> compileServiceWorkerGlobals(jsg::Lock& js,
    const Worker::Script::ScriptSource& source,
    const Worker::Isolate& isolate,
    const jsg::CompilationObserver& observer) {
  auto& lock = kj::downcast<typename JsgIsolate::Lock>(js);

  auto globals = source.globals.asPtr();
  auto compiledGlobals = kj::heapArrayBuilder<Worker::Script::CompiledGlobal>(globals.size());

  for (auto& global: globals) {
    js.withinHandleScope([&] {
      // Don't use String's usual TypeHandler here because we want to intern the string.
      auto name = jsg::v8StrIntern(js.v8Isolate, global.name);

      v8::Local<v8::Value> value;

      KJ_SWITCH_ONEOF(global.content) {
        KJ_CASE_ONEOF(content, Worker::Script::TextModule) {
          value =
              workerd::modules::legacy::template compileTextGlobal<JsgIsolate>(lock, content.body);
        }
        KJ_CASE_ONEOF(content, Worker::Script::DataModule) {
          value =
              workerd::modules::legacy::template compileDataGlobal<JsgIsolate>(lock, content.body);
        }
        KJ_CASE_ONEOF(content, Worker::Script::WasmModule) {
          value = workerd::modules::legacy::template compileWasmGlobal<JsgIsolate>(
              lock, content.body, observer);
        }
        KJ_CASE_ONEOF(content, Worker::Script::JsonModule) {
          value =
              workerd::modules::legacy::template compileJsonGlobal<JsgIsolate>(lock, content.body);
        }
        KJ_CASE_ONEOF(content, Worker::Script::EsModule) {
          KJ_FAIL_REQUIRE("modules not supported with mainScript");
        }
        KJ_CASE_ONEOF(content, Worker::Script::CommonJsModule) {
          KJ_FAIL_REQUIRE("modules not supported with mainScript");
        }
        KJ_CASE_ONEOF(content, Worker::Script::PythonModule) {
          KJ_FAIL_REQUIRE("modules not supported with mainScript");
        }
        KJ_CASE_ONEOF(content, Worker::Script::ObsoletePythonRequirement) {
          KJ_FAIL_REQUIRE("modules not supported with mainScript");
        }
        KJ_CASE_ONEOF(content, Worker::Script::CapnpModule) {
          KJ_FAIL_REQUIRE("modules not supported with mainScript");
        }
      }

      compiledGlobals.add(Worker::Script::CompiledGlobal{
        {lock.v8Isolate, name},
        {lock.v8Isolate, value},
      });
    });
  }

  return compiledGlobals.finish();
}

}  // namespace modules::legacy

// ===========================================================================================
// Python module support

namespace modules::python {
kj::Own<api::pyodide::PyodideMetadataReader::State> createPyodideMetadataState(
    const Worker::Script::ModulesSource& source,
    api::pyodide::IsWorkerd isWorkerd,
    api::pyodide::IsTracing isTracing,
    api::pyodide::SnapshotToDisk snapshotToDisk,
    api::pyodide::CreateBaselineSnapshot createBaselineSnapshot,
    PythonSnapshotRelease::Reader pythonRelease,
    kj::Maybe<kj::Own<api::pyodide::MemorySnapshotSource>> maybeSnapshot,
    CompatibilityFlags::Reader featureFlags);

jsg::Bundle::Reader retrievePyodideBundle(
    const api::pyodide::PythonConfig& pyConfig, kj::StringPtr version);

// Registers all the modules that are common to workerd and its embedders.
// Specialised modules like the Jaeger tracing module are registered only by embedders that
// implement them; if they are not specified in the arguments to this function then they get
// injected as "disabled" variants.
//
// This function is used by both workerd and its embedders.
//
// `pyodideWasmModuleHolder`, if given, must outlive the registry. Pyodide's pyodide.asm.wasm is
// then instantiated from it: once a Python isolate has stored a compilation there, later Python
// isolates with the same Wasm compile setting reuse it instead of compiling again.
//
// `moduleSource`, if given, provides the storage V8 reads the compiled-in PYODIDE_BUNDLE sources
// from; see jsg/module-source.h. The `pyodideBundle` sources are read where they are.
template <typename TracerApi, class Registry>
void registerPythonCommonModules(jsg::Lock& lock,
    Registry& modules,
    CompatibilityFlags::Reader featureFlags,
    jsg::Bundle::Reader pyodideBundle,
    const workerd::WorkerSource::ModulesSource& source,
    kj::Maybe<kj::Own<api::pyodide::MemorySnapshotSource>> maybeSnapshot,
    api::pyodide::IsWorkerd isWorkerd,
    api::pyodide::IsTracing isTracing,
    api::pyodide::SnapshotToDisk snapshotToDisk,
    api::pyodide::CreateBaselineSnapshot createBaselineSnapshot,
    kj::Maybe<kj::Own<api::pyodide::ArtifactBundler_State>> artifacts,
    kj::Maybe<jsg::Ref<api::pyodide::DiskCache>> diskCache,
    kj::Maybe<jsg::Ref<TracerApi>> internalJaeger,
    kj::Maybe<jsg::ModuleRegistry::ModuleCallback> maybeLimiter,
    kj::Maybe<const jsg::CompiledWasmModuleHolder&> pyodideWasmModuleHolder = kj::none,
    const jsg::ModuleSource* moduleSource = nullptr) {
  KJ_REQUIRE(featureFlags.getPythonWorkers(),
      "The python_workers compatibility flag is required to use Python.");

  // We add `pyodide:` packages here including python-entrypoint-helper.js.
  modules.addBuiltinBundle(PYODIDE_BUNDLE, kj::none, moduleSource);

  using namespace workerd::api::pyodide;
  auto pythonRelease = KJ_REQUIRE_NONNULL(getPythonSnapshotRelease(featureFlags));

  // Inject pyodide bundle.
  KJ_IF_SOME(holder, pyodideWasmModuleHolder) {
    modules.addBuiltinBundle(pyodideBundle, holder);
  } else {
    modules.addBuiltinBundle(pyodideBundle);
  }

  modules.addBuiltinModule("pyodide-internal:runtime-generated/metadata",
      lock.alloc<PyodideMetadataReader>(workerd::modules::python::createPyodideMetadataState(source,
          isWorkerd, isTracing, snapshotToDisk, createBaselineSnapshot, pythonRelease,
          kj::mv(maybeSnapshot), featureFlags)),
      jsg::ModuleRegistry::Type::INTERNAL);

  // Inject artifact bundler.
  modules.addBuiltinModule("pyodide-internal:artifacts",
      lock.alloc<api::pyodide::ArtifactBundler>(kj::mv(artifacts).orDefault(
          []() { return api::pyodide::ArtifactBundler::makeDisabledBundler(); })),
      jsg::ModuleRegistry::Type::INTERNAL);

  // Inject the Python stdlib packages that are extracted and embedded directly in the bundle.
  modules.addBuiltinModule("pyodide-internal:packages",
      api::pyodide::EmbeddedPackagesReader::fromBundle(lock, pyodideBundle),
      jsg::ModuleRegistry::Type::INTERNAL);

  // Inject a reader over the bundle's Python stdlib zip.
  modules.addBuiltinModule("pyodide-internal:python_stdlib",
      api::pyodide::ReadOnlyBuffer::fromBundleDataModule(
          lock, pyodideBundle, "pyodideRuntime-internal:python_stdlib.zip"),
      jsg::ModuleRegistry::Type::INTERNAL);

  // Inject disk cache module
  modules.addBuiltinModule("pyodide-internal:disk_cache",
      kj::mv(diskCache).orDefault([&lock]() { return lock.alloc<DiskCache>(); }),
      jsg::ModuleRegistry::Type::INTERNAL);

  // Inject the internal jaeger tracer (only implemented by embedders)
  KJ_IF_SOME(tracer, internalJaeger) {
    modules.addBuiltinModule(
        "pyodide-internal:internalJaeger", kj::mv(tracer), jsg::ModuleRegistry::Type::INTERNAL);
  } else {
    modules.addBuiltinModule("pyodide-internal:internalJaeger",
        DisabledInternalJaeger::create(lock), jsg::ModuleRegistry::Type::INTERNAL);
  }

  // Inject a WorkerFatalReporter for reporting fatal errors to Runtime Analytics.
  modules.addBuiltinModule("pyodide-internal:fatal-reporter",
      lock.alloc<api::pyodide::WorkerFatalReporter>(), jsg::ModuleRegistry::Type::INTERNAL);

  // Inject a SimplePythonLimiter
  KJ_IF_SOME(limiter, maybeLimiter) {
    modules.addBuiltinModule(
        "pyodide-internal:limiter", kj::mv(limiter), jsg::ModuleRegistry::Type::INTERNAL);
  } else {
    modules.addBuiltinModule("pyodide-internal:limiter", SimplePythonLimiter::makeDisabled(lock),
        jsg::ModuleRegistry::Type::INTERNAL);
  }
}

// This function is used to register Python Worker modules in workerd. It uses
// registerPythonCommonModules and implements other workerd-specific functionality like the disk
// cache.
template <typename JsgIsolate, class Registry>
void registerPythonWorkerdModules(jsg::Lock& lockParam,
    Registry& modules,
    CompatibilityFlags::Reader featureFlags,
    kj::Maybe<kj::Own<api::pyodide::ArtifactBundler_State>> artifacts,
    const api::pyodide::PythonConfig& pythonConfig,
    const workerd::WorkerSource::ModulesSource& source) {
  KJ_REQUIRE(featureFlags.getPythonWorkers(),
      "The python_workers compatibility flag is required to use Python.");

  auto pythonRelease = KJ_ASSERT_NONNULL(getPythonSnapshotRelease(featureFlags));
  auto version = getPythonBundleName(pythonRelease);
  auto bundle = retrievePyodideBundle(pythonConfig, version);
  auto& wasmModuleHolder =
      KJ_ASSERT_NONNULL(pythonConfig.pyodideBundleManager.getPyodideWasmModuleHolder(version));

  // Inject pyodide bootstrap module (TODO: load this from the capnproto bundle?)
  {
    Worker::Script::Module module{
      .name = source.mainModule, .content = Worker::Script::EsModule{PYTHON_ENTRYPOINT}};

    auto info = modules::legacy::tryCompileLegacyModule<JsgIsolate>(
        lockParam, module.name, module.content, modules.getObserver(), featureFlags);

    auto path = kj::Path::parse(source.mainModule);
    modules.add(path, kj::mv(KJ_REQUIRE_NONNULL(info)));
  }

  // Determine whether we are creating a baseline snapshot and/or snapshotting to/from disk. This
  // functionality is only supported in workerd.
  api::pyodide::CreateBaselineSnapshot createBaselineSnapshot(pythonConfig.createBaselineSnapshot);
  api::pyodide::SnapshotToDisk snapshotToDisk(
      pythonConfig.createSnapshot || createBaselineSnapshot);
  kj::Maybe<kj::Own<api::pyodide::MemorySnapshotSource>> snapshot = kj::none;
  KJ_IF_SOME(snapshotName, pythonConfig.loadSnapshotFromDisk) {
    auto& root = KJ_REQUIRE_NONNULL(pythonConfig.snapshotDirectory);
    kj::Path path(snapshotName);
    auto maybeFile = root->tryOpenFile(path);
    if (maybeFile == kj::none) {
      KJ_FAIL_REQUIRE("Expected to find", snapshotName, "in the package cache directory");
    }
    snapshot = api::pyodide::MemorySnapshotSource::fromBytes(
        KJ_REQUIRE_NONNULL(maybeFile)->readAllBytes());
  }

  // Create disk cache module
  auto diskCache = lockParam.alloc<api::pyodide::DiskCache>(pythonConfig.snapshotDirectory);

  modules::python::registerPythonCommonModules<api::pyodide::DisabledInternalJaeger>(lockParam,
      modules, featureFlags, bundle, source, kj::mv(snapshot), api::pyodide::IsWorkerd::YES,
      api::pyodide::IsTracing::NO, snapshotToDisk, createBaselineSnapshot, kj::mv(artifacts),
      kj::mv(diskCache), kj::none /* internalJaeger */, kj::none /* limiter */, wasmModuleHolder);
}
}  // namespace modules::python

}  // namespace workerd
