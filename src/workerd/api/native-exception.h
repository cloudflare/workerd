// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
// https://opensource.org/licenses/Apache-2.0

#pragma once

#include <workerd/jsg/exception.h>
#include <workerd/jsg/jsg.h>
#include <workerd/jsg/module-identifier.h>
#include <workerd/jsg/modules-new.h>
#include <workerd/jsg/util.h>

namespace workerd::api {

// Embedders opt in to let trusted JavaScript construct native exceptions. JavaScript can choose
// any KJ exception type, description, and detail IDs and bytes. The constructor validates the
// input format but imposes no policy restrictions, including on runtime-owned detail IDs.
// Each API decides which errors expose native details and which callbacks accept native exceptions.
class NativeException final: public jsg::Object {
 public:
  explicit NativeException(kj::Exception exception): exception(kj::mv(exception)) {}

  struct Detail {
    jsg::JsRef<jsg::JsBigInt> id;
    jsg::JsRef<jsg::JsUint8Array> data;
    JSG_STRUCT(id, data);
  };
  struct Init {
    kj::String type;
    kj::String description;
    jsg::Optional<kj::Array<Detail>> details;
    JSG_STRUCT(type, description, details);
  };

  static jsg::Ref<NativeException> constructor(jsg::Lock& js, Init init) {
    using Type = kj::Exception::Type;
    kj::Maybe<Type> type;
    for (auto candidate:
        {Type::FAILED, Type::OVERLOADED, Type::DISCONNECTED, Type::UNIMPLEMENTED}) {
      if (init.type == kj::str(candidate)) type = candidate;
    }
    kj::Exception exception(JSG_REQUIRE_NONNULL(type, TypeError, "Unknown KJ exception type"),
        "(JavaScript)", 0, kj::mv(init.description));
    KJ_IF_SOME(details, init.details) {
      for (const auto& detail: details) {
        auto id = JSG_REQUIRE_NONNULL(detail.id.getHandle(js).tryToUint64(js), RangeError,
            "Exception detail ID must be an unsigned 64-bit bigint");
        JSG_REQUIRE(
            exception.getDetail(id) == kj::none, TypeError, "Duplicate exception detail ID");
        const auto bytes = detail.data.getHandle(js);
        exception.setDetail(id, kj::heapArray(bytes.asArrayPtr()));
      }
    }
    return js.alloc<NativeException>(kj::mv(exception));
  }

  // Let fromError() recover the native exception from an already translated JS error.
  static void attachToError(jsg::Lock& js, v8::Local<v8::Value> error, kj::Exception&& exception);

  // Copy the original exception on explicit throw or rejection. Ordinary errors are ignored,
  // even if attachToError() made their details available to fromError().
  static kj::Maybe<kj::Exception> tryUnwrapThrown(jsg::Lock& js, v8::Local<v8::Value> value);

  static jsg::Optional<jsg::Ref<NativeException>> fromError(jsg::Lock& js, jsg::JsValue value);

  jsg::Value toError(jsg::Lock& js) {
    return js.exceptionToJs(exception.clone(), {.suppressInternalExceptionLog = true});
  }
  kj::String getType() {
    return kj::str(exception.getType());
  }
  kj::StringPtr getDescription() {
    return exception.getDescription();
  }
  kj::Array<Detail> getDetails(jsg::Lock& js) {
    return KJ_MAP(d, exception.getDetails()) {
      return Detail{js.bigInt(static_cast<uint64_t>(d.id)).addRef(js),
        jsg::JsUint8Array::create(js, d.value).addRef(js)};
    };
  }

  kj::Maybe<kj::Own<jsg::Wrappable>> snapshotClone() const override {
    return ownAsWrappable(kj::refcounted<NativeException>(exception.clone()));
  }

  JSG_RESOURCE_TYPE(NativeException) {
    JSG_STATIC_METHOD(fromError);
    JSG_METHOD(toError);
    JSG_READONLY_PROTOTYPE_PROPERTY(type, getType);
    JSG_READONLY_PROTOTYPE_PROPERTY(description, getDescription);
    JSG_READONLY_PROTOTYPE_PROPERTY(details, getDetails);
  }

 private:
  kj::Exception exception;
};

template <typename TypeWrapper>
v8::Local<v8::Function> nativeExceptionConstructor(jsg::Lock& js) {
  auto tmpl = TypeWrapper::from(js.v8Isolate)
                  .getTemplate(js.v8Isolate, static_cast<NativeException*>(nullptr));
  return jsg::check(tmpl->GetFunction(js.v8Context()));
}

template <typename TypeWrapper>
void registerNativeExceptionModule(
    jsg::ModuleRegistryImpl<TypeWrapper>& registry, const jsg::ModuleIdentifier& identifier) {
  using Registry = jsg::ModuleRegistry;
  auto name = identifier.getLegacySpecifier();
  registry.addAbsoluteBuiltinModule(name,
      [name = kj::str(name)](jsg::Lock& js, Registry::ResolveMethod,
          kj::Maybe<const kj::Path&>&) -> kj::Maybe<Registry::ModuleInfo> {
    return Registry::ModuleInfo(js, name, kj::none,
        Registry::ObjectModuleInfo(js, nativeExceptionConstructor<TypeWrapper>(js)));
  });
}

template <typename TypeWrapper>
void registerNativeExceptionModule(
    jsg::modules::ModuleRegistry::Builder& registry, const jsg::ModuleIdentifier& identifier) {
  jsg::modules::ModuleBundle::BuiltinBuilder bundle;
  bundle.addSynthetic(identifier.getNormalizedUrl(),
      [](jsg::Lock& js, const jsg::Url&, const jsg::modules::Module::ModuleNamespace& ns,
          const jsg::CompilationObserver&) {
    return ns.setDefault(js, jsg::JsValue(nativeExceptionConstructor<TypeWrapper>(js)));
  });
  registry.add(bundle.finish());
}

}  // namespace workerd::api

#define EW_NATIVE_EXCEPTION_ISOLATE_TYPES                                                          \
  workerd::api::NativeException, workerd::api::NativeException::Init,                              \
      workerd::api::NativeException::Detail
