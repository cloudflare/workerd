// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Entry point for the readable suite. Explicit named re-exports only
// (a collision must be a load-time error, not a silently dropped test).
//
// The default export serves the SELF binding used by the integration
// tests: it echoes the request body back, letting tests round-trip a
// ReadableStream through the fetch machinery in both directions, and
// reports the Content-Length the request carried. /gzip and /short serve
// expected-length.js's compressed and short responses, /strings
// string-chunks.js's response, /cancel-body the receiver
// integration-body-failures.js uploads to, which cancels the body, and
// /cross-request/ the two requests of each cross-request-reentry.js test,
// instead.

import { compressedResponse, shortResponse } from 'expected-length';
import { stringsResponse } from 'string-chunks';
import { cancelBodyResponse } from 'integration-body-failures';
import { crossRequestResponse } from 'cross-request-reentry';

export default {
  async fetch(request) {
    const url = new URL(request.url);
    if (url.pathname === '/gzip') {
      return compressedResponse(url);
    }
    if (url.pathname === '/short') {
      return shortResponse(url);
    }
    if (url.pathname === '/strings') {
      return stringsResponse();
    }
    if (url.pathname === '/cancel-body') {
      return cancelBodyResponse(request);
    }
    if (url.pathname.startsWith('/cross-request/')) {
      return crossRequestResponse(url);
    }
    return new Response(request.body, {
      headers: {
        'content-type': 'application/octet-stream',
        'observed-content-length': String(
          request.headers.get('content-length')
        ),
      },
    });
  },
};

export {
  readableGlobalsExist,
  controllerNotConstructable,
  getReaderBadModeThrows,
  defaultStreamNoByobReader,
  lockedStreamMessages,
  streamClassesOnGlobal,
  getReaderOptionsShapes,
  lockedLifecycle,
  runtimeClassMark,
} from 'api-surface';

export {
  garbageSourceValidation,
  invalidTypeValidation,
  argumentConversionOrder,
  proxyArgumentsSeeOnlyMemberReads,
  proxyArgumentsRunNoPrototypeTrap,
  strategyArgumentShapes,
  conversionErrorPrecedence,
  byteMembersOnDefaultSource,
  highWaterMarkValidated,
  hwmDefaultIsOne,
} from 'construction';

export {
  pullCountShape,
  pullOnLastChunkRead,
  pullSerialized,
  pullRejectionErrorsStream,
  pullThrowSecondCall,
  syncStartThrow,
  asyncStartRejectionErrorsStream,
  startPromiseSettledInNewPromise,
  cancelWithPendingPull,
} from 'source-algorithms';

export {
  desiredSizeAccounting,
  enqueueWithPendingReadSkipsQueue,
  desiredSizeTerminalStates,
  controllerErrorRejectsReads,
  errorIdempotence,
  closeTerminality,
  closeDrainsQueue,
  errorAfterCloseWithQueuedChunk,
  cancelAfterCloseWithQueuedChunk,
  controllerType,
} from 'controller';

export {
  readsResolveInOrder,
  releaseLockRejectsPendingReads,
  closedReplacedOnReleaseAfterClose,
  closedReplacedOnReleaseAfterError,
  closedRejectsWithUndefinedError,
  readerCancelResolvesReadsAndClosed,
  queuedChunksSurviveReaderSwap,
  doneReadResultShape,
} from 'reader';

export {
  cancelReasonIdentity,
  cancelLockedStreamRejects,
  cancelHookRejectionPropagates,
  cancelDiscardsQueue,
} from 'cancel';

export {
  sizeErrorsStreamThenThrows,
  sizeErrorsStreamThenReturnsInfinity,
  sizeMustBeFunction,
  invalidSizeReturnValue,
} from 'bad-strategies';

export {
  queueMathNearMaxSafeInteger,
  queueMathNearZeroClamped,
  queueMathNearZeroEndsZero,
  queueMathResidueClampedAtDequeue,
  queueMathPositiveResidueKept,
  queueMathResidueClampedPerTeeBranch,
  desiredSizeNarrowsToInt,
} from 'queue-math';

