// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Entry point for the AbortSignal and AbortController suite. Re-exports are
// explicit (not `export *`) so a name collision between modules is a
// load-time SyntaxError instead of a silently dropped test.

export {
  signalStatics,
  signalPrototype,
  controllerShape,
  ownProperties,
  constructors,
  brandChecks,
  inheritance,
  toStringTag,
  globals,
} from 'api-surface';

export {
  defaultReasons,
  defaultReasonStack,
  explicitReasons,
  abortIsIdempotent,
  abortEvent,
  algorithmsRunBeforeTheEvent,
  dependentsAbortWithTheirSource,
  reentrantAbortDoesNothing,
  abortDuringAnotherDispatch,
  reasonGettersRunBeforeTheAbort,
  throwingReasonGetter,
  listenerExceptions,
} from 'abort';

export {
  anyConvertsAnArray,
  anyReadsTheArrayInOrder,
  anyOfNothingNeverAborts,
  anyOfAnAbortedSource,
  anyAbortsWithTheFirstSource,
  anyOfDependents,
  dependentHasNoOtherWayToAbort,
} from 'any';

export {
  timeoutConvertsANumber,
  timeoutAbortsWithATimeoutError,
  timeoutOfNothingFiresSoon,
} from 'timeout';

export {
  signalIsNotCloneable,
  controllerIsNotCloneable,
  objectInheritingFromASignalIsCloned,
} from 'serialization';

export { inspectSignal, inspectController } from 'inspect';

export {
  inheritingObjectAsAListenerSignal,
  inheritingObjectAsASource,
  inheritingObjectAsAWaitSignal,
  readingThroughAnInheritingObject,
} from 'inheritance';

export {
  Hang,
  droppedTimeoutSignalFires,
  droppedDependentSignalAborts,
  droppedSignalCancelsItsFetch,
  droppedTimeoutSignalCancelsItsFetch,
} from 'gc';

export { hostileArraysAreNotUsed } from 'pollution';
