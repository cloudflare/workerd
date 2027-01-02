#pragma once

#include <workerd/api/service-stub.h>
#include <workerd/jsg/jsg.h>
#include <workerd/jsg/modules-new.h>
#include <workerd/jsg/url.h>

#include <csignal>
#include <iostream>

#ifdef _WIN32
#include <io.h>
#endif

#ifdef WORKERD_FUZZILLI
#include <workerd/api/fuzzilli.h>
#endif

namespace workerd::api {

// A special binding object that allows for dynamic evaluation.
class UnsafeEval final: public jsg::Object {
 public:
  UnsafeEval() = default;
  UnsafeEval(jsg::Lock&, const jsg::Url&) {}

  // Stateless binding object, safe to recreate for a worker started from a snapshot.
  static constexpr bool jsgSnapshotStateless = true;

  // A non-capturing eval. Compile and evaluates the given script, returning whatever
  // value is returned by the script. This version of eval intentionally does not
  // capture any part of the outer scope other than globalThis and globally scoped
  // variables. The optional `name` will appear in stack traces for any errors thrown.
  //
  // console.log(env.unsafe.eval('1 + 1'));  // prints 2
  //
  jsg::JsValue eval(jsg::Lock& js, kj::String script, jsg::Optional<kj::String> name);

  using UnsafeEvalFunction = jsg::Function<jsg::Value(jsg::Arguments<jsg::Value>)>;

  // Compiles and returns a new Function using the given script. The function does not
  // capture any part of the outer scope other than globalThis and globally scoped
  // variables. The optional `name` will be set as the name of the function and will
  // appear in stack traces for any errors thrown. An optional list of argument names
  // can be passed in.
  //
  // const fn = env.unsafe.newFunction('return m', 'foo', 'm');
  // console.log(fn(1));  // prints 1
  //
  UnsafeEvalFunction newFunction(jsg::Lock& js,
      jsg::JsString script,
      jsg::Optional<kj::String> name,
      jsg::Arguments<jsg::JsRef<jsg::JsString>> args,
      const jsg::TypeHandler<UnsafeEvalFunction>& handler);

  // Compiles and returns a new Async Function using the given script. The function
  // does not capture any part of the outer scope other than globalThis and globally
  // scoped variables. The optional `name` will be set as the name of the function
  // and will appear in stack traces for any errors thrown. An optional list of
  // arguments names can be passed in. If your function needs to use the await
  // key, use this instead of newFunction.
  UnsafeEvalFunction newAsyncFunction(jsg::Lock& js,
      jsg::JsString script,
      jsg::Optional<kj::String> name,
      jsg::Arguments<jsg::JsRef<jsg::JsString>> args,
      const jsg::TypeHandler<UnsafeEvalFunction>& handler);

  jsg::JsValue newWasmModule(jsg::Lock& js, kj::Array<kj::byte> src);

  JSG_RESOURCE_TYPE(UnsafeEval) {
    JSG_METHOD(eval);
    JSG_METHOD(newFunction);
    JSG_METHOD(newAsyncFunction);
    JSG_METHOD(newWasmModule);
  }
};

// A special binding that allows access to stdin. Used for REPL.
class Stdin: public jsg::Object {
 public:
  Stdin() = default;

  void reprl(jsg::Lock& js);

  kj::String getline(jsg::Lock& js) {
    std::string res;
    std::getline(std::cin, res);
    return kj::heapString(res.c_str());
  }

  JSG_RESOURCE_TYPE(Stdin) {
    JSG_METHOD(getline);
#ifdef WORKERD_FUZZILLI
    JSG_METHOD(reprl);
#endif
  }
};

class UnsafeModule final: public jsg::Object {
 public:
  UnsafeModule() = default;
  UnsafeModule(jsg::Lock&, const jsg::Url&) {}

  // Stateless module object, safe to recreate for a worker started from a snapshot.
  static constexpr bool jsgSnapshotStateless = true;
  jsg::Promise<void> abortAllDurableObjects(jsg::Lock& js);

  // Like abortAllDurableObjects(), but also deletes storage and cancels alarms so DOs
  // restart with clean state. Namespaces with preventEviction are not affected.
  jsg::Promise<void> deleteAllDurableObjects(jsg::Lock& js);

  struct EvictOptions {
    jsg::Optional<kj::String> webSockets;

    JSG_STRUCT(webSockets);
    JSG_STRUCT_TS_OVERRIDE({
      webSockets?: "hibernate" | "close";
    });
  };

  // Test-only: gracefully evict the Durable Object referred to by `stub` from its isolate,
  // simulating the runtime tearing it down when it goes idle. Durable storage is left intact, so
  // the DO rebuilds (rerunning its constructor) on its next request. Hibernatable WebSockets are
  // hibernated by default, or closed if options.webSockets is "close". Rejects if `stub` is not a
  // Durable Object stub, or if the target DO is not currently running.
  jsg::Promise<void> evict(jsg::Lock& js, ServiceStub stub, jsg::Optional<EvictOptions> options);

  // Test-only: gracefully evict every currently-running Durable Object that this worker can
  // address (in evictable namespaces). Unlike abortAllDurableObjects(), this preserves durable
  // storage and hibernates hibernatable WebSockets by default, or closes them if options.webSockets
  // is "close". Idle DOs are skipped (not an error).
  jsg::Promise<void> evictAllDurableObjects(jsg::Lock& js, jsg::Optional<EvictOptions> options);

  // Returns true if the TEST_WORKERD autogate is enabled.
  // This is used to verify that the all-autogates test variant is working correctly.
  bool isTestAutogateEnabled();

