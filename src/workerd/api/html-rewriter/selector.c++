// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#include "selector.h"

#include <workerd/api/html-rewriter-selector.h>

#include <kj/string.h>

namespace workerd::api::html_rewriter {

bool selector_exceeds_complexity_limit(::rust::Str selector) {
  // A copy, as a kj::StringPtr must be NUL-terminated and a Rust string isn't.
  return htmlrewriter::selectorExceedsComplexityLimit(
      kj::str(kj::arrayPtr(selector.data(), selector.size())));
}

size_t max_selector_complexity() {
  return htmlrewriter::MAX_SELECTOR_COMPLEXITY;
}

}  // namespace workerd::api::html_rewriter
