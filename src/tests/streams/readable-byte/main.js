// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Entry point for the readable-byte suite. Explicit named re-exports
// only. The default export serves the SELF binding used by the
// integration tests (echo).

import { compressedByteResponse } from 'expected-length';
import { unguardedSource } from 'shared-request';

// Cross-request gate for SELF test endpoints. Each open() starts a new
// generation; waitFor() polls until advance() reaches the target step,
// returning false (and closing the controller if superseded) when the
// stream is cancelled or replaced by a newer request.
function createGate() {
  let gen = 0;
  let step = 0;
  let emitted = 0;
  let done = true;
  return {
    open() {
      const myGen = ++gen;
      step = 0;
      emitted = 0;
      done = false;
      let cancelled = false;
      return {
        cancel() {
          cancelled = true;
          if (gen === myGen) done = true;
        },
        markEmitted(finished = false) {
          if (gen === myGen) {
            emitted++;
            if (finished) done = true;
          }
        },
        async waitFor(target, controller) {
          while (!cancelled && gen === myGen && step < target) {
            await scheduler.wait(1);
          }
          if (cancelled) return false;
          if (gen !== myGen) {
            controller.close();
            return false;
          }
          return true;
        },
      };
    },
    advance() {
      step++;
    },
    async advanceAndWait() {
      const myGen = gen;
      const target = ++step;
      while (gen === myGen && !done && emitted < target) {
        await scheduler.wait(1);
      }
    },
  };
}

const chunkedGate = createGate();
const delayedGate = createGate();
const failGate = createGate();

export default {
  async fetch(request) {
    const url = new URL(request.url);
    // Chunked byte-source endpoint for streaming multi-byte view tests.
    if (url.pathname === '/chunked') {
      const enc = new TextEncoder();
      const rs = new ReadableStream({
        type: 'bytes',
        async pull(controller) {
          for (const chunk of ['foo', 'bar', 'b', 'a', 'z']) {
            controller.enqueue(enc.encode(chunk));
            await scheduler.wait(1);
          }
          controller.close();
        },
      });
      return new Response(rs);
    }
    // A respond()-only byte source, for unguardedSourceServesBodies.
    if (url.pathname === '/unguarded') return new Response(unguardedSource());
    if (url.pathname === '/pump-request') {
      const rs = new ReadableStream({
        type: 'bytes',
        autoAllocateChunkSize: 8,
        pull(c) {
          const found = c.byobRequest === null ? 'null' : 'request';
          c.enqueue(new TextEncoder().encode(found));
          c.close();
        },
      });
      return new Response(rs);
    }
    // Gated chunked endpoint for readAtLeastByobReader: emits one chunk per
    // /chunked-next request so chunk boundaries neither coalesce across reads
    // nor collapse multi-chunk readAtLeast deliveries under runner load.
    if (url.pathname === '/chunked-gated') {
      const session = chunkedGate.open();
      const enc = new TextEncoder();
      const chunks = ['foo', 'bar', 'b', 'a', 'z'];
      let index = 0;
      const rs = new ReadableStream({
        type: 'bytes',
        async pull(controller) {
          if (!(await session.waitFor(index + 1, controller))) return;
          controller.enqueue(enc.encode(chunks[index++]));
          const finished = index >= chunks.length;
          if (finished) {
            controller.close();
          }
          session.markEmitted(finished);
        },
        cancel() {
          session.cancel();
        },
      });
      return new Response(rs);
    }
    if (url.pathname === '/chunked-next') {
      await chunkedGate.advanceAndWait();
      return new Response(null);
    }
    // Chunks foo, bar, baz held until /release-delayed, so a read of the body
    // stays in flight until the test cancels or releases the reader.
    if (url.pathname === '/delayed') {
      const session = delayedGate.open();
      const enc = new TextEncoder();
      const chunks = ['foo', 'bar', 'baz'];
      const rs = new ReadableStream({
        async pull(controller) {
          if (!(await session.waitFor(1, controller))) return;
          if (chunks.length > 0) {
            controller.enqueue(enc.encode(chunks.shift()));
          } else {
            controller.close();
          }
        },
        cancel() {
          session.cancel();
        },
      });
      return new Response(rs);
    }
    if (url.pathname === '/release-delayed') {
      delayedGate.advance();
      return new Response(null);
    }
    // Chunk foo, then an error once the test requests /fail-now, so a read
    // of the body stays in flight until the test is ready for the failure.
    if (url.pathname === '/failing') {
      const session = failGate.open();
      let sent = false;
      const rs = new ReadableStream({
        async pull(controller) {
          if (!sent) {
            sent = true;
            controller.enqueue(new TextEncoder().encode('foo'));
            return;
          }
          if (!(await session.waitFor(1, controller))) return;
          controller.error(new Error('the body failed'));
        },
        cancel() {
          session.cancel();
        },
      });
      return new Response(rs);
    }
    if (url.pathname === '/fail-now') {
      failGate.advance();
      return new Response(null);
    }
    if (url.pathname === '/gzip') {
      return compressedByteResponse();
    }
    return new Response(request.body, {
      headers: {
        'content-type': 'application/octet-stream',
        // The Content-Length the subrequest carried, for expected-length.js.
        'observed-content-length': String(
          request.headers.get('content-length')
        ),
      },
    });
  },
};

