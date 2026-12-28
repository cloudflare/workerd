// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Entry point for the fully-unflagged legacy cells, encoding-cpp-legacy.wd-test
// and encoding-ts-legacy.wd-test.

export {
  legacyEncoderIsIdentityPassThrough,
  legacyEncoderNoSurrogatePairing,
  legacyEncoderReadableSupportsByob,
  legacyDecoderDoesNotDecode,
  legacyFatalDefaultsTrueWithOptionsBag,
  legacyDecoderInvalidChunkThrowsSynchronously,
} from 'legacy-identity-fallback';
export { legacyAttributesAreOwnProperties } from 'legacy-api-surface';
