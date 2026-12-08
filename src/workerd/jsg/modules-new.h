// Copyright (c) 2017-2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#pragma once

#include <workerd/jsg/jsg.h>
#include <workerd/jsg/jsvalue.h>
#include <workerd/jsg/module-source.h>
#include <workerd/jsg/modules.capnp.h>
#include <workerd/jsg/modules.h>
#include <workerd/jsg/observer.h>
#include <workerd/jsg/setup.h>
#include <workerd/jsg/url.h>
#include <workerd/jsg/util.h>

#include <v8.h>

#include <capnp/schema-loader.h>
#include <kj/common.h>
#include <kj/function.h>
#include <kj/map.h>
#include <kj/refcount.h>
#include <kj/table.h>

namespace workerd::jsg::modules {

// Defines and implements workerd's (new) module loader subsystem.
//
// This new implementation of ModuleRegistry is designed to be more flexible,
// modular, and extensible than the previous implementation. It is also designed
// to support handling import specifiers as URLs, implement import.meta, properly
// handle import attributes, sharing of modules across isolate replicas, and more.
//
// Every Worker has exactly one ModuleRegistry associated with composed of
// of or more ModuleBundles (e.g. a ModuleBundle with modules from the worker
// bundle, a ModuleBundle representing built-in modules, a ModuleBundle that is
// a fallback service, etc). When multiple replicas of a Worker are created, they
// may share the same ModuleRegistry instance, since multiple workers may be
// acting across multiple threads, the ModuleRegistry instance must be thread-safe.
//
// The ModuleRegistry is the collection of individual Modules that can be
// imported (i.e. `import * from '...'` and `await import('...')`) or required
// (i.e. `require('...')`).
//
// The ModuleRegistry is conceptually immutable once created (individual
// instances may support dynamic resolution using, for instance, a fallback
// service but there is no API to manipulate the ModuleRegistry once it has
// been created). There is internal state that may change, such as caching of
// resolved modules, and compile cache data, but the set of modules that are
// available within the ModuleRegistry does not change. The only exception to
// this is the fallback service, which may dynamically resolved modules that
// are not otherwise available in the ModuleRegistry, but that is only used
// for local development in workerd and is never used in production.
//
// All access to the ModuleRegistry is thread-safe by way of (a) requiring callers
// to hold and pass the jsg::Lock& when resolving modules and (b) having the
// ModuleRegistry instance by AtomicRefcounted with MutexGuarded locks. With
// exception to the fallback service, all operations within the ModuleRegistry
// are either synchronous or expected to use JavaScript promises to perform
// asynchronous operations.
//
// When a Worker is created, a ModuleBundle is created to contain Module
// definitions declared by the worker source bundle configuration. One or more
// are also provided that provides modules from within the runtime.
//
// When a v8::Isolate* is created for a particular worker, the ModuleRegistry
// instance will be bound to the isolate in the form of a new IsolateModuleRegistry
// instance. This is the interface that is actually used to resolve specifiers into
// imported modules. The ModuleRegistry instance itself is owned by the Worker::Script
// and the IsolateModuleRegistry instance can be viewed as a client.
//
// When there are multiple IsolateModuleRegistry instances pointing to the same
// ModuleRegistry instance, only one can peform resolution at a time, controlled
// by an exclusive lock on a MutexGuarded within the ModuleRegistry.
//
// A note on language use: Resolving a module vs. Loading a module. We use
// the term "resolving" to refer to the overall process of taking a specifier
// and turning it into a Module instance. This includes locating the module
// within the registry, loading the module source code (if necessary), compiling
// the module (if necessary), instantiating the module (i.e. creating the v8::Module)
// instance, and evaluating the module (i.e. running the code). The part the
// ModuleRegistry is responsible for is locating the module within the registry
// and maintaining the cache of loaded modules along with additional metadata
// like the compile cache. The actual compilation, instantiation, and evaluation
// is performed by the IsolateModuleRegistry instance associated with the v8
// isolate/context.
//
// The ModuleRegistry, ModuleBundle, and individual Module instances do not /
// must not store any state that is specific to an isolate.
//
// Specifiers are always handled as URLs.
//
// Built-in modules are always identified using a prefixed-specifier that
// can be parsed as an absolute URL. For instance, `node:buffer` is a fully
// qualified, absolute URL whose protocol is `node:` and whose pathname is
// `buffer`.
//
// Specifiers for modules that come from the worker bundle config are always
// relative to `file:///bundle` (by default). Note that the `/bundle` part
// will be configurable in the future and is shared with the virtual file
// system used by the worker.
//
// For ESM modules, the specifier is accessible using import.meta.url.
// All ESM modules support import.meta.resolve(...)
//
// If the first module in the module worker bundle is an ESM it will specify
// import.meta.main = true.
//
// All modules are evaluated lazily when they are first imported. That is,
// the ModuleRegistry will not actually generate the v8::Local<v8::Module>,
// compile scripts, or evaluate it until the module is actually imported.
// This means that any modules that are never actually imported by a worker
// will never actually be compiled or evaluated. Keep in mind, that this does
// not mean everything is dynamically imported. Static imports will still
// be statically resolved and evaluated when the module that imports them
// is resolved/evaluated. The key difference is that if a module is never
// imported, it will never be resolved/compiled/evaluated.
//
// A ModuleBundle will have one of three basic types: Bundle, Builtin,
// or Builtin-Only.
//
//  * A Bundle ModuleBundle provides access to modules that are defined in the
//    worker bundle configuration. These may always be imported by the worker
//    bundle scripts and may override modules that are defined in the runtime.
//  * A Builtin ModuleBundle provides access to modules that are compiled into
//    the runtime and are importable by bundle scripts. These may always be
//    imported by the worker bundle scripts.
//  * A Builtin-Only ModuleBundle provides access to built-in modules that can
//    only be imported by other built-ins. These are invisible to bundle scripts.
//
// A special fourth type of ModuleBundle that is available only for local
// dev in workerd is the Fallback type. This will use dynamic resolution
// using a configurable fallback service. This will not be available in
// production.
//
// ModuleBundle instances will also have a resolution priority. That is,
// when a ModuleRegistry is using multiple ModuleBundle instances, the order
// in which they are searched is significant. The search order will vary based
// on resolve context.
//
// * If import is called from a bundle script, the search order is:
//
//   1. Bundle ModuleBundle
//   2. Builtin ModuleBundle
//   3. Fallback ModuleBundle (if available)
//
// * If import is called from a builtin script, the search order is:
//
//   1. Builtin ModuleBundle
//   2. Builtin-Only ModuleBundle
//
// * If import is called from a builtin-only script, the search order is:
//
//   1. Builtin-Only ModuleBundle
//
// When the Fallback ModuleBundle is used, modules loaded from the fallback
// are handled as if they are bundle scripts. The key difference, however, is
// that the fallback service is not limited to a specific URL root.
//
// Notice that for built-ins, the Bundle ModuleBundle is not used. This
// means it will not be possible to import worker bundle modules from a
// built-in.
//
// The ModuleRegistry evaluates modules synchronously and all modules are
// evaluated outside of the current IoContext (if any). This means the
// evaluation of any module cannot perform any i/o and therefore is expected
// to resolve synchronously. This allows for both ESM and CommonJS style
// imports/requires. However, this also means that module bundles that do need
// to be resolved, loaded, and evaluated asynchronously (like the fallback
// service) must make appropriate arrangements to be able to do so.
//
// Metrics can be collected for module loading and resolution.
//
// Other details:
//
// * Module specifiers can be aliases for other specifiers. When a specifier
//   resolves to an alias, the resolution starts over and the aliased module
//   can be located in any ModuleBundle. Chains of aliases are followed to any
//   depth; a cycle of aliases resolves to "module not found". This is really
//   closer to a symbolic link or a redirect than a true alias but "alias" is
//   the term we've used historically with the fallback service in the original
//   implementation so we're sticking with it for now.
// * Import attributes support type: "json" for JSON modules. Unsupported
//   attribute keys are rejected, and the "text" and "bytes" types are
//   recognized but not yet supported.
// * ES modules all support the compile cache. When the ModuleRegistry is
//   shared across multiple replicas of a Worker, the compile cache will speed
//   up module compilation since the same compile cache can be used across all
//   replicas.

// The ResolveContext identifies the module that is being resolved along with
// other key bits of information that may be used to resolve the module.
struct ResolveContext final {
  using Source = ResolveObserver::Source;
  using Type = ResolveObserver::Context;

