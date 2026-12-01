// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#pragma once

#include <rust/cxx.h>

#include <cstddef>

namespace workerd::api::html_rewriter {

// htmlrewriter::selectorExceedsComplexityLimit() (api/html-rewriter-selector.h), which C++
// HTMLRewriter::on() checks before lol-html parses a selector, so that both HTMLRewriters reject
// the same selectors.
bool selector_exceeds_complexity_limit(::rust::Str selector);

// htmlrewriter::MAX_SELECTOR_COMPLEXITY, for the error message.
size_t max_selector_complexity();

}  // namespace workerd::api::html_rewriter
