// Copyright (c) 2017-2022 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#pragma once

#include "jsg.h"

namespace workerd::jsg {

// Creates a DOMException with `name` and `message`, as Lock::domException() does, for native code
// that holds no jsg::Lock, such as Rust JSG's shims. Requires an entered context. Returns nothing,
// creating nothing, while an exception or a termination is pending: creating a DOMException
// enters V8 with the context, which would clear it. Also returns nothing if creating it threw,
// leaving that exception pending: one from V8 stays as it is, and a C++ exception becomes a
// pending internal error.
v8::MaybeLocal<v8::Object> newDOMException(
    v8::Isolate* isolate, kj::ArrayPtr<const char> name, v8::Local<v8::String> message);

// The name and message of a DOMException.
struct DOMExceptionNameAndMessage {
  kj::String name;
  kj::String message;
};

// If `value` is a DOMException, the name and message it was created with, as
// Lock::tryGetDomExceptionInfo() returns them, for native code that holds no jsg::Lock, such as
// Rust JSG's shims. Requires an entered context. Runs no JavaScript.
kj::Maybe<DOMExceptionNameAndMessage> tryGetDOMExceptionNameAndMessage(
    v8::Isolate* isolate, v8::Local<v8::Value> value);

}  // namespace workerd::jsg