export {
  sizeStrategyForBytes,
  autoAllocateChunkSizeValidated,
  fractionalAutoAllocateChunkSize,
  argumentConversionOrder,
  conversionErrorPrecedence,
  byteHwmDefaultIsZero,
  syncStartThrow,
  byteDesiredSizeNarrowsToInt,
} from 'construction';

export {
  pullCountShape,
  pullThrowErrorsStream,
  pullThrowIgnoredIfErrored,
  backpressureByteStreamHwm,
  startPromiseSettledInNewPromise,
} from 'pull-timing';

export {
  byobRequestOnDefaultRead,
  enqueueDiscardsByobRequest,
  closeWithPartiallyFilledView,
  closeWithPartiallyFilledViewDetached,
  readAfterCloseReturnsEmptyView,
  readAfterCancelReturnsEmptyView,
  readDetachesCallerBuffer,
  closeWithPendingUnfilledByobRead,
  closeWithPendingDefaultRead,
  controllerType,
  errorAfterCloseWithQueuedBytes,
  cancelAfterCloseWithQueuedBytes,
  cancelWithPartiallyFilledPull,
  readViewThenCancelOrdering,
  byteControllerCloseTerminality,
} from 'controller';

export {
  byobUint16Array,
  byobUint32Array,
  byobFloat32Array,
  byobFloat64Array,
  byobDataView,
  byobMixedViewTypes,
  byobViewOffset,
  byobAutoAllocateSizes,
  autoAllocateDefaultReadTakesQueuedChunk,
  byobPartialRespondMisalignsFillOffset,
  readableStreamBytesMismatchedSizes,
  readableStreamBytesMismatchedViewTypes,
  readableStreamBytesEnqueueSubarray,
  readableStreamMultiplePendingReads,
  byobreaderRegression,
  partialViewThenDefaultRead,
  nativeByobMultiByteViews,
  byobReaderOnSettledBranchOrDetachedBody,
  byobReaderOnSettledDefaultStream,
} from 'byob-reader';

