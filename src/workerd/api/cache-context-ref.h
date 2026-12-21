// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#pragma once

#include <workerd/jsg/jsg.h>
#include <workerd/rust/jsg-cpp/jsg-cpp.h>

namespace workerd::api {

class CacheContext;

// Tag for the embedder's Rust implementation of ctx.cache, whose instances the embedder recognises
// (Worker::Api::isCtxCacheRustInstance()). RTTI describes it as the C++ CacheContext
// (global-scope.h).
struct CacheContextTag {
  static constexpr const char* NAME = "CacheContext";
  using JsgRttiDelegate = jsg::Ref<CacheContext>;

  static kj::Maybe<bool> isInstance(v8::Isolate* isolate, rust::jsg_cpp::Local value);
};

using RustCacheContext = rust::jsg_cpp::RustRef<CacheContextTag>;

// The `ctx.cache` of the current request, as the embedder supplies it
// (Worker::Api::getCtxCacheRustProperty()), or none outside a request or when it supplies none.
jsg::Optional<RustCacheContext> currentCacheContext(jsg::Lock& js);

}  // namespace workerd::api
