// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Entry point for the Event suite's legacy cells.

export {
  legacyAttributesAreOwnProperties,
  legacyAttributesFollowTheEventsState,
  legacyAssignmentRunsTheSetter,
  legacySubclassCannotOverrideAnAttribute,
  legacyTargetsBeforeDispatch,
} from 'legacy-instance-properties';

export { legacyNoToStringTag } from 'legacy-to-string-tag';

export {
  omittedInitReadsNothing,
  inheritedInitMembersAreRead,
  descriptorPollutionChangesNothing,
  patchedBuiltinsAreNotUsed,
} from 'pollution';
