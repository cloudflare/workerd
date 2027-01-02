// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Entry point for the EventTarget suite's main and opt-in cells.
// Re-exports are explicit (not `export *`) so a name collision between
// modules is a load-time SyntaxError instead of a silently dropped test.

export {
  prototypeKeys,
  methods,
  interfaceObject,
  runtimeClassMarks,
  constructor,
  brandChecks,
  brandCheckComesFirst,
  globals,
} from 'api-surface';

export {
  argumentsAreRequired,
  typeIsConvertedToString,
  nullishListenerDoesNothing,
  primitiveListenerIsAnError,
  objectListenerNeedsCallableHandleEvent,
  handleEventIsReadOnce,
  objectListenerIdentity,
  functionListenerIsCalled,
  listenerReceiver,
  listenerGetsTheEventOnly,
  duplicatesAreIgnored,
  listenersRunInRegistrationOrder,
  removal,
  typeCanBeReused,
  targetsAreIndependent,
} from 'listeners';

export {
  optionsReadOrder,
  argumentsAreConvertedInOrder,
  optionGetterExceptionPropagates,
  nonObjectOptionsAreCapture,
  optionMembersAreBooleans,
  captureListenersRunFirst,
  captureIsPartOfIdentity,
  captureListenerEventPhase,
  passiveListenerCannotCancel,
  passiveIsNotPartOfIdentity,
  onceListener,
  onceListenerNotReachedStays,
} from 'options';

export {
  argumentMustBeAnEvent,
  dispatchResult,
  listenerReturningTrue,
  attributesDuringDispatch,
  attributesAfterDispatch,
  eventCanBeDispatchedAgain,
  eventBeingDispatchedCannotBeDispatched,
  nestedDispatch,
  canceledFlagIsUnsetAsDispatchStarts,
  stopImmediatePropagation,
  stopPropagationStopsNothing,
  listenerAddedDuringDispatch,
  listenerAddedDuringCaptureWaits,
  listenerRemovedDuringDispatch,
  listenerRemovedAndAddedDuringDispatchRuns,
  longListKeepsItsOrder,
  longListChangesDuringDispatch,
  typesMatchExactly,
  subclassedEventsDispatch,
} from 'dispatch';

export {
  onPropertyRunsBetweenThePasses,
  onPropertyIsReadOncePerDispatch,
  listenerAddedByTheGetterRuns,
  getterExceptionPropagates,
  nonCallableOnPropertyIsIgnored,
  inheritedOnPropertyRuns,
} from 'on-property';

export {
  exceptionsAreReportedInOrder,
  exceptionIsReportedBeforeTheNextListener,
  anyValueIsReported,
  onerrorSeesTheReport,
  listenerStateAfterAThrow,
  listenerStacks,
} from 'exceptions';

export {
  abortRemovesTheListener,
  abortedSignalAddsNothing,
  signalBelongsToItsRegistration,
  abortRemovesOnlyItsListener,
  oneSignalForManyListeners,
  abortAlgorithmRunsBeforeAbortListeners,
  syntheticAbortEventRemovesNothing,
  signalStateIsReadNatively,
  signalMustBeAnAbortSignal,
  signalFromAbortSignalAny,
} from 'signal';

export {
  subclassConstruction,
  subclassOverridesMethods,
  reflectConstructUsesNewTarget,
} from 'subclassing';

export {
  inheritedOptionsAreRead,
  nothingElseIsRead,
  inheritedHandleEventIsUsed,
  inheritedOnPropertyIsCalled,
  patchedBuiltinsAreNotUsed,
  hostileArraysAreNotUsed,
} from 'pollution';

export {
  signalDoesNotRetainDeadTargets,
  targetRetainsItsListeners,
  endedRegistrationsReleaseTheirListeners,
} from 'gc';

export {
  runtimeEventsAndTargets,
  runtimeTargets,
  theGlobal,
  nodeEventsHelpers,
  targetsAreNotCloneable,
  inspect,
} from 'interop';
