// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Entry point for the identity streams suite. Re-exports every test from the
// per-behavior modules so `workerd test` discovers them all. Re-exports are
// explicit (not `export *`) so that a name collision between two modules is
// a load-time SyntaxError instead of a silently dropped test.

import { crossRequestResponse } from 'cross-request';

export {
  toStringTag,
  fixedLengthIsSubclassOfIdentity,
  sidesAreStreamInstances,
  readableWritableAreStable,
  propertyPlacement,
  constructorSourceText,
  prototypeAccessorBrandChecks,
  runtimeClassMark,
} from 'api-surface';

export {
  identityConstruction,
  identityBrandChecks,
  fixedLengthValidLengths,
  fixedLengthInvalidLengths,
  fixedLengthLengthCoercion,
  fixedLengthLengthsAboveMaxSafeInteger,
  userStrategySizeNeverInvoked,
  strategyArgumentDictionaryConversion,
  highWaterMarkReadAndConvertedOnce,
  highWaterMarkConversionDivergence,
} from 'construction';

export {
  acceptsUint8Array,
  acceptsArrayBuffer,
  acceptsDataViewSubrange,
  acceptsSharedMemory,
  acceptsStringAsUtf8,
  stringWithNulDivergence,
  respectsViewOffsets,
  rejectsNumberChunk,
  invalidChunkAfterQueuedValidWrites,
  rejectsObjectChunk,
} from 'chunk-types';

export {
  zeroLengthUint8ArrayIsNoop,
  zeroLengthArrayBufferIsNoop,
  zeroLengthStringIsNoop,
  undefinedChunkIsNoop,
} from 'zero-length-writes';

export { writeCopiesData } from 'copy-semantics';

export {
  resizableShrinkAfterWrite,
  resizableGrowAfterWrite,
  resizableBufferShrinkToZeroAfterWrite,
  viewDetachedAfterWrite,
  bufferDetachedAfterWrite,
  alreadyDetachedBufferAtWrite,
  alreadyDetachedViewAtWrite,
  outOfBoundsViewAtWrite,
  lyingAboutLength,
  readChunkDetachedByReader,
} from 'buffer-lifecycle';

export {
  writesBeforeReads,
  readsBeforeWrites,
  aggregateContentPreserved,
} from 'ordering';

export {
  supportsByobReader,
  partialFillAcrossReads,
  byobReadSpansQueuedWrites,
  byobReadSpanningBoundaries,
  byobViewLyingAboutLength,
  byobViewLyingAfterEnqueue,
  byobReadCallValidation,
  byobInputBufferDetachedOnRead,
  eofReturnsZeroLengthView,
} from 'byob';

export {
  queuedWritesAndCloseBufferUntilRead,
  defaultHighWaterMarkIsOne,
  defaultHighWaterMarkAccounting,
  explicitHighWaterMarkIsInitialDesiredSize,
  desiredSizeTracksBytes,
  partialByobReadKeepsWriteCounted,
  stringWriteDesiredSizeAccounting,
  readyReflectsBackpressure,
} from 'backpressure';

export {
  closeResolvesPendingRead,
  closeThenReadIsDone,
  bufferedDataDrainsBeforeDone,
  writesAfterQueuedCloseReject,
} from 'close-propagation';

export {
  abortRejectsPendingRead,
  abortRejectsSubsequentReads,
  abortClearsPendingWrite,
  abortClearsParkedWrite,
  abortClearsParkedWriteAndQueue,
  abortParkedWriteErrorsReadable,
  readInAbortTurnGetsNothing,
  abortErrorsReadableAtNextRead,
  abortRejectsSubsequentWrites,
} from 'abort-propagation';

export {
  cancelRejectsPendingWriteAndClose,
  cancelRejectsSubsequentWrites,
  pipeRejectsWithReasonWithoutFrames,
  pipeCancellationWinsOverLaterReadableCancel,
  cancelResolvesReaderClosedPromise,
  cancelledReaderReadsResolveDone,
  cancelSettlesPendingRead,
} from 'cancel-propagation';

export {
  exactLengthSingleWrite,
  exactLengthTwoWrites,
  zeroLengthStreamClosesCleanly,
  highWaterMarkCappedAtExpectedLength,
  highWaterMarkKeptWhenSmaller,
  highWaterMarkCappedWithBigintLength,
  cappedHighWaterMarkWithDataFlow,
} from 'fixed-length';