  // The type of module being resolved (one of BUNDLE, BUILTIN, BUILTIN_ONLY,
  // or PUBLIC_BUILTIN — the last resolves only user-importable built-ins, e.g.
  // for process.getBuiltinModule()).
  Type type;

  // The source of the module resolution (e.g. import, dynamic import, require, etc);
  Source source;

  // The fully resolved absolute import specifier URL for the module being resolved.
  const Url& normalizedSpecifier;

  // The normalized specifier of the module that is importing this module.
  const Url& referrerNormalizedSpecifier;

  // The raw specifier is the original specifier passed in, if any,
  // before it was normalized into the specifier URL.
  kj::Maybe<kj::StringPtr> rawSpecifier = kj::none;

  // The value of the "type" import attribute for this resolution, if any
  // (e.g. `with { type: 'json' }`). The value is always one of the canonical
  // static-lifetime literals "json", "text", or "bytes": parseImportAttributes
  // rejects every other attribute key and type value before resolution begins,
  // so "type" is the only attribute that can reach a ResolveContext. The type
  // is validated against the resolved module's content type on every import
  // (including resolution cache hits) but is deliberately NOT part of the
  // module cache key: the standard treats attributes as part of the key, and
  // this deviation is benign precisely because the validation is per-import.
  // Revisit if attribute types that change module *interpretation* are added.
  // The value is also forwarded to the module fallback service (when
  // configured) as the "type" attribute of the V2 protocol.
  kj::Maybe<kj::StringPtr> importType = kj::none;
};

class ModuleRegistry;

// The abstraction of a module within the ModuleRegistry.
// Importantly, a Module is immutable once created and must be thread-safe.
// The Module class itself represents the definition of a module and not
// its actual instantiation.
// The Module class is a virtual base class that is specialized for the
// different types of modules being supported. There are essentially two
// types of modules: ESM and Synthetic. ESM modules are the standard backed
// by an ESM module script. Synthetic modules are any other type of module.
class Module {
 public:
  // The types here echo the types in ResolveContext::Type but also include
  // the FALLBACK, which is used to identify modules that are loaded from the
  // fallback service.
  enum class Type : uint8_t {
    BUNDLE,
    BUILTIN,
    BUILTIN_ONLY,
    FALLBACK,
  };

