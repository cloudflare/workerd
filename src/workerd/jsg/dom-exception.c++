// Copyright (c) 2017-2022 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#include "dom-exception.h"

#include "jsvalue.h"

#include <kj/string.h>

namespace workerd::jsg {

v8::MaybeLocal<v8::Object> newDOMException(
    v8::Isolate* isolate, kj::ArrayPtr<const char> name, v8::Local<v8::String> message) {
  // A missing context is a bug in the caller: fail loudly in debug builds, and in release builds
  // throw an internal error rather than crash.
  KJ_DASSERT(isolate->InContext(), "creating a DOMException requires an entered context");
  // Creating a DOMException enters V8 with the context, which would clear a pending termination
  // and let the script run on.
  if (isolate->IsExecutionTerminating() || isolate->HasPendingException()) return {};
  try {
    KJ_REQUIRE(isolate->InContext(), "creating a DOMException requires an entered context");
    auto& js = Lock::from(isolate);
    // JsString::toString() copies the whole message, where kj::str() of a handle would stop at
    // its first NUL.
    v8::Local<v8::Object> exception =
        js.domException(kj::str(name), JsString(message).toString(js));
    return exception;
  } catch (JsExceptionThrown&) {
    // Creating the DOMException threw, for instance because the stack is exhausted; that
    // exception stays pending.
    return {};
  } catch (...) {
    throwInternalError(isolate, kj::getCaughtExceptionAsKj());
    return {};
  }
}

kj::Maybe<DOMExceptionNameAndMessage> tryGetDOMExceptionNameAndMessage(
    v8::Isolate* isolate, v8::Local<v8::Value> value) {
  KJ_REQUIRE(isolate->InContext(), "unwrapping a DOMException requires an entered context");
  auto& js = Lock::from(isolate);
  return js.tryGetDomExceptionInfo(JsValue(value)).map([](Lock::DomExceptionInfo&& info) {
    return DOMExceptionNameAndMessage{
      .name = kj::mv(info.name),
      .message = kj::mv(info.message),
    };
  });
}

}  // namespace workerd::jsg
