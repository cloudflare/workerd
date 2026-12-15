// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Which parser this cell runs, and the dated compat flags the suite
// branches on.

const flags = globalThis.Cloudflare.compatibilityFlags;

// The ada-backed parser; otherwise the legacy jsg::UrlPattern one.
export const urlPatternStandard = flags['urlpattern_standard'] === true;

// Prototypes carry Symbol.toStringTag.
export const setToStringTag = flags['set_tostring_tag'] === true;
