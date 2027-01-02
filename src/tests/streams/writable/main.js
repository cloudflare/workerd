// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Entry point for the writable streams suite. Re-exports are explicit
// (not `export *`) so a name collision between modules is a load-time
// SyntaxError instead of a silently dropped test.

export {
  writableGlobalsExist,
  controllerNotConstructable,
  newWritableStream,
  runtimeClassMark,
  lockedStreamMessages,
} from 'api-surface';

export {
  highWaterMarkValidated,
  sinkTypeValidation,
  argumentConversionOrder,
  garbageSinkValidation,
  strategyArgumentShapes,
  conversionErrorPrecedence,
  readyFulfillTiming,
  nonCallableSizeThrows,
  globalScopePipe,
  strategyMembersReadOnce,
} from 'construction';

export {
  newWritableStreamWithSink,
  newWritableStreamWithSinkAsync,
  newWritableStreamStartError,
  newWritableStreamWriteError,
  newWritableStreamAbortError,
  newWritableStreamCloseError,
  writableStreamSizeAlgorithm,
  sinkHooksCapturedAtConstruction,
  secondWriteRejectionErrorsStream,
  sinkHooksNotCalledAfterStartThrow,
  startPromiseSettledInNewPromise,
  startSettlementSettlesReady,
} from 'sink-algorithms';

export {
  writableStreamMultiplePendingWrites,
  writableStreamWriteSubarray,
  writableStreamWriteAny,
  writableStreamPromisesResolvedInOrder,
  cancelWriteOnReleaseLock,
  writeWithoutSinkWriteCompletesAtOnce,
  queuedWritesWithoutSinkWriteComplete,
} from 'write-semantics';

export {
  chunkMutationVisibility,
  detachedBufferChunkPassesThrough,
  detachAfterWriteTiming,
  resizableGrowAfterWrite,
  resizableShrinkOutOfBounds,
  sizeRecordedBeforeDetach,
} from 'buffer-lifecycle';

export {
  writableStreamCloseThrowRejectsPromises,
  writerDoubleClose,
  closeWhileQueuedCloseAwaitsAbort,
  writeWhileClosing,
  closeWithoutSinkCloseCompletesAtOnce,
} from 'close-semantics';

export {
  writableStreamWriteAbort,
  writableStreamAbortReadyRejected,
  writableStreamAbortOptional,
  writableStreamAbortWhileStarting,
  writableStreamAbortWhileWriting,
  writableStreamReleaseLockWhileAborting,
  writableStreamAbortTiming,
  writableStreamAbortWriteClosePending,
  writableStreamErrorDuringInFlightWrite,
  writableStreamStartErrorAfterAbort,
  writableStreamRejectedWriteNoPreventAbort,
  writableStreamAbortedTwice,
  writableStreamAbortOnErroredResolves,
  writableStreamSinkAlgNoCallErrorBeforeAbort,
  writableStreamWriterWithPendingAbort,
  errorRaceWithCloseWritable,
  abortRejectsOutstandingWriteWithReason,
} from 'abort-semantics';

export {
  abortBeforeStartReasonIdentity,
  erroredStateReasonIdentity,
  sinkAbortSkippedAfterBadStrategyError,
  inFlightWriteRejectionDuringAbort,
  abortThenControllerErrorInFlight,
  abortThenControllerErrorInFlightRejects,
  controllerErrorThenAbortInFlight,
  abortSignalReason,
  abortSignalReadAfterAbort,
  concurrentAbortPromiseIdentity,
} from 'abort-matrix';

export {
  writableStreamDesiredSize,
  backpressureWritableDesiredSize,
  backpressureWritableSlowSink,
  floatingPointQueueTotals,
  fractionalSizeTruncation,
  invalidSizeReturnRejects,
  invalidSizeAfterCloseRejectsOnlyTheWrite,
  desiredSizeWhileErroring,
  writableFloatQueueTotal,
} from 'backpressure';

export {
  reentrantWriteFromSize,
  releaseLockInsideSize,
  controllerErrorInsideWriteHook,
  sizeNotCalledForDoomedWrite,
  sizeReceiverAndArity,
  sizeConsultedForWriteInsideSinkClose,
  sizeConsultedForWriteInsideSinkAbort,
} from 'reentrancy';

export { thenGetterDoesNotFireOnWriterPromises } from 'then-interceptors';

export {
  writableStreamGc,
  writableStreamGcTraceFinishes,
  sinkReleasedOnceEnded,
} from 'gc';

export {
  manySmallWrites,
  largeSingleWrite,
  largeChunkedWrites,
  veryLargeChunkedWrites,
} from 'data-volumes';

export { structuredCloneWritable } from 'transfer';

export {
  pollutedResolversDoNotReachWriterPromises,
  omittedDictionariesReadNothing,
} from 'pollution';

export { writerPromisesAreMarkedHandled } from 'unhandled-rejection';

export { releasedWriterMembers } from 'released-writer';

export {
  internalCloseAfterEnd,
  internalReadyAcrossRelease,
} from 'internal-streams';
