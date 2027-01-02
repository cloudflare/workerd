// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Entry point for the piping suite. Explicit named re-exports, and the
// handler for SELF requests.

import { cyclesResponse } from 'cycles';

export {
  pipeThroughJsToInternal,
  pipeThroughJsToInternalErroredSource,
  pipeToJsToInternalErroredSource,
  pipeThroughJsToInternalErroredSourcePreventAbort,
  pipeToJsToInternalErroredSourcePreventAbort,
  pipeThroughJsToInternalErroredDest,
  pipeToJsToInternalErroredDest,
  pipeThroughJsToInternalCloses,
  pipeThroughJsToInternalPreventClose,
  pipeThroughJsByobToInternal,
  pipeToJsByobToInternal,
  pipeToInternalToJsSimple,
  pipeToInternalToJsError,
  pipeToInternalToJsErrorPrevent,
  pipeToInternalToJsClose,
  pipeToInternalToJsClosePrevent,
  pipeToJsToJsSimple,
  pipeToJsToJsErrorReadable,
  pipeToJsToJsErrorReadablePrevent,
  pipeToJsToJsErrorWritable,
  pipeToJsToJsErrorWritablePrevent,
  pipeToJsToJsCloseReadable,
  pipeToJsToJsCloseReadablePrevent,
  pipeToJsToJsTee,
  pipeToJsToJsCancelAlready,
  pipeToJsToNativeCancelAlready,
  pipeToJsToJsCancel,
  pipeToJsToNativeCancel,
  pipeToJsToInternalAbortMidRead,
  pipeToJsToInternalAbortPreventCancel,
  pipeToJsToInternalAbortPreventAbort,
  pipeToJsToJsAbortMidRead,
  pipeToJsToJsAbortPreventCancel,
  pipeToJsToJsCloseQueuedDestination,
  pipeToJsToJsCloseQueuedDestinationPreventCancel,
} from 'pipe-matrix';

export {
  optionGetterReadOrder,
  throwingOptionGetter,
  invalidSignalRejected,
  pipeOptionsShapes,
  brandChecks,
  pipeThroughLockedEndpoints,
  pipeToLockedEndpoints,
  badDestinationLeavesSourceUnlocked,
  optionGetterLocksDestination,
  shadowedWritableLocked,
} from 'api-surface';

export {
  syntheticAbortEventIgnored,
  stopImmediatePropagationDoesNotBlockAbort,
  abortAfterPipeSettled,
  preAbortedPipeIntoInternal,
  abortedPipeLeavesEarlierWriteAlone,
  pipeBehindEarlierWriteReadsNothing,
  failedPumpErrorsSource,
  abortedJsSourcePipeWaitsForWrite,
  abortDuringLastWriteWinsOverSourceClose,
} from 'abort-signal';

export {
  sourceStartsErrored,
  sourceStartsErroredPreventAbort,
  sourceErroredAfterChunkHwmZero,
  sourceErroredAfterChunkHwmZeroPreventAbort,
  destStartsErrored,
  destStartsErroredPreventCancel,
  errorTypePreservationPipeTo,
  errorTypePreservationPipeThrough,
  destAbortPromiseStates,
  preventAbortAndCancelCombo,
  shutdownWaitsForInFlightWrite,
} from 'error-propagation';

export {
  externalCloseOnPipedDestRejects,
  externalAbortOnPipedDestRejects,
  destWriteThrowsMidPipe,
  destWriteThrowsMidPipePreventCancel,
  destControllerErrorsMidPipe,
  destErroringWaitsForInFlightWrite,
  destStartsErroredCancelFails,
  destErrorsMidPipeCancelFails,
  destWriteThrowsMidPipeCancelFails,
  closeQueuedDestCancelFails,
  pipeIntoDestinationClosedBeforePipe,
  pipeIntoClosingDestinationPreventCancel,
  destReadableCancelledMidPipe,
  closedDestReleasedAtOnce,
  preventCloseHidesLastChunkFailure,
  destErrorReasonThrowsOnConversion,
} from 'close-propagation';

export {
  backpressurePipeChain,
  pipeStopsPullingWhenDestStalls,
} from 'flow-control';

export {
  abortWithBacklogKeepsUnwrittenChunks,
  abortWithBacklogHighWaterMark,
  sourceErrorWithBacklogWritesNoMore,
  invalidChunkWithBacklogEndsPipe,
  invalidLastChunkFailsClosingPipe,
} from 'shutdown-backlog';

export {
  lateChunkDuringShutdownWait,
  lateChunkInAbortTurnIsLost,
  lateChunkAfterIdleAbort,
} from 'shutdown-pending-read';

export {
  cancelPropagationThroughIdentity,
  cancelPropagationThroughJsTransform,
  fixedLengthStreamPipeExact,
  fixedLengthStreamPipeOverflow,
  fixedLengthStreamPipeUnderflow,
  closedSourceToClosedDest,
  closedSourceToLiveDest,
} from 'interop';

export {
  largePipeJsToJs,
  veryLargePipeChain,
  largePipeJsToIdentity,
  largePipeIdentityToJs,
} from 'data-volumes';

export {
  sabViewThroughCompressionRoundTrip,
  sabViewThroughIdentityTransform,
  sabViewThroughJsPipeChain,
  resizableViewThroughIdentityTransform,
  resizableViewThroughJsPipeChain,
} from 'special-buffers';

export { pipeCycleWarnings } from 'cycles';

export {
  byteSourceIntoDigestStream,
  defaultSourceIntoDigestStream,
  byteSourceIntoIdentityTransformStream,
  teedByteSourceIntoDigestStreams,
  nativeSourceIntoDigestStream,
  nativeSourceIntoDigestStreamPreventAbort,
  closedSourceIntoAbortingWritableStream,
  unhandledPipeIntoDigestStreamIsReported,
  unhandledPipeIntoIdentityTransformStreamIsReported,
  unhandledReadOfAbortedIdentityReadableIsReported,
  unhandledWriteBeforePipeIsReported,
} from 'unhandled-rejection';

// Serves cycles.js at /cycles.
export default {
  async fetch(request) {
    const url = new URL(request.url);
    if (url.pathname === '/cycles') return cyclesResponse();
    return new Response('not found', { status: 404 });
  },
};
