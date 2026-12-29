// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
// https://opensource.org/licenses/Apache-2.0

#include "native-exception.h"

#include <workerd/jsg/promise.h>
#include <workerd/jsg/setup.h>
#include <workerd/jsg/wrappable.h>

namespace workerd::api {

static constexpr auto NATIVE_EXCEPTION_KEY = "workerd.nativeException"_kjc;

void NativeException::attachToError(
    jsg::Lock& js, v8::Local<v8::Value> error, kj::Exception&& exception) {
  if (!jsg::IsolateBase::from(js.v8Isolate).retainsNativeExceptions() || !error->IsObject()) {
    return;
  }
  jsg::JsObject(error.As<v8::Object>())
      .setPrivate(js, NATIVE_EXCEPTION_KEY, js.opaque(kj::mv(exception)));
}

jsg::Optional<jsg::Ref<NativeException>> NativeException::fromError(
    jsg::Lock& js, jsg::JsValue value) {
  if (!jsg::IsolateBase::from(js.v8Isolate).retainsNativeExceptions() ||
      v8::Local<v8::Value>(value)->IsProxy()) {
    return kj::none;
  }
  KJ_IF_SOME(object, value.tryCast<jsg::JsObject>()) {
    auto holder = object.getPrivate(js, NATIVE_EXCEPTION_KEY);
    if (!holder.isUndefined()) {
      return js.alloc<NativeException>(
          jsg::unwrapOpaqueRef<kj::Exception>(js.v8Isolate, holder).clone());
    }
  }
  return kj::none;
}

kj::Maybe<kj::Exception> NativeException::tryUnwrapThrown(
    jsg::Lock& js, v8::Local<v8::Value> value) {
  if (!jsg::IsolateBase::from(js.v8Isolate).retainsNativeExceptions() || !value->IsObject()) {
    return kj::none;
  }
  // Match the wrapper itself so only an actual NativeException opts into forwarding.
  auto range = js.getWrappableTagRangeFor<NativeException>();
  KJ_IF_SOME(wrapper,
      jsg::Wrappable::tryUnwrapFromShimWithTag(
          js.v8Isolate, value.As<v8::Object>(), static_cast<uint16_t>(range.first))) {
    return jsg::downcastWrappable<NativeException>(wrapper).exception.clone();
  }
  return kj::none;
}

}  // namespace workerd::api
