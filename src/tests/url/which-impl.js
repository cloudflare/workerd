// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Which backend this cell runs, and the dated compat flags the suite
// branches on.

const flags = globalThis.Cloudflare.compatibilityFlags;

// The ada-backed parser; otherwise the legacy kj::Url one.
export const urlStandard = flags['url_standard'] === true;

// URLSearchParams delete() and has() take an optional value argument.
export const deleteHasValueArg =
  flags['urlsearchparams_delete_has_value_arg'] === true;

// The legacy URL's attributes are prototype accessors rather than own
// properties of each instance.
export const gettersSettersOnPrototype =
  flags['workers_api_getters_setters_on_prototype'] === true;

// Prototypes carry Symbol.toStringTag.
export const setToStringTag = flags['set_tostring_tag'] === true;
