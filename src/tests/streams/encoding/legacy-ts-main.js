// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Entry point for the fully-unflagged cell under the TypeScript
// implementation: the tests of transformstream_enable_standard_constructor,
// which pin that its encoding streams are unaffected (ledger #9). The others
// assert the C++ sides of capture_async_api_throws and pedantic_wpt, which
// the TypeScript implementation does not consult. See
// encoding-ts-legacy.wd-test.

export {
  legacyEncoderIsIdentityPassThrough,
  legacyEncoderNoSurrogatePairing,
  legacyEncoderReadableSupportsByob,
  legacyDecoderDoesNotDecode,
} from 'legacy-identity-fallback';