  // The content type of the module, used to validate import attributes.
  // For instance, `import data from './data.json' with { type: 'json' }`
  // will only succeed if the module's content type is JSON.
  enum class ContentType : uint8_t {
    NONE,  // No specific content type (ESM, CJS, builtin objects, etc.)
    JSON,  // JSON module
    TEXT,  // Text module
    DATA,  // Data/binary module
    WASM,  // WebAssembly module
  };

  // The flags are set internally and are used to identify various properties
  // of the module.
  enum class Flags : uint8_t {
    NONE = 0,
    // A Module with the MAIN flag set would specify import.meta.main = true.
    // This is generally only suitable for worker-bundle entry point modules,
    // but could in theory be applied to any module. Typically only one module
    // in the ModuleRegistry should have this flag set. We do not verify/enforce
    // that however.
    MAIN = 1 << 0,
    // A Module with the ESM flag set is interpreted as an ECMAScript module.
    ESM = 1 << 1,
    // A Module with the EVAL flag set is interpreted as a module that requires
    // code evaluation to complete. This is generally used for synthetic modules
    // that require JavaScript evaluation outside of the current request context.
    // The eval callback must be set or the flag is ignored.
    EVAL = 1 << 2,
    // A Module with the WASM flag set is a WebAssembly module.
    WASM = 1 << 3,
  };

  // The Evaluator is used to to ensure evaluation of a module outside of an
  // IoContext, when necessary.
  class Evaluator final {
   public:
    KJ_DISALLOW_COPY_AND_MOVE(Evaluator);
    kj::Maybe<jsg::JsPromise> operator()(jsg::Lock& js,
        const Module& module,
        v8::Local<v8::Module> v8Module,
        const CompilationObserver& observer,
        v8::ModuleImportPhase phase = v8::ModuleImportPhase::kEvaluation) const;

   private:
    Evaluator(const ModuleRegistry& registry): registry(registry) {}
    const ModuleRegistry& registry;
    friend class ModuleRegistry;
  };

  KJ_DISALLOW_COPY_AND_MOVE(Module);
  virtual ~Module() noexcept(false) = default;

  // The fully resolved absolute import specifier URL for the module.
  inline const Url& id() const KJ_LIFETIMEBOUND {
    return id_;
  }

  // The module type.
  inline Type type() const {
    return type_;
  }

  // If isEsm() returns false the implication is that the module is a synthetic module
  bool isEsm() const;

  // If isMain() returns true, then import.meta.main will be true for this module
  bool isMain() const;

  // If isEval() returns true, then the module requires code evaluation to complete
  // outside of a request context (that is, it cannot perform certain I/O tasks).
  bool isEval() const;

  // If isWasm() returns true, then the module is a WebAssembly module.
  bool isWasm() const;

  // Returns the content type of the module.
  inline ContentType contentType() const {
    return contentType_;
  }

  // Returns a v8::Module representing this Module definition for the given isolate.
  // The return value follows the established v8 rules for Maybe. If the returned
  // maybe is empty, then an exception should have been scheduled on the isolate
  // via the lock. Do not throw C++ exceptions from this method unless they are fatal.
  // The returned v8::Module is not yet instantiated.
  virtual v8::MaybeLocal<v8::Module> getDescriptor(
      Lock& js, const CompilationObserver& observer) const KJ_WARN_UNUSED_RESULT = 0;

  // Determines if this module can be resolved in the given context.
  virtual bool evaluateContext(const ResolveContext& context) const KJ_WARN_UNUSED_RESULT;

  // Instantiates the given module. If false is returned, then an exception should
  // have been scheduled on the isolate via the lock. Do not throw C++ exceptions
  // from this method unless they are fatal.
  bool instantiate(Lock& js,
      v8::Local<v8::Module> module,
      const CompilationObserver& observer) const KJ_WARN_UNUSED_RESULT;

  // Evaluates the given module, returning the result of the evaluation in the form
  // of a JS value. This is the value that is actually returned by the import or
  // require. The return value follows the established v8 rules for Maybe. If the
  // returned maybe is empty, then an exception should have been scheduled on the
  // isolate via the lock. If the module has not yet been instantiated, it will
  // be instantiated first. Do not throw C++ exceptions from this method unless they
  // are fatal.
  virtual v8::MaybeLocal<v8::Value> evaluate(Lock& js,
      v8::Local<v8::Module> module,
      const CompilationObserver& observer,
      const Evaluator& maybeEvaluate) const KJ_WARN_UNUSED_RESULT = 0;

  // Like evaluate(), for `import.defer()`: evaluates only the module's asynchronous transitive
  // dependencies, leaving the module itself to be evaluated by V8 when a property of its deferred
  // namespace is first read. Resolves to undefined or an array, not the namespace.
  v8::MaybeLocal<v8::Value> evaluateForImportDefer(Lock& js,
      v8::Local<v8::Module> module,
      const CompilationObserver& observer,
      const Evaluator& maybeEvaluate) const KJ_WARN_UNUSED_RESULT;

  virtual v8::MaybeLocal<v8::Value> actuallyEvaluate(Lock& js,
      v8::Local<v8::Module> module,
      const CompilationObserver& observer) const KJ_WARN_UNUSED_RESULT = 0;

