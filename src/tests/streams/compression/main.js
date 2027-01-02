// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Entry point for the compression streams suite. Re-exports are explicit
// (not `export *`) so a name collision between modules is a load-time
// SyntaxError instead of a silently dropped test. The default export
// serves the SELF loopback fetches driven by body-integration.js.

import { handleFetch } from 'body-integration';

export default { fetch: handleFetch };

export {
  toStringTagBranding,
  codecFactoryNotExposed,
  sidesAreStableStreamInstances,
  transformStreamInheritance,
  constructorSurface,
  nodeStreamWebAliases,
  accessorBrandChecks,
  runtimeClassMark,
} from 'api-surface';

export {
  validFormatsConstruct,
  invalidFormatThrows,
  formatToStringCoercedOnce,
  nonStringFormatThrows,
} from 'construction';

export { allFormatsRoundTrip, pendingReadServedOnWrite } from 'round-trip';

export {
  byteAtATimeCompression,
  splitCompressedInput,
  allFormatsChunkedWrites,
} from 'chunk-boundaries';

export { largePayloadRoundtrip } from 'large-payload';

export { emptyPayloadRoundTrip } from 'empty-stream';

export {
  invalidDataRejectsWrite,
  invalidDataErrorsIteration,
  invalidMagicBytesReject,
} from 'corrupt-input';

export {
  trailingDataRejectsWrite,
  closeWithoutAnyDataRejects,
  truncatedMemberRejectsClose,
} from 'strict-checks';

export { byobReadSupported } from 'byob';

export { desiredSizeAccounting, writesSettleWithoutReads } from 'backpressure';

export {
  abortRejectsPendingRead,
  cancelSettlesPendingRead,
  abortErrorsBothSides,
  abortReasonIdentity,
  abortErrorsReadableInsideCall,
  writesQueuedBeforeCancel,
  writeAfterAbortDiverges,
  nonErrorAbortReasonSurfacing,
  writesAfterQueuedCloseReject,
  cancelReadableWritableAftermath,
} from 'propagation';

export {
  compressDecompressPipeChain,
  transformSourceThroughCompression,
  compressionThroughIdentity,
  badDataPropagatesThroughPipes,
} from 'pipe-integration';

export {
  compressedResponseBody,
  responseBodyThroughDecompression,
  decompressThroughTransformsToIdentity,
  compressionPipeline,
  decompressionPipeline,
} from 'body-integration';

export { decompressionStreamUnhandledRejection } from 'unhandled-rejection';

export {
  mutationAfterWriteIsInvisible,
  detachAfterWriteStillDelivers,
  resizableShrinkAfterWriteStillDelivers,
  alreadyDetachedChunkIsNoop,
  degenerateViewsAreNoops,
  lyingMetadataNeverConsulted,
} from 'buffer-lifecycle';

export {
  bufferSourceChunksAccepted,
  stringChunkDiverges,
  sharedArrayBufferChunkDiverges,
  invalidChunkAftermathDiverges,
} from 'chunk-types';

export {
  thenInterceptionDuringReadResolution,
  cancelFromReadResultThenGetterDuringWrite,
  cancelFromReadResultThenGetterDuringClose,
  interopErrorFromReadResultThenGetterDuringClose,
  interopErrorFromReadResultThenGetterDuringWrite,
  secondConcurrentRead,
  writeFromReadContinuation,
  cancelSiblingFromReadContinuation,
} from 'reentrancy';

export { teeBothBranchesIdentical, cancelOneBranchSurvivorDrains } from 'tee';

export {
  drainingReaderSweepsBufferedBacklog,
  drainingReaderTakesBoundedPieces,
  drainingReaderLocksReadable,
} from 'draining-reader';

export {
  largeOutputDeliveredInBoundedPieces,
  byobReadsFillTheView,
  concurrentReadsTakeConsecutivePieces,
  teeBranchesReceiveBoundedPieces,
  trailingJunkAfterLargeOutput,
} from 'delivery-shape';

export {
  abortCompressionWriterAfterGc,
  decompressAfterStreamWrapperGc,
} from 'gc-interplay';

export { internalDictionariesIgnorePollution } from 'pollution';

export { structuredCloneCompressionStreams } from 'transfer';

export {
  brotliDecodesKnownVector,
  brotliLargeRoundTrip,
  brotliCorruptInputRejectsWrite,
  brotliTrailingDataRejectsWrite,
  brotliCloseWithoutDataRejects,
  brotliTruncatedStreamRejectsClose,
} from 'brotli';