export {
  teeConsumeOneBranchFully,
  teeDifferentReadRates,
  teeCancelSlowBranch,
  teeLargeChunkCount,
  teeAfterPartialRead,
  teeErrorPropagatesBothBranches,
  teeCancelReasonComposite,
  teeCancelReverseOrder,
  teePullPerRead,
  teeBackpressureFollowsSlowestBranch,
  teeCancelAfterSiblingDrainedToClose,
  teeCancelSettlesWhenErroredBranchLeavesAfterClose,
} from 'tee';

export {
  transformTeeReentrancySynchronousCancel,
  transformStreamTeeReentrancy,
  teeWithCancelMidStream,
} from 'tee-reentrancy';

export {
  readableStreamFromAsyncGenerator,
  readableStreamFromSyncGenerator,
  readableStreamFromSyncGenerator2,
  readableStreamFromAsyncCanceled,
  readableStreamFromThrowingAsyncGen,
  readableStreamFromNoopAsyncGen,
  readableStreamFromCancelRejectsWhenReturnRejects,
  readableStreamFromCancelRejectsWhenReturnThrows,
  readableStreamFromCancelRejectsWhenReturnNotMethod,
  readableStreamFromCancelRejectsWhenReturnNonObject,
  readableStreamFromCancelResolvesWhenReturnMissing,
  fromString,
  fromReturnValidationMessages,
  fromReadsNextOnce,
  fromSyncResultReadsDoneBeforeValue,
  fromIteratorLookupsAreGets,
  fromAcceptsObjectsOnly,
  fromCancelReturnLookup,
  fromArrayBufferViewIsOneChunk,
  fromIteratorProtocolEdges,
  fromSyncIterableSettlesEarly,
} from 'from';

export {
  asyncIteratorBreakCancels,
  asyncIteratorReturnMethod,
  asyncIteratorReturnThenNext,
  asyncIteratorPreventCancel,
  valuesOptionsShapes,
  asyncIteratorOnClosedStream,
  asyncIteratorOnErroredStream,
  asyncIteratorLocksStream,
  returnThenNextNoAwait,
  nextThenReturnNoAwait,
  iteratorPrototypeShape,
  iteratorMethodsRejectForeignThis,
  firstNextPullsSynchronously,
  nextFromPullReadsBehindOuter,
  nextFromEarlierContinuationReadsAhead,
  nextFromEarlierContinuationBeatsReturn,
  nextAfterRejectedNextIsDone,
  iteratorResultShape,
} from 'async-iteration';

export {
  enqueueInsideSize,
  closeInsideSize,
  closeInsideSizeWithQueuedChunk,
  closeInsideSizeTeeDrainedBranch,
  closeInsideSizeTeeBranchesBehind,
  cancelInsideSize,
  readInsideSize,
} from 'reentrancy';

export {
  chunkHeldByReference,
  detachWhileQueuedObserved,
} from 'buffer-lifecycle';

export {
  readAllTextRequestSmall,
  readAllTextRequestBig,
  readAllTextResponseSmall,
  readAllTextKeepsEmbeddedNul,
  readAllTextResponseBig,
  readAllTextFailedPull,
  readAllTextFailedStart,
  readAllTextControllerError,
  readAllTextLargeBody,
  bodyConsumptionNormalizesBufferSourceChunks,
  bodyConsumptionPinsResizableArrayBufferExtent,
  cloneWithStreamBody,
  cancelBodyThenConsume,
  fetchBodyRoundtrip,
  fetchRequestBodyRoundtrip,
  echoedBodyIsConsumable,
} from 'integration-body';

export {
  bodyTextStripsLeadingBom,
  bodyTextKeepsLaterBom,
  bodyTextBomSplitAcrossChunks,
} from 'integration-body-bom';

export {
  nonBytesChunkCancelsSource,
  everyConsumerCancelsOnNonBytes,
  nonBytesCancelRejectionReplacesFailure,
  nonBytesChunkInClosingBatch,
  transformExpectedLengthOverflow,
  transformExpectedLengthMet,
  sourceExpectedLengthOverflow,
  expectedLengthUnderflow,
  goneDestinationCancelsSource,
} from 'integration-body-failures';