  // A helper interface that is used to make it easier for a synthetic module
  // evaluation callback to set the exports of the module.
  class ModuleNamespace final {
   public:
    explicit ModuleNamespace(
        v8::Local<v8::Module> inner, kj::ArrayPtr<const kj::String> namedExports);
    KJ_DISALLOW_COPY_AND_MOVE(ModuleNamespace);

    bool set(Lock& js, kj::StringPtr name, JsValue value) const;
    bool setDefault(Lock& js, JsValue value) const;

    // Returns the list of the named exports expected for the module
    // (should not include the "default")
    kj::ArrayPtr<const kj::StringPtr> getNamedExports() const;

   private:
    v8::Local<v8::Module> inner;
    kj::HashSet<kj::StringPtr> namedExports;
  };

  // The EvaluateCallback is used to evaluate a synthetic module. The callback
  // is called after the module is resolved and instantiated. Note that this
  // is different from the Module::Evaluator, which is used to ensure that
  // evaluation of a module occurs outside of an IoContext. This callback
  // is always called to actually perform the evaluation of a synthetic module.
  // If false is returned, then an exception should have been scheduled on the isolate.
  using EvaluateCallback =
      Function<bool(const Url&, const ModuleNamespace&, const CompilationObserver&)>;

  // Returns a new synthetic module. The callback is invoked to evaluate the module. Due to
  // the nature of synthetic modules, the callback is expected to perform all necessary evaluation
  // synchronously and return a boolean indicating whether the evaluation succeeded or not. The
  // evaluation cannot be async because V8 does not wait for the synthetic module evaluation
  // promises to resolve before it considers the module to be evaluated. The most it will do is
  // track errors thrown synchronously from the callback to determine whether evaluation failed.
  static kj::Own<Module> newSynthetic(Url id,
      Type type,
      EvaluateCallback callback,
      kj::Array<kj::String> namedExports = nullptr,
      Flags flags = Flags::NONE,
      ContentType contentType = ContentType::NONE);

  // Creates a new ESM module that shares ownership of the given code.
  // This is generally used to construct ESM modules from a worker bundle. A
  // module with a `codeCacheKey` uses the code cache of an isolate that has one
  // (see IsolateBase::setCodeCacheStore()).
  static kj::Own<Module> newEsm(Url id,
      Type type,
      kj::Arc<OwnedAscii> code,
      Flags flags = Flags::NONE,
      kj::Maybe<CodeCacheKey> codeCacheKey = kj::none);

  // Creates a new ESM module that does not take ownership of the given code.
  // The source and any embedded compileCache must have static process lifetime. This is used to
  // construct ESM modules from compiled-in built-in modules.
  // This variation of newEsm does not take Flags as none of the existing
  // Flags are relevant other than the ESM flag which will be set automatically.
  static kj::Own<Module> newEsm(Url id,
      Type type,
      kj::ArrayPtr<const char> code,
      kj::ArrayPtr<const kj::byte> compileCache = nullptr);
  // The source is already encoded as Latin-1 or UTF-16 for V8.
  static kj::Own<Module> newEsm(Url id,
      Type type,
      StaticExternalStringSource code,
      kj::ArrayPtr<const kj::byte> compileCache = nullptr);

  // The following methods are used to create the evaluation callbacks for various
  // kinds of common simple synthetic module types. The module registry is not
  // limited to just these kinds of modules, however. These are just the most
  // common.

  static EvaluateCallback newTextModuleHandler(kj::ArrayPtr<const char> data) KJ_WARN_UNUSED_RESULT;
  static EvaluateCallback newDataModuleHandler(
      kj::ArrayPtr<const kj::byte> data) KJ_WARN_UNUSED_RESULT;
  static EvaluateCallback newJsonModuleHandler(kj::ArrayPtr<const char> data) KJ_WARN_UNUSED_RESULT;
  // If `maybeCompiled` is given, it seeds the compilation cache so the module is never
  // recompiled from `data`.
  static EvaluateCallback newWasmModuleHandler(kj::ArrayPtr<const kj::byte> data,
      kj::Maybe<v8::CompiledWasmModule> maybeCompiled = kj::none) KJ_WARN_UNUSED_RESULT;

  // An eval function is used for CommonJS style modules (including Node.js compat
  // modules. The expectation is that this method will be called when the CommonJS
  // style module is evaluated (e.g. within the EvaluationCallback).
  static Function<void()> compileEvalFunction(Lock& js,
      kj::StringPtr code,
      kj::StringPtr name,
      kj::Maybe<JsObject> compileExtensions,
      const CompilationObserver& observer) KJ_WARN_UNUSED_RESULT;

