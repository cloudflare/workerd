// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Entry point for the transform streams suite. Re-exports are explicit
// (not `export *`) so a name collision between modules is a load-time
// SyntaxError instead of a silently dropped test.

export {
  transformGlobalsExist,
  controllerNotConstructable,
  defaultIdentityTransform,
  savedControllerRetainsStream,
  runtimeClassMark,
} from 'api-surface';

export {
  simpleTransform,
  delayTransform,
  differentTypesTransform,
  hookInvocationShape,
  prototypeChainTransformer,
  startSettlementTiming,
} from 'transformer-algorithms';

export {
  readableWritableTypeValidation,
  highWaterMarkValidated,
  hwmInfinityRejected,
  argumentConversionOrder,
  garbageTransformerValidation,
  strategyArgumentShapes,
  conversionErrorPrecedence,
  strategyMembersReadOnce,
} from 'construction';

export {
  readableCancelRunsCancelHook,
  writableAbortRunsCancelHook,
  cancelHookErrorFanOut,
  cancelHookRunsOnce,
  asyncCancelHookAwaitedAndThrowPropagates,
} from 'cancel-matrix';

export {
  terminateClosesReadableErrorsWritable,
  errorAfterTerminateWithQueuedChunk,
  terminateAfterReadableCancel,
} from 'terminate';

export {
  syncErrorDuringStart,
  asyncErrorDuringStart,
  syncErrorDuringTransform,
  asyncErrorDuringTransform,
  syncErrorDuringFlush,
  asyncErrorDuringFlush,
  errorInTransformFlush,
  errorNoopAfterTransformThrow,
  enqueueAfterCloseRequestedLeavesWritable,
} from 'error-propagation';

export {
  writeBackpressure,
  backpressureTransformBothStrategies,
  defaultReadableHwmZero,
  backpressureAppliedAtReadableHwm,
  writeReleasedByReadSurvivesSameTurnEnqueue,
  writeReleasedByDequeueSurvivesSameTurnEnqueue,
  writeReleasedByReadThenErroredSameTurn,
} from 'backpressure';

export {
  sizeCallbackErrorDoesNotUAF,
  sizeCallbackErrorAndThrowDoesNotUAF,
  sizeCallbackErrorSequential,
  enqueueInsideSize,
  terminateInsideSize,
  readableCancelInsideSize,
  readableCancelInsideThrowingSize,
  writerWriteInsideSize,
  syncWriterWriteInsideSize,
  sizeCallbackErrorIdentity,
  readInsideSize,
  writerCloseInsideSize,
  writableAbortInsideSize,
  enqueueThrowsReadableStoredError,
} from 'reentrancy';

export { transformRoundtrip } from 'roundtrip';

export { thenGetterFireCount } from 'then-interceptors';

export {
  chunkIdentityThroughTransform,
  detachWhileQueuedObservedByReader,
} from 'buffer-lifecycle';

export {
  transformStreamGc,
  transformerCollectedAfterFinish,
  settledWritableReleasesReadable,
} from 'gc';

export {
  drainingReaderThroughTransform,
  drainingReaderSweepsTransformBacklog,
  drainingReaderSeesFlushOutput,
  drainingReaderTransformErrorPropagation,
} from 'draining-reader';

export {
  largeBytePassthrough,
  veryLargeXorTransform,
  mediumChunkCountThroughTransform,
} from 'data-volumes';

export {
  transformExpectedLengthFetchBody,
  transformExpectedLengthRequestBody,
} from 'roundtrip';

export {
  transformExpectedLengthAccepted,
  transformExpectedLengthRejected,
  transformExpectedLengthCoercion,
  transformExpectedLengthRange,
  transformForkContentLength,
} from 'expected-length';

// Echo handler for the expectedLength fetch-body tests (roundtrip.js,
// expected-length.js): reports the Content-Length the subrequest actually
// carried and echoes the body.
export default {
  async fetch(request) {
    return new Response(request.body, {
      headers: {
        'observed-content-length': String(
          request.headers.get('content-length')
        ),
      },
    });
  },
};

export { structuredCloneTransform } from 'transfer';

export { omittedDictionariesReadNothing } from 'pollution';
export {
  cancelThenAbortSameTurn,
  abortThenCancelSameTurn,
  cancelThenTerminateAfterStart,
  cancelAfterWritableSizeError,
  cancelThenCloseSameTurn,
  writeReachesSinkAfterCancelClearedAlgorithms,
  writeAfterCancelSameTurn,
} from 'cancel-outcomes';

export {
  queuedWritesAfterPairErrors,
  overlappingFinishHooks,
} from 'overlapping-shutdown';