  // Whether this Worker's isolate was started from a startup snapshot rather than evaluating its
  // top level itself (docs/startup-snapshot.md). Meaningful at request time only: asked at module
  // scope, the answer is the zygote's and is baked into the snapshot.
  bool startedFromStartupSnapshot(jsg::Lock& js);

  JSG_RESOURCE_TYPE(UnsafeModule) {
    JSG_METHOD(abortAllDurableObjects);
    JSG_METHOD(deleteAllDurableObjects);
    JSG_METHOD(evict);
    JSG_METHOD(evictAllDurableObjects);
    JSG_METHOD(isTestAutogateEnabled);
    JSG_METHOD(startedFromStartupSnapshot);
  }
};

#ifdef WORKERD_FUZZILLI
// Fuzzilli fuzzing support for triggering crashes and printing debug output
class Fuzzilli: public jsg::Object {
 public:
  Fuzzilli() = default;
  Fuzzilli(jsg::Lock&, const jsg::Url&) {}

  // Fuzzilli function for triggering crashes or printing debug output
  // fuzzilli('FUZZILLI_CRASH', type: number): Triggers a crash based on type
  // fuzzilli('FUZZILLI_PRINT', message: string): Prints message to fuzzer output
  void fuzzilli(jsg::Lock& js, jsg::Arguments<jsg::Value> args);

  JSG_RESOURCE_TYPE(Fuzzilli) {
    JSG_METHOD(fuzzilli);
  }
};
#endif

template <class Registry>
void registerUnsafeModule(Registry& registry) {
  registry.template addBuiltinModule<UnsafeModule>(
      "workerd:unsafe", workerd::jsg::ModuleRegistry::Type::BUILTIN);
  registry.template addBuiltinModule<UnsafeEval>(
      "workerd:unsafe-eval", workerd::jsg::ModuleRegistry::Type::BUILTIN);
}

#ifdef WORKERD_FUZZILLI
#define EW_UNSAFE_ISOLATE_TYPES                                                                    \
  api::UnsafeEval, api::UnsafeModule, api::UnsafeModule::EvictOptions, api::Stdin, api::Fuzzilli
#else
#define EW_UNSAFE_ISOLATE_TYPES                                                                    \
  api::UnsafeEval, api::UnsafeModule, api::UnsafeModule::EvictOptions, api::Stdin
#endif

template <class Registry>
void registerUnsafeModules(Registry& registry, auto featureFlags) {
  if (featureFlags.getPythonWorkers()) {
    registry.template addBuiltinModule<UnsafeEval>(
        "internal:unsafe-eval", workerd::jsg::ModuleRegistry::Type::INTERNAL);
  }
#ifdef WORKERD_FUZZILLI
  registry.template addBuiltinModule<Stdin>(
      "workerd:stdin", workerd::jsg::ModuleRegistry::Type::BUILTIN);

  if (featureFlags.getWorkerdExperimental()) {
    registry.template addBuiltinModule<Fuzzilli>(
        "workerd:fuzzilli", workerd::jsg::ModuleRegistry::Type::BUILTIN);
  }
#endif
}

template <typename TypeWrapper>
kj::Own<jsg::modules::ModuleBundle> getInternalUnsafeModuleBundle(auto featureFlags) {
  jsg::modules::ModuleBundle::BuiltinBuilder builder(
      jsg::modules::ModuleBundle::BuiltinBuilder::Type::BUILTIN_ONLY);
  if (featureFlags.getPythonWorkers()) {
    static const auto kSpecifier = "internal:unsafe-eval"_url;
    builder.addObject<UnsafeEval, TypeWrapper>(kSpecifier);
  }
  return builder.finish();
}

template <typename TypeWrapper>
kj::Own<jsg::modules::ModuleBundle> getExternalUnsafeModuleBundle(auto featureFlags) {
  jsg::modules::ModuleBundle::BuiltinBuilder builder(
      jsg::modules::ModuleBundle::BuiltinBuilder::Type::BUILTIN);
  static const auto kSpecifier = "workerd:unsafe-eval"_url;
  builder.addObject<UnsafeEval, TypeWrapper>(kSpecifier);

  static const auto kUnsafeSpecifier = "workerd:unsafe"_url;
  builder.addObject<UnsafeModule, TypeWrapper>(kUnsafeSpecifier);

  return builder.finish();
}

#ifdef WORKERD_FUZZILLI
// Returns a bundle containing the fuzzer support modules, which are importable
// by user code in fuzzilli builds. This bundle is registered unconditionally
// (not gated on the unsafe_module flag), matching the legacy registry's
// registerUnsafeModules(): workerd:stdin is always available, while
// workerd:fuzzilli additionally requires the workerd experimental flag.
template <typename TypeWrapper>
kj::Own<jsg::modules::ModuleBundle> getExternalFuzzilliModuleBundle(auto featureFlags) {
  jsg::modules::ModuleBundle::BuiltinBuilder builder(
      jsg::modules::ModuleBundle::BuiltinBuilder::Type::BUILTIN);

  static const auto kStdinSpecifier = "workerd:stdin"_url;
  builder.addSynthetic(kStdinSpecifier,
      jsg::modules::Module::newJsgObjectModuleHandler<Stdin, TypeWrapper>(
          [](jsg::Lock& js) { return js.alloc<Stdin>(); }));

  if (featureFlags.getWorkerdExperimental()) {
    static const auto kFuzzilliSpecifier = "workerd:fuzzilli"_url;
    builder.addSynthetic(kFuzzilliSpecifier,
        jsg::modules::Module::newJsgObjectModuleHandler<Fuzzilli, TypeWrapper>(
            [](jsg::Lock& js) { return js.alloc<Fuzzilli>(); }));
  }

  return builder.finish();
}
#endif
}  // namespace workerd::api
