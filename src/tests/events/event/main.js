// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Entry point for the Event suite's main and opt-in cells. Re-exports are
// explicit (not `export *`) so a name collision between modules is a
// load-time SyntaxError instead of a silently dropped test.

export {
  prototypeKeys,
  attributeAccessors,
  instanceOwnProperties,
  methods,
  phaseConstants,
  interfaceObjects,
  runtimeClassMarks,
  brandChecks,
  constructorsRequireNew,
  readOnlyAttributesRejectAssignment,
  globals,
} from 'api-surface';

export {
  typeArgumentIsRequired,
  typeIsConvertedToString,
  typeWithALoneSurrogate,
  initDictionaryConversion,
  initMembersReadOnceInOrder,
  initMembersAreConvertedToBoolean,
  initMembersAreIndependent,
  initMemberExceptionPropagates,
  defaultAttributes,
  extraArgumentsAreIgnored,
  composedPathIsFresh,
} from 'construction';

export { preventDefaultNeedsCancelable, returnValueSetter } from 'cancelation';

export {
  stopPropagationSetsCancelBubble,
  cancelBubbleSetter,
  cancelBubbleFalseClearsTheFlag,
  stopImmediatePropagationLeavesCancelBubble,
  setterWithoutAnArgument,
} from 'propagation-flags';

export {
  detailDefaultsToUndefined,
  detailIsReturnedAsGiven,
  customEventIsAnEvent,
} from 'custom-event';

export {
  subclassConstruction,
  subclassOverridesAnAttribute,
  isTrustedCanBeShadowed,
  reflectConstructUsesNewTarget,
  customEventSubclass,
  subclassInstancesDispatch,
} from 'subclassing';

export {
  omittedInitReadsNothing,
  inheritedInitMembersAreRead,
  descriptorPollutionChangesNothing,
  patchedBuiltinsAreNotUsed,
} from 'pollution';

export {
  eventsAreNotCloneable,
  inspect,
  runtimeEvents,
  runtimeEventsKeepEventPrototype,
} from 'interop';