  // A CjsStyleModuleHandler is used for CommonJS style modules (including
  // The template type T must be a jsg::Object that implements a getExports(Lock&)
  // method returning a JsValue. This is set as the default export of the
  // synthetic module. All methods and properties exposed by the template
  // type T are exposed as additional globals within the executed scope.
  template <typename T, typename TypeWrapper>
  static EvaluateCallback newCjsStyleModuleHandler(kj::StringPtr source) KJ_WARN_UNUSED_RESULT {
    return [source](Lock& js, const Url& id, const Module::ModuleNamespace& ns,
               const CompilationObserver& observer) mutable -> bool {
      return js.tryCatch([&] {
        auto& wrapper = TypeWrapper::from(js.v8Isolate);
        auto ext = js.alloc<T>(js, id);
        ns.setDefault(js, ext->getExports(js));
        // The module's canonical URL is used as the compiled script's origin name.
        // V8 reports the origin name as the referrer for dynamic import() performed
        // by the script, and dynamicImportModuleCallback() identifies the referring
        // module in the registry's lookup cache by that URL — a non-URL origin
        // would make dynamic import from this module unable to resolve anything.
        // This also keeps CJS stack-trace filenames consistent with ESM modules,
        // whose origins are always their canonical URLs.
        auto href = kj::str(id.getHref());
        auto fn = Module::compileEvalFunction(js, source, href,
            JsObject(wrapper.wrap(js, js.v8Context(), kj::none, ext.addRef())), observer);
        fn(js);
        // If there are named exports specified for the module namespace,
        // then we want to examine the ext->getExports() to extract those.
        JsValue exports = ext->getModuleExports(js);
        KJ_IF_SOME(obj, exports.template tryCast<JsObject>()) {
          for (auto& name: ns.getNamedExports()) {
            ns.set(js, name, obj.get(js, name));
          }
        }
        return ns.setDefault(js, exports);
      }, [&](Value exception) {
        js.v8Isolate->ThrowException(exception.getHandle(js));
        return false;
      });
    };
  }

  // A ModuleHandler used to create a synthetic module that is backed by a jsg::Object.
  template <typename T, typename TypeWrapper, typename Func>
  static EvaluateCallback newJsgObjectModuleHandler(Func factory) KJ_WARN_UNUSED_RESULT {
    return [factory = kj::mv(factory)](Lock& js, const Url& id, const Module::ModuleNamespace& ns,
               const CompilationObserver& observer) mutable -> bool {
      Ref<T> instance = factory(js);
      auto value =
          TypeWrapper::from(js.v8Isolate).wrap(js, js.v8Context(), kj::none, kj::mv(instance));
      return ns.setDefault(js, JsValue(value));
    };
  }

 protected:
  Module(Url id, Type type, Flags flags = Flags::NONE, ContentType contentType = ContentType::NONE);

 private:
  const Url id_;
  Type type_;
  Flags flags_;
  ContentType contentType_;

  // TODO: Support source objects as optional instantiation-hook creations and move
  // Wasm compilation to start at instantiation-time instead of evaluation-time.
  // kj::Maybe<HashableV8Ref<v8::Object>> sourceObject_;
};

constexpr Module::Flags operator&(const Module::Flags& a, const Module::Flags& b) {
  return static_cast<Module::Flags>(static_cast<uint8_t>(a) & static_cast<uint8_t>(b));
}
constexpr Module::Flags operator|(const Module::Flags& a, const Module::Flags& b) {
  return static_cast<Module::Flags>(static_cast<uint8_t>(a) | static_cast<uint8_t>(b));
}

// A ModuleBundle is a source of modules that can be imported or required.
// A ModuleRegistry is a collection of ModuleBundles.
// Importantly, a ModuleBundle is immutable once created with exception to
// any internal caching it may use to optimize resolution. Accesses to the
// bundle must be thread-safe.
class ModuleBundle {
 public:
  using Type = Module::Type;

  // A Builder is used to construct a ModuleBundle.
  class Builder {
   public:
    KJ_DISALLOW_COPY_AND_MOVE(Builder);

    // The resolve callback is used to perform resolution of a module context.
    // If the callback returns a string, then resolution will start over with
    // the new specifier. If the callback returns a Module, then that module
    // will be used as the resolved module. If the callback returns kj::none,
    // then the module is not resolved.
    using ResolveCallback =
        kj::Function<kj::Maybe<kj::OneOf<kj::String, kj::Own<Module>>>(const ResolveContext&)>;

    Builder& add(const Url& id, ResolveCallback callback) KJ_LIFETIMEBOUND;

    Builder& alias(const Url& alias, const Url& id) KJ_LIFETIMEBOUND;

    kj::Own<ModuleBundle> finish() KJ_WARN_UNUSED_RESULT;

    inline Type type() const {
      return type_;
    }

   protected:
    Builder(Type type);

    void ensureIsNotBundleSpecifier(const Url& id);

    Type type_;
    kj::HashMap<Url, ResolveCallback> modules_;
    kj::HashMap<Url, Url> aliases_;
  };

  // Used to build a ModuleBundle representing modules sourced from a worker bundle.
  class BundleBuilder final: public Builder {
   public:
    BundleBuilder(const jsg::Url& bundleBase);
    KJ_DISALLOW_COPY_AND_MOVE(BundleBuilder);

    using EvaluateCallback = Module::EvaluateCallback;

    BundleBuilder& addSyntheticModule(kj::StringPtr name,
        EvaluateCallback callback,
        kj::Array<kj::String> namedExports = nullptr,
        Module::ContentType contentType = Module::ContentType::NONE) KJ_LIFETIMEBOUND;

    // Adds source backed by static process-lifetime storage, such as a
    // compiled-in string literal. Use the Arc<OwnedAscii> overload for all
    // other source buffers. Both overloads copy `compileHints` into the shared definition.
    BundleBuilder& addEsmModule(kj::StringPtr name,
        kj::ArrayPtr<const char> code,
        Module::Flags flags = Module::Flags::ESM,
        kj::ArrayPtr<const int> compileHints = nullptr) KJ_LIFETIMEBOUND;

