// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Entry point for the legacy (unflagged) identity streams suite under the
// TypeScript implementation without spec_compliant_streams: the tests of
// the flags behind the legacy suite that it consults as C++ does. See
// identity-ts-legacy.wd-test.

export { legacyPropertyPlacement, legacyToStringTag } from 'legacy-api-surface';

export { legacyInvalidChunkThrowsSynchronously } from 'legacy-invalid-chunks';

export {
  legacyByobFillsInPlace,
  legacyByobDestinationTransferredMidRead,
  legacyByobDestinationShrunkMidRead,
  legacyByobDestinationGrownMidRead,
  legacyByobEofReturnsUndefined,
} from 'legacy-byob';

export {
  legacyAbortWaitsForPendingWrite,
  legacyAbortWithPendingReadResolves,
} from 'legacy-abort';
