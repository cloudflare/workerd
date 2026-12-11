// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Entry point for the timers suite. Re-exports are explicit (not
// `export *`) so a name collision between modules is a load-time
// SyntaxError instead of a silently dropped test. A name two modules share
// is exported with the module's name before it.

export {
  globalPlacement,
  immediateNeedsNodeJsCompatV2,
  order,
  functionShape,
  notConstructors,
  sourceText,
  replaceable,
  sameFunctionEveryTime,
} from 'api-surface';

export {
  receiver,
  receiverIsCheckedFirst,
  missingArgument,
  callbacksAreFunctions,
  callbackIsCheckedBeforeTheDelay,
  delaysAreConvertedOnce,
  unconvertibleDelays,
  idsAreConvertedOnce,
  idsThatNameNoTimer,
  convertedIdsClear,
  extraArgumentsAreIgnored,
} from 'arguments';

export {
  topLevel,
  stacksStartAtTheCaller,
  freshErrorEachTime,
  quotaExceeded,
  stackFramesDuringConversion,
} from 'errors';

export {
  timeoutsCallTheirCallback,
  intervalsRepeat,
  microtasksRunBeforeTimers,
  timersFireInDeadlineOrder,
  unusableDelaysAreZero,
  clearingCancels as timersClearingCancels,
  idsAreShared,
  asyncContextIsPropagated,
  errorsInCallbacksAreReported,
  schedulingTwiceIsIndependent,
} from 'scheduling';

export {
  returnsAnImmediate,
  immediatesCallTheirCallback,
  clearingCancels as immediatesClearingCancels,
  clearImmediateTakesAnImmediate,
} from 'immediate';

export {
  unreplaced,
  replacedGlobals,
  replacedStatics,
  replacedPrototypeMethods,
  objectPrototypeAccessors,
} from 'pollution';