    // Adds source with shared ownership of its backing storage. See
    // ModuleRegistry::Builder::newCodeCacheKey() for `codeCacheKey`.
    BundleBuilder& addEsmModule(kj::StringPtr name,
        kj::Arc<OwnedAscii> code,
        Module::Flags flags = Module::Flags::ESM,
        kj::Maybe<CodeCacheKey> codeCacheKey = kj::none,
        kj::ArrayPtr<const int> compileHints = nullptr) KJ_LIFETIMEBOUND;

    BundleBuilder& addWasmModule(kj::StringPtr name,
        kj::ArrayPtr<const kj::byte> data,
        kj::Maybe<v8::CompiledWasmModule> maybeCompiled = kj::none) KJ_LIFETIMEBOUND;

    BundleBuilder& alias(kj::StringPtr alias, kj::StringPtr name) KJ_LIFETIMEBOUND;

   private:
    const jsg::Url& bundleBase;
  };

  // Used to build a ModuleBundle representing modules sources from the runtime.
  class BuiltinBuilder final: public Builder {
   public:
    enum class Type {
      BUILTIN,
      BUILTIN_ONLY,
    };
    BuiltinBuilder(Type type = Type::BUILTIN);
    KJ_DISALLOW_COPY_AND_MOVE(BuiltinBuilder);

    BuiltinBuilder& addSynthetic(
        const Url& id, BundleBuilder::EvaluateCallback callback) KJ_LIFETIMEBOUND;

    // The source and any embedded compileCache must be backed by static process-lifetime storage.
    BuiltinBuilder& addEsm(const Url& id,
        kj::ArrayPtr<const char> source,
        kj::ArrayPtr<const kj::byte> compileCache = nullptr) KJ_LIFETIMEBOUND;
    // The UTF-8 source shares ownership of its backing storage.
    BuiltinBuilder& addEsm(const Url& id, kj::Arc<OwnedAscii> source) KJ_LIFETIMEBOUND;
    // The source is already encoded as Latin-1 or UTF-16 for V8. Both buffers have process lifetime.
    BuiltinBuilder& addEsm(const Url& id,
        StaticExternalStringSource source,
        kj::ArrayPtr<const kj::byte> compileCache = nullptr) KJ_LIFETIMEBOUND;

    // Adds a module that is implemented in C++ as a jsg::Object
    template <typename T, typename TypeWrapper>
    BuiltinBuilder& addObject(const Url& id) KJ_LIFETIMEBOUND {
      ensureIsNotBundleSpecifier(id);
      add(id,
          [id = id.clone(), type = type()](const ResolveContext& context) mutable
          -> kj::Maybe<kj::OneOf<kj::String, kj::Own<Module>>> {
        if (context.normalizedSpecifier != id) return kj::none;
        kj::Own<Module> mod = Module::newSynthetic(kj::mv(id), type,
            [](Lock& js, const Url& id, const Module::ModuleNamespace& ns,
                const CompilationObserver&) {
          auto value = TypeWrapper::from(js.v8Isolate)
                           .wrap(js, js.v8Context(), kj::none, js.alloc<T>(js, id));
          ns.setDefault(js, JsValue(value));
          return true;
        });
        return kj::Maybe<kj::OneOf<kj::String, kj::Own<Module>>>(kj::mv(mod));
      });
      return *this;
    }
  };

  static kj::Own<ModuleBundle> newFallbackBundle(
      Builder::ResolveCallback callback) KJ_WARN_UNUSED_RESULT;

  // Adds the bundle's modules of the builder's type. If `moduleSource` is given, V8 reads each
  // source module from the storage it provides (see jsg/module-source.h) instead of the
  // compiled-in bytes.
  static void getBuiltInBundleFromCapnp(
      BuiltinBuilder& builder, Bundle::Reader bundle, const ModuleSource* moduleSource = nullptr);

  // Overload that accepts a per-module filter predicate. Only modules for which
  // the filter returns true are added to the builder. This is used for per-module
  // feature flag gating (e.g., individual node:* modules behind compat flags).
  static void getBuiltInBundleFromCapnp(BuiltinBuilder& builder,
      Bundle::Reader bundle,
      kj::Function<bool(::workerd::jsg::Module::Reader)> filter,
      const ModuleSource* moduleSource = nullptr);

  KJ_DISALLOW_COPY_AND_MOVE(ModuleBundle);

  inline Type type() const {
    return type_;
  }

  virtual ~ModuleBundle() noexcept(false) = default;

  struct Resolved {
    // This struct exists only to work around the limitation that a kj::OneOf
    // cannot be used with a const reference or we get a compiler error.
    kj::Maybe<const Module&> module;
    kj::Maybe<kj::String> specifier;
  };

  // Load a module context. If a string is returned, then it must be a
  // module specifier. The resolution will start over with the new specifier.
  // If a Module is returned, then that is the loaded module. If kj::none
  // is returned, then the module is not known by this module.
  virtual kj::Maybe<Resolved> lookup(
      const ResolveContext& context) KJ_LIFETIMEBOUND KJ_WARN_UNUSED_RESULT = 0;

 protected:
  ModuleBundle(Type type);

