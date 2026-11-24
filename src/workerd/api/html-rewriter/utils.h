// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#pragma once

#include <workerd/jsg/jsg.h>

namespace workerd::api::html_rewriter {

// The native half of the TypeScript HTMLRewriter: the constructor function of the crate's
// HtmlRewriterUtils class, whose static methods are its entry points. An embedder's
// Worker::Api::newHtmlRewriterUtils() returns it.
jsg::JsObject newUtils(jsg::Lock& js);

}  // namespace workerd::api::html_rewriter
