// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Entry point for the encoding streams suite. Re-exports are explicit (not
// `export *`) so a name collision between modules is a load-time
// SyntaxError instead of a silently dropped test.

export {
  encoderEncoding,
  toStringTagBranding,
  transformStreamInheritance,
  accessorPlacement,
  sidesAreStableStreamInstances,
  prototypeAccessorBrandChecks,
  nodeStreamWebAliases,
  constructorSurface,
  runtimeClassMark,
} from 'api-surface';

export {
  decoderOptionsReflection,
  fatalDefaults,
  invalidLabelThrows,
  labelNormalization,
  decoderArgumentConversion,
} from 'construction';

export { encoderCoercesChunksToString } from 'encode-coercion';

export {
  decoderAcceptsBufferSources,
  decoderSharedArrayBufferChunks,
  decoderDetachedBufferIsNoop,
  decoderRejectsNonBufferSource,
  encoderSymbolChunkErrorsStream,
} from 'chunk-types';

export {
  encoderEmptyStringIsNoop,
  decoderEmptyChunksAreNoops,
} from 'zero-length-writes';

export {
  surrogatePairSplitAcrossWrites,
  loneHighBeforeBmpBecomesReplacement,
  loneLowSurrogateBecomesReplacement,
  pendingHighAtCloseFlushesReplacement,
} from 'encode-surrogates';

export {
  bomSplitAcrossWritesIsStripped,
  bomPreservedWithIgnoreBOM,
  incompleteSequenceReplacedAtClose,
} from 'decode-splits';

export {
  fatalInvalidBytesErrorStream,
  fatalIncompleteAtCloseRejects,
} from 'fatal-mode';

export {
  desiredSizeCountsQueuedChunks,
  writesParkWithoutReadDemand,
  readyReflectsBackpressure,
} from 'backpressure';

export {
  closeResolvesPendingRead,
  cancelReasonReachesWriter,
  abortReasonReachesReader,
} from 'propagation';

export { decoderTeeBothBranches } from 'tee';

export {
  encoderResponseBody,
  encoderRequestBody,
  decoderReadableAsBodyRejectsText,
  responseBodyThroughDecoder,
  byteBodyIntoEncoderCoercesChunks,
  largeEncodedResponseBody,
} from 'body-integration';

export {
  mutationAfterWriteIsVisible,
  shrinkAfterWriteDecodesRemainingBytes,
  detachWhileQueuedContributesNothing,
  lyingMetadataNeverConsulted,
} from 'buffer-lifecycle';

export {
  thenInterceptionDuringReadResolution,
  closeWriterFromThenInterceptorDuringRead,
  encoderChunkToStringReentersStream,
  cancelReadableFromChunkToString,
  writeFromReadContinuation,
  secondConcurrentReadParked,
  cancelSiblingFromReadContinuation,
} from 'reentrancy';

export {
  drainingReaderOverEncoder,
  drainingReaderBatchesEncoderBacklog,
  drainingReaderOverDecoderYieldsRawStrings,
} from 'draining-reader';

export {
  abortEncoderWriterAfterGc,
  decodeAfterStreamWrapperGc,
} from 'gc-interplay';

export { big5StreamingDecode } from 'decode-non-utf8';

export { encoderDecoderPipeline } from 'pipe-integration';

export {
  patchedControllerEnqueueDoesNotRewriteOutput,
  internalDictionariesIgnorePollution,
} from 'pollution';

export { structuredCloneEncodingStreams } from 'transfer';
