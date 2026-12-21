// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Entry point for the legacy (unflagged) cell under the TypeScript
// implementation, which consults set_tostring_tag as C++ does but hard-codes
// the prototype accessors workers_api_getters_setters_on_prototype selects.
// See digest-ts-legacy.wd-test.

export { legacyToStringTag } from 'legacy-shape';
