// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
// https://opensource.org/licenses/Apache-2.0

#include "native-exception.h"

#include <workerd/jsg/jsg-test.h>
#include <workerd/jsg/module-identifier.h>

namespace workerd::api {
namespace {

jsg::V8System v8System;

struct TestContext: public jsg::Object, public jsg::ContextGlobal {
  void failWithDetails(jsg::Lock& js) {
    auto exception = KJ_EXCEPTION(OVERLOADED, "jsg.Error: native API is busy");
    jsg::markTransient(exception);
    exception.setDetail(42, kj::heapArray<kj::byte>({1, 2, 255}));
    auto error = js.exceptionToJs(exception.clone());
    NativeException::attachToError(js, error.getHandle(js), kj::mv(exception));
    js.throwException(kj::mv(error));
  }

  JSG_RESOURCE_TYPE(TestContext) {
    JSG_METHOD(failWithDetails);
  }
};
JSG_DECLARE_ISOLATE_TYPE(TestIsolate, TestContext, EW_NATIVE_EXCEPTION_ISOLATE_TYPES);

KJ_TEST("the embedder chooses the native exception module name") {
  TestIsolate isolate(v8System, jsg::newIsolateGroup(), nullptr, kj::heap<jsg::IsolateObserver>());
  isolate.setUsingNewModuleRegistry();
  isolate.runInLockScope([&](TestIsolate::Lock& lock) {
    JSG_WITHIN_CONTEXT_SCOPE(
        lock, lock.newContext<TestContext>().getHandle(lock), [&](jsg::Lock& js) {
      using Registry = jsg::modules::ModuleRegistry;
      const auto base = "file:///"_url;
      const auto normalized = "https://example.com/failure"_url;
      Registry::Builder builder(base);
      registerNativeExceptionModule<TestIsolate_TypeWrapper>(
          builder, jsg::ModuleIdentifier("https://example.com:443/%66ailure"_kj));
      auto registry = builder.finish();
      jsg::ResolveObserver observer;
      KJ_EXPECT(registry->lookup({.type = jsg::modules::ResolveContext::Type::BUNDLE,
                                   .source = jsg::modules::ResolveContext::Source::INTERNAL,
                                   .normalizedSpecifier = normalized,
                                   .referrerNormalizedSpecifier = base},
                    observer) != kj::none);
      jsg::CompilationObserver compilation;
      auto attachment = registry->attachToIsolate(js, compilation);
      isolate.enableNativeExceptions();
      auto error = js.exceptionToJs(KJ_EXCEPTION(OVERLOADED, "jsg.RangeError: ordinary error"));
      auto errorValue = jsg::JsValue(error.getHandle(js));
      KJ_EXPECT(NativeException::fromError(js, errorValue) == kj::none);
      NativeException::attachToError(js, errorValue, KJ_EXCEPTION(OVERLOADED, "peer is busy"));
      auto ctor = Registry::resolve(js, "https://example.com:443/%66ailure", "default"_kjc);
      auto obj = KJ_ASSERT_NONNULL(ctor.tryCast<jsg::JsObject>());
      auto method = KJ_ASSERT_NONNULL(obj.get(js, "fromError"_kj).tryCast<jsg::JsFunction>());
      auto instance = method.call(js, ctor, errorValue);
      auto type = KJ_ASSERT_NONNULL(instance.tryCast<jsg::JsObject>()).get(js, "type"_kj);
      KJ_EXPECT(type.toString(js) == "overloaded");
      auto ordinary = js.exceptionToKj(errorValue);
      KJ_EXPECT(ordinary.getDescription() != "peer is busy");
    });
  });
}

KJ_TEST("an internal API can expose and explicitly accept native exception details") {
  TestIsolate isolate(v8System, jsg::newIsolateGroup(), nullptr, kj::heap<jsg::IsolateObserver>());
  isolate.runInLockScope([&](TestIsolate::Lock& lock) {
    JSG_WITHIN_CONTEXT_SCOPE(
        lock, lock.newContext<TestContext>().getHandle(lock), [&](jsg::Lock& js) {
      auto context = js.v8Context();
      auto script = jsg::check(v8::Script::Compile(context, jsg::v8Str(js.v8Isolate, R"JS(
        try {
          failWithDetails();
        } catch (error) {
          const native = NativeException.fromError(error);
          throw native ?? error;
        }
      )JS"_kj)));
      jsg::JsObject(context->Global())
          .set(js, "NativeException"_kj,
              jsg::JsValue(nativeExceptionConstructor<TestIsolate_TypeWrapper>(js)));

      auto run = [&] {
        return js.tryCatch([&]() -> kj::Maybe<kj::Exception> {
          jsg::check(script->Run(context));
          KJ_FAIL_EXPECT("Expected the native API to throw");
          return kj::none;
        }, [&](jsg::Value error) {
          return NativeException::tryUnwrapThrown(js, error.getHandle(js));
        });
      };
      KJ_EXPECT(run() == kj::none);

      isolate.enableNativeExceptions();
      auto forwarded = KJ_ASSERT_NONNULL(run());
      KJ_EXPECT(forwarded.getType() == kj::Exception::Type::OVERLOADED);
      KJ_EXPECT(forwarded.getDescription() == "jsg.Error: native API is busy");
      KJ_EXPECT(jsg::isRetryable(forwarded));
      auto detail = KJ_ASSERT_NONNULL(forwarded.getDetail(42));
      const auto expected = kj::heapArray<kj::byte>({1, 2, 255});
      KJ_EXPECT(detail == expected.asPtr());
    });
  });
}

KJ_TEST("the legacy registry uses the embedder's native exception module name") {
  TestIsolate isolate(v8System, jsg::newIsolateGroup(), nullptr, kj::heap<jsg::IsolateObserver>());
  isolate.enableNativeExceptions();
  isolate.runInLockScope([&](TestIsolate::Lock& lock) {
    JSG_WITHIN_CONTEXT_SCOPE(
        lock, lock.newContext<TestContext>().getHandle(lock), [&](jsg::Lock& js) {
      auto& registry = *jsg::ModuleRegistryImpl<TestIsolate_TypeWrapper>::from(js);
      registerNativeExceptionModule(
          registry, jsg::ModuleIdentifier("https://example.com:443/%66ailure"_kj));
      KJ_EXPECT_THROW_MESSAGE("conflicts with an existing legacy module path",
          registerNativeExceptionModule(
              registry, jsg::ModuleIdentifier("https://example.com:443//%66ailure"_kj)));
      registry.setDynamicImportCallback([](jsg::Lock& js, kj::Function<jsg::Value()> load) {
        return js.resolvedPromise(load());
      });
      auto main = kj::Path::parse("nested/main");
      registry.add(main,
          jsg::ModuleRegistry::ModuleInfo(js, "nested/main"_kj,
              R"JS(
                import NativeException from 'https://example.com:443/%66ailure';
                export default NativeException;
                export const dynamic = (await import('https://example.com:443/%66ailure')).default;
              )JS"_kj,
              registry.getObserver()));
      auto module = KJ_ASSERT_NONNULL(registry.resolve(js, main)).module.getHandle(js);
      jsg::instantiateModule(js, module);
      auto exports = jsg::JsObject(module->GetModuleNamespace().As<v8::Object>());
      auto ctor = exports.get(js, "default"_kj);
      KJ_EXPECT(ctor.isFunction());
      KJ_EXPECT(ctor == exports.get(js, "dynamic"_kj));
    });
  });
}

}  // namespace
}  // namespace workerd::api
