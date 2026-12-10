// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Entry point for the legacy (unflagged) identity streams suite under the
// TypeScript implementation: the BYOB tests and legacyToStringTag, since of
// the flags behind the legacy suite's tests, the TypeScript implementation
// consults only streams_byob_reader_detaches_buffer and set_tostring_tag.
// See identity-ts-legacy.wd-test.

export { legacyToStringTag } from 'legacy-api-surface';

export {
  legacyByobFillsInPlace,
  legacyByobDestinationTransferredMidRead,
  legacyByobDestinationShrunkMidRead,
  legacyByobDestinationGrownMidRead,
  legacyByobEofReturnsUndefined,
} from 'legacy-byob';
