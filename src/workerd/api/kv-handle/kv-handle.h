// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#pragma once

#include <workerd/api/binding-channel.h>
#include <workerd/api/kv-io.h>
#include <workerd/jsg/jsg.h>

namespace workerd::api {

// A new Rust KvHandle (kv-handle/lib.rs), a KV namespace binding named `bindingName` whose
// requests go to `channel`, each with `additionalHeaders`, as a C++ KvNamespace configured the
// same way sends them.
jsg::JsValue newKvHandle(jsg::Lock& js,
    kj::StringPtr bindingName,
    kj::Array<KvAdditionalHeader> additionalHeaders,
    BindingChannel channel);

}  // namespace workerd::api
