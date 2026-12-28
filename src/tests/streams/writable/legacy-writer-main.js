// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Entry point for the legacy-writer cells, C++ and TypeScript.

export {
  legacyReleaseLockInsideSizeWriteSucceeds,
  legacyReleaseLockLeavesReadyFulfilled,
  legacyDoubleCloseThrowsSync,
  legacyWriteOnReleasedRejects,
  legacyReadyAtAcquireFollowsStart,
  legacyReadyAtAcquireWhileErroring,
} from 'legacy-writer';