 private:
  Type type_;
};

// A ModuleRegistry is a collection of zero or more ModuleBundles.
// Importantly, the ModuleRegistry is immutable once created and
// must be thread-safe. In workerd, the module registry is created
// and owned by a single Worker instance. In production, however, a
// single ModuleRegistry instance may be shared by multiple replicas
// of a Worker and therefore must be AtomicRefcounted.

// When passed to tryResolveModuleNamespace, controls whether non-ESM
// (synthetic) modules return the default export instead of the full
// module namespace. Matches Node.js require() semantics.
WD_STRONG_BOOL(UnwrapDefault);

class ModuleRegistry final: public kj::AtomicRefcounted, public ModuleRegistryBase {
 private:
  enum BundleIndices { kBundle, kBuiltin, kBuiltinOnly, kFallback, kBundleCount };

 public:
  // The EvalCallback is used to to ensure evaluation of a module outside of an
  // IoContext, when necessary. If the EvalCallback is not set, then the
  // Flag::EVAL on a module is ignored. If the EvalCallback is set, then any
  // Modules that have the Flag::EVAL set will have their evaluation deferred
  // to this callback.
  //
  // A shared registry serves multiple isolates, each with its own lock, so the callback may be
  // called concurrently from different threads. It is a kj::ConstFunction, not a jsg::Function:
  // calling a jsg::Function adds and drops a reference to it, which is not thread-safe.
  //
  // `phase` is kDefer for `import.defer()`, which calls v8Module->EvaluateForImportDefer() rather
  // than Evaluate().
  using EvalCallback = kj::ConstFunction<jsg::JsPromise(Lock& js,
      const Module& module,
      v8::Local<v8::Module> v8Module,
      const CompilationObserver& observer,
      v8::ModuleImportPhase phase)>;

  class Builder final {
   public:
    enum class Options {
      NONE = 0,
      // When set, allows the ModuleRegistry to use a fallback ModuleBundle to
      // dynamically resolve a module that cannot be resolved by any other
      // registered bundles. The fallback service is only used when using the
      // ResolveContext::Type::BUNDLE context and is always the last bundle
      // checked. The fallback service should only be used for local dev.
      ALLOW_FALLBACK = 1 << 0,
      // When set, newCodeCacheKey() computes code cache keys for bundle ES
      // modules. Set it if the registry serves isolates with a code cache store.
      CODE_CACHE_KEYS = 1 << 1,
    };
    Builder(const jsg::Url& bundleBase, Options options = Options::NONE);
    KJ_DISALLOW_COPY_AND_MOVE(Builder);

    Builder& add(kj::Own<ModuleBundle> bundle) KJ_LIFETIMEBOUND;

    kj::Arc<ModuleRegistry> finish() KJ_WARN_UNUSED_RESULT;

    Builder& setEvalCallback(EvalCallback callback) KJ_LIFETIMEBOUND;

    capnp::SchemaLoader& getSchemaLoader() {
      return *schemaLoader;
    }

    // Returns the code cache key of a bundle ES module whose UTF-8 source is
    // `code`, if the registry is built with CODE_CACHE_KEYS, and adds it to
    // getBundleCodeCacheKeys(). Pass the key to BundleBuilder::addEsmModule().
    // Computing it here keeps the hash out of the isolates' startup, which only
    // look it up (see jsg::IsolateCodeCache::prepare()).
    kj::Maybe<CodeCacheKey> newCodeCacheKey(kj::ArrayPtr<const char> code);

   private:
    bool allowsFallback() const;

    // One slot for each of ModuleBundle::Type
    const jsg::Url& bundleBase;
    const Options options;
    kj::FixedArray<kj::Vector<kj::Own<ModuleBundle>>, ModuleRegistry::kBundleCount> bundles_;
    kj::Maybe<EvalCallback> maybeEvalCallback = kj::none;
    kj::Own<capnp::SchemaLoader> schemaLoader;
    kj::Vector<CodeCacheKey> codeCacheKeys;
    friend class ModuleRegistry;
  };

  kj::Maybe<const Module&> lookup(const ResolveContext& context,
      const ResolveObserver& observer) const KJ_LIFETIMEBOUND KJ_WARN_UNUSED_RESULT;

  // Attaches the ModuleRegistry to the given isolate by creating an IsolateModuleRegistry
  // and linking that to the isolate.
  kj::Own<void> attachToIsolate(Lock& js, const CompilationObserver& observer) const override;

  // Synchronously resolve the specified module from the registry bound to the given lock.
  // This will throw a JsExceptionThrown exception if the module cannot be found or an
  // error occurs while the module is being evaluated. Modules resolved with this method
  // must be capable of fully evaluating within one drain of the microtask queue.
  static JsValue resolve(Lock& js,
      kj::StringPtr specifier,
      kj::StringPtr exportName = "default"_kjc,
      ResolveContext::Type type = ResolveContext::Type::BUNDLE,
      ResolveContext::Source source = ResolveContext::Source::INTERNAL,
      kj::Maybe<const Url&> maybeReferrer = kj::none);

  // Synchronously resolve the specified module from the registry bound to the given lock.
  // This variant will return kj::none if the module cannot be found but will throw a
  // JsExceptionThrown exception if an error occurs while the module is being evaluated.
  // Modules resolved with this method must be capable of fully evaluating within one
  // drain of the microtask queue.
  // When requireEsm is YES, a resolved module that is not an ECMAScript module is
  // rejected with a TypeError before evaluation. This is used for worker entry-point
  // modules, which must always be ESM.
  static kj::Maybe<JsValue> tryResolveModuleNamespace(Lock& js,
      kj::StringPtr specifier,
      ResolveContext::Type type = ResolveContext::Type::BUNDLE,
      ResolveContext::Source source = ResolveContext::Source::INTERNAL,
      kj::Maybe<const Url&> maybeReferrer = kj::none,
      UnwrapDefault unwrapDefault = UnwrapDefault::NO,
      RequireEsm requireEsm = RequireEsm::NO,
      SettleTopLevelAwait settle = SettleTopLevelAwait::NO);

