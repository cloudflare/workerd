// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Entry point for the fully-unflagged cell under the TypeScript
// implementation with spec_compliant_streams: the tests of
// transformstream_enable_standard_constructor, which pin that its encoding
// streams are unaffected (ledger #9), and the attribute placement test,
// which pins that their attributes stay the prototype's accessors. See
// encoding-ts-legacy-spec.wd-test.

export {
  legacyEncoderIsIdentityPassThrough,
  legacyEncoderNoSurrogatePairing,
  legacyEncoderReadableSupportsByob,
  legacyDecoderDoesNotDecode,
} from 'legacy-identity-fallback';
export { legacyAttributesAreOwnProperties } from 'legacy-api-surface';