export {
  responseBodyMethodsJsByob,
  requestBodyMethodsJsByob,
  jsSource,
  jsSourceAsyncPull,
  jsByteSource,
  jsByteSourceMultipleChunks,
  jsTeeSource,
  jsTeeClose,
  bigEnqueue,
  bigEnqueueBytes,
  bigEnqueueViaIdentityTransform,
  bigEnqueueViaIdentityTransformAsync,
  bigEnqueueViaJsTransform,
  bigEnqueueViaJsTransformAsync,
  bigEnqueueViaJsTransformSplit,
  enqueueChunkMultipleTimes,
  enqueueChunkMultipleTimesBytes,
  bigEnqueueOddSize,
  multistepTransform,
  multistepTransformPreventClose,
  jsSourceError,
  jsSourceErrorAsync,
  jsErroredSourceAsync,
  jsErroredSourceAsyncDelayed,
  jsNotBytesInPull,
  jsNotBytesInStart,
  jsTeeError,
  jsTeeErrorByob,
  jsSourceTeed,
  jsByteSourceLargeData,
  jsByteSourceLargeDataEnqueue,
  bodyPumpByobRequestPresence,
  readableStreamByteRespond,
  respondAfterCloseFromLaterMicrotask,
  respondAfterCloseAndReleaseFromLaterMicrotask,
  byobRequestAfterError,
  respondToReleasedReadDetachesView,
  readableStreamByteRespondWithNewView,
  readableStreamByteRespondWithNewViewUsesNewElementSize,
  respondRemainderSettlesHeadFirst,
  readableStreamAutoAllocateChunkSize,
} from 'respond';

export {
  relockRespondRoutesToSecondReader,
  relockUint16RespondAcrossResponds,
  relockRespondWithNewView,
  relockAutoAllocateRespond,
  relockAutoAllocateEnqueue,
  relockTwoPendingRespond,
  relockAutoAllocateTwoPendingRespond,
  relockPartialHeadThenEnqueue,
  relockPartialHeadThenEnqueueShapes,
  relockRespondOverflowSecondView,
  nativeBodyFailureAfterReleaseMidRead,
} from 'release-relock';

export {
  byobMin,
  fractionalByteCounts,
  readMinStagedFulfillment,
  readMinValidation,
  byobReadOptionsShapes,
  closeBelowMin,
  closedOrderAtEndOfData,
  closedOrderAtNativeEndOfData,
  teeAfterShortNativeReadAtLeast,
  minMetThenClose,
  readAtLeastDefaultReaderThrows,
  byobReaderConstraints,
  readAtLeastByobReader,
} from 'read-min';

export {
  teeClonesChunksPerBranch,
  teeBranchBodyResultIsItsOwn,
  teeByteStreamDefaultReaders,
  teeByteStreamMixedReaders,
  teeCancelComposite,
  teeErrorPropagatesToBothBranches,
  teeCloseThenErrorResolvesDrainedBranchRead,
  teeReleasedPendingRead,
  teePipeAbortReleasesPendingRead,
  teeReleasedPartialReadByob,
  teeReleasedPartialReadDefault,
  teeReleasedPartialReadBuffered,
  teeReleasedPartialReadPiped,
  teeAfterReleasedPartialRead,
  teeOfBranchWithReleasedPartialRead,
  teeKeepsHeldByobRequest,
  teeSoleBranchUsesHeldByobRequest,
  teeHeldByobRequestWithReleasedBytes,
  teeByobRequestFirstTakenAfterTee,
  teeHeldByobRequestAfterCloseOrError,
  teeHeldByobRequestFractionalAtClose,
  teeHeldByobRequestFromBranchFractionalAtClose,
  teeHeldByobRequestAcrossNestedTee,
  teeHeldByobRequestEnqueueFillsByobRead,
  teeHeldByobRequestNewViewAndAutoAllocate,
  teeNativeBodyAfterReleaseMidRead,
  teeClosedNativeBodyLocksOriginal,
  teeBranchFractionalCloseErrorsBranch,
  teeSoleBranchFractionalCloseSkipsSourceCancel,
  teeBranchesFractionalCloseErrorEach,
  teeBranchByobReadByobRequest,
} from 'tee';

