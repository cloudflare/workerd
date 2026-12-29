// Copyright (c) 2025 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#include "per-isolate-bootstrap.h"

#include <workerd/api/per-isolate-bootstrap-audit.h>
#include <workerd/api/per-isolate-native-ops.h>
#include <workerd/io/compatibility-date.h>
#include <workerd/io/worker-interface.capnp.h>
#include <workerd/jsg/jsg.h>
#include <workerd/jsg/jsvalue.h>
#include <workerd/jsg/ser.h>
#include <workerd/jsg/setup.h>
#include <workerd/jsg/util.h>
#include <workerd/util/autogate.h>
#include <workerd/util/sentry.h>
#include <workerd/util/use-perfetto-categories.h>

#include <per_isolate/per_isolate.capnp.h>

#if KJ_HAS_COMPILER_FEATURE(address_sanitizer) || defined(__SANITIZE_ADDRESS__)
#include <sanitizer/lsan_interface.h>
#endif

#include <capnp/dynamic.h>
#include <capnp/message.h>
#include <capnp/schema.h>
#include <kj/encoding.h>
#include <kj/mutex.h>

namespace workerd {

static_assert(jsg::SERIALIZATION_TAG_JS_SERIALIZABLE ==
    static_cast<uint32_t>(rpc::SerializationTag::JS_SERIALIZABLE));
static_assert(jsg::SERIALIZATION_TAG_DOM_EXCEPTION_V3 ==
    static_cast<uint32_t>(rpc::SerializationTag::DOM_EXCEPTION_V3));
static_assert(jsg::SERIALIZATION_TAG_QUOTA_EXCEEDED_ERROR ==
    static_cast<uint32_t>(rpc::SerializationTag::QUOTA_EXCEEDED_ERROR));

namespace {

// The script lookup table is the same for every context since PER_ISOLATE_BUNDLE
// is a compile-time constant. We cache it as a process-wide static to avoid
// rebuilding the HashMap on every context creation. This is safe because:
//   - The table is immutable after construction (read-only concurrent access)
//   - Keys (kj::StringPtr) and values (Module::Reader) are non-owning views
//     into the static capnp bundle data which lives for the process lifetime
//   - C++ guarantees thread-safe initialization of function-local statics
const kj::HashMap<kj::StringPtr, jsg::Module::Reader>& getScriptTable() {
  static const auto table = []() {
    jsg::Bundle::Reader bundle = PER_ISOLATE_BUNDLE;
    kj::HashMap<kj::StringPtr, jsg::Module::Reader> t;
    for (auto module: bundle.getModules()) {
      t.insert(module.getName(), module);
    }
    return t;
  }();
  return table;
}

// Parsed compat flag field: maps a JS-visible flag name to the capnp schema field.
// The schema is compiled into the binary, so these are cached per-process.
struct CompatFlagField {
  kj::StringPtr enableFlag;
  capnp::StructSchema::Field field;
};

kj::StaticArrayPtr<const CompatFlagField> getCompatFlagFields() {
  static const auto table = []() {
    auto schema = capnp::Schema::from<CompatibilityFlags>();
    kj::Vector<CompatFlagField> fields;
    for (auto field: schema.getFields()) {
      for (auto annotation: field.getProto().getAnnotations()) {
        if (annotation.getId() == COMPAT_ENABLE_FLAG_ANNOTATION_ID) {
          fields.add(CompatFlagField{
            .enableFlag = annotation.getValue().getText(),
            .field = field,
          });
          break;
        }
      }
    }
    return fields.releaseAsArray();
  }();
  return {table.begin(), table.size()};
}

// Normalize a require() specifier by stripping a leading "./" prefix.
kj::StringPtr normalizeSpecifier(kj::StringPtr specifier) {
  if (specifier.startsWith("./"_kj)) {
    return specifier.slice(2);
  }
  return specifier;
}

// Per-context state for the bootstrap require() mechanism.
// Heap-allocated and stored in the context's BOOTSTRAP_STATE embedder data slot
// so that require() remains callable for lazy evaluation after the initial
// bootstrap completes. The slot holds it as the jsg::BootstrapModules through which
// the deserializer finds classes implemented in the bootstrap scripts.
struct BootstrapState final: public jsg::BootstrapModules {
  BootstrapState(const kj::HashMap<kj::StringPtr, jsg::Module::Reader>& scripts,
      kj::Maybe<const EmbedderBootstrap&> embedder,
      const jsg::ModuleSource* moduleSource)
      : scripts(scripts),
        embedder(embedder),
        moduleSource(moduleSource) {}

  kj::Maybe<jsg::JsValue> tryGetLoadedExports(jsg::Lock& js, kj::StringPtr specifier) override {
    // The cache is populated by require() calls. If the module was never required, it won't be
    // in the cache and we return none.
    KJ_IF_SOME(cached, cache.find(normalizeSpecifier(specifier))) {
      return cached.getHandle(js);
    }
    return kj::none;
  }

