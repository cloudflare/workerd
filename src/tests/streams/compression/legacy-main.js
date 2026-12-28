// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Entry point for the fully-unflagged legacy cell.

export {
  legacyTrailingDataTolerated,
  legacyCloseWithoutDataTolerated,
  legacyTruncatedMemberCloseTolerated,
  legacyInvalidChunkThrowsSynchronously,
} from 'legacy-nonstrict';

export {
  brotliDecodesKnownVector,
  brotliLargeRoundTrip,
  brotliCorruptInputRejectsWrite,
  brotliTrailingDataRejectsWrite,
  brotliCloseWithoutDataRejects,
  brotliTruncatedStreamRejectsClose,
} from 'brotli';
export { legacyAttributesAreOwnProperties } from 'legacy-api-surface';
