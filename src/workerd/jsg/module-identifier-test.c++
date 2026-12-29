// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#include "module-identifier.h"

#include <kj/test.h>

namespace workerd::jsg {
namespace {

KJ_TEST("builtin module identifier preserves legacy spelling and normalizes the lookup URL") {
  constexpr auto specifier = "https://example.com:443/%66ailure"_kj;
  const auto identifier = ModuleIdentifier(specifier).clone();
  KJ_EXPECT(identifier.getLegacySpecifier() == specifier);
  KJ_EXPECT(identifier.getNormalizedUrl().getHref() == "https://example.com/failure"_kj);
  const auto referrer = "https://example.net/bundle/main.js"_url;
  auto resolved = KJ_ASSERT_NONNULL(referrer.tryResolve(specifier));
  KJ_EXPECT(
      resolved.clone(Url::EquivalenceOption::NORMALIZE_PATH) == identifier.getNormalizedUrl());
}

KJ_TEST("builtin module identifier rejects names that cannot be used by both registries") {
  KJ_EXPECT_THROW_MESSAGE("must be an absolute URL", ModuleIdentifier("native-exception"_kj));
  KJ_EXPECT_THROW_MESSAGE("reserved file: scheme", ModuleIdentifier("file:///failure"_kj));
  KJ_EXPECT_THROW_MESSAGE("nonempty legacy module path", ModuleIdentifier("fixture:/.."_kj));
  KJ_EXPECT_THROW_MESSAGE(
      "cannot have a query or fragment", ModuleIdentifier("https://example.com/failure?v=1"_kj));
  KJ_EXPECT_THROW_MESSAGE(
      "cannot have a query or fragment", ModuleIdentifier("https://example.com/failure#"_kj));
  KJ_EXPECT_THROW_MESSAGE(
      "requires // after a special URL scheme", ModuleIdentifier("https:example.com/failure"_kj));
  KJ_EXPECT_THROW_MESSAGE(
      "requires // after a special URL scheme", ModuleIdentifier("https:/example.com/failure"_kj));
  KJ_EXPECT_THROW_MESSAGE("reserved Node.js specifier", ModuleIdentifier("NODE:process"_kj));
  KJ_EXPECT_THROW_MESSAGE("reserved Node.js specifier", ModuleIdentifier("node:sys"_kj));
}

}  // namespace
}  // namespace workerd::jsg