  // Scripts is a const reference to the process-wide script lookup table built
  // from the compiled-in bundle. It is guaranteed to outlive this BootstrapState
  const kj::HashMap<kj::StringPtr, jsg::Module::Reader>& scripts;
  // The embedder's scripts, which the caller of runPerIsolateBootstrap() keeps alive for the
  // lifetime of the context.
  kj::Maybe<const EmbedderBootstrap&> embedder;
  // Where V8 reads script source from, if not the compiled-in bundles. Same lifetime as
  // `embedder`.
  const jsg::ModuleSource* moduleSource;
  kj::HashMap<kj::String, jsg::JsRef<jsg::JsValue>> cache;
  // Functions found by tryGetBootstrapFunction(), by module specifier, then name.
  kj::HashMap<kj::String, kj::HashMap<kj::String, jsg::JsRef<jsg::JsFunction>>> functionCache;
  kj::HashSet<kj::String> loading;
  // What nativeOps('bootstrap').getCompatFlags() returns: each compatibility enable-flag mapped to
  // whether it is set. runPostSnapshotBootstrap() sets it before main-post runs. Until then the
  // main phase is running, which must not depend on the flags, so requirePostSnapshotPhase()
  // throws, and with it getCompatFlags().
  kj::Maybe<jsg::JsRef<jsg::JsObject>> compatFlagsObj;
  jsg::JsRef<jsg::JsObject> autogatesObj;
  // The nativeOps() injected into every script.
  jsg::JsRef<jsg::JsFunction> nativeOpsFn;
  // The objects of the native ops that nativeOps() has created in the context, by name.
  kj::HashMap<kj::String, jsg::JsRef<jsg::JsObject>> nativeOpsCache;
  // The require() injected into workerd's scripts, which resolves only workerd's scripts.
  jsg::JsRef<jsg::JsFunction> requireFn;
  // The require() injected into the embedder's scripts, which also resolves the embedder's. Set
  // when there is an embedder.
  kj::Maybe<jsg::JsRef<jsg::JsFunction>> embedderRequireFn;
  // In debug builds, the context as it was before the first script ran, until
  // runPostSnapshotBootstrap() has checked it. A context from a startup snapshot has none.
  kj::Maybe<PerIsolateBootstrapAudit> audit;
  // The configuration `audit` checks, which runPostSnapshotBootstrap() records as audited once the
  // check passes.
  kj::String auditKey;
  // The primordials object, loaded before main and injected as a pseudo-global
  // into every script. Provides prototype-pollution-safe references to built-in
  // methods and constructors.
  kj::Maybe<jsg::JsRef<jsg::JsValue>> primordials;
};

// Retrieve the BootstrapState from the given context's embedder data, if it has one. Only
// runPerIsolateBootstrap() stores a jsg::BootstrapModules in the slot of a context it runs in,
// since this downcasts what the slot holds; a test supplies modules of its own with
// setBootstrapExportForTest().
kj::Maybe<BootstrapState&> tryGetBootstrapState(v8::Local<v8::Context> context) {
  KJ_IF_SOME(modules,
      jsg::getAlignedPointerFromEmbedderData<jsg::BootstrapModules>(
          context, jsg::ContextPointerSlot::BOOTSTRAP_STATE)) {
    return kj::downcast<BootstrapState>(modules);
  }
  return kj::none;
}

// Retrieve the BootstrapState from the current context's embedder data.
BootstrapState& getBootstrapState(jsg::Lock& js) {
  return KJ_REQUIRE_NONNULL(
      tryGetBootstrapState(js.v8Context()), "per-isolate bootstrap state not initialized");
}

// Both property kinds read the bootstrap module's own export of the property's name in the
// current context, never walking the prototype chain (an own accessor still runs).
static void LazyDataPropertyGetter(
    v8::Local<v8::Name> name, const v8::PropertyCallbackInfo<v8::Value>& info) {
  jsg::liftKj(info, [&]() -> v8::Local<v8::Value> {
    auto& js = jsg::Lock::from(info.GetIsolate());
    auto specifier =
        jsg::JsString(jsg::callbackData(info).As<v8::Value>().As<v8::String>()).toString(js);
    auto exports =
        KJ_ASSERT_NONNULL(requireBootstrapExport(js, specifier).tryCast<jsg::JsObject>());
    v8::Local<v8::Object> exportsObj = exports;
    auto context = js.v8Context();
    if (!jsg::check(exportsObj->HasRealNamedProperty(context, name))) {
      return js.v8Undefined();
    }
    return jsg::check(exportsObj->GetRealNamedProperty(context, name));
  });
}

// Lazy properties let V8 replace the getter on first read. For a native property
// the export controls when to store the value, since it may run user code.
enum class PropertyKind { LAZY, NATIVE };

template <PropertyKind kind>
static void DefineBootstrapDataProperty(const v8::FunctionCallbackInfo<v8::Value>& args) {
  jsg::liftKj(args, [&]() -> v8::Local<v8::Value> {
    constexpr auto opName = kind == PropertyKind::NATIVE ? "defineNativeDataProperty()"_kj
                                                         : "defineLazyDataProperty()"_kj;
    auto& js = jsg::Lock::from(args.GetIsolate());
    auto target = JSG_REQUIRE_NONNULL(
        jsg::JsValue(args[0]).tryCast<jsg::JsObject>(), TypeError, opName, " expects an object");
    JSG_REQUIRE(args[1]->IsName(), TypeError, opName, " expects a property key");
    JSG_REQUIRE(args[2]->IsString(), TypeError, opName, " expects a module specifier");
    auto attributes = args[3]->IsTrue() ? v8::PropertyAttribute::None : v8::DontEnum;
    // A property still lazy when a zygote takes its snapshot keeps its callbacks, and their data,
    // in the heap. V8 serializes an accessor's data into the isolate snapshot, which is shared by
    // every context restored from it and so cannot hold a function of this one: the data is the
    // specifier, and the getter requires the module in the context it is read in.
    jsg::isolateRegisterExternalReference(
        js.v8Isolate, reinterpret_cast<intptr_t>(&LazyDataPropertyGetter));
    if constexpr (kind == PropertyKind::NATIVE) {
      // V8's default setter replaces the native property in place on assignment.
      KJ_ASSERT(jsg::check(v8::Local<v8::Object>(target)->SetNativeDataProperty(js.v8Context(),
          args[1].As<v8::Name>(), &LazyDataPropertyGetter, nullptr, args[2], attributes)));
    } else {
      KJ_ASSERT(jsg::check(v8::Local<v8::Object>(target)->SetLazyDataProperty(
          js.v8Context(), args[1].As<v8::Name>(), &LazyDataPropertyGetter, args[2], attributes)));
    }
    return js.v8Undefined();
  });
}

static void GetCompatFlags(const v8::FunctionCallbackInfo<v8::Value>& args) {
  jsg::liftKj(args, [&]() -> v8::Local<v8::Value> {
    auto& js = jsg::Lock::from(args.GetIsolate());
    requirePostSnapshotPhase(js, "nativeOps('bootstrap').getCompatFlags()"_kj);
    return KJ_ASSERT_NONNULL(getBootstrapState(js).compatFlagsObj).getHandle(js);
  });
}

// nativeOps('bootstrap'): the bootstrap's own state and modules.
void initializeBootstrapOps(jsg::Lock& js, jsg::JsObject ops) {
  setNativeOp(js, ops, "getCompatFlags"_kj, GetCompatFlags);
  setNativeOp(
      js, ops, "defineLazyDataProperty"_kj, DefineBootstrapDataProperty<PropertyKind::LAZY>);
  setNativeOp(
      js, ops, "defineNativeDataProperty"_kj, DefineBootstrapDataProperty<PropertyKind::NATIVE>);
}

constexpr NativeOps BOOTSTRAP_NATIVE_OPS = {"bootstrap"_kj, &initializeBootstrapOps};

// The native ops named `name`, if any: nativeOps('bootstrap') or one of getPerIsolateNativeOps().
// The table is built once per process, as the script table is.
kj::Maybe<const NativeOps&> tryGetNativeOps(kj::StringPtr name) {
  static const auto table = []() {
    kj::HashMap<kj::StringPtr, const NativeOps*> t;
    t.insert(BOOTSTRAP_NATIVE_OPS.name, &BOOTSTRAP_NATIVE_OPS);
    for (auto& ops: getPerIsolateNativeOps()) {
      t.insert(ops.name, &ops);
    }
    return t;
  }();
  KJ_IF_SOME(ops, table.find(name)) {
    return *ops;
  }
  return kj::none;
}

// The V8 callback backing the nativeOps() function injected into bootstrap scripts: returns the
// object of the native ops its argument names, which it creates the first time a script in the
// context asks for it.
void nativeOpsCallback(const v8::FunctionCallbackInfo<v8::Value>& info) {
  jsg::liftKj(info, [&]() -> v8::Local<v8::Value> {
    auto& js = jsg::Lock::from(info.GetIsolate());
    auto& state = getBootstrapState(js);
    auto str = JSG_REQUIRE_NONNULL(jsg::JsValue(info[0]).tryCast<jsg::JsString>(), TypeError,
        "nativeOps() expects a string argument");
    auto name = str.toString(js);
    KJ_IF_SOME(cached, state.nativeOpsCache.find(name)) {
      return v8::Local<v8::Value>(cached.getHandle(js));
    }
    auto& ops = JSG_REQUIRE_NONNULL(
        tryGetNativeOps(name), TypeError, "nativeOps() has no ops named '", name, "'");
    auto obj = js.objNoProto();
    ops.initialize(js, obj);
    // Every script in the context shares the object, so it is frozen: no script can replace an op
    // that the others call.
    jsg::check(
        v8::Local<v8::Object>(obj)->SetIntegrityLevel(js.v8Context(), v8::IntegrityLevel::kFrozen));
    state.nativeOpsCache.insert(kj::mv(name), obj.addRef(js));
    return v8::Local<v8::Value>(obj);
  });
}

// The pseudo-global variables that scripts access directly (e.g. `require`, `primordials`).
// Each script is compiled as a function taking them as parameters, in this order.
// gen-compile-cache (src/rust/gen-compile-cache/cxx-bridge.c++) compiles the scripts with the
// same parameter list, which must match for V8 to accept the cache.
//
// They are parameters rather than the properties of a context extension object because an
// extension object makes V8 resolve every free variable in the script (`undefined` included)
// with a dynamic lookup slot: a runtime call that walks the context chain on every access,
// even in optimized code.
constexpr kj::StringPtr PSEUDO_GLOBAL_NAMES[] = {
  "require"_kj,
  "autogates"_kj,
  "module"_kj,
  "exports"_kj,
  "primordials"_kj,
  "nativeOps"_kj,
};
constexpr size_t PSEUDO_GLOBAL_COUNT = kj::size(PSEUDO_GLOBAL_NAMES);

// The values of PSEUDO_GLOBAL_NAMES for a script, in the same order.
v8::LocalVector<v8::Value> pseudoGlobalValues(jsg::Lock& js,
    BootstrapState& state,
    const jsg::JsObject& moduleObj,
    const jsg::JsObject& exportsObj,
    kj::Maybe<jsg::JsFunction> require) {
  v8::LocalVector<v8::Value> values(js.v8Isolate,
      {
        js.v8Undefined(),  // require
        v8::Local<v8::Value>(state.autogatesObj.getHandle(js)),
        v8::Local<v8::Value>(moduleObj),
        v8::Local<v8::Value>(exportsObj),
        js.v8Undefined(),  // primordials
        v8::Local<v8::Value>(state.nativeOpsFn.getHandle(js)),
      });
  KJ_ASSERT(values.size() == PSEUDO_GLOBAL_COUNT);

  KJ_IF_SOME(fn, require) {
    values[0] = v8::Local<v8::Value>(fn);
  }
  KJ_IF_SOME(primordials, state.primordials) {
    values[4] = v8::Local<v8::Value>(primordials.getHandle(js));
  }
  return values;
}

// Which scripts a require() function resolves: workerd's only, or the embedder's as well.
enum class RequireScope { WORKERD, EMBEDDER };

// The implementation of both require() functions injected into bootstrap scripts.
void requireImpl(const v8::FunctionCallbackInfo<v8::Value>& info, RequireScope scope) {
  jsg::liftKj(info.GetIsolate(), [&] {
    auto& js = jsg::Lock::from(info.GetIsolate());
    auto& state = getBootstrapState(js);

    js.withinHandleScope([&] {
      KJ_REQUIRE(info.Length() >= 1 && info[0]->IsString(), "require() expects a string argument");

      auto specifierUtf8 = jsg::JsValue(info[0]).toString(js);
      auto normalized = normalizeSpecifier(specifierUtf8);

      // workerd's scripts cannot see the embedder's, even once they are cached.
      bool isEmbedderScript = false;
      KJ_IF_SOME(embedder, state.embedder) {
        isEmbedderScript = embedder.isInNamespace(normalized);
      }
      KJ_REQUIRE(!isEmbedderScript || scope == RequireScope::EMBEDDER,
          "per-isolate bootstrap: workerd's scripts cannot require the embedder's", normalized);

      // Check cache.
      KJ_IF_SOME(cached, state.cache.find(normalized)) {
        info.GetReturnValue().Set(v8::Local<v8::Value>(cached.getHandle(js)));
        return;
      }

      // Cycle detection.
      KJ_REQUIRE(!state.loading.contains(normalized),
          "circular dependency in per-isolate bootstrap", normalized);

      // Look up the script in its bundle, and the require() it gets: the embedder's scripts
      // resolve everything, workerd's only workerd's, and primordials nothing.
      kj::Maybe<jsg::Module::Reader> maybeScript;
      kj::Maybe<jsg::JsFunction> scriptRequire;
      if (isEmbedderScript) {
        maybeScript = KJ_ASSERT_NONNULL(state.embedder).tryGetScript(normalized);
        scriptRequire = KJ_ASSERT_NONNULL(state.embedderRequireFn).getHandle(js);
      } else {
        KJ_IF_SOME(found, state.scripts.find(normalized)) {
          maybeScript = found;
        }
        if (normalized != "primordials") {
          scriptRequire = state.requireFn.getHandle(js);
        }
      }
      auto script =
          KJ_REQUIRE_NONNULL(maybeScript, "per-isolate bootstrap: unknown script", normalized);

      // Mark as loading.
      state.loading.insert(kj::str(normalized));
      KJ_DEFER(state.loading.eraseMatch(normalized));

      // Create the module and exports objects for this script. `exports` is an own data
      // property of the module object: a script can load after user code has run, and neither
      // creating the property, a script's assignment to it, nor the read below may reach an
      // accessor that user code put on Object.prototype.
      auto moduleObj = js.obj();
      auto exportsObj = js.obj();
      moduleObj.createDataProperty(js, js.strIntern("exports"_kj), exportsObj);

      auto args = pseudoGlobalValues(js, state, moduleObj, exportsObj, scriptRequire);

      // Compile the script as a function whose parameters are the pseudo-globals, which
      // makes them available as variables in the script without putting them on globalThis.
      auto source = script.getSrc();
      auto& observer = jsg::IsolateBase::from(js.v8Isolate).getObserver();
      // Without a ModuleSource, V8 gets the script's bytes as a one-byte (Latin-1) string
      // without transcoding, so the text a script produces at runtime must be ASCII: a
      // non-ASCII character in a string literal reads as its UTF-8 bytes. A ModuleSource
      // transcodes, which for ASCII source is the identity.
      v8::Local<v8::String> sourceStr;
      if (state.moduleSource != nullptr) {
        sourceStr = jsg::newExternalString(js, state.moduleSource->get(source.asChars()));
      } else {
#if KJ_HAS_COMPILER_FEATURE(address_sanitizer) || defined(__SANITIZE_ADDRESS__)
        // Under LSAN, use a copied string to avoid false-positive leak reports.
        // The ExternString resource is properly owned by V8 (freed via Dispose()
        // on GC), but LSAN can't trace through V8's heap to see it.
        sourceStr = js.str(source);
#else
        // Use strExtern to avoid copying: the source data lives in the static
        // capnp bundle for the lifetime of the process.
        sourceStr = js.strExtern(source.asChars());
#endif
      }
      auto originName = kj::str(PER_ISOLATE_SCRIPT_ORIGIN_PREFIX, normalized);
      v8::ScriptOrigin origin(js.strIntern(originName));

      // Use the compile cache from the bundle if available and compatible.
      v8::ScriptCompiler::CachedData* cachedData = nullptr;
      auto options = v8::ScriptCompiler::kNoCompileOptions;
      auto compileCache = script.getCompileCache();
      if (compileCache.size() > 0 && compileCache.begin() != nullptr) {
        // V8 takes ownership of the CachedData instance but not the underlying
        // buffer (which lives in the static capnp bundle data).
        cachedData = new v8::ScriptCompiler::CachedData(compileCache.begin(), compileCache.size(),
            v8::ScriptCompiler::CachedData::BufferNotOwned);
        auto check = cachedData->CompatibilityCheck(js.v8Isolate);
        if (check != v8::ScriptCompiler::CachedData::kSuccess) {
          LOG_WARNING_ONCE("NOSENTRY per-isolate bootstrap compile cache failed its "
                           "compatibility check; scripts will be compiled from source",
              normalized, static_cast<int>(check));
          observer.onCompileCacheRejected(js.v8Isolate);
          delete cachedData;
          cachedData = nullptr;
        }
      }

      // Source takes ownership of cachedData. Do not use cachedData after this.
      v8::ScriptCompiler::Source compilerSource(sourceStr, origin, cachedData);

      auto maybeCached = compilerSource.GetCachedData();
      if (maybeCached != nullptr && !maybeCached->rejected) {
        options = v8::ScriptCompiler::kConsumeCodeCache;
      }

      v8::Local<v8::String> params[PSEUDO_GLOBAL_COUNT];
      for (auto i: kj::indices(params)) {
        params[i] = js.strIntern(PSEUDO_GLOBAL_NAMES[i]);
      }
      auto fn = jsg::JsFunction(jsg::check(v8::ScriptCompiler::CompileFunction(
          js.v8Context(), &compilerSource, PSEUDO_GLOBAL_COUNT, params, 0, nullptr, options)));

      if (options == v8::ScriptCompiler::kConsumeCodeCache) {
        if (compilerSource.GetCachedData()->rejected) {
          LOG_WARNING_ONCE("NOSENTRY per-isolate bootstrap compile cache was rejected by V8 "
                           "while compiling; scripts will be compiled from source",
              normalized);
          observer.onCompileCacheRejected(js.v8Isolate);
        } else {
          observer.onCompileCacheFound(js.v8Isolate);
        }
      }

      // Execute the script.
      fn.call(js, js.undefined(), args);

      // Read back module.exports (script may have reassigned it).
      auto result = moduleObj.get(js, "exports"_kj);

      // Cache the result.
      state.cache.insert(kj::str(normalized), result.addRef(js));

      info.GetReturnValue().Set(v8::Local<v8::Value>(result));
    });
  });
}

// The V8 callback backing the require() function injected into workerd's bootstrap scripts.
void requireCallback(const v8::FunctionCallbackInfo<v8::Value>& info) {
  requireImpl(info, RequireScope::WORKERD);
}

// The V8 callback backing the require() function injected into the embedder's bootstrap scripts.
void embedderRequireCallback(const v8::FunctionCallbackInfo<v8::Value>& info) {
  requireImpl(info, RequireScope::EMBEDDER);
}

// A function of the context that calls `callback`, for require() and nativeOps().
jsg::JsRef<jsg::JsFunction> newBootstrapFunction(jsg::Lock& js, v8::FunctionCallback callback) {
  // No v8::External needed: the callback reads the state from the context embedder slot.
  jsg::isolateRegisterExternalReference(js.v8Isolate, reinterpret_cast<intptr_t>(callback));
  return jsg::JsFunction(jsg::check(v8::Function::New(js.v8Context(), callback))).addRef(js);
}

// Build the JS object that nativeOps('bootstrap').getCompatFlags() returns, which maps the name of
// every compatibility enable-flag, in schema order, to whether it is set for this worker.
// Disable-flags do not appear. The object has no prototype: scripts read flags after user code has
// run, and a name that is no flag must not read as what user code put on Object.prototype.
jsg::JsRef<jsg::JsObject> buildCompatFlagsObject(jsg::Lock& js, CompatibilityFlags::Reader flags) {
  auto obj = js.objNoProto();
  auto dynamicFlags = capnp::toDynamic(flags);

  for (auto& entry: getCompatFlagFields()) {
    obj.set(js, entry.enableFlag, js.boolean(dynamicFlags.get(entry.field).as<bool>()));
  }

  return obj.addRef(js);
}

// Build a JS object with { gateName: true } entries for enabled autogates.
// Disabled autogates are omitted. As for the compat flags, the object has no prototype.
jsg::JsRef<jsg::JsObject> buildAutogatesObject(jsg::Lock& js) {
  auto obj = js.objNoProto();

  for (util::AutogateKey key: util::getAutogateKeys()) {
    if (util::Autogate::isEnabled(key)) {
      auto name = kj::str(key);
      obj.set(js, name, js.boolean(true));
    }
  }

  return obj.addRef(js);
}

// Heap-allocates the per-context state and stores it in the BOOTSTRAP_STATE pointer slot. The
// slot holds a raw pointer, so this uses `new` rather than kj::heap; cleanupPerIsolateBootstrap()
// frees it.
BootstrapState* allocateBootstrapState(jsg::Lock& js,
    const kj::HashMap<kj::StringPtr, jsg::Module::Reader>& scripts,
    kj::Maybe<const EmbedderBootstrap&> embedder,
    const jsg::ModuleSource* moduleSource) {
  auto* state = new BootstrapState(scripts, embedder, moduleSource);
#if KJ_HAS_COMPILER_FEATURE(address_sanitizer) || defined(__SANITIZE_ADDRESS__)
  // Tell LSAN to ignore this allocation. The pointer is stored exclusively
  // in V8's embedder data (BOOTSTRAP_STATE slot), which LSAN can't trace.
  // The allocation is properly freed by cleanupPerIsolateBootstrap() when
  // the context is disposed. Instances of BootstrapState are specific to
  // each v8::Context and cannot be shared, and since we might create multiple
  // contexts over a Worker::Isolate lifetime, it's not all that efficient to
  // store them in a field in Worker::Isolate::Impl.
  __lsan_ignore_object(state);
#endif
  jsg::setAlignedPointerInEmbedderData(js.v8Context(), jsg::ContextPointerSlot::BOOTSTRAP_STATE,
      static_cast<jsg::BootstrapModules*>(state));
  return state;
}

// Property names of the object a zygote pins into the startup snapshot
// (SnapshotArtifact::bootstrapStateIndex): the bootstrap's JS-held state.
constexpr kj::StringPtr STASH_REQUIRE = "require"_kj;
// Present only when the zygote ran with an embedder bootstrap.
constexpr kj::StringPtr STASH_EMBEDDER_REQUIRE = "embedderRequire"_kj;
constexpr kj::StringPtr STASH_AUTOGATES = "autogates"_kj;
constexpr kj::StringPtr STASH_NATIVE_OPS = "nativeOps"_kj;
constexpr kj::StringPtr STASH_PRIMORDIALS = "primordials"_kj;
// A null-prototype object mapping each normalized specifier in the require() cache to its
// module.exports.
constexpr kj::StringPtr STASH_CACHE = "cache"_kj;
// A null-prototype object mapping the name of each native ops object that nativeOps() created to
// the object.
constexpr kj::StringPtr STASH_NATIVE_OPS_CACHE = "nativeOpsCache"_kj;

// Returns the state a zygote pinned into the snapshot `context` was deserialized from. V8 hands
// a pinned value out exactly once, so the restore cannot run twice. Only valid in an isolate
// started from a snapshot.
kj::Maybe<jsg::JsObject> tryTakeSnapshotBootstrapState(
    jsg::Lock& js, v8::Local<v8::Context> context) {
  auto& isolateBase = jsg::IsolateBase::from(js.v8Isolate);
  KJ_IF_SOME(idx, isolateBase.finalizedSnapshotArtifact().bootstrapStateIndex) {
    return jsg::JsObject(isolateBase.extractOnceFromSnapshot(context, idx));
  }
  return kj::none;
}

// Rebuilds the C++ view of the bootstrap from the state a zygote pinned into its snapshot.
// Nothing is loading. The embedder is the restoring isolate's, which must be the zygote's: its
// scripts' exports are in the cache under their prefixed specifiers, and its require() is
// restored only when the state has an embedder.
void restoreBootstrapState(jsg::Lock& js, BootstrapState* state, jsg::JsObject bag) {
  auto takeObject = [&](kj::StringPtr name) -> jsg::JsRef<jsg::JsObject> {
    auto maybeObj = JSG_TRY_CAST_OBJECT(bag.get(js, name));
    auto& obj = KJ_REQUIRE_NONNULL(maybeObj, "snapshot bootstrap state is missing an object", name);
    return obj.addRef(js);
  };
  auto takeFunction = [&](kj::StringPtr name) -> jsg::JsRef<jsg::JsFunction> {
    auto maybeFn = JSG_TRY_CAST_FUNCTION(bag.get(js, name));
    auto& fn = KJ_REQUIRE_NONNULL(maybeFn, "snapshot bootstrap state is missing a function", name);
    return fn.addRef(js);
  };
  state->autogatesObj = takeObject(STASH_AUTOGATES);
  state->requireFn = takeFunction(STASH_REQUIRE);
  state->nativeOpsFn = takeFunction(STASH_NATIVE_OPS);
  if (state->embedder != kj::none) {
    state->embedderRequireFn = takeFunction(STASH_EMBEDDER_REQUIRE);
  }
  state->primordials = bag.get(js, STASH_PRIMORDIALS).addRef(js);

  // Calls `restore` with the name and value of each own property of the object `name`.
  auto forEachEntry = [&](kj::StringPtr name, auto restore) {
    auto obj = takeObject(name).getHandle(js);
    auto names = obj.getPropertyNames(js, jsg::OWN_ONLY, jsg::ALL_PROPERTIES, jsg::SKIP_INDICES);
    for (uint32_t i = 0; i < names.size(); i++) {
      auto key = names.get(js, i);
      restore(key.toString(js), obj.get(js, key));
    }
  };
  forEachEntry(STASH_CACHE, [&](kj::String specifier, jsg::JsValue exports) {
    state->cache.insert(kj::mv(specifier), exports.addRef(js));
  });
  forEachEntry(STASH_NATIVE_OPS_CACHE, [&](kj::String name, jsg::JsValue ops) {
    auto maybeObj = JSG_TRY_CAST_OBJECT(ops);
    auto& obj = KJ_REQUIRE_NONNULL(maybeObj, "snapshot native ops are not an object", name);
    state->nativeOpsCache.insert(kj::mv(name), obj.addRef(js));
  });
}

// Bootstraps a context built from scratch: creates require(), loads primordials and runs main.
// runPostSnapshotBootstrap() runs the rest.
void bootstrapFromScripts(jsg::Lock& js, BootstrapState* state) {
  state->autogatesObj = buildAutogatesObject(js);
  state->nativeOpsFn = newBootstrapFunction(js, nativeOpsCallback);

  state->requireFn = newBootstrapFunction(js, requireCallback);
  if (state->embedder != kj::none) {
    state->embedderRequireFn = newBootstrapFunction(js, embedderRequireCallback);
  }

  // Load primordials first — this must happen before any other script so that
  // built-in prototype methods are captured before anything could pollute them.
  // The result is cached in state and passed as the `primordials` parameter to every
  // subsequent script.
  {
    TRACE_EVENT("workerd", "PerIsolateBootrap::primordials");
    auto result =
        state->requireFn.getHandle(js).call(js, js.undefined(), js.strIntern("primordials"_kj));
    state->primordials = result.addRef(js);
  }

  {
    TRACE_EVENT("workerd", "PerIsolateBootstrap::main");
    // Run the entry point. This synchronously executes main.js, which may
    // require() other scripts. All execution is synchronous.
    state->requireFn.getHandle(js).call(js, js.undefined(), js.strIntern("main"_kj));
  }
}

}  // namespace

EmbedderBootstrap::EmbedderBootstrap(jsg::Bundle::Reader bundle, kj::StringPtr prefix)
    : prefix(kj::str(prefix)),
      entryPoint(kj::str(prefix, "main")) {
  KJ_REQUIRE(prefix.size() > 1 && prefix.endsWith("/") && !prefix.startsWith("./"),
      "embedder bootstrap prefix must be a non-empty path ending with '/'", prefix);
  for (auto& entry: getScriptTable()) {
    KJ_REQUIRE(!entry.key.startsWith(prefix),
        "embedder bootstrap prefix overlaps workerd's bootstrap scripts", prefix, entry.key);
  }
  for (auto module: bundle.getModules()) {
    auto name = module.getName();
    KJ_REQUIRE(
        name.startsWith(prefix), "embedder bootstrap script is not under its prefix", name, prefix);
    scripts.insert(name, module);
  }
  KJ_REQUIRE(scripts.find(entryPoint) != kj::none,
      "embedder bootstrap bundle is missing its entry point", entryPoint);
}

kj::Maybe<jsg::Module::Reader> EmbedderBootstrap::tryGetScript(kj::StringPtr specifier) const {
  KJ_IF_SOME(script, scripts.find(specifier)) {
    return script;
  }
  return kj::none;
}

namespace {

// The configurations whose bootstrap has passed the audit in this process. Each is a key from
// makeAuditKey().
const kj::MutexGuarded<kj::HashSet<kj::String>>& getAuditedConfigurations() {
  static const kj::MutexGuarded<kj::HashSet<kj::String>> audited;
  return audited;
}

// Identifies what the bootstrap's scripts depend on: the autogates' states, the embedder's entry
// point and the flags' canonical encoding in hex.
kj::String makeAuditKey(
    CompatibilityFlags::Reader flags, kj::Maybe<const EmbedderBootstrap&> embedder) {
  auto gates = kj::heapString(util::getAutogateKeys().size());
  for (auto i: kj::indices(util::getAutogateKeys())) {
    gates[i] = util::Autogate::isEnabled(util::getAutogateKeys()[i]) ? '1' : '0';
  }
  kj::StringPtr entryPoint;
  KJ_IF_SOME(e, embedder) {
    entryPoint = e.getEntryPoint();
  }
  return kj::str(gates, ' ', entryPoint, ' ', kj::encodeHex(capnp::canonicalize(flags).asBytes()));
}

}  // namespace

void runPerIsolateBootstrap(jsg::Lock& js,
    kj::Maybe<const EmbedderBootstrap&> embedder,
    const jsg::ModuleSource* moduleSource,
    kj::Maybe<CompatibilityFlags::Reader> auditFlags) {
  auto context = js.v8Context();

  // Get (or lazily build) the process-wide script lookup table.
  auto& scripts = getScriptTable();

  // Verify required scripts exist.
  KJ_REQUIRE(scripts.find("primordials"_kj) != kj::none,
      "per-isolate bootstrap bundle is missing 'primordials' script");
  KJ_REQUIRE(scripts.find("main"_kj) != kj::none,
      "per-isolate bootstrap bundle is missing 'main' entry point");

  JSG_TRY(js) {
    if (js.isStartingFromSnapshot()) {
      // A context deserialized from a startup snapshot. The scripts' effects came with it: the
      // globals main installed, every module's exports, the closures holding require(),
      // nativeOps() and primordials. The zygote ran under the same autogate as this isolate, so a
      // missing stash would mean two class sets.
      auto maybeBag = tryTakeSnapshotBootstrapState(js, context);
      auto& bag = KJ_REQUIRE_NONNULL(maybeBag,
          "context deserialized from a startup snapshot carries no per-isolate bootstrap state");
      TRACE_EVENT("workerd", "PerIsolateBootstrap::restore");
      restoreBootstrapState(js, allocateBootstrapState(js, scripts, embedder, moduleSource), bag);
    } else {
      auto state = allocateBootstrapState(js, scripts, embedder, moduleSource);
      KJ_IF_SOME(flags, auditFlags) {
        if (PerIsolateBootstrapAudit::ENABLED) {
          auto key = makeAuditKey(flags, embedder);
          if (!getAuditedConfigurations().lockShared()->contains(key)) {
            state->audit.emplace(js);
            state->auditKey = kj::mv(key);
          }
        }
      }
      bootstrapFromScripts(js, state);
    }
  }
  JSG_CATCH(exception) {
    kj::throwException(js.exceptionToKj(kj::mv(exception)));
  }
}

void runPostSnapshotBootstrap(jsg::Lock& js, CompatibilityFlags::Reader flags) {
  auto context = js.v8Context();
  auto& state =
      KJ_ASSERT_NONNULL(tryGetBootstrapState(context), "Per-isolate bootstrap is not instantiated");

  JSG_TRY(js) {
    // From here on nativeOps('bootstrap').getCompatFlags() returns the flags.
    state.compatFlagsObj = buildCompatFlagsObject(js, flags);
    {
      TRACE_EVENT("workerd", "PerIsolateBootstrap::postSnapshot");
      state.requireFn.getHandle(js).call(js, js.undefined(), js.strIntern("main-post"_kj));
    }
    KJ_IF_SOME(audit, state.audit) audit.checkGlobals(js);

    KJ_IF_SOME(e, state.embedder) {
      TRACE_EVENT("workerd", "PerIsolateBootstrap::embedderMain");
      // The embedder's entry point runs once all of workerd's globals are installed, and before
      // the WeakRef globals are removed, so that its scripts see the same environment as
      // workerd's.
      KJ_ASSERT_NONNULL(state.embedderRequireFn)
          .getHandle(js)
          .call(js, js.undefined(), js.strIntern(e.getEntryPoint()));
    }
    KJ_IF_SOME(audit, state.audit) {
      audit.checkBuiltins(js);
      state.audit = kj::none;
      // Recorded only once the check has passed, so that after a failure the next context with
      // this configuration is audited too. Two contexts may have been audited at once.
      {
        auto audited = getAuditedConfigurations().lockExclusive();
        if (!audited->contains(state.auditKey)) audited->insert(kj::mv(state.auditKey));
      }
      // The record is a few hundred kilobytes, and a Worker's memory limit counts the pages the
      // heap grew by to hold it.
      js.v8Isolate->LowMemoryNotification();
    }

    if (!flags.getJsWeakRef()) {
      jsg::deleteWeakRefGlobals(js.v8Isolate, context);
    }
  }
  JSG_CATCH(exception) {
    kj::throwException(js.exceptionToKj(kj::mv(exception)));
  }
}

void requirePostSnapshotPhase(jsg::Lock& js, kj::StringPtr op) {
  JSG_REQUIRE(getBootstrapState(js).compatFlagsObj != kj::none, Error, op,
      " cannot be called in the main phase of the per-isolate bootstrap, which must not depend on "
      "compatibility flags. Call it from main-post onwards.");
}

void cleanupPerIsolateBootstrap(jsg::Lock& js, v8::Local<v8::Context> context) {
  KJ_IF_SOME(state, tryGetBootstrapState(context)) {
    delete &state;
    jsg::setAlignedPointerInEmbedderData(
        context, jsg::ContextPointerSlot::BOOTSTRAP_STATE, nullptr);
  }
}

void stashPerIsolateBootstrapForSnapshot(jsg::Lock& js, v8::Local<v8::Context> context) {
  KJ_REQUIRE(js.isPreparingSnapshot());
  KJ_IF_SOME(state, tryGetBootstrapState(context)) {
    // The zygote's top-level evaluation has left its context scope; creating the objects and
    // setting their properties needs the context entered.
    JSG_WITHIN_CONTEXT_SCOPE(js, context, [&](jsg::Lock& js) {
      KJ_REQUIRE(state.loading.size() == 0, "require() still in progress at snapshot time");
      // The cache is read now rather than when the bootstrap finished: a lazy require() during
      // the zygote's top-level evaluation grows it after main returned.
      auto cache = js.objNoProto();
      for (auto& entry: state.cache) {
        cache.set(js, entry.key, entry.value.getHandle(js));
      }
      auto nativeOpsCache = js.objNoProto();
      for (auto& entry: state.nativeOpsCache) {
        nativeOpsCache.set(js, entry.key, entry.value.getHandle(js));
      }
      auto bag = js.objNoProto();
      bag.set(js, STASH_REQUIRE, state.requireFn.getHandle(js));
      if (state.embedderRequireFn != kj::none) {
        bag.set(
            js, STASH_EMBEDDER_REQUIRE, KJ_ASSERT_NONNULL(state.embedderRequireFn).getHandle(js));
      }
      bag.set(js, STASH_AUTOGATES, state.autogatesObj.getHandle(js));
      bag.set(js, STASH_NATIVE_OPS, state.nativeOpsFn.getHandle(js));
      bag.set(js, STASH_PRIMORDIALS,
          KJ_REQUIRE_NONNULL(state.primordials, "bootstrap did not load primordials")
              .getHandle(js));
      bag.set(js, STASH_CACHE, cache);
      bag.set(js, STASH_NATIVE_OPS_CACHE, nativeOpsCache);
      auto& isolateBase = jsg::IsolateBase::from(js.v8Isolate);
      isolateBase.mutableSnapshotArtifact().bootstrapStateIndex =
          isolateBase.pinIntoSnapshot(context, v8::Local<v8::Object>(bag));
    });
  }
  // CreateBlob rejects live global handles: release the C++ state as for any context being
  // disposed.
  cleanupPerIsolateBootstrap(js, context);
}

kj::Maybe<jsg::JsValue> tryGetBootstrapExport(jsg::Lock& js, kj::StringPtr specifier) {
  return getBootstrapState(js).tryGetLoadedExports(js, specifier);
}

jsg::JsValue requireBootstrapExport(jsg::Lock& js, kj::StringPtr specifier) {
  auto& state = getBootstrapState(js);
  KJ_IF_SOME(exports, state.tryGetLoadedExports(js, specifier)) {
    return exports;
  }
  return state.requireFn.getHandle(js).call(js, js.undefined(), js.strIntern(specifier));
}

kj::Maybe<jsg::JsFunction> tryGetBootstrapFunction(
    jsg::Lock& js, kj::StringPtr specifier, kj::StringPtr name) {
  auto& state = getBootstrapState(js);
  auto normalized = normalizeSpecifier(specifier);

  KJ_IF_SOME(functions, state.functionCache.find(normalized)) {
    KJ_IF_SOME(cached, functions.find(name)) {
      return cached.getHandle(js);
    }
  }

  KJ_IF_SOME(cached, state.cache.find(normalized)) {
    KJ_IF_SOME(obj, cached.getHandle(js).tryCast<jsg::JsObject>()) {
      KJ_IF_SOME(func, obj.get(js, name).tryCast<jsg::JsFunction>()) {
        auto& functions = state.functionCache.findOrCreate(normalized,
            [&]() -> decltype(state.functionCache)::Entry { return {kj::str(normalized), {}}; });
        functions.insert(kj::str(name), func.addRef(js));
        return func;
      }
    }
  }
  return kj::none;
}

void setBootstrapExportForTest(jsg::Lock& js, kj::StringPtr specifier, jsg::JsValue exports) {
  auto& state = getBootstrapState(js);
  auto normalized = normalizeSpecifier(specifier);
  state.functionCache.erase(normalized);
  state.cache.upsert(kj::str(normalized), exports.addRef(js));
}

}  // namespace workerd
