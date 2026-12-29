// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#include "module-identifier.h"

#include <kj/debug.h>
#include <kj/filesystem.h>

namespace workerd::jsg {
namespace {

Url parseBuiltinModuleUrl(kj::StringPtr specifier) {
  auto url = KJ_REQUIRE_NONNULL(
      Url::tryParse(specifier), "Builtin module identifier must be an absolute URL", specifier);
  auto scheme = url.getSchemeType();
  KJ_REQUIRE(scheme != Url::SchemeType::FILE,
      "Builtin module identifier cannot use the reserved file: scheme", specifier);
  if (scheme != Url::SchemeType::NOT_SPECIAL) {
    // Without an explicit authority, a special-scheme URL can resolve relative to a same-scheme
    // importer even though it parses as an absolute URL on its own.
    auto colon = KJ_ASSERT_NONNULL(specifier.findFirst(':'));
    KJ_REQUIRE(specifier.slice(colon + 1).startsWith("//"),
        "Builtin module identifier requires // after a special URL scheme", specifier);
  }
  // The new registry strips queries and fragments before looking up a module definition.
  auto href = url.getHref();
  KJ_REQUIRE(href.findFirst('?') == kj::none && href.findFirst('#') == kj::none,
      "Builtin module identifier cannot have a query or fragment", specifier);
  auto normalized = url.clone(Url::EquivalenceOption::NORMALIZE_PATH);
  auto normalizedHref = normalized.getHref();
  // Legacy imports redirect node:process, and both registries alias node:sys to node:util in
  // Node.js compatibility mode.
  KJ_REQUIRE(normalizedHref != "node:process"_kj && normalizedHref != "node:sys"_kj,
      "Builtin module identifier cannot use a reserved Node.js specifier", specifier);
  return normalized;
}

}  // namespace

ModuleIdentifier::ModuleIdentifier(kj::StringPtr specifier)
    : ModuleIdentifier(kj::str(specifier), parseBuiltinModuleUrl(specifier)) {
  // The legacy registry uses a KJ path as its lookup key.
  KJ_REQUIRE(kj::Path::parse(specifier).size() > 0,
      "Builtin module identifier must have a nonempty legacy module path", specifier);
}

ModuleIdentifier ModuleIdentifier::clone() const {
  return ModuleIdentifier(kj::str(specifier), normalizedUrl.clone());
}

}  // namespace workerd::jsg