  // The constructor is public because kj::heap requires is to be. Do not
  // use the constructor directly. Use the ModuleRegistry::Builder
  ModuleRegistry(ModuleRegistry::Builder* builder);
  KJ_DISALLOW_COPY_AND_MOVE(ModuleRegistry);

  const jsg::Url& getBundleBase() const {
    return bundleBase;
  }

  const capnp::SchemaLoader& getSchemaLoader() const override {
    return *schemaLoader;
  }

  const Module::Evaluator getEvaluator() const {
    return Module::Evaluator(*this);
  }

  // The keys returned by Builder::newCodeCacheKey(), so that an isolate can look
  // them up before it compiles the modules.
  kj::ArrayPtr<const CodeCacheKey> getBundleCodeCacheKeys() const {
    return codeCacheKeys;
  }

 private:
  struct Impl {
    // One slot for each of ModuleBundle::Type, within each slot is
    // an array of bundles of that type in registration order.
    kj::FixedArray<kj::Array<kj::Own<ModuleBundle>>, kBundleCount> bundles;
    Impl(kj::ArrayPtr<kj::Vector<kj::Own<ModuleBundle>>> bundles);
  };

  jsg::Url bundleBase;
  kj::MutexGuarded<Impl> impl;
  // Called concurrently from different threads (see EvalCallback): implementations must be
  // thread-safe and must not rely on captured mutable state (the workerd callback captures
  // nothing).
  kj::Maybe<EvalCallback> maybeEvalCallback = kj::none;
  kj::Own<capnp::SchemaLoader> schemaLoader;
  const kj::Array<const CodeCacheKey> codeCacheKeys;

  struct ModuleRef {
    const Module& module;
  };
  using ModuleOrRedirect = kj::OneOf<ModuleRef, Url>;

  // Performs one resolution pass over the bundles for the context's type,
  // restarting with the target specifier whenever a bundle returns a redirect.
  // `seen` accumulates every specifier this resolution has visited (the caller
  // seeds it with the original specifier); a redirect to a specifier already
  // in `seen` is a cycle and resolves to kj::none.
  kj::Maybe<const Module&> lookupImpl(Impl& impl,
      const ResolveContext& context,
      kj::Vector<Url>& seen) const KJ_LIFETIMEBOUND KJ_WARN_UNUSED_RESULT;

  kj::Maybe<ModuleOrRedirect> tryFindInBundleGroup(const ResolveContext& context,
      kj::ArrayPtr<kj::Own<ModuleBundle>> bundles) const KJ_LIFETIMEBOUND KJ_WARN_UNUSED_RESULT;

  // Attempts to find the module in the given bundle. If found, returns
  // const Module&, if an alias is found, returns the new ResolveContext
  // to try again with. If not found, returns kj::none.
  static kj::Maybe<ModuleOrRedirect> tryFindInBundle(const ResolveContext& context,
      ModuleBundle& bundle,
      const Url& bundleBase) KJ_WARN_UNUSED_RESULT;

  kj::Maybe<jsg::JsPromise> evaluateImpl(jsg::Lock& js,
      const Module& module,
      v8::Local<v8::Module> v8Module,
      const CompilationObserver& observer,
      v8::ModuleImportPhase phase) const;

  friend class Module::Evaluator;
};

// The address of the evaluation-steps callback every synthetic module of the new registry is
// created with. V8 stores it as a Foreign on the module, so a startup snapshot needs it in the
// external-reference table (jsg::isolateRegisterExternalReference), like the legacy registry's
// getSyntheticModuleEvalRef().
intptr_t getSyntheticModuleEvaluationStepsRef();

// For jsg::IsolateBase::createSnapshotBlob: stores the v8::Module of every module that the
// registry bound to `context` instantiated in the snapshot with `creator.AddData(context, ...)`,
// and returns the records (see SnapshotArtifact::newModuleRegistryRecords) from which
// ModuleRegistry::attachToIsolate rebuilds the registry of an isolate restored from the blob. The
// registry forgets the modules, so it is unusable afterwards; the zygote is discarded anyway.
kj::Array<SnapshotArtifact::NewModuleRegistryRecord> recordIsolateModuleRegistryForSnapshot(
    v8::Local<v8::Context> context, v8::SnapshotCreator& creator);

constexpr ModuleRegistry::Builder::Options operator|(
    const ModuleRegistry::Builder::Options& a, const ModuleRegistry::Builder::Options& b) {
  return static_cast<ModuleRegistry::Builder::Options>(
      static_cast<uint8_t>(a) | static_cast<uint8_t>(b));
}
constexpr ModuleRegistry::Builder::Options operator&(
    const ModuleRegistry::Builder::Options& a, const ModuleRegistry::Builder::Options& b) {
  return static_cast<ModuleRegistry::Builder::Options>(
      static_cast<uint8_t>(a) & static_cast<uint8_t>(b));
}

}  // namespace workerd::jsg::modules
