// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Entry point for the no-auto-allocate flag cells.

export {
  byobRequestIsNullWithoutAutoAllocate,
  byobRequestAvailableWithAutoAllocate,
  byobReadStillWorks,
  branchReadsWithoutAutoAllocate,
  defaultReadFillsSixteenKiBBuffer,
  multipleReadsWithEnqueue,
  pipeToWorksWithoutAutoAllocate,
} from 'flag-no-auto-allocate';
