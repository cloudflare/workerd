// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#pragma once

#include <workerd/jsg/url.h>

namespace workerd::jsg {

// An embedder-provided builtin module name usable by both module registries.
class ModuleIdentifier final {
 public:
  // The specifier must be an absolute URL without a query or fragment. Special URL schemes like
  // https: require an explicit // authority. The file: scheme, node:process, and node:sys are
  // reserved.
  explicit ModuleIdentifier(kj::StringPtr specifier);

  // The legacy registry uses the configured spelling to recognize absolute imports, then parses
  // it as a KJ path. Distinct spellings can share a path key and cannot both be registered.
  kj::StringPtr getLegacySpecifier() const KJ_LIFETIMEBOUND {
    return specifier;
  }

  // The new registry looks up a canonical URL with normalized path encoding.
  const Url& getNormalizedUrl() const KJ_LIFETIMEBOUND {
    return normalizedUrl;
  }

  ModuleIdentifier clone() const;

 private:
  ModuleIdentifier(kj::String specifier, Url normalizedUrl)
      : specifier(kj::mv(specifier)),
        normalizedUrl(kj::mv(normalizedUrl)) {}

  kj::String specifier;
  Url normalizedUrl;
};

}  // namespace workerd::jsg
