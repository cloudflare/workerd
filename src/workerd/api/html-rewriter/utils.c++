// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#include "utils.h"

#include <workerd/api/html-rewriter/ffi.rs.h>
#include <workerd/rust/jsg/ffi-inl.h>

namespace workerd::api::html_rewriter {

jsg::JsObject newUtils(jsg::Lock& js) {
  v8::Local<v8::Value> utils;
  if (!::workerd::rust::jsg::maybe_local_from_ffi<v8::Value>(new_utils(js.v8Isolate))
           .ToLocal(&utils)) {
    throw jsg::JsExceptionThrown();
  }
  return jsg::JsObject(utils.As<v8::Object>());
}

}  // namespace workerd::api::html_rewriter
