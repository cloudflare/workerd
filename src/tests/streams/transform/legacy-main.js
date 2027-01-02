// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Entry point for the legacy identity-fallback cell.

export {
  legacyCtorFallsBackToIdentity,
  legacyFallbackEncodesStrings,
  legacyFallbackIgnoresPatchedIdentityGetters,
} from 'legacy-identity-fallback';
export { legacyFallbackWarnsOnce } from 'legacy-warning';
export { legacyAttributesAreOwnProperties } from 'legacy-api-surface';