export {
  unguardedSourceServesEveryReader,
  unguardedSourceServesNestedTees,
  unguardedSourceServesBodies,
  requestWithNoReadWaiting,
  requestFirstTakenAfterReadLeft,
  requestSizedToBranchRead,
  heldRequestOutlivesItsRead,
  respondCopiesForEachBranch,
  enqueueRetiresHeldRequest,
  errorAndCancelRetireHeldRequest,
  closeLeavesHeldRequestForEmptyResponse,
  heldRequestValidatesResponses,
  minimumOnBranchKeepsRequesting,
  implicitRequestForDefaultReads,
  branchRequestFollowsReadOrder,
  byobRequestPresence,
  enqueueOfRequestBuffer,
  enqueueOfPartlyFilledRequestBuffer,
} from 'shared-request';

export {
  enqueueDetachedBuffer,
  readDetachedView,
  respondAfterViewDetached,
  enqueueWithDetachedPullIntoChangesNothing,
  respondWithNewViewForeignBuffer,
  enqueueResizableBuffer,
  readResizableView,
  resizableByobRequestCannotShrink,
  resizableBuffersDeliveredFixedLength,
  resizedByobRequestBuffer,
  detachedByobRequestBufferClose,
  sharedBuffersRejected,
  nonViewArgumentsRejected,
  viewConvertedBeforeMethodSteps,
  nonDetachableBuffersRejected,
} from 'buffer-lifecycle';

export {
  teeBranchesCollected,
  teeSurvivorBranchCollected,
  teeBranchesCollectedPullStops,
  teeHeldByobRequestBranchesCollected,
  pendingByobReadSurvivesGc,
  byobRequestSurvivesGc,
  sourceReleasedOnceEnded,
  pendingByobReadRejectsOnErrorAfterGc,
  pendingByobReadSettlesOnCancelAfterGc,
} from 'gc';

export {
  byobRoundtrip,
  readAtLeastOnEchoedBody,
  bytesMethodOnByteSource,
} from 'integration';

export {
  defaultStreamNoByobReader,
  closedPromiseByteReaders,
  cancelPendingReadsByteReaders,
  lockedByteStreamOpsThrow,
  byteDesiredSizeAccounting,
  byteGlobalsExist,
} from 'js-compat';

export {
  drainingReaderSweepsByteBacklog,
  drainingReaderByteMaxSizeEndsAtClose,
  drainingReaderByteExpectedLengthPassThrough,
  drainingReaderDrivesBytePull,
  drainingReaderByteErrorPropagation,
  drainingReaderByteCancelReachesSource,
} from 'draining-reader';

export {
  smallByteTransfer,
  mediumByteTransfer,
  largeByteTransferDefaultReader,
  largeByteTransferByobReader,
  veryLargeByteTransfer,
  veryLargeByteTransferMismatchedViews,
} from 'data-volumes';

export {
  patchedByteControllerErrorStillErrors,
  readAtLeastIgnoresPatchedRead,
  speciesNotConsultedByInternalCopies,
  nativeSourceIgnoresPollutedMembers,
  thenGetterFiresOncePerByteRead,
  thenGetterReleasesReaderWhileByteReadsSettle,
  thenGetterErrorsSourceWhileBranchByteReadsSettle,
  thenGetterCancelsBranchWhileResponseEndsReads,
  thenGetterClosesSourceWhileBranchByteReadsFill,
  thenGetterRespondsAtCloseBeforeBranchIsNotified,
  byobReadThenLookupFollowsItsPull,
} from 'pollution';

export {
  byteSourceExpectedLengthAccepted,
  byteSourceExpectedLengthRejected,
  byteSourceExpectedLengthCoercion,
  byteSourceExpectedLengthRange,
  byteSourceExpectedLengthContract,
  byteSourceExpectedLengthHeldRequest,
  byteSourceForkBeforeReadKeepsLength,
  byteSourceForkAfterReadSendsChunked,
  byteSourceCompressedResponseDropsLength,
} from 'expected-length';

export { readerMembersOnOtherReaderClasses } from 'reader-brand-checks';