export {
  singleOverwriteErrorsReadable,
  incrementalOverwriteErrorsReadable,
  partialReadOverwriteRejectsWrite,
  spanningReadOverwriteCompletesWrites,
  overwriteAtFirstWriteRejectsLaterWrites,
  underwriteErrorsStream,
  closeWithoutAnyWriteErrorsStream,
  abortSkipsUnderwriteCheck,
} from 'fixed-length-errors';

export {
  teeIdentityBothBranches,
  teeFixedLengthBothBranches,
  teeSingleBranchReadDoesNotHang,
} from 'tee';

export {
  teeCreatesNoDemand,
  singleBranchReadDrivesWriter,
  writerDesiredSizeAcrossTee,
  cancelOneBranchKeepsWriterFlowing,
  inFlightWriteRejectsWhenBranchesLeaveAfterRead,
  abortBeforeStarvedReadRejectsInFlightWrite,
  writeAfterBothBranchesCancel,
} from 'tee-backpressure';

export {
  teeByobBranchesReadDifferentSizes,
  teeLaggingBranchHoldsWriterDesiredSize,
  teeCancelSlowerBranchSettlesWrites,
  teeMixedByobAndDefaultReaders,
  teePartialByobReadLeavesRestIntact,
  nestedTeeByobLeavesReadDifferentSizes,
} from 'tee-byob';

export {
  teeOfTeeBranchDeliversToAllLeaves,
  nestedTeeSingleLeafReadDoesNotHang,
} from 'tee-nested';

export {
  drainingReaderExposure,
  drainingReaderExpectedLengthPassThrough,
  drainingReaderDrainsIdentityStream,
  drainingReaderBatchesBufferedChunks,
  drainingReaderTakesTeeBranchBacklogAlone,
  drainingReaderDrainsFixedLengthStream,
  drainingReaderLocking,
  drainingReaderFindsShortFixedLengthClose,
} from 'draining-reader';

export {
  responseTextReadsIdentityBody,
  responseBodyIsTheSameStream,
  requestWithIdentityBody,
  fixedLengthResponseText,
  largeResponseBody,
  largeRequestBody,
  largeFixedLengthResponseBody,
  cancelledBodyRejectsConsumption,
  fixedLengthUnderwriteRejectsBodyRead,
} from 'body-integration';

export {
  pipeToBetweenIdentityStreams,
  pipeToDeliversLargeBody,
  pipeToPropagatesSourceError,
  pipeToPropagatesDestinationError,
  pipeThroughIdentityStream,
  circularPipeThrough,
} from 'pipe-integration';

export { releaseLockRejectsClosedPromises } from 'lock-release';

export {
  readAtLeastWaitsForMinimum,
  readAtLeastSpanningWritesSettlesEach,
  readAtLeastValidation,
  readAtLeastUnavailableOnDefaultReader,
} from 'read-at-least';

export {
  readerWriterDirectConstructors,
  getReaderInvalidModeThrows,
} from 'reader-writer-acquisition';

export { cancelReasonTypeSurfacing } from 'cancel-reason-types';

export { abortWriterAfterGc } from 'gc-interplay';

export {
  thenInterceptionDuringReadResolution,
  closeWriterFromThenInterceptorDuringRead,
  abortWriterFromThenInterceptorDuringRead,
  closeFromReadContinuationWithSecondReadParked,
  writeFromReadContinuation,
  cancelSiblingFromReadContinuation,
} from 'reentrancy';

export { structuredCloneIdentity } from 'transfer';

export { internalDictionariesIgnorePollution } from 'pollution';

export {
  fixedLengthBodyContentLength,
  fixedLengthTeeAfterReadContentLength,
  fixedLengthTeeBranchKeepsUnreadLength,
} from 'content-length';

export { crossRequestClose } from 'cross-request';

// Serves cross-request.js at /cross-request/; otherwise the echo handler for
// content-length.js, which reports the Content-Length the subrequest
// actually carried and echoes the body.
export default {
  async fetch(request) {
    const url = new URL(request.url);
    if (url.pathname.startsWith('/cross-request/')) {
      return crossRequestResponse(url);
    }
    return new Response(request.body, {
      headers: {
        'observed-content-length': String(
          request.headers.get('content-length')
        ),
      },
    });
  },
};

export {
  throwingReasonLeavesStreamOpen,
  reasonConvertedOnce,
  abortAfterReadRejectsWrite,
  largeWriteReadWhole,
  fixedLengthOverflowDeliversNothing,
} from 'shutdown-details';
