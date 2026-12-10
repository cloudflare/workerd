// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Entry point for the nodetach legacy window cells,
// readable-byte-cpp-nodetach.wd-test and readable-byte-ts-nodetach.wd-test.

export {
  nodetachJsBackedStillDetaches,
  nodetachNativeKeepsCallerBuffer,
  nodetachNativeTeeBranchKeepsCallerBuffer,
  nodetachClosedNativeTeeBranchKeepsCallerBuffer,
  nodetachPipedNativeKeepsCallerBuffer,
  PipedNativeTarget,
  nodetachIdentityKeepsCallerBuffer,
  nodetachCompressionKeepsCallerBuffer,
  nodetachReadAtLeastDetaches,
  nodetachMinGetterDetachingViewRejects,
} from 'legacy-nodetach';