export {
  chunksCollectibleDuringConsumption,
  oddChunkSizesAssembleIntact,
  chunkWiderThanABlockAssemblesIntact,
  mixedChunkSizesAssembleIntact,
  largeViewsIntoLargerBuffersAssembleIntact,
  declaredLengthBodyIsExact,
} from 'integration-body-memory';

export {
  forkBeforeReadKeepsDeclaredLength,
  forkAfterReadSendsChunked,
  compressedResponseDropsDeclaredLength,
  shortBodyFailsTransfer,
} from 'expected-length';

export {
  disturbedStreamIntoResponse,
  lockedStreamIntoResponse,
  bodyIdentityAndLockCoupling,
  settledStreamConsumedWithoutLock,
  teedStreamIntoResponse,
  bodyUsedAfterBodyTee,
} from 'integration-locked-disturbed';

export {
  pendingReadSurvivesGc,
  asyncIterationSurvivesGc,
  readableStreamFromPendingPromiseCollects,
  controllerOnlyHeldStreamLiveness,
  teeBranchesCollected,
  teeBranchesCollectedReleaseBacklog,
  teeSurvivorBranchCollected,
  teeCollectedBranchReleasesWhatSiblingRead,
  teeBranchesCollectedPullStops,
  sourceReleasedOnceEnded,
  pendingReadRejectsOnErrorAfterGc,
  pendingReadSettlesOnCancelAfterGc,
  responseTextRejectsOnErrorAfterGc,
} from 'gc';

export {
  thenGetterFireCountOnRead,
  thenGetterFiresOncePerRead,
  thenGetterTimingForWaitingRead,
  thenGetterNotConsultedByPipeReads,
  thenGetterPerIteratorNext,
  thenGetterPerIteratorReturn,
  thenGetterCancelsBranchDuringEnqueue,
  thenGetterCancelsBranchDuringEnqueueBacklog,
  thenGetterCancelsBranchDuringClose,
  thenGetterErrorsSourceDuringClose,
  thenGetterErrorsSourceDuringPartialClose,
  thenGetterCancelsTwoBranchesDuringEnqueue,
  thenGetterReleasesReaderWhileReadsSettle,
  thenPatchOnlyInterceptsConsumptionResult,
} from 'then-interceptors';

export {
  releaseReentryKeepsReplacementPipe,
  closeReentryFindsSourceClosed,
  errorReentryFindsSourceErrored,
  partialCloseReentryKeepsDrainedBranchesClosed,
  errorReentryTeesBranch,
  closeReentryReleasesReader,
} from 'cross-request-reentry';

export {
  drainingReaderSweepsQueuedBacklog,
  drainingReaderMaxSizeEndsAtClose,
  drainingReaderSizeOverflowEndsAtClose,
  drainingReaderPullDriven,
  drainingReaderErrorPropagation,
  drainingReaderCancelReachesSource,
  drainingReaderLockExclusivity,
  drainingReaderReportsDeclaredLength,
  drainingReaderReportsNoLengthAfterRead,
} from 'draining-reader';

export {
  mediumChunkCountTransfer,
  largeSingleStringChunk,
  veryLargeAggregateTransfer,
  largeTransferThroughTee,
} from 'data-volumes';

export {
  backpressureReadableHwmZero,
  backpressureReadableHwmOne,
  backpressureReadableHwmLarge,
} from 'backpressure';

export {
  structuredCloneReadable,
  structuredCloneReadableParts,
} from 'transfer';

export {
  nativeHandlesAreNotReflectable,
  patchedArrayIteratorKeepsBody,
  replacedNumberKeepsBody,
  patchedObjectThenKeepsText,
  patchedControllerErrorStillErrors,
  omittedDictionariesReadNothing,
  fromBuildsNoDictionariesFromObjectPrototype,
  asyncIteratorShape,
} from 'pollution';

export { readerClosedIsMarkedHandled } from 'unhandled-rejection';

export {
  stringChunksInRequestBody,
  stringChunksInIterableRequestBody,
  stringChunksInReturnedResponse,
} from 'string-chunks';
