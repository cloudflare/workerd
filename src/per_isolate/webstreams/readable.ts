'use strict';

import type {
  PromiseWithResolvers as PromiseWithResolversType,
  QueuingStrategy,
  ReadableByteStreamController as ReadableByteStreamControllerType,
  ReadableStream as ReadableStreamType,
  ReadableStreamBYOBReaderReadOptions,
  ReadableStreamBYOBReader as ReadableStreamBYOBReaderType,
  ReadableStreamBYOBRequest as ReadableStreamBYOBRequestType,
  ReadableStreamDefaultController as ReadableStreamDefaultControllerType,
  ReadableStreamDefaultReader as ReadableStreamDefaultReaderType,
  ReadableStreamReader as ReadableStreamReaderType,
  ReadableStreamReadResult,
  StreamPipeOptions,
  TransformStream as TransformStreamType,
  UnderlyingByteSource,
  UnderlyingDefaultSource,
  UnderlyingSource,
  WritableStream as WritableStreamType,
  WritableStreamDefaultWriter as WritableStreamDefaultWriterType,
} from './types';
import type {
  ByteQueueEntry,
  ByteStreamConsumer as ByteStreamConsumerType,
  ByteStreamCursor as ByteStreamCursorType,
  ErrorStreamCallback,
  PullIntoBuffer,
  PullIntoDescriptor,
  QueueCursor as QueueCursorType,
  StreamConsumer as StreamConsumerType,
  StreamQueue as StreamQueueType,
  TakenRead,
} from './queue';
import type {
  NativeReadableStreamController as NativeReadableStreamControllerType,
  NativeStreamInternals,
} from './native';
import type { AbortInternals } from '../abort/abort-internals';

type AnyReadableController =
  | ReadableStreamDefaultControllerType
  | ReadableByteStreamControllerType
  | NativeReadableStreamControllerType;
type ReadableStreamState = 'readable' | 'closed' | 'errored';

const {
  AggregateError,
  ArrayBuffer,
  ArrayBufferPrototypeByteLengthGet,
  ArrayBufferPrototypeDetachedGet,
  ArrayBufferPrototypeTransferToFixedLength,
  ArrayPrototypePush,
  AsyncIteratorPrototype,
  BigInt,
  DataView,
  DataViewPrototypeGetBuffer,
  DataViewPrototypeGetByteLength,
  DataViewPrototypeGetByteOffset,
  MathMax,
  MathMin,
  Number,
  MathTrunc,
  NumberIsFinite,
  NumberIsNaN,
  Object: ObjectCtor,
  ObjectCreate,
  ObjectDefineProperty,
  ObjectDefineProperties,
  ObjectFreeze,
  ObjectSetPrototypeOf,
  PromiseResolve,
  PromiseReject,
  PromiseWithResolvers,
  PromisePrototypeThen,
  RangeError,
  SafeArrayIterator,
  SafeWeakMap,
  Symbol,
  SymbolAsyncIterator,
  SymbolFor,
  SymbolIterator,
  SymbolToStringTag,
  TypeError,
  TypedArrayCtorByName,
  TypedArrayPrototypeGetBuffer,
  TypedArrayPrototypeGetByteLength,
  TypedArrayPrototypeGetByteOffset,
  TypedArrayPrototypeGetLength,
  TypedArrayPrototypeGetSymbolToStringTag,
  TypedArrayPrototypeSet,
  Uint8Array,
  uncurryThis,
  FunctionPrototypeCall,
} = primordials;

const { isArrayBuffer, isArrayBufferView, isSharedArrayBuffer } =
  nativeOps('types');
const { getPrivateSymbol, markPromiseHandled, queueReaction } =
  nativeOps('util');
const { addAbortAlgorithm, AbortSignalAbortedGet, AbortSignalReasonGet } =
  require('abort/abort-internals') as AbortInternals;
const { logWarningOnce } = nativeOps('warnings');
// The spec's "Type(x) is Object", which includes callables, for the iterator
// protocol's object checks in from(); isActualObject excludes functions for
// option-bag validation.
const { isObject } = require('is-object') as IsObjectHelpers;

const {
  StreamQueue,
  QueueCursor,
  ByteStreamCursor,
  CLOSE_SENTINEL,
  cloneArrayBuffer,
  createReadResult,
  fractionalFillError,
  hasFractionalFill,
  pullIntoBufferCovers,
  transferPullIntoBuffer,
  unfilledView,
} = require('webstreams/queue');

// Internal writable operations for the pipe (never re-exported to users).
const {
  kExtractNativeSink,
  internalsForPipe: writableInternals,
} = require('webstreams/writable');

import type {
  CommonHelpers,
  PromiseSlot,
  UnderlyingSourceDict,
} from './common';
import type { SerializationHelpers } from '../serialization';
import type { IsObjectHelpers } from '../is-object';
const {
  isActualObject,
  kNullProtoObject,
  kEnumerable,
  nullPrototypeRecord,
  UnderlyingSourceRecord,
  toStringTagProperty,
  legacyInstanceProperties,
  instanceAccessors,
  promiseResolvedWith,
  runStartAlgorithm,
  newHandledPending,
  newHandledRejected,
  slotPromise,
  resolveSlot,
  rejectSlot,
  kInternalReleaseError,
  requireObject,
  toDictionary,
  convertQueuingStrategy,
  extractHighWaterMark,
  extractSizeAlgorithm,
  convertUnderlyingSource,
  isInternalRecord,
  requireStreamConstructors,
  convertStreamReason,
  tunnelStreamReason,
} = require('webstreams/common') as CommonHelpers;

const { markUncloneable } = require('serialization') as SerializationHelpers;

import type { CompatFlags } from './compat';
const {
  byobDetachesBuffer,
  byobReturnView,
  cppCompat,
  fastJsgStruct,
  noAutoAllocateChunkSize,
  pedanticWpt,
  pipeToBackwardPropagation,
} = require('webstreams/compat') as CompatFlags;

import type { Messages } from './messages';
const {
  byobReaderNeedsByteStream,
  pipeSourceLocked,
  pipeDestinationClosed,
  pipeChunkNotBytes,
  pipeThroughDestinationLocked,
  pipeToDestinationLocked,
  readerLocked,
  readerReleased,
  defaultControllerCloseClosed,
  defaultControllerEnqueueClosed,
  byteControllerCloseClosed,
  byteControllerEnqueueClosed,
  iteratorReturnNotFunction,
  asyncIteratorReturnNotObject,
  syncIteratorReturnNotObject,
  byobRequestInvalidated,
  respondNonZeroAfterClose,
  pullIntoBufferDetached,
  newViewBufferWrongLength,
  readViewShared,
  readViewNotDetachable,
  readViewEmpty,
  enqueueChunkShared,
  enqueueChunkNotDetachable,
  enqueueChunkEmpty,
  newViewShared,
  readViewNotView,
  readAtLeastViewNotView,
  enqueueChunkNotView,
  newViewNotView,
  readMinZero,
  readableStreamUncloneable,
  readableSourceNotStruct,
  readableStrategyNotStruct,
  autoAllocateChunkSizeZero,
  readerOptionsNotObject,
  valuesOptionsNotObject,
  cancelLockedReadable,
  teeLockedReadable,
  iterateLockedReadable,
  byobReadOptionsNotObject,
  pipeToOptionsNotObject,
  pipeThroughOptionsNotObject,
} = require('webstreams/messages') as Messages;

const kSinglePendingRead =
  'This ReadableStream only supports a single pending read request at a time.';

import type { CppConversionHelpers } from './cpp-conversion';
const {
  convertJsgInt,
  convertJsgUint64,
  convertQueuingStrategyCpp,
  convertUnderlyingSourceCpp,
  convertReadableStreamTypeCpp,
} = require('webstreams/cpp-conversion') as CppConversionHelpers;

import type { ViewExtentHelpers } from './view-extent';
const { viewByteExtent } =
  require('webstreams/view-extent') as ViewExtentHelpers;

// The native backend (see the fence conventions in native.ts and
// queue.ts). The cast restores the real shape the untyped loader erases,
// so the brand predicates keep their type-guard narrowing.
const { nativeStreamInternals } = require('webstreams/native') as {
  nativeStreamInternals: NativeStreamInternals;
};
const {
  kExtractNativeSource,
  isNativeUnderlyingSource,
  isNativeController,
  createNativeReadableStreamParts,
  nativeControllerPullIfNeeded,
  nativeControllerCancelSteps,
  nativeControllerError,
  nativeControllerErrorAndRelease,
  nativeControllerMaybeCloseStream,
  nativeControllerOnReaderRelease,
  nativeControllerCloseIfEnded,
  nativeControllerTeeSource,
  nativeControllerExtractSource,
  nativeControllerExpectedLength,
  nativeControllerPeekSource,
} = nativeStreamInternals;

// --- Composite tee-cancel reasons ------------------------------------------
// DELIBERATE SPEC DIVERGENCE (recorded in the design doc's divergence
// table): once the last consumer of a teed queue has left, the source's
// cancel algorithm receives a single AggregateError carrying the reason of
// every consumer that left (in the order they left), rather than the spec's
// two-element array. Tees of tee branches add consumers to the same queue,
// so the list is flat by construction.
function makeCompositeCancelReason(reasons: unknown[]): AggregateError {
  // SafeArrayIterator: AggregateError's iterable conversion must not run
  // through the patchable %ArrayIteratorPrototype%.
  return new AggregateError(
    new SafeArrayIterator(reasons),
    'All readable stream tee branches were canceled'
  ) as AggregateError;
}

const kPrivateSymbol = Symbol('private');

function assertPrivateSymbol(symbol: symbol) {
  if (symbol !== kPrivateSymbol) {
    throw new TypeError('Illegal constructor');
  }
}

let isReadableStreamLocked: <R>(stream: ReadableStream<R>) => boolean;
let isReadableStreamUnusable: <R>(stream: ReadableStream<R>) => boolean;
let getReaderBase: <R>(reader: object) => ReadableStreamReaderBase<R>;
let isReaderBoundToStream: (reader: object) => boolean;
let acquireReadableStreamDefaultReader: <R>(
  stream: ReadableStream<R>
) => ReadableStreamDefaultReader<R>;
let initializeReadableStreamGenericReader: <R>(
  stream: ReadableStream<R>,
  reader: ReadableStreamReaderBase<R>
) => void;
let cancelReadableStreamGenericReader: (
  reader: object,
  reason?: unknown
) => Promise<void>;
let acquireReadableStreamBYOBReader: <R>(
  stream: ReadableStream<R>
) => ReadableStreamBYOBReaderType;
let readableStreamCancel: <R>(
  stream: ReadableStream<R>,
  reason?: unknown
) => Promise<void>;
let readableStreamPipeThroughTo: <R>(
  source: ReadableStream<R>,
  destination: WritableStreamType<R>,
  options: ConvertedPipeOptions
) => Promise<void>;
let readableStreamPipeTo: <R>(
  source: ReadableStream<R>,
  destination: WritableStreamType<R>,
  options?: StreamPipeOptions
) => Promise<void>;
let readableStreamTee: <R>(
  stream: ReadableStream<R>
) => [ReadableStream<R>, ReadableStream<R>];
// The C++ bridge arm of JsReadableStream::detach(): takes over the stream's
// internal state into a fresh stream, leaving the original a permanently
// locked, disturbed husk. Assigned in ReadableStream's static block.
let detachReadableStream: <R>(
  stream: ReadableStream<R>,
  ignoreDisturbed: boolean
) => ReadableStream<R>;
// `releaseError` defaults to a new TypeError, as the spec's; an internal
// reader passes kInternalReleaseError.
let readableStreamReaderGenericRelease: (
  reader: object,
  releaseError?: TypeError
) => void;

// Closes a stream whose data has moved to another stream (extraction, and
// the tee or detach of a native stream, or of a queued one other than its
// controller's own stream, such as a tee branch) and drops its controller,
// so it neither reaches nor retains the moved source. Legacy C++ leaves the
// same streams locked, disturbed and closed.
let closeReadableStreamHusk: <R>(stream: ReadableStream<R>) => void;
// closeReadableStreamHusk's first step: drops the controller and consumer,
// leaving the stream's state as it is.
let dropReadableStreamController: <R>(stream: ReadableStream<R>) => void;

// Errors a queued tee branch alone (see [kControllerErrorFunction]).
let readableStreamErrorBranch: <R>(
  stream: ReadableStream<R>,
  reason: unknown
) => void;

// A tee branch's byte cursor errors its branch alone.
const errorTeeBranchFromCursor: ErrorStreamCallback = (e, owner) => {
  if (owner !== undefined) {
    readableStreamErrorBranch(owner as ReadableStream<unknown>, e);
  }
};

let isReadableStream: (value: unknown) => boolean;
let isByteStreamController: (value: unknown) => boolean;

// C++-recognition brand (JsReadableStream::tryUnwrapTs): a V8-private
// marker stamped on every instance by the constructor, so the C++ bridge
// can recognize TypeScript streams without executing JavaScript.
// That constraint is load-bearing:
// unwrap runs during RPC deserialization, inside V8's no-JS-execution
// scope. Proxies deliberately do not convey it (the C++ check rejects
// proxies up front), matching the #-brand's no-tunneling behavior.
const kReadableStreamBrand = getPrivateSymbol('kReadableStreamBrand');

// The Node.js stream-interop hooks, keyed by the well-known symbols Node's
// own web streams carry. node:stream's finished()/eos() observes a web
// stream's completion through `stream[kIsClosedPromise].promise` (which
// settles with the stream: fulfilled on close, rejected with the stored
// error), and addAbortSignal() errors a stream from outside through
// `stream[kControllerErrorFunction](reason)`. Both are prototype members
// (a getter and a method) so instances pay nothing until asked. The
// symbols are deliberately the Symbol.for() ones rather than API-registry
// symbols: userland ports of Node's streams look for exactly these.
const kIsClosedPromise: symbol = SymbolFor('nodejs.webstream.isClosedPromise');
const kControllerErrorFunction: symbol = SymbolFor(
  'nodejs.webstream.controllerErrorFunction'
);

// Settles the stream's closed-promise hook (if one was ever requested) to
// match a state transition; assigned in ReadableStream's static block.
let settleReadableStreamClosedPromise: <R>(stream: ReadableStream<R>) => void;
let setReadableStreamInteropErrorHook: <R>(
  stream: ReadableStream<R>,
  hook: ((reason: unknown) => void) | undefined
) => void;
// The destination of the pipe reading the stream (see #pipeDestination).
let getReadableStreamPipeDestination: <R>(
  stream: ReadableStream<R>
) => WritableStreamType<R> | undefined;
let setReadableStreamPipeDestination: <R>(
  stream: ReadableStream<R>,
  destination: WritableStreamType<R> | undefined
) => void;

// BACKEND-DISPATCH: the byte-CAPABLE gate (one of the five sanctioned
// dispatch points). True for any controller whose backend can satisfy
// BYOB reads: the queued byte controller, or ANY native controller -
// native sources are byte-capable by definition (the marker is
// sufficient). Distinct from isByteStreamController, which remains the
// QUEUED-byte brand check used by the queued-only paths (the cursor forks
// of tee and detach).
function isByteCapableController(value: unknown): boolean {
  return isByteStreamController(value) || isNativeController(value);
}

let getReadableStreamController: <R>(
  stream: ReadableStream<R>
) => AnyReadableController | undefined;
let getReadableStreamReader: <R>(
  stream: ReadableStream<R>
) => ReadableStreamReaderType<R> | undefined;
// The stream OWNS its consumer (readers only borrow it while locked; it
// persists across reader attach/detach). Created during controller setup.
// The consumer is the FENCE between backends: a QueueCursor/
// ByteStreamCursor (queued) today, a NativePullConduit (native) later.
// The reader layer must stay backend-blind - it programs against
// StreamConsumer only; backend-specific access (cursor position/queue for
// tee, the controllers' close checks) happens behind sanctioned casts at
// the enumerated dispatch points.
let getReadableStreamConsumer: <R>(
  stream: ReadableStream<R>
) => StreamConsumerType<R> | undefined;
let setReadableStreamConsumer: <R>(
  stream: ReadableStream<R>,
  consumer: StreamConsumerType<R> | undefined
) => void;
// Controller internals exposed for the reader/stream layers. Each takes the
// full controller union; the implementations are CHAINED (see the
// BACKEND-DISPATCH note at the default controller's static block): the
// queued arm, assigned there, reaches either queued controller's core
// through queuedCoreOf, and the native backend's wrap is joined at the
// bottom of this module (its brand lives across the module fence in
// native.ts).
//
// The core of a queued controller, default or byte; undefined for a native
// controller. Chained in turn: each queued class answers for its own brand.
let queuedCoreOf: (
  controller: AnyReadableController
) => QueuedControllerCore<unknown, unknown> | undefined;
let controllerPullIfNeeded: (controller: AnyReadableController) => void;
// cpp-compat (HR-1): a pull whatever the queue's desired size (see
// QueuedControllerCore.callForcePull); a native controller's pull if needed.
let controllerForcePull: (controller: AnyReadableController) => void;
let controllerCancelSteps: (
  controller: AnyReadableController,
  reason: unknown
) => Promise<void>;
// `readBy`, when given, is the stream whose read prompted the check.
let controllerMaybeCloseStream: (
  controller: AnyReadableController,
  readBy?: ReadableStream<unknown>
) => void;
// tee() forked the queue's consumer (see QueuedControllerCore.markTeed).
let controllerMarkTeed: (controller: AnyReadableController) => void;
// A reader released its lock. The native controller drops its cached
// byobRequest; the queued byte controller keeps its own (spec).
let controllerOnReaderRelease: (controller: AnyReadableController) => void;
// A consumer of the controller's queue leaves it - cancelled, or errored
// alone before close is requested (controllerConsumerErrored). Only the last
// one to leave cancels the underlying source, with the reasons of every
// consumer that left (see makeCompositeCancelReason); the others receive a
// promise that settles with that cancel, or with undefined once the source
// has closed or errored on its own (spec ReadableStreamTee's shared cancel
// promise). A native controller has one consumer, so the leaving is its
// cancel.
let controllerConsumerLeaving: (
  controller: AnyReadableController,
  reason: unknown,
  isLastConsumer: boolean
) => Promise<void>;
// A consumer of a QUEUED controller's queue errors alone (see
// readableStreamErrorBranch). Before close is requested it leaves as a
// cancelled one does (controllerConsumerLeaving). Once close has been
// requested the source has nothing more to produce, and an errored branch is
// no cancel (the spec errors that branch's controller and never forwards it
// to the source): it leaves without a reason, and if it was the last
// consumer the source ends as when every consumer has drained.
let controllerConsumerErrored: (
  controller:
    ReadableStreamDefaultControllerType | ReadableByteStreamControllerType,
  reason: unknown,
  isLastConsumer: boolean
) => Promise<void>;
// The stream a QUEUED controller was created for - the source's own stream,
// as opposed to the tee branches sharing the controller. undefined for a
// native controller.
let controllerStream: (controller: AnyReadableController) => object | undefined;
// The controller's error() for internal callers, which must not dispatch
// through the user-patchable prototype method.
let controllerError: (
  controller: AnyReadableController,
  reason: unknown
) => void;
let getReaderStream: <R>(reader: object) => ReadableStream<R> | undefined;

// BACKEND-DISPATCH point #4: the shared extractor function installed
// in native-backed streams' kExtractNativeSource private slots, and the
// extraction it runs, which body consumption also uses
// (extractNativeSourceForCollection). Assigned in ReadableStream's static
// block (needs private-field access).
let extractNativeSource: <R>(this: ReadableStream<R>) => object;
let extractReadableStreamNativeSource: <R>(
  stream: ReadableStream<R>,
  keepHuskOpen?: boolean
) => object;
// Takes over a stream's onEof subscription (see getReadableStreamOnEof).
let takeReadableStreamOnEof: <R>(
  stream: ReadableStream<R>
) => (() => void) | undefined;

// The non-standard expectedLength pass-through behind
// getReadableStreamExpectedLength. Chained like the other controller
// helpers, each reporting the value its underlying source declared,
// cached at construction: default and queued byte (a TransformStream's
// readable declares its transformer's), and native (joined in
// ReadableStream's static block).
let getControllerExpectedLength: (
  controller: AnyReadableController
) => bigint | undefined;
let byteControllerEnqueueBatch: (
  controller: ReadableByteStreamController,
  chunks: Uint8Array[]
) => void;
let byteControllerSetConsumptionHook: (
  controller: ReadableByteStreamController,
  hook: (() => void) | undefined
) => void;
// Whether C++ implements the controller's stream as an internal stream,
// rather than over a JavaScript source: the native streams and the
// readables of the identity and compression streams
// (byteControllerMarkCppInternal). Some C++ behaviors depend on it, such
// as a BYOB read() filling the caller's buffer in place in a worker
// without streams_byob_reader_detaches_buffer (see byobReadsInPlace).
// Chained: the queued byte controller's arm, then native (joined in
// ReadableStream's static block).
let controllerIsCppInternal: (controller: AnyReadableController) => boolean;
let byteControllerMarkCppInternal: (
  controller: ReadableByteStreamController
) => void;
// controllerIsCppInternal for the stream's controller, or, for a
// stream without one, for the controller it had or copies: a husk
// (closeReadableStreamHusk), or a shell made without one (a closed or
// errored stream's tee branch or detached copy).
let readableStreamIsCppInternal: <R>(stream: ReadableStream<R>) => boolean;
let byteControllerPullSettled: (
  controller: ReadableByteStreamController
) => void;
let byteControllerPullingByobRead: (
  controller: ReadableByteStreamController
) => PullIntoDescriptor | undefined;
// cpp-compat (ID-26): what a byte stream declaring expectedLength has left
// to deliver to `consumer`: what its source has yet to deliver, plus what
// `consumer` has not read of what it has delivered. undefined for any
// other controller, or when none is declared.
let controllerLengthLeft: (
  controller: AnyReadableController,
  consumer: StreamConsumerType<unknown> | undefined
) => bigint | undefined;
let defaultControllerCanCloseOrEnqueue: <R>(
  controller: ReadableStreamDefaultController<R>
) => boolean;

let setReadableStreamPendingClosure: <R>(stream: ReadableStream<R>) => void;
let isReadableStreamPendingClosure: <R>(stream: ReadableStream<R>) => boolean;
let getReadableStreamOnEof: <R>(stream: ReadableStream<R>) => Promise<void>;
let getReadableStreamExpectedLength: <R>(
  stream: ReadableStream<R>
) => bigint | undefined;
// Non-detaching access to a native-backed stream's underlying source object
// for the C++ bridge's encoding-aware tryGetLength arm; undefined for
// queued-backed streams. Assigned in ReadableStream's static block.
let getReadableStreamNativeSource: <R>(
  stream: ReadableStream<R>
) => object | undefined;
let getReadableStreamGetState: <R>(
  stream: ReadableStream<R>
) => ReadableStreamState;
let getReadableStreamIsDisturbed: <R>(stream: ReadableStream<R>) => boolean;
let getReadableStreamStoredError: <R>(stream: ReadableStream<R>) => unknown;
let setReadableStreamState: <R>(
  stream: ReadableStream<R>,
  state: ReadableStreamState
) => void;
// Marks the stream disturbed (one-way - there is no un-disturb).
let setReadableStreamDisturbed: <R>(stream: ReadableStream<R>) => void;
let setReadableStreamStoredError: <R>(
  stream: ReadableStream<R>,
  error: unknown
) => void;
let setReadableStreamReader: <R>(
  stream: ReadableStream<R>,
  reader: ReadableStreamReaderType<R> | undefined
) => void;
let getGenericReaderClosedPromise: (reader: object) => Promise<void>;
let resolveGenericReaderPromise: (reader: object) => void;
let rejectGenericReaderPromise: (reader: object, reason?: unknown) => void;

// --- ReadableStream async iterator prototype (spec section 4.2.4) -----------------
// Shared prototype with next/return methods; per-instance state stored in a
// WeakMap. This matches the spec's ReadableStreamAsyncIteratorPrototype which
// sits between each iterator instance and %AsyncIteratorPrototype%.
interface IteratorInternalState {
  reader: ReadableStreamDefaultReaderType;
  preventCancel: boolean;
  done: boolean;
  // The ongoing promise: a next() result, or a return()'s steps.
  current: Promise<IteratorResult<unknown> | undefined> | undefined;
}

const iteratorStateMap = new SafeWeakMap() as WeakMap<
  object,
  IteratorInternalState
>;

// WebIDL's next steps over the streams spec's read request: its chunk,
// close and error steps settle the promise next() returns, clearing the
// ongoing promise as WebIDL's fulfill and reject steps do.
function iteratorNextSteps(s: IteratorInternalState) {
  if (s.done) {
    return PromiseResolve(userReadResult(undefined, true));
  }
  const stream = getReaderStream(s.reader);
  if (stream === undefined) {
    return PromiseReject(
      new TypeError('The reader is not bound to a ReadableStream')
    );
  }
  const promise = PromiseWithResolvers();
  PromisePrototypeThen(
    defaultReaderReadInternal(s.reader, stream),
    (result: ReadableStreamReadResult<unknown>) => {
      s.current = undefined;
      if (result.done) {
        s.done = true;
        readableStreamReaderGenericRelease(s.reader, kInternalReleaseError);
        promise.resolve(userReadResult(undefined, true));
      } else {
        promise.resolve(userReadResult(result.value, false));
      }
    },
    (e: unknown) => {
      s.current = undefined;
      s.done = true;
      readableStreamReaderGenericRelease(s.reader, kInternalReleaseError);
      promise.reject(e);
    }
  );
  return promise.promise;
}

// WebIDL's returnSteps: an already-finished iterator resolves with its own
// result object; otherwise the stream's return algorithm runs, whose
// promise settles with undefined. return() builds the caller's result.
function iteratorReturnSteps(
  s: IteratorInternalState,
  value: unknown
): Promise<IteratorResult<unknown> | undefined> {
  if (s.done) {
    return PromiseResolve(userReadResult(value, true));
  }
  s.done = true;

  if (!isReaderBoundToStream(s.reader)) {
    return PromiseReject(
      new TypeError('The reader is not bound to a ReadableStream')
    );
  }

  if (!s.preventCancel) {
    const result = cancelReadableStreamGenericReader(s.reader, value);
    readableStreamReaderGenericRelease(s.reader, kInternalReleaseError);
    return result as Promise<undefined>;
  }

  readableStreamReaderGenericRelease(s.reader, kInternalReleaseError);
  return PromiseResolve(undefined);
}

// WebIDL's ongoing promise: a next() or return() made while one is set
// runs its steps once that promise settles, either way, and its own
// promise becomes the ongoing one at once. One made with none set runs
// its steps at once, so the first next() reads (and pulls) synchronously,
// and its promise becomes the ongoing one only once they return: a next()
// made inside them (from the pull() they run) runs at once too, reading
// right behind them. Only a next() clears the ongoing promise, when its
// read settles, so a settled one (a return()'s, or a finished next()'s)
// can stay set, and later calls still chain on it.
function runAfterOngoing(
  s: IteratorInternalState,
  steps: (
    s: IteratorInternalState,
    arg: unknown
  ) => Promise<IteratorResult<unknown> | undefined>,
  arg?: unknown
): Promise<IteratorResult<unknown> | undefined> {
  const ongoing = s.current;
  let current: Promise<IteratorResult<unknown> | undefined>;
  if (ongoing === undefined) {
    current = steps(s, arg);
  } else {
    const run = () => steps(s, arg);
    current = PromisePrototypeThen(ongoing, run, run);
  }
  s.current = current;
  return current;
}

// cpp-compat (RS-22, RS-24, RS-26): the C++ iterator is JSG's
// AsyncIteratorBase over ReadableStream's nextFunction and returnFunction,
// which these functions follow. A call made while another is outstanding
// runs its steps once the latest outstanding one fulfills; if that one
// rejects, the call rejects with its error instead. Once return() is called,
// every later call resolves done at once, and once a read reports done or a
// return's steps complete, the iterator is finished and does the same. A
// rejected read does not finish it: the reader stays locked, and later reads
// reject with the stored error. Internal promises settle with backend
// results, whose `then` no patched Object.prototype supplies, and each
// call's promise settles with one plain result, as JSG converts the C++ one.
interface CppIteratorState {
  reader: ReadableStreamDefaultReaderType | undefined;
  preventCancel: boolean;
  finished: boolean;
  returning: boolean;
  // AsyncIteratorImpl's pendingStack, which each read and each chained
  // next() is pushed onto, and which loses its oldest entry as each one
  // settles. Its newest entry is the latest one pushed, so a count and that
  // entry stand in for it.
  pendingCount: number;
  latest: Promise<void> | undefined;
}

const cppIteratorStateMap = new SafeWeakMap() as WeakMap<
  object,
  CppIteratorState
>;

// AsyncIteratorBase::pushCurrent.
function cppIteratorPush(s: CppIteratorState, promise: Promise<unknown>) {
  const settled = PromisePrototypeThen(
    promise,
    () => {
      if (!s.finished) s.pendingCount--;
      return PromiseResolve();
    },
    (e: unknown) => {
      if (!s.finished) s.pendingCount--;
      return PromiseReject(e);
    }
  ) as Promise<void>;
  markPromiseHandled(settled);
  s.pendingCount++;
  s.latest = settled;
}

// JSG drops the iterator's state, its reader and pending entries included.
function cppIteratorFinish(s: CppIteratorState) {
  s.finished = true;
  s.reader = undefined;
  s.latest = undefined;
}

// ReadableStream::nextFunction: a read that reports done releases the
// reader. Like each JSG continuation here, the continuation returns a
// promise, so the promise `then` made settles two microtasks after it runs.
function cppIteratorRead(
  s: CppIteratorState
): Promise<ReadableStreamReadResult<unknown>> {
  const reader = s.reader;
  if (reader === undefined) {
    return PromiseResolve(createReadResult(undefined, true));
  }
  const stream = getReaderStream(reader);
  if (stream === undefined) {
    return PromiseReject(
      new TypeError('The reader is not bound to a ReadableStream')
    );
  }
  return PromisePrototypeThen(
    defaultReaderReadInternal(reader, stream),
    (result: ReadableStreamReadResult<unknown>) => {
      if (result.done) {
        readableStreamReaderGenericRelease(reader, kInternalReleaseError);
      }
      return PromiseResolve(result);
    }
  ) as Promise<ReadableStreamReadResult<unknown>>;
}

// The steps AsyncIteratorBase::nextImpl runs for a call.
function cppIteratorNextSteps(
  s: CppIteratorState
): Promise<ReadableStreamReadResult<unknown>> {
  if (s.finished) return PromiseResolve(createReadResult(undefined, true));
  const read = cppIteratorRead(s);
  cppIteratorPush(s, read);
  return PromisePrototypeThen(
    read,
    (result: ReadableStreamReadResult<unknown>) => {
      if (result.done) cppIteratorFinish(s);
      return PromiseResolve(result);
    }
  ) as Promise<ReadableStreamReadResult<unknown>>;
}

// ReadableStream::returnFunction.
function cppIteratorCancel(s: CppIteratorState, value: unknown) {
  const reader = s.reader;
  if (reader === undefined) return PromiseResolve();
  s.reader = undefined;
  if (s.preventCancel) {
    readableStreamReaderGenericRelease(reader, kInternalReleaseError);
    return PromiseResolve();
  }
  const cancelled = cancelReadableStreamGenericReader(reader, value);
  readableStreamReaderGenericRelease(reader, kInternalReleaseError);
  const result = PromisePrototypeThen(cancelled, () => PromiseResolve());
  markPromiseHandled(result);
  return result;
}

// The steps AsyncIteratorBase::returnImpl runs for a call.
function cppIteratorReturnSteps(
  s: CppIteratorState,
  value: unknown
): Promise<ReadableStreamReadResult<unknown>> {
  if (s.finished) return PromiseResolve(createReadResult(value, true));
  return PromisePrototypeThen(cppIteratorCancel(s, value), () => {
    cppIteratorFinish(s);
    return PromiseResolve(createReadResult(value, true));
  }) as Promise<ReadableStreamReadResult<unknown>>;
}

// JSG's conversion of the C++ result: `done` comes first. Without
// enable_fast_jsg_struct, `value` is left out when the C++ result has none,
// as for a read that reported done or a return() given undefined.
function toCppIteratorResult(
  result: ReadableStreamReadResult<unknown>
): IteratorResult<unknown> {
  if (!result.done) return { done: false, value: result.value };
  if (result.value === undefined && !fastJsgStruct) {
    return { done: true } as IteratorResult<unknown>;
  }
  return { done: true, value: result.value };
}

// AsyncIteratorBase::nextImpl. A call made with nothing outstanding runs
// its steps at once.
function cppIteratorNext(
  s: CppIteratorState
): Promise<IteratorResult<unknown>> {
  let step: Promise<ReadableStreamReadResult<unknown>>;
  if (s.finished || s.returning) {
    step = PromiseResolve(createReadResult(undefined, true));
  } else if (s.pendingCount > 0) {
    step = PromisePrototypeThen(s.latest, () =>
      cppIteratorNextSteps(s)
    ) as Promise<ReadableStreamReadResult<unknown>>;
    cppIteratorPush(s, step);
  } else {
    try {
      step = cppIteratorNextSteps(s);
    } catch (e) {
      step = PromiseReject(e);
    }
  }
  return PromisePrototypeThen(step, toCppIteratorResult) as Promise<
    IteratorResult<unknown>
  >;
}

// AsyncIteratorBase::returnImpl. Unlike next(), a return() is not pushed.
function cppIteratorReturn(
  s: CppIteratorState,
  value: unknown
): Promise<IteratorResult<unknown>> {
  let step: Promise<ReadableStreamReadResult<unknown>>;
  if (s.finished || s.returning) {
    step = PromiseResolve(createReadResult(value, true));
  } else {
    s.returning = true;
    if (s.pendingCount > 0) {
      step = PromisePrototypeThen(s.latest, () =>
        cppIteratorReturnSteps(s, value)
      ) as Promise<ReadableStreamReadResult<unknown>>;
    } else {
      try {
        step = cppIteratorReturnSteps(s, value);
      } catch (e) {
        step = PromiseReject(e);
      }
    }
  }
  return PromisePrototypeThen(step, toCppIteratorResult) as Promise<
    IteratorResult<unknown>
  >;
}

// WebIDL: next() and return() called on anything but one of these
// iterators return a rejected promise rather than throwing.
const ReadableStreamAsyncIteratorPrototype = ObjectSetPrototypeOf(
  {
    next(this: object) {
      // cpp-compat (RS-25): JSG checks the receiver as the call is made,
      // and throws.
      if (cppCompat) {
        const c = cppIteratorStateMap.get(this);
        if (c === undefined) throw new TypeError('Illegal invocation');
        return cppIteratorNext(c);
      }
      const s = iteratorStateMap.get(this);
      if (s === undefined) {
        return PromiseReject(new TypeError('Illegal invocation'));
      }
      return runAfterOngoing(s, iteratorNextSteps);
    },

    return(this: object, error: unknown) {
      // cpp-compat (RS-25): as for next().
      if (cppCompat) {
        const c = cppIteratorStateMap.get(this);
        if (c === undefined) throw new TypeError('Illegal invocation');
        return cppIteratorReturn(c, error);
      }
      const s = iteratorStateMap.get(this);
      if (s === undefined) {
        return PromiseReject(new TypeError('Illegal invocation'));
      }
      // Unlike next(), the caller gets a separate promise chained on the
      // ongoing one.
      return PromisePrototypeThen(
        runAfterOngoing(s, iteratorReturnSteps, error),
        () => userReadResult(error, true)
      );
    },

    [SymbolAsyncIterator](this: object) {
      return this;
    },
  },
  AsyncIteratorPrototype
);
ObjectDefineProperty(
  ReadableStreamAsyncIteratorPrototype,
  SymbolToStringTag,
  toStringTagProperty('ReadableStream AsyncIterator')
);
// ---- end async iterator prototype ------------------------------------------

class ReadableStreamReaderBase<R> {
  #stream?: ReadableStream<R> | undefined;
  // @ts-expect-error
  #closedPromise: PromiseSlot;
  // NOTE: pending reads live on the stream's cursor (PendingRead entries
  // keyed by reader identity), not on the reader - the cursor outlives
  // reader attach/detach cycles.

  static {
    initializeReadableStreamGenericReader = <R>(
      stream: ReadableStream<R>,
      base: ReadableStreamReaderBase<R>
    ) => {
      base.#stream = stream;

      switch (getReadableStreamGetState(stream)) {
        case 'readable': {
          base.#closedPromise = newHandledPending();
          break;
        }
        case 'closed': {
          base.#closedPromise = PromiseResolve();
          break;
        }
        case 'errored': {
          base.#closedPromise = newHandledRejected(
            getReadableStreamStoredError(stream)
          );
          break;
        }
      }
    };

    getGenericReaderClosedPromise = (reader: object) =>
      slotPromise(getReaderBase(reader).#closedPromise);

    // Both store the settled promise before they settle the slot (see
    // slotPromise in common.ts), and leave a settled slot as it is: the
    // stream's end settles the closed promise of the reader it finds,
    // which may be one made after the end (see readableStreamSettleEnded).
    resolveGenericReaderPromise = (reader: object) => {
      const base = getReaderBase(reader);
      const slot = base.#closedPromise;
      base.#closedPromise = slotPromise(slot);
      resolveSlot(slot);
    };

    rejectGenericReaderPromise = (reader: object, reason?: unknown) => {
      const base = getReaderBase(reader);
      const slot = base.#closedPromise;
      base.#closedPromise = slotPromise(slot);
      rejectSlot(slot, reason);
    };

    isReaderBoundToStream = (reader: object) => {
      const base = getReaderBase(reader);
      return base.#stream !== undefined;
    };

    cancelReadableStreamGenericReader = (reader: object, reason?: unknown) => {
      const base = getReaderBase(reader);
      const stream = base.#stream;
      if (stream === undefined) {
        return PromiseReject(new TypeError(readerReleased));
      }
      return readableStreamCancel(stream, reason);
    };

    readableStreamReaderGenericRelease = (
      reader: object,
      releaseError = new TypeError(readerReleased)
    ) => {
      const base = getReaderBase(reader);
      const stream = base.#stream;
      if (stream === undefined) return;
      // The release is complete before anything settles: settling the
      // closed promise or a read can run user code (a warning about a
      // promise settled from another request runs a patched
      // Error.prototype.name setter), which may release this reader again,
      // a no-op, or lock the stream to another reader or a pipe.
      base.#stream = undefined;
      setReadableStreamReader(stream, undefined);
      // Take THIS reader's pending reads. The consumer itself persists -
      // it is stream-owned, and a future reader resumes where it left off.
      const consumer = getReadableStreamConsumer(stream);
      const reads =
        consumer === undefined
          ? undefined
          : consumer.takeReadsForReader(reader, releaseError);
      // Notify the controller that the reader was released. For byte
      // controllers, the head pull-into descriptor STAYS (readerType ->
      // 'none'); the byobRequest is NOT invalidated per spec.
      const controller = getReadableStreamController(stream);
      if (controller !== undefined) {
        controllerOnReaderRelease(controller);
      }
      // Per spec: on a readable stream the pending closedPromise is
      // rejected; otherwise it is replaced with a fresh rejected promise.
      // A stream that ended along with others may not have settled the
      // slot yet (see readableStreamMarkClosed): it settles here as the
      // end would have settled it, before its replacement. The reads
      // reject after it, as in the spec.
      const slot = base.#closedPromise;
      const state = getReadableStreamGetState(stream);
      if (state === 'readable') {
        base.#closedPromise = slotPromise(slot);
        rejectSlot(slot, releaseError);
      } else {
        // cpp-compat (RS-7): the reader of a closed or errored stream
        // keeps its closed promise, settled as the end settles it.
        base.#closedPromise = cppCompat
          ? slotPromise(slot)
          : newHandledRejected(releaseError);
        if (state === 'closed') {
          resolveSlot(slot);
        } else {
          rejectSlot(slot, getReadableStreamStoredError(stream));
        }
      }
      if (reads !== undefined) {
        for (let i = 0; i < reads.length; i++) {
          (reads[i] as TakenRead).reject(releaseError);
        }
      }
    };

    getReaderStream = <R>(reader: object) => {
      const base = getReaderBase<R>(reader);
      return base.#stream;
    };
  }
}

// The user-visible error for reads/pipes/tees attempted after the stream's
// owning object initiated closure (see #pendingClosure). The text matches
// the legacy internal controller's exactly.
function pendingClosureError(): TypeError {
  return new TypeError(
    'This ReadableStream belongs to an object that is closing.'
  );
}

// Spec PullSteps for a chunk (or the end of the stream) already at the
// consumer: dequeue, pull trigger, then drain-then-close, all synchronous.
// Undefined when the read would have to wait.
//
// Without spec_compliant_streams there is no pull trigger: C++ pulls only
// for a read that waits, after an enqueue() and when a pull asks again,
// never for a read the queue answers.
function readBufferedSync<R>(
  reader: object,
  stream: ReadableStream<R>,
  consumer: StreamConsumerType<R>,
  controller: AnyReadableController | undefined
): ReadableStreamReadResult<R> | undefined {
  const result = consumer.tryReadSync(reader) as
    ReadableStreamReadResult<R> | undefined;
  if (result === undefined) return undefined;
  // cpp-compat (RS-4, RS-5)
  if (controller !== undefined && !cppCompat) {
    controllerPullIfNeeded(controller);
  }
  readCompletionSteps(stream, controller, result.done);
  return result;
}

// The pipe's synchronous read: the next buffered chunk, taken whole as a
// default read takes it. Only for a readable
// stream; the pump's shutdown checks establish that. Undefined when the
// read would wait or fail; defaultReaderReadInternal handles those.
function pipeReadBuffered<R>(
  reader: object,
  stream: ReadableStream<R>
): ReadableStreamReadResult<R> | undefined {
  if (isReadableStreamPendingClosure(stream)) return undefined;
  const consumer = getReadableStreamConsumer(stream);
  if (consumer === undefined) return undefined;
  return readBufferedSync<R>(
    reader,
    stream,
    consumer,
    getReadableStreamController(stream)
  );
}

// The default-read steps (spec ReadableStreamDefaultReaderRead and the
// controller's PullSteps) with a promise as the read request. The promise
// settles in the call that answers the read: here, or inside the enqueue(),
// close() or delivery that fulfills it, after the read's completion steps
// (so reader.closed resolves first, as in spec ReadableStreamClose).
// `present` turns the backend's result into the one the promise settles
// with: as is for internal readers, a plain copy for the user's.
//
// BACKEND-BLIND: this function programs against StreamConsumer and must
// never branch on the backend. (The autoAllocate check below is the ONE
// sanctioned queued-byte-specific check - see the marker.)
function defaultReaderReadSteps<R>(
  reader: object,
  stream: ReadableStream<R>,
  present: (result: ReadableStreamReadResult<R>) => ReadableStreamReadResult<R>
): Promise<ReadableStreamReadResult<R>> {
  if (isReadableStreamPendingClosure(stream)) {
    return PromiseReject(pendingClosureError());
  }
  setReadableStreamDisturbed(stream);
  const state = getReadableStreamGetState(stream);
  if (state === 'errored') {
    return PromiseReject(getReadableStreamStoredError(stream));
  }
  const consumer = getReadableStreamConsumer(stream);
  if (state === 'closed' || consumer === undefined) {
    // Closed, or the consumer was detached (cancelled/tee'd-away).
    return PromiseResolve(present(createReadResult(undefined, true)));
  }
  const controller = getReadableStreamController(stream);

  // --- Synchronous fast path (spec PullSteps step 3) ---
  // When data is immediately available the spec dequeues, performs the
  // drain-then-close check, and fulfills the read request all in one
  // synchronous call, so reader.closed resolves in the same call. This
  // includes byte streams with autoAllocateChunkSize: queued bytes are
  // handed over as the head chunk, uncopied; only an empty queue allocates.
  // (Without spec_compliant_streams, a byte stream's cursor copies them
  // into a buffer instead, as C++ does: see reproduceCppReads.)
  const syncResult = readBufferedSync<R>(reader, stream, consumer, controller);
  if (syncResult !== undefined) {
    return PromiseResolve(present(syncResult));
  }

  // cpp-compat (ID-16, CP-14): C++'s internal streams take one pending read
  // at a time, and reject a second user read at once. Pipes and the async
  // iterator read through kj in C++, so their reads are not checked.
  if (
    cppCompat &&
    present === toUserReadResult &&
    consumer.hasReadsForReader(reader) &&
    readableStreamIsCppInternal(stream)
  ) {
    return PromiseReject(new TypeError(kSinglePendingRead));
  }

  // --- The read waits ---
  // On the consumer (spec PullSteps step 4), or with autoAllocateChunkSize
  // on an allocated pull-into descriptor (step 4 of the byte controller's
  // PullSteps). Either settles the request from the call that answers it.
  const pending = PromiseWithResolvers() as PromiseWithResolversType<
    ReadableStreamReadResult<R>
  >;
  // Without spec_compliant_streams, the user's promise settles a microtask
  // after the call that answers the read, as C++'s does, so its `then`
  // lookup follows that call. A rejection waits as long, so the reads keep
  // their order. An internal reader's result looks up no `then`.
  // TODO(perf): queueReaction() calls into C++ for each such read, which
  // makes a default read that waits about 1.5 times as slow as under
  // spec_compliant_streams. Look for a cheaper way to get the same order.
  // cpp-compat (RS-16)
  const deferred = cppCompat && present === toUserReadResult;
  const resolve = (result: ReadableStreamReadResult<unknown>): void => {
    readCompletionSteps(stream, controller, result.done);
    if (deferred) {
      queueReaction(() => {
        pending.resolve(present(result as ReadableStreamReadResult<R>));
      });
      return;
    }
    pending.resolve(present(result as ReadableStreamReadResult<R>));
  };
  const reject = deferred
    ? (reason: unknown): void => {
        queueReaction(() => {
          pending.reject(reason);
        });
      }
    : pending.reject;
  const autoAllocateChunkSize =
    controller !== undefined
      ? getByteControllerAutoAllocateChunkSize(controller)
      : undefined;
  if (autoAllocateChunkSize !== undefined) {
    // QUEUED-BYTE-SPECIFIC (sanctioned exception to backend-blindness):
    // autoAllocateChunkSize exists only on the queued byte controller -
    // native sources are forbidden from declaring it (they allocate their
    // own buffers for default reads), so a native stream correctly falls
    // through to the plain submitRead() below.
    readViaAutoAllocateDescriptor(
      consumer as unknown as ByteStreamConsumerType,
      autoAllocateChunkSize,
      reader,
      {
        promise: pending.promise as unknown as Promise<
          ReadableStreamReadResult<ArrayBufferView>
        >,
        resolve: resolve as (value: unknown) => void,
        reject,
      }
    );
  } else {
    consumer.submitRead({ resolve, reject, reader, forPump: false });
  }
  // A read request is a pull trigger (spec PullSteps ordering: the pull's
  // synchronous side-effects run before the read result is delivered).
  if (controller !== undefined) controllerPullIfNeeded(controller);
  return pending.promise;
}

// The default read for internal readers (the async iterator, pipes). They
// MUST use this rather than the public read() - reader prototypes end up
// user-reachable, so internal dispatch through them would be
// interceptable. The result is the backend's own (createReadResult), which
// never reaches user code, so settling it looks up no `then`.
function defaultReaderReadInternal<R>(
  reader: object,
  stream: ReadableStream<R>
): Promise<ReadableStreamReadResult<R>> {
  return defaultReaderReadSteps<R>(reader, stream, internalReadResult);
}

// ReadableStreamDefaultReader.read(): the user's promise settles with a
// plain { value, done }, and resolving it is the read's one `then` lookup,
// at the spec's moment.
function defaultReaderRead<R>(
  reader: object,
  stream: ReadableStream<R>
): Promise<ReadableStreamReadResult<R>> {
  return defaultReaderReadSteps<R>(reader, stream, toUserReadResult);
}

function internalReadResult<T>(
  result: ReadableStreamReadResult<T>
): ReadableStreamReadResult<T> {
  return result;
}

// Submit a default-style read through the BYOB machinery via a synthetic
// auto-allocate pull-into descriptor (spec ReadableByteStreamController
// PullSteps step 4, [[autoAllocateChunkSize]] present): the source's pull
// then observes a byobRequest over the auto-allocated buffer. Shared by
// the default reader's read paths and the draining reader's
// empty-fallback wait-read (the body/pipe pump). The descriptor settles
// through `withResolvers`, whose promise is the one returned.
function readViaAutoAllocateDescriptor(
  consumer: ByteStreamConsumerType,
  autoAllocateChunkSize: number,
  reader: object,
  withResolvers: PromiseWithResolversType<
    ReadableStreamReadResult<ArrayBufferView>
  > = PromiseWithResolvers() as PromiseWithResolversType<
    ReadableStreamReadResult<ArrayBufferView>
  >
): Promise<ReadableStreamReadResult<ArrayBufferView>> {
  const descriptor: PullIntoDescriptor = {
    buffer: new ArrayBuffer(autoAllocateChunkSize),
    bufferByteLength: autoAllocateChunkSize,
    byteOffset: 0,
    byteLength: autoAllocateChunkSize,
    bytesFilled: 0,
    minimumFill: 1,
    elementSize: 1,
    viewCtor: Uint8Array,
    readerType: 'default',
    settledAtEndOfData: false,
    byobRequestSpent: false,
    promise: withResolvers.promise,
    resolve: withResolvers.resolve,
    reject: withResolvers.reject,
    reader,
  };
  return consumer.readBYOB(descriptor);
}

// What a read does once it has its result, before handing it over.
// Shared by the default and draining reads; each does its own pull.
function readCompletionSteps<R>(
  stream: ReadableStream<R>,
  controller: AnyReadableController | undefined,
  done: boolean
): void {
  // Drain-then-close (spec HandleQueueDrain): if this read consumed the
  // last data with close requested, the controller's primary stream
  // transitions now - checked on every read completion, not just done
  // results, because a default read that drains the final chunk resolves
  // with done: false.
  if (controller !== undefined) controllerMaybeCloseStream(controller, stream);
  if (done) {
    // This stream's cursor reached the sentinel. Close THIS stream (tee
    // branches close independently of the controller's primary stream).
    readableStreamClose(stream);
  }
}

// The user's read result: a plain object (Object.prototype), unlike the
// results the backends settle internal reads with (createReadResult).
// cpp-compat (RS-43): without enable_fast_jsg_struct, JSG leaves out the
// optional field a C++ struct leaves empty, so a done read without a value
// has no `value`.
function userReadResult<T>(value: T, done: false): { value: T; done: false };
function userReadResult<T>(
  value: T | undefined,
  done: true
): { value: T | undefined; done: true };
function userReadResult<T>(
  value: T | undefined,
  done: boolean
): ReadableStreamReadResult<T>;
function userReadResult<T>(
  value: T | undefined,
  done: boolean
): ReadableStreamReadResult<T> {
  if (done && value === undefined && cppCompat && !fastJsgStruct) {
    return { done } as ReadableStreamReadResult<T>;
  }
  return { value, done } as ReadableStreamReadResult<T>;
}

function toUserReadResult<T>(
  result: ReadableStreamReadResult<T>
): ReadableStreamReadResult<T> {
  return userReadResult(result.value, result.done);
}

let assertIsReadableStreamDefaultReader: <R>(
  self: ReadableStreamDefaultReader<R>
) => void;

// Under legacyInstanceProperties, the reader's own `closed`.
let defaultReaderOwnProperties: PropertyDescriptorMap | undefined = undefined;

class ReadableStreamDefaultReader<
  R,
> implements ReadableStreamDefaultReaderType<R> {
  #base: ReadableStreamReaderBase<R>;

  static {
    assertIsReadableStreamDefaultReader = function <R>(
      self: ReadableStreamDefaultReader<R>
    ): void {
      if (!isActualObject(self) || !(#base in self))
        throw new TypeError('Illegal invocation');
    };

    // Wire getReaderBase for the first reader type. The BYOB and draining
    // readers chain onto this in their own static blocks. It accepts a
    // reader of any of the three classes, so each reader's public members
    // check their own class first.
    const defaultGetBase = <R>(reader: object) => {
      return (reader as ReadableStreamDefaultReader<R>).#base;
    };
    getReaderBase = defaultGetBase;
  }

  constructor(stream: ReadableStream<R>) {
    markUncloneable(this);
    if (defaultReaderOwnProperties !== undefined) {
      ObjectDefineProperties(this, defaultReaderOwnProperties);
    }
    this.#base = new ReadableStreamReaderBase();
    if (isReadableStreamLocked(stream)) {
      throw new TypeError(readerLocked);
    }
    setReadableStreamReader(
      stream,
      this as unknown as ReadableStreamReaderType<R>
    );
    initializeReadableStreamGenericReader(stream, this.#base);
  }

  get closed(): Promise<void> {
    // cpp-compat (RB-U6): C++ throws for a foreign `this`.
    if (cppCompat) assertIsReadableStreamDefaultReader(this);
    try {
      assertIsReadableStreamDefaultReader(this);
      return getGenericReaderClosedPromise(this);
    } catch (e) {
      return PromiseReject(e);
    }
  }

  cancel(reason: unknown = undefined): Promise<void> {
    // cpp-compat (RB-U6): C++ throws for a foreign `this`.
    if (cppCompat) assertIsReadableStreamDefaultReader(this);
    try {
      assertIsReadableStreamDefaultReader(this);
      return cancelReadableStreamGenericReader(this, reason);
    } catch (e) {
      return PromiseReject(e);
    }
  }

  read(): Promise<ReadableStreamReadResult<R>> {
    // cpp-compat (RB-U6): C++ throws for a foreign `this`.
    if (cppCompat) assertIsReadableStreamDefaultReader(this);
    try {
      assertIsReadableStreamDefaultReader(this);
      const stream = getReaderStream<R>(this);
      if (stream === undefined) {
        return PromiseReject(new TypeError(readerReleased));
      }
      return defaultReaderRead<R>(this, stream);
    } catch (e) {
      return PromiseReject(e);
    }
  }

  releaseLock(): void {
    assertIsReadableStreamDefaultReader(this);
    if (cppCompat) checkCppReleaseLock(this); // cpp-compat (RB-29)
    readableStreamReaderGenericRelease(this);
  }
}

let assertIsReadableStreamBYOBReader: (self: ReadableStreamBYOBReader) => void;

// Under legacyInstanceProperties, the reader's own `closed`.
let byobReaderOwnProperties: PropertyDescriptorMap | undefined = undefined;

class ReadableStreamBYOBReader implements ReadableStreamBYOBReaderType {
  #base: ReadableStreamReaderBase<ArrayBufferView>;

  static {
    assertIsReadableStreamBYOBReader = function (
      self: ReadableStreamBYOBReader
    ): void {
      if (!isActualObject(self) || !(#base in self))
        throw new TypeError('Illegal invocation');
    };

    const prev = getReaderBase;
    getReaderBase = <R>(reader: object) => {
      if (#base in reader) {
        return reader.#base as unknown as ReadableStreamReaderBase<R>;
      }
      return prev<R>(reader);
    };
  }

  constructor(stream: ReadableStream<ArrayBufferView>) {
    markUncloneable(this);
    if (byobReaderOwnProperties !== undefined) {
      ObjectDefineProperties(this, byobReaderOwnProperties);
    }
    this.#base = new ReadableStreamReaderBase();
    if (isReadableStreamLocked(stream)) {
      throw new TypeError(readerLocked);
    }
    const controller = getReadableStreamController(stream);
    // The byte-CAPABLE gate (see isByteCapableController): queued byte
    // controllers and ALL native controllers pass (native sources are
    // byte-capable by definition). Using the queued-only brand here would
    // wrongly reject getReader({mode:'byob'}) on a native stream. A stream
    // with no controller passes too, as in C++: it is a shell of a closed or
    // errored stream (makeShell), which #read settles without one; the
    // other kind, a handed-off husk, is locked. A closed or errored stream
    // that still has a default controller is refused, as the spec has it.
    // cpp-compat (RB-37): C++ accepts it; #read settles it before it uses
    // the consumer.
    if (
      controller !== undefined &&
      !isByteCapableController(controller) &&
      !(cppCompat && getReadableStreamGetState(stream) !== 'readable')
    ) {
      throw new TypeError(byobReaderNeedsByteStream);
    }
    setReadableStreamReader(
      stream,
      this as unknown as ReadableStreamReaderType<ArrayBufferView>
    );
    initializeReadableStreamGenericReader(stream, this.#base);
  }

  get closed(): Promise<void> {
    // cpp-compat (RB-U6): C++ throws for a foreign `this`.
    if (cppCompat) assertIsReadableStreamBYOBReader(this);
    try {
      assertIsReadableStreamBYOBReader(this);
      return getGenericReaderClosedPromise(this);
    } catch (e) {
      return PromiseReject(e);
    }
  }

  cancel(reason: unknown = undefined): Promise<void> {
    // cpp-compat (RB-U6): C++ throws for a foreign `this`.
    if (cppCompat) assertIsReadableStreamBYOBReader(this);
    try {
      assertIsReadableStreamBYOBReader(this);
      return cancelReadableStreamGenericReader(this, reason);
    } catch (e) {
      return PromiseReject(e);
    }
  }

  read<T extends ArrayBufferView>(
    view: T,
    options: ReadableStreamBYOBReaderReadOptions = kNullProtoObject as ReadableStreamBYOBReaderReadOptions
  ): Promise<ReadableStreamReadResult<T>> {
    // cpp-compat (RB-U6): C++ throws for a foreign `this`.
    if (cppCompat) assertIsReadableStreamBYOBReader(this);
    try {
      assertIsReadableStreamBYOBReader(this);
      return this.#read(view, options, true);
    } catch (e) {
      // A foreign `this`: the brand check throws, and promise-returning
      // operations reject (WebIDL).
      return PromiseReject(e);
    }
  }

  // The read body; readAtLeast() must not dispatch through the
  // user-patchable prototype's read(). Throws synchronously for what the
  // spec rejects before the read is submitted (both callers turn a throw
  // into a rejection). Otherwise returns the promise the descriptor settles:
  // with a plain { value, done } in the call that answers the read, after
  // the drain-then-close check, as in defaultReaderRead. `mayReadInPlace`
  // is false for readAtLeast(), which transfers the buffer in every worker,
  // as in C++ (see byobReadsInPlace).
  #read<T extends ArrayBufferView>(
    view: T,
    options: ReadableStreamBYOBReaderReadOptions,
    mayReadInPlace: boolean
  ): Promise<ReadableStreamReadResult<T>> {
    // --- Argument conversion (WebIDL): both arguments convert before the
    // steps read the view, whose buffer the min getter may detach or
    // shrink. The dictionary reads min once.
    if (!isArrayBufferView(view)) {
      throw new TypeError(readViewNotView);
    }
    options = toDictionary(
      options,
      byobReadOptionsNotObject
    ) as ReadableStreamBYOBReaderReadOptions;
    const minMember = options.min;
    let min = 1;
    if (minMember !== undefined) {
      // WebIDL's [EnforceRange], and C++'s conversion, drop the fraction.
      min = MathTrunc(+minMember);
      if (!NumberIsFinite(min) || min < 0) {
        throw new TypeError('options.min must be a non-negative integer');
      }
    }
    // --- View validation (spec read(view, options) steps 1-3) ---
    const info = getNonEmptyUnsharedViewInfo(
      view,
      readViewNotView,
      readViewShared,
      readViewEmpty
    );
    // --- min validation (steps 4-6). min is in ELEMENTS for typed arrays
    // (bytes for DataView, where info.length === byteLength). NO clamping:
    // out-of-range is an error, not a request to do less.
    if (min === 0) {
      throw new TypeError(readMinZero);
    }
    if (min > info.length) {
      // cpp-compat (RB-11): C++'s TypeError.
      if (cppCompat) checkCppReadMinimum(min, info);
      throw new RangeError(
        'options.min must not exceed the length of the view'
      );
    }
    const stream = getReaderStream(this);
    if (stream === undefined) {
      throw new TypeError(readerReleased);
    }
    if (isReadableStreamPendingClosure(stream)) {
      throw pendingClosureError();
    }
    setReadableStreamDisturbed(stream);
    if (getReadableStreamGetState(stream) === 'errored') {
      throw getReadableStreamStoredError(stream);
    }
    const controller = getReadableStreamController(stream);
    // cpp-compat (RB-28): C++ reads one of its internal streams as bytes.
    const byteRead = cppCompat && readableStreamIsCppInternal(stream);
    const readInfo = byteRead ? byteViewInfo(info) : info;
    // cpp-compat (ID-16, CP-14): as for a default read (see
    // defaultReaderRead), one pending read at a time.
    if (
      byteRead &&
      getReadableStreamConsumer(stream)?.hasReadsForReader(this) === true
    ) {
      throw new TypeError(kSinglePendingRead);
    }
    const inPlace = mayReadInPlace && byobReadsInPlace(stream);
    // Transfer the buffer regardless of state (spec step), unless the read
    // leaves it with the caller.
    const transferred = inPlace
      ? info.buffer
      : transferBuffer(
          info.buffer,
          readViewNotDetachable,
          transferPullIntoBuffer
        );
    if (getReadableStreamGetState(stream) === 'closed') {
      // Closed or cancelled alike: a zero-length view over the transferred
      // buffer (spec ReadableByteStreamControllerPullInto "closed" branch),
      // or over the caller's, which an in-place read leaves with it.
      const emptyView = new readInfo.viewCtor(
        transferred,
        readInfo.byteOffset,
        0
      );
      const value = byteRead ? cppInternalEndValue(emptyView) : emptyView;
      return PromiseResolve(userReadResult(value as T, true));
    }
    // What the read fills: the transferred buffer, or a temporary of the
    // view's length that deliverInPlace() copies into the caller's buffer.
    const buffer = inPlace ? new ArrayBuffer(info.byteLength) : transferred;
    // BACKEND-BLIND: the byte-consumer interface covers both backends; the
    // cast is justified by the byte-capable reader gate in the constructor,
    // which lets in a stream with no controller only when it is closed or
    // errored, as settled above.
    const consumer = getReadableStreamConsumer(
      stream
    ) as unknown as ByteStreamConsumerType;
    const withResolvers = PromiseWithResolvers() as PromiseWithResolversType<
      ReadableStreamReadResult<ArrayBufferView>
    >;
    const toUser = (result: ReadableStreamReadResult<ArrayBufferView>) => {
      const user = inPlace
        ? deliverInPlace(readInfo, result)
        : toUserReadResult(result);
      if (byteRead && user.done) {
        return userReadResult(cppInternalEndValue(user.value), true);
      }
      return user;
    };
    const answer = (result: ReadableStreamReadResult<ArrayBufferView>) => {
      withResolvers.resolve(toUser(result));
    };
    // Set while readBYOB() runs: a result it hands over then is one answered
    // from the queue, and the spec (PullInto, HandleQueueDrain) pulls before
    // it runs the chunk steps, so it is held until after the pull below. A
    // later result (an enqueue(), a respond(), a close) settles at once, as
    // the spec fulfills the read before that call pulls. Without
    // spec_compliant_streams it settles a microtask later instead, after
    // that call's pull, as C++'s promise does: its `then` lookup follows the
    // pull.
    let submitting = true;
    let answeredFromQueue:
      ReadableStreamReadResult<ArrayBufferView> | undefined;
    const resolve = (result: ReadableStreamReadResult<ArrayBufferView>) => {
      if (cppCompat && descriptor.settledAtEndOfData) {
        // cpp-compat (RB-27): a read the end of the data settles fulfills
        // at once, ahead of `closed`, as C++'s does: no pull follows it.
        // The cursor has already waited a microtask (see
        // reproduceCppReads).
        answer(result);
        if (controller !== undefined) {
          controllerMaybeCloseStream(controller, stream);
        }
        return;
      }
      // Drain-then-close (spec HandleQueueDrain): a BYOB fill that consumed
      // the last queued bytes with close requested must transition the
      // stream - without this, the NEXT read(view) would pend forever (BYOB
      // descriptors are not auto-committed at the sentinel).
      if (controller !== undefined) {
        controllerMaybeCloseStream(controller, stream);
      }
      if (submitting) {
        answeredFromQueue = result;
        return;
      }
      if (cppCompat) {
        // cpp-compat (RB-34)
        const userResult = toUser(result);
        queueReaction(() => {
          withResolvers.resolve(userResult);
        });
        return;
      }
      answer(result);
    };
    // A later rejection waits as long, so the reads keep their order.
    const reject = (reason: unknown): void => {
      if (cppCompat && !submitting) {
        queueReaction(() => {
          withResolvers.reject(reason);
        });
        return;
      }
      withResolvers.reject(reason);
    };
    const descriptor: PullIntoDescriptor = {
      buffer,
      bufferByteLength: ArrayBufferPrototypeByteLengthGet(buffer),
      byteOffset: inPlace ? 0 : info.byteOffset,
      byteLength: info.byteLength,
      bytesFilled: 0,
      minimumFill: min * info.elementSize,
      elementSize: readInfo.elementSize,
      viewCtor: readInfo.viewCtor,
      readerType: 'byob',
      settledAtEndOfData: false,
      byobRequestSpent: false,
      promise: withResolvers.promise,
      resolve,
      reject,
      reader: this,
    };
    consumer.readBYOB(descriptor);
    submitting = false;
    // Without spec_compliant_streams, no pull for a read the queue answered,
    // as in readBufferedSync.
    // cpp-compat (RB-3)
    const pulls = !cppCompat || answeredFromQueue === undefined;
    if (controller !== undefined && pulls) controllerPullIfNeeded(controller);
    if (answeredFromQueue !== undefined) answer(answeredFromQueue);
    return withResolvers.promise as unknown as Promise<
      ReadableStreamReadResult<T>
    >;
  }

  readAtLeast<T extends ArrayBufferView>(
    minElements: number,
    view: T
  ): Promise<ReadableStreamReadResult<T>> {
    // cpp-compat (RB-U6): C++ throws for a foreign `this`.
    if (cppCompat) assertIsReadableStreamBYOBReader(this);
    try {
      assertIsReadableStreamBYOBReader(this);
      if (cppCompat) {
        // cpp-compat (ID-18): C++'s reader converts the minimum as a jsg
        // int and checks it against the view before the read.
        const min = convertJsgInt(minElements);
        checkCppReadMinimum(
          min,
          getNonEmptyUnsharedViewInfo(
            view,
            readAtLeastViewNotView,
            readViewShared,
            readViewEmpty
          )
        );
        return this.#read(view, { min }, false);
      }
      return this.#read(view, { min: minElements }, false);
    } catch (e) {
      return PromiseReject(e);
    }
  }

  releaseLock(): void {
    assertIsReadableStreamBYOBReader(this);
    if (cppCompat) checkCppReleaseLock(this); // cpp-compat (RB-29)
    readableStreamReaderGenericRelease(this);
  }
}

// Stream-level state transitions shared by the controllers and (in later
// phases) the read paths. Defined as plain functions - they only use the
// static-block-exported accessors, which are assigned at class-definition
// time, strictly before any of this can run.
//
// Each transition has two steps. The first moves a readable stream to its
// final state and drops the interop error hook: the hook fires only from
// 'readable', so once the state is terminal it can never run, and keeping
// it would retain the transform pair for as long as this half lives (the
// ClearAlgorithms discipline of the controllers, applied to the stream's
// own slot). The second settles what the move owes: the reader's closed
// promise and the Node.js interop closed promise. Settling can run user
// code (a warning about a promise settled from another request runs a
// patched Error.prototype.name setter), so code that ends several streams
// at once moves all of them before it settles any: user code that runs
// then finds every one of them in its final state.
function readableStreamMarkClosed<R>(stream: ReadableStream<R>): boolean {
  if (getReadableStreamGetState(stream) !== 'readable') return false;
  setReadableStreamState(stream, 'closed');
  setReadableStreamInteropErrorHook(stream, undefined);
  return true;
}

function readableStreamMarkErrored<R>(
  stream: ReadableStream<R>,
  e: unknown
): boolean {
  if (getReadableStreamGetState(stream) !== 'readable') return false;
  setReadableStreamState(stream, 'errored');
  setReadableStreamStoredError(stream, e);
  setReadableStreamInteropErrorHook(stream, undefined);
  return true;
}

// The second step, for a stream that one of the first steps has moved.
function readableStreamSettleEnded<R>(stream: ReadableStream<R>): void {
  const reader = getReadableStreamReader(stream);
  if (reader !== undefined) {
    if (getReadableStreamGetState(stream) === 'closed') {
      resolveGenericReaderPromise(reader);
    } else {
      rejectGenericReaderPromise(reader, getReadableStreamStoredError(stream));
    }
  }
  settleReadableStreamClosedPromise(stream);
}

function readableStreamClose<R>(stream: ReadableStream<R>): void {
  if (readableStreamMarkClosed(stream)) readableStreamSettleEnded(stream);
}

function readableStreamError<R>(stream: ReadableStream<R>, e: unknown): void {
  if (readableStreamMarkErrored(stream, e)) readableStreamSettleEnded(stream);
}

// Metadata snapshot of an ArrayBufferView, captured at a trust boundary.
// All reads go through captured prototype getters - view.buffer et al. are
// patchable accessors, and view.constructor is user-controllable.
interface ViewInfo {
  buffer: ArrayBuffer;
  byteOffset: number;
  byteLength: number;
  elementSize: number; // BYTES_PER_ELEMENT; 1 for DataView
  length: number; // element count; byteLength for DataView
  // The view's REAL constructor, resolved from the internal type slot via
  // the primordials name->ctor map (DataView capture for DataViews).
  viewCtor: new (
    buffer: ArrayBuffer,
    byteOffset: number,
    length: number
  ) => ArrayBufferView;
}

// A view's ViewInfo at the byte-stream trust boundaries (read(view),
// enqueue(), respondWithNewView()), after WebIDL's ArrayBufferView
// conversion, without [AllowShared], so a value that is not a view, or a
// view backed by a SharedArrayBuffer, throws. notViewMessage and
// sharedMessage are the caller's messages for a value that is not a view
// and for a SharedArrayBuffer-backed view. Every
// ArrayBufferView is either a typed array (identified via the internal
// [[TypedArrayName]] slot) or a DataView.
function getUnsharedViewInfo(
  view: unknown,
  notViewMessage: string,
  sharedMessage: string
): ViewInfo {
  if (!isArrayBufferView(view)) {
    throw new TypeError(notViewMessage);
  }
  let info: ViewInfo;
  const name = TypedArrayPrototypeGetSymbolToStringTag(view);
  if (name !== undefined) {
    const viewCtor = TypedArrayCtorByName[name];
    info = {
      buffer: TypedArrayPrototypeGetBuffer(view),
      byteOffset: TypedArrayPrototypeGetByteOffset(view),
      byteLength: TypedArrayPrototypeGetByteLength(view),
      // BYTES_PER_ELEMENT is a non-writable, non-configurable own property
      // of the captured constructor - safe to read.
      elementSize: viewCtor.BYTES_PER_ELEMENT,
      length: TypedArrayPrototypeGetLength(view),
      viewCtor,
    };
  } else {
    const dataView = view as DataView;
    const byteLength = DataViewPrototypeGetByteLength(dataView);
    info = {
      buffer: DataViewPrototypeGetBuffer(dataView),
      byteOffset: DataViewPrototypeGetByteOffset(dataView),
      byteLength,
      elementSize: 1,
      length: byteLength,
      viewCtor: DataView,
    };
  }
  if (isSharedArrayBuffer(info.buffer)) {
    throw new TypeError(sharedMessage);
  }
  return info;
}

// getUnsharedViewInfo() for a view that must hold bytes (spec read(view)
// steps 1-3, enqueue() steps 1-2): a zero-length view throws. The spec
// also checks that the view's buffer is neither zero-length nor detached,
// because a view's [[ByteLength]] slot keeps its value once the buffer is
// detached. Here the byteLength getters read 0 for a detached or
// out-of-bounds typed array (a DataView's throw), and a view that holds
// bytes lies within its buffer, so those checks cannot fail. emptyMessage
// is the caller's message for a view with no bytes.
function getNonEmptyUnsharedViewInfo(
  view: unknown,
  notViewMessage: string,
  sharedMessage: string,
  emptyMessage: string
): ViewInfo {
  const info = getUnsharedViewInfo(view, notViewMessage, sharedMessage);
  if (info.byteLength === 0) {
    throw new TypeError(emptyMessage);
  }
  return info;
}

// cpp-compat (RB-11, ID-18): C++'s check of a read's minimum, in elements,
// against the view. It refuses 0, then a minimum that exceeds the view's
// byte length when compared as an unsigned 64-bit integer, so that a
// negative one shows sign-extended, and then one whose bytes exceed it.
function checkCppReadMinimum(min: number, info: ViewInfo): void {
  if (min === 0) {
    throw new TypeError(readMinZero);
  }
  const byteLength = info.byteLength;
  let atLeast: number | bigint = min;
  if (min < 0) {
    atLeast = BigInt(min) + 2n ** 64n;
  } else if (min <= byteLength) {
    atLeast = min * info.elementSize;
  }
  if (min < 0 || atLeast > byteLength) {
    throw new TypeError(
      `Minimum bytes to read (${atLeast}) exceeds size of buffer ` +
        `(${byteLength}).`
    );
  }
}

// Transfers buffer with `transfer`, which detaches it, as the spec's
// TransferArrayBuffer does. A buffer that cannot be detached, such as a
// WebAssembly.Memory's, throws V8's TypeError. cpp-compat (RB-18): C++
// throws its own text for one, notDetachableMessage.
function transferBuffer(
  buffer: ArrayBuffer,
  notDetachableMessage: string,
  transfer: (buffer: ArrayBuffer) => ArrayBuffer
): ArrayBuffer {
  if (!cppCompat) return transfer(buffer);
  try {
    return transfer(buffer);
  } catch {
    throw new TypeError(notDetachableMessage);
  }
}

// A byte view of the same bytes as `info`'s: how C++ reads one of its
// internal streams (RB-28), into a Uint8Array whatever the view's type.
function byteViewInfo(info: ViewInfo): ViewInfo {
  return {
    buffer: info.buffer,
    byteOffset: info.byteOffset,
    byteLength: info.byteLength,
    elementSize: 1,
    length: info.byteLength,
    viewCtor: Uint8Array,
  };
}

// The value of a done read(view) of one of C++'s internal streams (RB-48):
// its empty view only with internal_stream_byob_return_view.
function cppInternalEndValue<T>(view: T): T | undefined {
  return byobReturnView ? view : undefined;
}

// C++ refuses to release the reader of one of its internal streams while a
// read of it is pending.
function checkCppReleaseLock(reader: object): void {
  const stream = getReaderStream(reader);
  if (stream === undefined || !readableStreamIsCppInternal(stream)) return;
  if (getReadableStreamConsumer(stream)?.hasReadsForReader(reader) === true) {
    throw new TypeError(
      'Cannot call releaseLock() on a reader with outstanding read promises.'
    );
  }
}

// Whether a BYOB read() leaves the caller's buffer attached, filling a
// temporary whose bytes deliverInPlace() copies into it when the read
// completes, rather than transferring it. C++ reads in place in a worker
// without streams_byob_reader_detaches_buffer, from its internal streams
// only (readableStreamIsCppInternal), closed ones included;
// readAtLeast(), and every other stream, transfer the buffer.
function byobReadsInPlace<R>(stream: ReadableStream<R>): boolean {
  return !byobDetachesBuffer && readableStreamIsCppInternal(stream);
}

// C++'s warnings for an in-place read whose buffer the caller detached or
// shrank while the read was pending.
const kInPlaceDetachedWarning =
  'A buffer that was being used for a read operation on a ReadableStream ' +
  'was detached while the read was pending. The read completed with a ' +
  'zero-length buffer and the data that was read is lost. Avoid detaching ' +
  'buffers that are being used for active read operations on streams, or ' +
  'use the streams_byob_reader_detaches_buffer compatibility flag, to ' +
  'prevent this from happening.';
const kInPlaceShrunkWarning =
  'A buffer that was being used for a read operation on a ReadableStream ' +
  'was resized smaller while the read was pending. The read completed ' +
  'with a truncated buffer containing only the bytes that fit within the ' +
  'new size. Avoid resizing buffers that are being used for active read ' +
  'operations on streams, or use the streams_byob_reader_detaches_buffer ' +
  'compatibility flag, to prevent this from happening.';

// The user's result of an in-place read (byobReadsInPlace) of the view
// `info` describes, from the read's result over its temporary: the bytes
// read, copied into the caller's buffer, and a view of them there. As in
// C++, a caller that detached the buffer while the read was pending gets a
// zero-length view over a fresh buffer, and one that shrank it the bytes
// that still fit, in whole elements here; either loses the rest, with a
// warning.
function deliverInPlace(
  info: ViewInfo,
  result: ReadableStreamReadResult<ArrayBufferView>
): ReadableStreamReadResult<ArrayBufferView> {
  const { value, done } = result;
  // A cancel answers with no view.
  if (value === undefined) return toUserReadResult(result);
  const read = getUnsharedViewInfo(
    value,
    'value must be an ArrayBufferView',
    'value must not be backed by a SharedArrayBuffer'
  );
  const { buffer, elementSize, viewCtor } = info;
  let byteOffset = info.byteOffset;
  let amount = read.byteLength;
  if (ArrayBufferPrototypeDetachedGet(buffer)) {
    if (amount > 0) logWarningOnce(kInPlaceDetachedWarning);
    return {
      value: new viewCtor(new ArrayBuffer(0), 0, 0),
      done,
    } as ReadableStreamReadResult<ArrayBufferView>;
  }
  const liveLength = ArrayBufferPrototypeByteLengthGet(buffer);
  if (byteOffset > liveLength || amount > liveLength - byteOffset) {
    if (amount > 0) logWarningOnce(kInPlaceShrunkWarning);
    if (byteOffset >= liveLength) {
      // The view's offset is past the buffer's end now.
      byteOffset = 0;
      amount = 0;
    } else {
      amount = liveLength - byteOffset;
      amount -= amount % elementSize;
    }
  }
  TypedArrayPrototypeSet(
    new Uint8Array(buffer, byteOffset, amount),
    new Uint8Array(read.buffer, read.byteOffset, amount)
  );
  return {
    value: new viewCtor(buffer, byteOffset, amount / elementSize),
    done,
  } as ReadableStreamReadResult<ArrayBufferView>;
}

// What an internal source's pull returns instead of a promise (see
// internalsForTransform): it completed synchronously, or it is parked until
// the source calls pullSettled.
const kPullDone: unique symbol = Symbol('pullDone');
const kPullParked: unique symbol = Symbol('pullParked');
type PullResult = Promise<void> | typeof kPullDone | typeof kPullParked;

// A queued controller's underlying source and the pull and cancel hooks the
// ReadableStream constructor read off it: the spec's pull and cancel
// algorithms (CreateAlgorithmFromUnderlyingMethod) as data, which
// pullSource() and cancelSource() call. ClearAlgorithms drops the record,
// and with it the only path from the controller to the source. Closures
// over the source would not reliably release it: V8 may keep a closure it
// is optimizing alive, and with it the closure's context, after the
// stream has dropped it. A source with neither hook has no record (see
// makeSourceHooks), so a stream does not keep a source that has only
// start(). Made per stream, so a record class (see nullPrototypeRecord).
class SourceHooks {
  // The hooks' receiver.
  declare underlyingSource: unknown;
  // What pull() is called with: the owning controller.
  declare controller: unknown;
  declare pull: ((controller: never) => unknown) | undefined;
  declare cancel: ((reason: unknown) => unknown) | undefined;
  constructor(
    underlyingSource: unknown,
    controller: unknown,
    pull: ((controller: never) => unknown) | undefined,
    cancel: ((reason: unknown) => unknown) | undefined
  ) {
    this.underlyingSource = underlyingSource;
    this.controller = controller;
    this.pull = pull;
    this.cancel = cancel;
  }
}
nullPrototypeRecord(SourceHooks);

function makeSourceHooks(
  underlyingSource: unknown,
  controller: unknown,
  pull: SourceHooks['pull'],
  cancel: SourceHooks['cancel']
): SourceHooks | undefined {
  if (pull === undefined && cancel === undefined) return undefined;
  return new SourceHooks(underlyingSource, controller, pull, cancel);
}

// Spec PromiseCall on a source hook: a sync throw becomes a rejection, and
// a missing hook resolves.
function pullSource(hooks: SourceHooks | undefined): PullResult {
  if (hooks?.pull === undefined) return PromiseResolve();
  try {
    const result: unknown = FunctionPrototypeCall(
      hooks.pull,
      hooks.underlyingSource,
      hooks.controller
    );
    if (result === kPullDone || result === kPullParked) return result;
    return PromiseResolve(result) as Promise<void>;
  } catch (e) {
    return PromiseReject(e);
  }
}

function cancelSource(
  hooks: SourceHooks | undefined,
  reason: unknown
): Promise<void> {
  if (hooks?.cancel === undefined) return PromiseResolve();
  try {
    return PromiseResolve(
      FunctionPrototypeCall(hooks.cancel, hooks.underlyingSource, reason)
    ) as Promise<void>;
  } catch (e) {
    return PromiseReject(e);
  }
}

// The state both queued controllers keep, and the steps they share: the
// queue, the source's algorithms, starting and pulling, closing, erroring
// and cancelling the source, and the queued tee's consumers leaving (see
// THE QUEUED TEE MODEL in webstreams/AGENTS.md). Each controller owns one
// and keeps what is its own: enqueue(), close()'s checks and, for bytes,
// the BYOB request.
class QueuedControllerCore<T, R> {
  #stream: ReadableStream<R>;
  #queue: StreamQueueType<T, R>;
  // Algorithms are cleared on close-complete, error, and cancel, per spec
  // ClearAlgorithms, and flag-off at close() (see requestClose). Only a
  // default controller sizes its chunks.
  #sizeAlgorithm: ((chunk: R) => number) | undefined;
  #sourceHooks: SourceHooks | undefined;
  #started: boolean = false;
  #pulling: boolean = false;
  #pullAgain: boolean = false;
  // See readUnanswered.
  #tracksUnansweredReads: boolean = false;
  #readUnanswered: boolean = false;
  #closeRequested: boolean = false;
  #cancelPromise: Promise<void> | undefined;
  // The source has reached its end: errored, cancelled, or closed with
  // every consumer drained (the spec's "stream is no longer readable",
  // which gates error()). Tracked here rather than read off #stream: once
  // that stream is teed away its state follows the source's own events
  // (see maybeCloseStream), while what the branches have yet to drain
  // after a close is this controller's business.
  #done: boolean = false;
  // Consumers that left the queue (see controllerConsumerLeaving) while
  // others remained: their reasons, for the composite the last one to leave
  // hands the source, and the promise their cancel() returned, settled with
  // the source's cancel or with undefined once the source has closed or
  // errored on its own.
  #departedReasons: unknown[] = [];
  #pendingCancel: PromiseWithResolversType<void> | undefined;
  // See controllerIsCppInternal.
  #cppInternal: boolean = false;
  // See markIdentitySource.
  #identitySource: boolean = false;
  // See markTeed.
  #teed: boolean = false;
  // The owning controller's own end-of-life steps (the byte controller's
  // byobRequest and released head), called where they belong among the
  // core's, with whether the source errored. Never called when the source
  // ends with every consumer drained: the spec keeps a byobRequest valid
  // then, for respond(0).
  #onEnd: ((errored: boolean) => void) | undefined;

  constructor(
    stream: ReadableStream<R>,
    highWaterMark: number,
    sourceHooks: SourceHooks | undefined,
    sizeAlgorithm: ((chunk: R) => number) | undefined,
    onEnd?: (errored: boolean) => void
  ) {
    this.#stream = stream;
    this.#sourceHooks = sourceHooks;
    this.#sizeAlgorithm = sizeAlgorithm;
    this.#onEnd = onEnd;
    this.#queue = new StreamQueue(highWaterMark, () => {
      // No consumer remains (see StreamQueue#noConsumers). If the last one
      // left, cancelled or errored alone, it has already ended the source
      // (cancelSteps, consumerErrored), which ran these steps. If it was
      // collected, release the source rather than cancel it: GC timing
      // must not run the user's cancel callback. The size algorithm stays,
      // so enqueue() sizes chunks as before; the queue drops them.
      this.#sourceHooks = undefined;
      this.#onEnd?.(false);
    }) as StreamQueueType<T, R>;
  }

  get stream(): ReadableStream<R> {
    return this.#stream;
  }

  get queue(): StreamQueueType<T, R> {
    return this.#queue;
  }

  get sizeAlgorithm(): ((chunk: R) => number) | undefined {
    return this.#sizeAlgorithm;
  }

  get cppInternal(): boolean {
    return this.#cppInternal;
  }

  markCppInternal(): void {
    this.#cppInternal = true;
  }

  get identitySource(): boolean {
    return this.#identitySource;
  }

  // cpp-compat (ID-15): an identity or FixedLengthStream readable. Its tee
  // branches share the core, so they carry the mark too. C++ refuses to
  // pipe one into an identity writable (see pipeToInternal).
  markIdentitySource(): void {
    this.#identitySource = true;
  }

  // tee() forked the queue's consumer, so its consumers are tee branches
  // from now on. C++'s internal streams treat them differently (see
  // consumerLeaving): a detached copy's cancel still cancels the source.
  // So does a standard stream's length (getReadableStreamExpectedLength).
  markTeed(): void {
    this.#teed = true;
  }

  get teed(): boolean {
    return this.#teed;
  }

  get desiredSize(): number | null {
    // null when ERRORED, 0 when CLOSED, computed while readable - including
    // while close-requested-but-still-draining (spec GetDesiredSize).
    switch (getReadableStreamGetState(this.#stream)) {
      case 'errored':
        return null;
      case 'closed':
        return 0;
      default:
        // cpp-compat (RS-18, RB-23): C++'s close() closes the controller
        // at once, chunks still queued or not.
        if (cppCompat && this.#closeRequested) return 0;
        return this.#queue.desiredSize;
    }
  }

  // Runs the source's start(): pulling starts once its result settles, and
  // a rejection errors the stream.
  start(
    startFn: Function | undefined,
    underlyingSource: unknown,
    controller: unknown
  ): void {
    const starting = runStartAlgorithm(startFn, underlyingSource, controller);
    if (starting === undefined) {
      // cpp-compat (RB-U1): there is no start(), so the stream starts now.
      this.#started = true;
      this.callPullIfNeeded();
      return;
    }
    PromisePrototypeThen(
      starting,
      () => {
        this.#started = true;
        this.callPullIfNeeded();
      },
      (e: unknown) => {
        this.error(e);
      }
    );
  }

  canCloseOrEnqueue(): boolean {
    // #cancelPromise marks a cancelled source: CancelSteps cleared its
    // algorithms, whatever state its stream reports.
    return (
      !this.#closeRequested &&
      this.#cancelPromise === undefined &&
      getReadableStreamGetState(this.#stream) === 'readable'
    );
  }

  // close(), once the controller's checks have passed.
  requestClose(): void {
    this.#closeRequested = true;
    // cpp-compat (RS-18): C++'s close() of a JavaScript source clears the
    // algorithms at once, so a cancel() while chunks are still queued does
    // not reach the source's cancel().
    if (cppCompat && !this.#cppInternal) this.#clearAlgorithms();
    this.#queue.close(); // pushes the sentinel; notifies all cursors
    // If the stream's own cursor has already drained to the sentinel, the
    // stream closes immediately; otherwise the read paths complete the
    // transition when the cursor reaches the sentinel (drain-then-close).
    this.maybeCloseStream();
  }

  // Internal callers error through here: the prototype's error() is
  // user-patchable.
  //
  // cpp-compat (RS-18, RB-23): C++'s close() closes the controller at once
  // and for good, so an error after it, from error() or a failed pull, is
  // ignored, and the chunks still queued drain to a clean close.
  error(reason: unknown): void {
    if (cppCompat && this.#closeRequested) return;
    this.errorEvenIfClosing(reason);
  }

  // error(), also after close(): for a fractional fill found at the close
  // sentinel, which errors the stream in both modes.
  errorEvenIfClosing(reason: unknown): void {
    if (this.#done) return;
    this.#done = true;
    this.#onEnd?.(true);
    this.#clearAlgorithms();
    // Every consumer stream (the tee branches, through the cursors' weak
    // owner refs, with no strong retention of branches) and the source's
    // own stream error before any settles; see readableStreamMarkClosed.
    // The own stream, which has no cursor once teed away, settles first: in
    // the spec, the source's stream errors before its tee errors the
    // branches.
    //
    // A consumer that a requested close has closed stays closed: a tee
    // branch that drained before its siblings. maybeCloseStream closes
    // every drained consumer before anything it does runs user code, so a
    // callback that re-enters this error() finds them closed. Its cursor
    // goes in `drained`, so that its pending reads resolve done rather than
    // reject: a BYOB read there waits for the deferred end-of-data
    // settlement (ByteStreamCursor), which would find the queue errored.
    const moved: ReadableStream<R>[] = [];
    const drained: QueueCursorType<T, R>[] = [];
    if (
      getReadableStreamConsumer(this.#stream) === undefined &&
      readableStreamMarkErrored(this.#stream, reason)
    ) {
      ArrayPrototypePush(moved, this.#stream);
    }
    const owners = this.#queue.getLiveOwners();
    for (let i = 0; i < owners.length; i++) {
      const owner = owners[i] as ReadableStream<R>;
      if (readableStreamMarkErrored(owner, reason)) {
        ArrayPrototypePush(moved, owner);
        continue;
      }
      const cursor = getReadableStreamConsumer(owner) as
        QueueCursorType<T, R> | undefined;
      if (
        cursor !== undefined &&
        getReadableStreamGetState(owner) === 'closed' &&
        this.#isDrained(cursor)
      ) {
        ArrayPrototypePush(drained, cursor);
      }
    }
    // Every stream settles before its pending reads do: reader.closed
    // settles first (spec ReadableStreamClose, ReadableStreamError).
    for (let i = 0; i < moved.length; i++) {
      readableStreamSettleEnded(moved[i] as ReadableStream<R>);
    }
    for (let i = 0; i < drained.length; i++) {
      (drained[i] as QueueCursorType<T, R>).settleReadsAtClose();
    }
    this.#queue.error(reason); // rejects pending reads, drops buffered data
    // The source settled on its own: consumers that had left are owed
    // undefined (spec ReadableStreamTee step 14.c.ii).
    this.#pendingCancel?.resolve();
  }

  maybeCloseStream(readBy?: ReadableStream<unknown>): void {
    if (!this.#closeRequested) return;
    // A read moves only its own stream's cursor: unless that cursor has
    // drained, no consumer has, and the walk below would change nothing.
    if (readBy !== undefined) {
      const cursor = getReadableStreamConsumer(readBy) as
        QueueCursorType<T, R> | undefined;
      if (cursor !== undefined && !this.#isDrained(cursor)) return;
    }
    // A stream whose cursor has reached the close sentinel transitions to
    // 'closed'; one with buffered data before the sentinel stays 'readable'
    // until drained (drain-then-close on subsequent reads).
    //
    // The source's own stream. With a cursor it is the queue's only
    // consumer (tee and detach take its cursor away) and drains to the
    // sentinel like any; without one it consumes nothing, so there is
    // nothing to drain and it closes now. The source's own events close it
    // - close requested here, cancelled in cancelSteps, errored in error()
    // - never the branches' progress (the queued tee model, AGENTS.md).
    // Its closing does not end the source: that is #done, below, once
    // every consumer has drained.
    //
    // Every stream to close is chosen, and the source ended if every
    // consumer has drained, before any closes, and every one closes before
    // any settles (see readableStreamMarkClosed): an error() that runs then
    // finds the source ended, or each drained consumer closed. The source's
    // own stream settles first: in the spec, it closes before its tee
    // closes the branches.
    const closing: ReadableStream<R>[] = [this.#stream];
    let ended = true;
    const parentCursor = getReadableStreamConsumer(this.#stream) as
      QueueCursorType<T, R> | undefined;
    if (parentCursor !== undefined) {
      if (!this.#isDrained(parentCursor)) return;
    } else {
      // Check every live consumer stream (the tee branches).
      const owners = this.#queue.getLiveOwners();
      for (let i = 0; i < owners.length; i++) {
        const owner = owners[i] as ReadableStream<R>;
        const cursor = getReadableStreamConsumer(owner) as
          QueueCursorType<T, R> | undefined;
        if (cursor === undefined) continue;
        if (this.#isDrained(cursor)) {
          ArrayPrototypePush(closing, owner);
        } else {
          ended = false;
        }
      }
    }
    if (ended) {
      this.#done = true;
      this.#clearAlgorithms();
    }
    const moved: ReadableStream<R>[] = [];
    for (let i = 0; i < closing.length; i++) {
      const stream = closing[i] as ReadableStream<R>;
      if (readableStreamMarkClosed(stream)) ArrayPrototypePush(moved, stream);
    }
    for (let i = 0; i < moved.length; i++) {
      const stream = moved[i] as ReadableStream<R>;
      const cursor = getReadableStreamConsumer(stream) as
        QueueCursorType<T, R> | undefined;
      if (cursor?.settlesCloseLate === true) {
        // cpp-compat (RB-27): after the reads the close answered.
        queueReaction(() => {
          readableStreamSettleEnded(stream);
        });
        continue;
      }
      readableStreamSettleEnded(stream);
    }
    // Every remaining consumer has closed: the source will never be
    // cancelled, and consumers that had left are owed undefined (spec
    // ReadableStreamTee step 14.b.v).
    if (ended) this.#pendingCancel?.resolve();
  }

  // A consumer leaves the queue; see controllerConsumerLeaving. Decided
  // BEFORE the cursor's removal (QueueCursor.cancelStream): removing it
  // first would make the leaving consumer look like it was not the last
  // (parking the cancel in #pendingCancel with nobody left to settle it)
  // and fire the all-cursors-gone hook, which clears the cancel algorithm
  // before cancelSteps could run it.
  consumerLeaving(reason: unknown, isLastConsumer: boolean): Promise<void> {
    if (cppCompat) return this.#consumerLeavingAsCpp(reason, isLastConsumer);
    const reasons = this.#departedReasons;
    ArrayPrototypePush(reasons, reason);
    if (isLastConsumer) {
      // The composite reason is built only for a cancel algorithm to
      // receive: no other code can observe it, and an AggregateError's
      // stack trace is costly.
      const composite =
        reasons.length > 1 &&
        this.#sourceHooks?.cancel !== undefined &&
        this.#cancelPromise === undefined;
      return this.cancelSteps(
        composite ? makeCompositeCancelReason(reasons) : reason
      );
    }
    this.#pendingCancel ??=
      PromiseWithResolvers() as PromiseWithResolversType<void>;
    return this.#pendingCancel.promise;
  }

  // cpp-compat (RS-11, RB-14, ID-13, ID-14, CP-U7): in C++, a tee branch
  // that leaves while another remains settles its cancel() at once, and the
  // last to leave cancels the source with its own reason, not an
  // AggregateError of every branch's. An internal stream's last branch
  // does not cancel it at all: C++'s tee branches ignore a cancel, so the
  // source is only released, and a later write parks for good.
  #consumerLeavingAsCpp(
    reason: unknown,
    isLastConsumer: boolean
  ): Promise<void> {
    if (!isLastConsumer || (this.#teed && this.#cppInternal)) {
      return PromiseResolve();
    }
    return this.cancelSteps(reason);
  }

  // A consumer errors alone; see controllerConsumerErrored. Decided before
  // the cursor's removal, as consumerLeaving is.
  consumerErrored(reason: unknown, isLastConsumer: boolean): Promise<void> {
    if (!this.#closeRequested) {
      return this.consumerLeaving(reason, isLastConsumer);
    }
    if (isLastConsumer) {
      // As in maybeCloseStream once every consumer has drained; with no
      // consumer left, the controller's own steps run too (see #onEnd).
      this.#done = true;
      this.#onEnd?.(false);
      this.#clearAlgorithms();
      this.#pendingCancel?.resolve();
    }
    return PromiseResolve();
  }

  callPullIfNeeded(): void {
    if (!this.#shouldCallPull()) return;
    this.#pull();
  }

  // cpp-compat (HR-1): C++'s forcePullIfNeeded, which its draining reads
  // use: a pull whatever the queue's desired size. One asked for while a
  // pull is in flight runs once that pull settles, and then only if a pull
  // is needed.
  callForcePull(): void {
    if (!this.#started || !this.canCloseOrEnqueue()) return;
    this.#pull();
  }

  #pull(): void {
    if (
      this.#tracksUnansweredReads &&
      this.#queue.someLiveCursor((cursor) => cursor.hasPendingRead)
    ) {
      this.#readUnanswered = true;
    }
    if (this.#pulling) {
      this.#pullAgain = true;
      return;
    }
    this.#pulling = true;
    const result = pullSource(this.#sourceHooks);
    if (result === kPullParked) return;
    if (result === kPullDone) {
      this.pullSettled();
      return;
    }
    PromisePrototypeThen(
      result,
      () => {
        this.pullSettled();
      },
      (e: unknown) => {
        this.error(e);
      }
    );
  }

  // With spec_compliant_streams, whether the source has been pulled for a
  // read and has delivered nothing since. The byte controller offers a
  // byobRequest until then, even if the read has gone: in the spec, the
  // read a tee makes of its source stays pending when the branch it was for
  // is released or cancelled. The controller says when it is answered
  // (markReadAnswered): by a delivery, or by the source's end. Always false
  // unless the controller asked for it with trackUnansweredReads.
  get readUnanswered(): boolean {
    return this.#readUnanswered;
  }

  trackUnansweredReads(): void {
    this.#tracksUnansweredReads = true;
  }

  markReadAnswered(): void {
    this.#readUnanswered = false;
  }

  // The pull in flight has completed.
  pullSettled(): void {
    this.#pulling = false;
    if (this.#pullAgain) {
      this.#pullAgain = false;
      this.callPullIfNeeded();
    }
  }

  // Cancel the underlying source (spec CancelSteps). Idempotent and cached.
  // Reached through consumerLeaving once the last consumer has left the
  // queue - an explicit stream/branch cancel, or a branch errored through
  // the Node.js interop hook. The all-cursors-gone hook never comes here:
  // for consumers that were collected, it only releases the source (see
  // the constructor).
  cancelSteps(reason: unknown): Promise<void> {
    if (this.#cancelPromise !== undefined) return this.#cancelPromise;
    this.#done = true;
    // The source's own stream, if teed away, closes with this cancel, as
    // readableStreamCancel closes an un-teed stream before its cancel
    // steps; being locked, nothing else can reach it.
    if (getReadableStreamConsumer(this.#stream) === undefined) {
      readableStreamClose(this.#stream);
    }
    this.#onEnd?.(false);
    const sourceHooks = this.#sourceHooks;
    this.#clearAlgorithms();
    this.#cancelPromise = cancelSource(sourceHooks, reason);
    // Consumers that left earlier were promised the source's cancel.
    this.#pendingCancel?.resolve(this.#cancelPromise);
    return this.#cancelPromise;
  }

  // A consumer has drained once its cursor reaches the close sentinel,
  // unless a pending read holds part of an element: the close errors that
  // consumer instead, when its cursor sees the close. maybeCloseStream can
  // run before then, while queue.close() is still notifying the cursors (a
  // branch the close errors alone runs it as it leaves); closing such a
  // consumer then would leave its read pending for good, its error finding
  // the stream closed.
  #isDrained(cursor: QueueCursorType<T, R>): boolean {
    return (
      this.#queue.getEntry(cursor.position) === CLOSE_SENTINEL &&
      !cursor.hasFractionalFill
    );
  }

  #shouldCallPull(): boolean {
    if (!this.#started) return false;
    if (!this.canCloseOrEnqueue()) return false;
    // The pending-read clause is what keeps a fast consumer from starving
    // when the queue is at the high water mark: a consumer that reads
    // faster than the HWM drains must still trigger pulls. With every
    // consumer collected there is nobody to pull for.
    return this.#queue.wantsPull();
  }

  #clearAlgorithms(): void {
    this.#sourceHooks = undefined;
    this.#sizeAlgorithm = undefined;
  }
}

let assertIsReadableStreamDefaultController: <R>(
  self: ReadableStreamDefaultController<R>
) => void;

class ReadableStreamDefaultController<
  R = unknown,
> implements ReadableStreamDefaultControllerType<R> {
  #stream: ReadableStream<R>;
  #core: QueuedControllerCore<R, R>;
  // The non-standard expectedLength the source declared (undefined =
  // unknown): the TOTAL bytes the stream will deliver, from which the C++
  // bridge derives a body's Content-Length. Chunks need not be bytes, so
  // the controller does not enforce it; body consumption does.
  #expectedLength: bigint | undefined;

  static {
    assertIsReadableStreamDefaultController = function <R>(
      self: ReadableStreamDefaultController<R>
    ): void {
      if (!isActualObject(self) || !(#core in self))
        throw new TypeError('Illegal invocation');
    };

    // BACKEND-DISPATCH: the chained controller helpers (one of the five
    // sanctioned dispatch points). Each backend wraps the previous
    // implementation behind its own brand check - private-brand `in` for
    // the queued controllers, NEVER instanceof: these classes end up on
    // the global, so Symbol.hasInstance on them is user-reachable. Both
    // queued controllers share one arm per helper, below, through
    // queuedCoreOf, which the byte controller chains in its static block;
    // the native controller's wrap is joined at the bottom of this module
    // (its brand predicate crosses the module fence from native.ts).
    queuedCoreOf = (controller) =>
      #core in controller
        ? (controller as ReadableStreamDefaultController).#core
        : undefined;

    controllerPullIfNeeded = (controller) => {
      queuedCoreOf(controller)?.callPullIfNeeded();
    };

    controllerForcePull = (controller) => {
      const core = queuedCoreOf(controller);
      if (core === undefined) {
        controllerPullIfNeeded(controller);
      } else {
        core.callForcePull();
      }
    };

    // The byte and native arms of this chain report their own cached
    // values.
    getControllerExpectedLength = (controller) =>
      (controller as ReadableStreamDefaultController).#expectedLength;

    defaultControllerCanCloseOrEnqueue = (controller) =>
      controller.#core.canCloseOrEnqueue();

    controllerCancelSteps = (controller, reason) =>
      queuedCoreOf(controller)?.cancelSteps(reason) ?? PromiseResolve();

    controllerMaybeCloseStream = (controller, readBy) => {
      queuedCoreOf(controller)?.maybeCloseStream(readBy);
    };

    controllerMarkTeed = (controller) => {
      queuedCoreOf(controller)?.markTeed();
    };

    controllerConsumerLeaving = (controller, reason, isLastConsumer) =>
      queuedCoreOf(controller)?.consumerLeaving(reason, isLastConsumer) ??
      PromiseResolve();

    controllerConsumerErrored = (controller, reason, isLastConsumer) =>
      queuedCoreOf(controller)?.consumerErrored(reason, isLastConsumer) ??
      PromiseResolve();

    controllerStream = (controller) => queuedCoreOf(controller)?.stream;

    controllerError = (controller, reason) => {
      queuedCoreOf(controller)?.error(reason);
    };

    // Nothing to do for either queued controller. A default controller has
    // no byobRequest; the byte controller keeps its own (spec: releaseLock
    // does not invalidate the byobRequest; the head pull-into descriptor
    // stays with readerType 'none', and a later respond() enqueues its
    // bytes for the next reader). The native arm, chained at the bottom of
    // this module, drops the native controller's cached byobRequest.
    controllerOnReaderRelease = (_controller) => {};
  }

  constructor(
    privateSymbol: symbol,
    stream: ReadableStream<R>,
    // The hooks' receiver, and its members as the ReadableStream
    // constructor converted them.
    underlyingSource: UnderlyingDefaultSource<R>,
    sourceDict: UnderlyingSourceDict<R, UnderlyingDefaultSource<R>>,
    sizeAlgorithm: (chunk: R) => number,
    highWaterMark: number
  ) {
    markUncloneable(this);
    assertPrivateSymbol(privateSymbol);
    this.#stream = stream;

    const {
      cancel: cancelFn,
      expectedLength,
      pull: pullFn,
      start: startFn,
    } = sourceDict;
    this.#expectedLength = expectedLength;
    // Strategy already extracted by caller (WebIDL conversion order).
    const core = new QueuedControllerCore<R, R>(
      stream,
      highWaterMark,
      makeSourceHooks(underlyingSource, this, pullFn, cancelFn),
      sizeAlgorithm
    );
    this.#core = core;

    // --- The stream's own cursor ---
    const cursor = new QueueCursor(core.queue, stream) as QueueCursorType<R, R>;
    setReadableStreamConsumer(stream, cursor);

    // --- Start ---
    // Per spec, start is invoked synchronously and a sync throw propagates
    // out of the ReadableStream constructor (see runStartAlgorithm for C++).
    core.start(startFn, underlyingSource, this);
  }

  get desiredSize(): number | null {
    assertIsReadableStreamDefaultController(this);
    return this.#core.desiredSize;
  }

  enqueue(chunk: R = undefined as R): void {
    assertIsReadableStreamDefaultController(this);
    const core = this.#core;
    if (!core.canCloseOrEnqueue()) {
      throw new TypeError(defaultControllerEnqueueClosed);
    }
    if (cppCompat) {
      this.#enqueueAsCpp(core, chunk);
      return;
    }
    // Spec step 3: if the stream has a default reader with pending read
    // requests, fulfill the first one directly - no size() call, no queue.
    // This must be checked BEFORE size() to avoid reentrant reads from
    // inside size() being fulfilled eagerly by the queue notification.
    const cursor = getReadableStreamConsumer(this.#stream) as
      QueueCursorType<R, R> | undefined;
    if (
      cursor !== undefined &&
      cursor.hasPendingRead &&
      isReadableStreamLocked(this.#stream)
    ) {
      cursor.fulfillFirstPendingRead(chunk);
      core.callPullIfNeeded();
      return;
    }
    // Snapshot pending-read state before size(). Reads added reentrantly
    // from inside size() must NOT be auto-filled by this enqueue's queue
    // notification - the spec's EnqueueValueWithSize just stores the
    // chunk; the reentrant reads wait for the next enqueue to fulfill
    // them via the direct path (step 3 above).
    const hadPendingRead = cursor !== undefined && cursor.hasPendingRead;
    let size: number;
    try {
      // assert: sizeAlgorithm is set (canCloseOrEnqueue guard above
      // rejects after clearAlgorithms)
      const sizeAlgorithm = core.sizeAlgorithm as (chunk: R) => number;
      size = +sizeAlgorithm(chunk as R);
      // Spec EnqueueValueWithSize: NaN, negative, and +Infinity sizes are
      // RangeErrors.
      if (NumberIsNaN(size) || size < 0 || size === Infinity) {
        throw new RangeError('Invalid chunk size');
      }
    } catch (e) {
      // A throwing size() (or invalid size) errors the stream AND
      // propagates to the caller (spec enqueue error steps).
      core.error(e);
      throw e;
    }
    // Suppress cursor notification when reads were added reentrantly
    // during size(). The chunk goes into the queue (updating the size
    // accounting) but pending reads are left unfilled until the next
    // enqueue triggers the direct-fulfillment path (step 3).
    const notify = hadPendingRead || !cursor?.hasPendingRead;
    core.queue.enqueue({ value: chunk as R, size }, notify);
    core.callPullIfNeeded();
  }

  // cpp-compat (RS-8, RS-9, RS-10, RS-14, RS-30): C++'s enqueue() calls
  // size() first, even with a read waiting, and converts its result as a
  // uint64, so a fractional size truncates. A throw or a failed conversion
  // errors the stream, and enqueue() returns. The chunk is queued only if
  // the stream can still take it, since size() may have closed or errored
  // it, and a read made inside size() takes it.
  #enqueueAsCpp(core: QueuedControllerCore<R, R>, chunk: R): void {
    let size: number;
    try {
      // assert: sizeAlgorithm is set (canCloseOrEnqueue was true)
      const sizeAlgorithm = core.sizeAlgorithm as (chunk: R) => unknown;
      size = Number(convertJsgUint64(sizeAlgorithm(chunk)));
    } catch (e) {
      core.error(e);
      return;
    }
    if (!core.canCloseOrEnqueue()) return;
    // A waiting read takes the chunk directly, as it would from the queue.
    const stream = this.#stream;
    const cursor = getReadableStreamConsumer(stream) as
      QueueCursorType<R, R> | undefined;
    if (
      cursor !== undefined &&
      cursor.hasPendingRead &&
      isReadableStreamLocked(stream)
    ) {
      cursor.fulfillFirstPendingRead(chunk);
    } else {
      core.queue.enqueue({ value: chunk, size }, true);
    }
    core.callPullIfNeeded();
  }

  close(): void {
    assertIsReadableStreamDefaultController(this);
    if (!this.#core.canCloseOrEnqueue()) {
      throw new TypeError(defaultControllerCloseClosed);
    }
    this.#core.requestClose();
  }

  error(reason: unknown = undefined): void {
    assertIsReadableStreamDefaultController(this);
    this.#core.error(reason);
  }
}

// Cross-class accessors for the BYOB request/controller pairing, assigned
// in the respective static blocks. The request methods delegate to the byte
// controller (assigned later in module evaluation - only ever called at
// runtime, after all classes are defined).
let initializeByobRequest: (
  request: ReadableStreamBYOBRequest,
  controller: ReadableByteStreamController,
  view: Uint8Array,
  atLeast: number
) => void;
let invalidateByobRequestObject: (
  request: ReadableStreamBYOBRequest,
  keepView: boolean
) => void;
let byteControllerRespond: (
  controller: ReadableByteStreamController,
  bytesWritten: number
) => void;
let byteControllerRespondWithNewView: (
  controller: ReadableByteStreamController,
  info: ViewInfo
) => void;
// The queued byte controller's autoAllocateChunkSize; undefined for any
// other controller.
let getByteControllerAutoAllocateChunkSize: (
  controller: AnyReadableController
) => number | undefined;
// tee() and detach are about to replace the cursor `from`; `wasSole` when
// it was the queue's only cursor.
let byteControllerOnFork: (
  controller: ReadableByteStreamController,
  from: ByteStreamCursorType,
  wasSole: boolean
) => void;

let assertIsReadableStreamBYOBRequest: (
  self: ReadableStreamBYOBRequest
) => void;

class ReadableStreamBYOBRequest implements ReadableStreamBYOBRequestType {
  // All null once invalidated. Per spec, EVERY respond()/
  // respondWithNewView()/enqueue() invalidates the outstanding request;
  // the next byobRequest access mints a fresh one over the remainder.
  #controller: ReadableByteStreamController | null = null;
  #view: Uint8Array | null = null;
  #atLeast: number | null = null;

  static {
    assertIsReadableStreamBYOBRequest = function (
      self: ReadableStreamBYOBRequest
    ): void {
      if (!isActualObject(self) || !(#view in self))
        throw new TypeError('Illegal invocation');
    };

    initializeByobRequest = (request, controller, view, atLeast) => {
      request.#controller = controller;
      request.#view = view;
      request.#atLeast = atLeast;
    };

    invalidateByobRequestObject = (request, keepView) => {
      request.#controller = null;
      if (!keepView) request.#view = null;
      request.#atLeast = null;
    };
  }

  constructor(privateSymbol: symbol) {
    markUncloneable(this);
    assertPrivateSymbol(privateSymbol);
  }

  get view(): Uint8Array | null {
    assertIsReadableStreamBYOBRequest(this);
    return this.#view;
  }

  // Non-standard workerd extension (compat parity with the existing
  // implementation's getAtLeast): the minimum number of BYTES (never
  // elements) the source must still deliver before the outstanding read
  // is satisfied - i.e., the head descriptor's remaining minimum
  // (minimumFill - bytesFilled), captured at mint. The capture stays
  // fresh because every fill path (respond/respondWithNewView/enqueue)
  // invalidates this request and the next access mints a new one. For a
  // min-less read(view) this equals the view's element size, matching the
  // old implementation's max(elementSize, atLeast) floor. null once
  // invalidated, mirroring the old kj::Maybe behavior.
  get atLeast(): number | null {
    assertIsReadableStreamBYOBRequest(this);
    return this.#atLeast;
  }

  respond(bytesWritten: number): void {
    assertIsReadableStreamBYOBRequest(this);
    if (this.#controller === null) {
      throw new TypeError(byobRequestInvalidated);
    }
    byteControllerRespond(this.#controller, bytesWritten);
  }

  respondWithNewView(view: ArrayBufferView): void {
    assertIsReadableStreamBYOBRequest(this);
    // WebIDL converts the view before the method steps run.
    // cpp-compat (RB-41): C++ takes a BufferSource, and an ArrayBuffer as
    // a view over the whole buffer.
    if (cppCompat && isArrayBuffer(view)) view = new Uint8Array(view);
    const info = getUnsharedViewInfo(view, newViewNotView, newViewShared);
    if (this.#controller === null) {
      throw new TypeError(byobRequestInvalidated);
    }
    // Spec step 2: detached buffers are TypeError, not RangeError.
    if (ArrayBufferPrototypeDetachedGet(info.buffer)) {
      throw new TypeError("The view's buffer has been detached");
    }
    byteControllerRespondWithNewView(this.#controller, info);
  }
}

let assertIsReadableByteStreamController: (
  self: ReadableByteStreamController
) => void;

// The buffer sizes of C++'s default reads of a byte source that sets no
// autoAllocateChunkSize: its default autoAllocateChunkSize, and its read
// size with streams_no_default_auto_allocate_chunk_size.
const kCppDefaultAutoAllocateChunkSize = 4096;
const kCppDefaultReadSize = 16384;

class ReadableByteStreamController implements ReadableByteStreamControllerType {
  #stream: ReadableStream<Uint8Array>;
  #core: QueuedControllerCore<ByteQueueEntry, Uint8Array>;
  #autoAllocateChunkSize: number | undefined;
  // The non-standard exact-total byte contract (undefined = unknown).
  // The source must deliver exactly this many bytes over its lifetime
  // (via enqueue AND byobRequest responds combined): overflow at
  // delivery and underflow at close() are RangeError violations.
  // Consumer-initiated cancel is exempt.
  #expectedLength: bigint | undefined;
  #bytesDelivered: bigint = 0n;
  #byobRequest: ReadableStreamBYOBRequest | null = null;
  // A released reader's head pull-into, taken over from the sole cursor at
  // tee()/detach so that a byobRequest held across the fork keeps working
  // (spec: the controller's head, untouched by the fork). The forked
  // cursors hold copies of its filled bytes (adoptReleasedBytes). While it
  // is set, byobRequest is over it, and respond() enqueues its bytes, old
  // and new, for every cursor, dropping their copies. enqueue(), error(),
  // cancel and a closed-state respond(0) discard it.
  #releasedHead: PullIntoDescriptor | undefined;
  // Whether #releasedHead came from a cursor whose fractional fill at close
  // errors the whole stream (the source's own, or its successor after a
  // detach), so that close() checks it as it does such a cursor's head.
  // Taken from a tee branch's cursor, it is that branch's read: the forked
  // cursors' copies of it error their branches alone.
  #releasedHeadErrorsStream: boolean = false;
  // The buffer under a byobRequest that belongs to no single read: made when
  // the source looks at byobRequest and #sharedRequest finds one is due,
  // which it is for the reads of tee branches. It holds no bytes: any
  // response is enqueued for every cursor, so it outlives the read it was
  // made for. enqueue(), error(), cancel and a closed-state respond(0)
  // discard it. Never set together with #releasedHead.
  #sharedPullInto: PullIntoBuffer | undefined;
  // The read(view) that #sharedPullInto was made for, if any.
  #sharedPullIntoRead: PullIntoDescriptor | undefined;

  static {
    isByteStreamController = (value: unknown) => {
      return isActualObject(value) && #core in value;
    };

    // Enqueues several chunks, in order, notifying the consumers once after
    // the last, so a pending BYOB read on any cursor fills across all of
    // them before it is answered (a per-chunk notify would answer it with
    // the first). Only for internal sources (the identity streams), whose
    // chunks are non-empty views over fixed-length buffers that they copied
    // and hand over: no other code holds the buffers, so they are queued
    // as they are, without enqueue()'s validation and transfer. Each chunk
    // is accounted as by enqueue().
    byteControllerEnqueueBatch = (controller, chunks) => {
      if (!controller.#core.canCloseOrEnqueue()) {
        throw new TypeError(
          'Cannot enqueue a chunk into a stream that is closed or closing'
        );
      }
      const last = chunks.length - 1;
      for (let i = 0; i <= last; i++) {
        const chunk = chunks[i] as Uint8Array;
        controller.#enqueueEntry(
          {
            buffer: TypedArrayPrototypeGetBuffer(chunk) as ArrayBuffer,
            byteOffset: TypedArrayPrototypeGetByteOffset(chunk) as number,
            byteLength: TypedArrayPrototypeGetByteLength(chunk) as number,
          },
          i === last
        );
      }
    };

    byteControllerSetConsumptionHook = (controller, hook) => {
      controller.#core.queue.setConsumptionHook(hook);
    };
    controllerIsCppInternal = (controller) =>
      #core in controller && controller.#core.cppInternal;
    byteControllerMarkCppInternal = (controller) => {
      controller.#core.markCppInternal();
      // C++'s internal streams keep the spec's reads.
      controller.#core.queue.forEachLiveCursor((cursor) => {
        (cursor as unknown as ByteStreamCursorType).reproduceCppReads(0);
      });
    };
    byteControllerPullSettled = (controller) => {
      controller.#core.pullSettled();
    };
    // The read that a pull is serving: the first live cursor with a read
    // waiting and nothing queued to answer it.
    byteControllerPullingByobRead = (controller) => {
      let read: PullIntoDescriptor | undefined;
      let found = false;
      controller.#core.queue.forEachLiveCursor((cursor) => {
        if (found || !cursor.hasPendingRead || cursor.remainingSize !== 0) {
          return;
        }
        found = true;
        read = (cursor as unknown as ByteStreamCursorType).nextByobRead;
      });
      return read;
    };
    controllerLengthLeft = (controller, consumer) => {
      if (!(#core in controller)) return undefined;
      const expected = controller.#expectedLength;
      if (expected === undefined) return undefined;
      const unread =
        consumer === undefined
          ? 0
          : (consumer as unknown as ByteStreamCursorType).remainingSize;
      return expected - controller.#bytesDelivered + BigInt(unread);
    };

    assertIsReadableByteStreamController = function (
      self: ReadableByteStreamController
    ): void {
      if (!isByteStreamController(self))
        throw new TypeError('Illegal invocation');
    };

    // Chain queuedCoreOf, which the default controller's static block
    // (run earlier in module evaluation) assigned for its own class. The
    // two classes' #core private names are distinct brands, so the `in`
    // checks discriminate correctly.
    const prevQueuedCoreOf = queuedCoreOf;
    queuedCoreOf = (controller) =>
      #core in controller
        ? (controller.#core as QueuedControllerCore<unknown, unknown>)
        : prevQueuedCoreOf(controller);

    byteControllerRespond = (controller, bytesWritten) => {
      controller.#respond(bytesWritten);
    };

    byteControllerRespondWithNewView = (controller, info) => {
      controller.#respondWithNewView(info);
    };

    getByteControllerAutoAllocateChunkSize = (controller) => {
      return #core in controller
        ? controller.#autoAllocateChunkSize
        : undefined;
    };

    byteControllerOnFork = (controller, from, wasSole) => {
      // The controller's own buffer serves the forked cursors as it did
      // `from`.
      if (controller.#sharedPullInto !== undefined) return;
      // Fork needs an unlocked stream, so a head here is a released one.
      const head = from.headPullInto;
      if (
        wasSole &&
        head !== undefined &&
        controller.#releasedHead === undefined
      ) {
        controller.#releasedHead = head;
        controller.#releasedHeadErrorsStream =
          from.errorStreamCallback !== errorTeeBranchFromCursor;
        return;
      }
      // A request over `from`'s head would outlive it.
      if (controller.#releasedHead === undefined) {
        controller.#invalidateByobRequest();
      }
    };

    const prevExpectedLength = getControllerExpectedLength;
    getControllerExpectedLength = (controller) => {
      if (#core in controller) {
        return (controller as ReadableByteStreamController).#expectedLength;
      }
      return prevExpectedLength(controller);
    };
  }

  constructor(
    privateSymbol: symbol,
    stream: ReadableStream<Uint8Array>,
    // The hooks' receiver, and its members as the ReadableStream
    // constructor converted them.
    underlyingSource: UnderlyingByteSource,
    sourceDict: UnderlyingSourceDict<Uint8Array, UnderlyingByteSource>,
    highWaterMark: number
  ) {
    markUncloneable(this);
    assertPrivateSymbol(privateSymbol);
    this.#stream = stream;

    const {
      autoAllocateChunkSize,
      cancel: cancelFn,
      expectedLength,
      pull: pullFn,
      start: startFn,
    } = sourceDict;
    // The conversion accepts zero; the spec's setup step rejects it, after
    // the highWaterMark. cpp-compat (RB-2): C++'s int conversion lets a
    // negative value through to this check, which refuses it too.
    if (
      autoAllocateChunkSize === 0 ||
      (cppCompat &&
        autoAllocateChunkSize !== undefined &&
        autoAllocateChunkSize < 0)
    ) {
      throw new TypeError(autoAllocateChunkSizeZero);
    }
    this.#autoAllocateChunkSize = autoAllocateChunkSize;
    // Non-standard extension: the TOTAL bytes this source promises to
    // produce, from which the C++ bridge derives a body's Content-Length.
    // This controller enforces the contract at enqueue/respond (overflow)
    // and close() (underflow); see #enforcedExpectedLength.
    this.#expectedLength = expectedLength;

    // Strategy already extracted by caller (WebIDL conversion order).
    const core = new QueuedControllerCore<ByteQueueEntry, Uint8Array>(
      stream,
      highWaterMark,
      makeSourceHooks(underlyingSource, this, pullFn, cancelFn),
      undefined,
      (errored) => {
        // The source has ended other than drained: the request is retired,
        // and none is minted over the released head again. cpp-compat
        // (RB-25): C++'s error() keeps the request, over its view; it then
        // takes only respond(0) (see #respondKeptAfterError).
        if (!(cppCompat && errored)) this.#invalidateByobRequest();
        this.#releasedHead = undefined;
        this.#dropSharedPullInto();
        this.#core.markReadAnswered();
      }
    );
    this.#core = core;
    // Only #sharedRequest asks, and only for such a source.
    if (!cppCompat && autoAllocateChunkSize !== undefined) {
      core.trackUnansweredReads();
    }

    // --- The stream's own (byte) cursor ---
    const cursor = new ByteStreamCursor(core.queue, stream);
    // Wire up the fractional-element-at-close error callback so the
    // cursor can error the stream when a BYOB read lands at the close
    // sentinel with a non-element-aligned partial fill.
    cursor.errorStreamCallback = (e: unknown) => {
      this.#core.errorEvenIfClosing(e);
    };
    // cpp-compat (RB-17, RB-20, RB-22, RB-31, RB-32, RB-43, RB-U8): the
    // stream reads as C++'s standard byte streams do (C++'s internal
    // streams, marked later, keep the spec's reads). A default read fills
    // a buffer of C++'s allocation: autoAllocateChunkSize, else 4096 bytes,
    // or 16 KiB with streams_no_default_auto_allocate_chunk_size. The
    // source gets a byobRequest for the read except in that last case (see
    // #sharedRequest).
    if (cppCompat) {
      cursor.reproduceCppReads(
        autoAllocateChunkSize ??
          (noAutoAllocateChunkSize
            ? kCppDefaultReadSize
            : kCppDefaultAutoAllocateChunkSize)
      );
    }
    setReadableStreamConsumer(stream, cursor);

    // --- Start (a sync throw propagates out of the ReadableStream ctor,
    // except as runStartAlgorithm says) ---
    core.start(startFn, underlyingSource, this);
  }

  get desiredSize(): number | null {
    assertIsReadableByteStreamController(this);
    return this.#core.desiredSize;
  }

  get byobRequest(): ReadableStreamBYOBRequestType | null {
    assertIsReadableByteStreamController(this);
    // With spec_compliant_streams, a source that sets no
    // autoAllocateChunkSize never finds a request once its stream is teed,
    // whatever reads the branches and however many are left: it sees every
    // read of a branch as a default read, and must enqueue(). This is
    // deliberate. The spec offers a request for a branch's read(view), over
    // that read's own buffer, which the shared queue cannot do. A request
    // the source took before the tee can still be answered.
    if (
      !cppCompat &&
      this.#autoAllocateChunkSize === undefined &&
      this.#core.teed
    ) {
      return null;
    }
    if (this.#byobRequest === null) {
      // cpp-compat (RB-U5): after close(), C++ keeps only a request
      // already made. Under pedantic_wpt, C++'s close() makes the request
      // for a pending read(view), so it stays available, as in the spec.
      if (cppCompat && !pedanticWpt && !this.#core.canCloseOrEnqueue()) {
        return null;
      }
      const released = this.#releasedHead;
      if (released !== undefined) {
        const request = new ReadableStreamBYOBRequest(kPrivateSymbol);
        initializeByobRequest(
          request,
          this,
          unfilledView(released),
          released.minimumFill - released.bytesFilled
        );
        this.#byobRequest = request;
        return request;
      }
      // Zero-copy is only unambiguous with exactly one consumer, and only
      // when it has a head pull-into descriptor (from a BYOB read, or
      // auto-allocated for a default read when autoAllocateChunkSize is
      // set). Otherwise the request, if one is due, is over a buffer of the
      // controller's own. The request object is cached for identity until
      // invalidated.
      const cursor = this.#core.queue.singleCursor as
        ByteStreamCursorType | undefined;
      const view = cursor?.pendingPullIntoView;
      const head = cursor?.headPullInto;
      if (view === undefined || head === undefined) {
        return this.#sharedRequest();
      }
      if (head.byobRequestSpent) return null; // cpp-compat (RB-21)
      const request = new ReadableStreamBYOBRequest(kPrivateSymbol);
      // atLeast = the head descriptor's remaining minimum, in bytes. The
      // head is unfulfilled by construction (a fulfilled descriptor is
      // shifted before any request could be minted), so this is >= 1.
      initializeByobRequest(
        request,
        this,
        view,
        head.minimumFill - head.bytesFilled
      );
      this.#byobRequest = request;
    }
    return this.#byobRequest;
  }

  // The size of the buffer that a default read's byobRequest is over, or
  // undefined if it gets none.
  get #allocatedRequestSize(): number | undefined {
    // cpp-compat (RB-5): C++ allocates 4096 bytes for a source that sets no
    // autoAllocateChunkSize, unless
    // streams_no_default_auto_allocate_chunk_size.
    return (
      this.#autoAllocateChunkSize ??
      (cppCompat && !noAutoAllocateChunkSize
        ? kCppDefaultAutoAllocateChunkSize
        : undefined)
    );
  }

  // The cursor whose read has waited the longest, of those whose read
  // #sharedRequest can be for.
  #cursorAwaitingRequest(): ByteStreamCursorType | undefined {
    let first: ByteStreamCursorType | undefined;
    this.#core.queue.forEachLiveCursor((c) => {
      const cursor = c as unknown as ByteStreamCursorType;
      if (!cursor.hasPendingRead) return;
      if (cppCompat) {
        const read: PullIntoDescriptor | undefined = cursor.nextPullInto;
        const none =
          read === undefined
            ? // cpp-compat (RB-5): C++'s pump's reads get no request.
              this.#allocatedRequestSize === undefined ||
              cursor.nextPendingRead?.forPump === true
            : read.byobRequestSpent; // cpp-compat (RB-21)
        if (none) return;
      }
      if (first === undefined || cursor.waitingSince < first.waitingSince) {
        first = cursor;
      }
    });
    return first;
  }

  // A request over a buffer of the controller's own (#sharedPullInto), or
  // null if none is due. One is due for a waiting read: over a default
  // read's buffer, or a read(view)'s unfilled bytes, which the buffer here
  // is a copy of. With spec_compliant_streams, only a source that sets
  // autoAllocateChunkSize gets one here (see byobRequest), and it stays due
  // until the source answers, if the read has gone or the source has closed
  // (for its respond(0)). cpp-compat (RB-5, RB-47): any source gets one, as
  // in C++, while the read waits.
  #sharedRequest(): ReadableStreamBYOBRequest | null {
    // Internal sources take the reads of tee branches as they come (see
    // byteControllerPullingByobRead).
    if (this.#core.cppInternal) return null;
    let size = this.#allocatedRequestSize;
    if (!cppCompat && size === undefined) return null;
    const cursor = this.#cursorAwaitingRequest();
    if (cursor === undefined && !this.#core.readUnanswered) return null;
    const read: PullIntoDescriptor | undefined = cursor?.nextPullInto;
    let buffer: ArrayBuffer | undefined;
    if (read !== undefined) {
      size = read.byteLength - read.bytesFilled;
      if (read.readerType === 'byob') {
        buffer = cloneArrayBuffer(
          read.buffer,
          read.byteOffset + read.bytesFilled,
          size
        );
      }
    }
    if (size === undefined) return null;
    const atLeast =
      read === undefined ? 1 : read.minimumFill - read.bytesFilled;
    const shared: PullIntoBuffer = {
      buffer: buffer ?? new ArrayBuffer(size),
      bufferByteLength: size,
      byteOffset: 0,
      byteLength: size,
      bytesFilled: 0,
      minimumFill: 1,
      elementSize: 1,
      viewCtor: Uint8Array,
      settledAtEndOfData: false,
      byobRequestSpent: false,
    };
    const request = new ReadableStreamBYOBRequest(kPrivateSymbol);
    initializeByobRequest(request, this, unfilledView(shared), atLeast);
    this.#sharedPullInto = shared;
    this.#sharedPullIntoRead = read?.readerType === 'byob' ? read : undefined;
    this.#byobRequest = request;
    return request;
  }

  #dropSharedPullInto(): void {
    this.#sharedPullInto = undefined;
    this.#sharedPullIntoRead = undefined;
  }

  enqueue(chunk: ArrayBufferView): void {
    assertIsReadableByteStreamController(this);
    // cpp-compat (RB-41): C++ takes a BufferSource, and an ArrayBuffer as
    // a view over the whole buffer.
    if (cppCompat && isArrayBuffer(chunk)) chunk = new Uint8Array(chunk);
    this.#enqueueChunk(chunk);
  }

  #enqueueChunk(chunk: ArrayBufferView): void {
    // Trust boundary: snapshot metadata via captured getters and validate:
    // WebIDL's conversion and spec steps 1-2 come before the state checks.
    const info = getNonEmptyUnsharedViewInfo(
      chunk,
      enqueueChunkNotView,
      enqueueChunkShared,
      enqueueChunkEmpty
    );
    if (!this.#core.canCloseOrEnqueue()) {
      throw new TypeError(byteControllerEnqueueClosed);
    }
    // cpp-compat (RB-18): C++ refuses the chunk before it detaches it, so a
    // refused chunk stays attached. The spec transfers it first.
    if (cppCompat) this.#requirePullIntoBuffersAttached();
    // Transfer the backing buffer and normalize to a {buffer, byteOffset,
    // byteLength} triple; queue internals never touch the user's view,
    // which is now detached. The transfer is to fixed length (spec
    // TransferArrayBuffer), so a source cannot shrink a buffer we hold.
    const entry: ByteQueueEntry = {
      buffer: transferBuffer(
        info.buffer,
        enqueueChunkNotDetachable,
        ArrayBufferPrototypeTransferToFixedLength
      ),
      byteOffset: info.byteOffset,
      byteLength: info.byteLength,
    };
    // cpp-compat (RB-21): a read(view) that the chunk fills only in part
    // has spent its byobRequest.
    if (cppCompat && !this.#core.cppInternal) this.#spendByobRequest();
    if (cppCompat) this.#replaceEnqueuedPullInto(info.buffer, entry.buffer);
    this.#enqueueEntry(entry, true);
  }

  // cpp-compat (RB-51): C++ does not refuse a chunk over the byobRequest's
  // own buffer, from a source that filled the request's view and then
  // enqueue()d it rather than respond(), but it loses the bytes. They are
  // delivered here. That buffer, `enqueued`, is now `transferred`, so the
  // pull-into it backed gets a copy, which keeps the bytes the read already
  // holds. In the spec, enqueue() throws.
  #replaceEnqueuedPullInto(
    enqueued: ArrayBufferLike,
    transferred: ArrayBuffer
  ): void {
    if (this.#sharedPullInto?.buffer === enqueued) {
      // It holds no bytes, and the enqueue() retires it anyway.
      this.#dropSharedPullInto();
      return;
    }
    const cursor = this.#core.queue.singleCursor as
      ByteStreamCursorType | undefined;
    const pullInto: PullIntoDescriptor | undefined =
      this.#releasedHead ?? cursor?.headPullInto;
    if (pullInto?.buffer !== enqueued) return;
    pullInto.buffer = cloneArrayBuffer(
      transferred,
      0,
      ArrayBufferPrototypeByteLengthGet(transferred) as number
    );
  }

  // The read(view) that byobRequest is over, or would be, gets no other.
  #spendByobRequest(): void {
    const cursor = this.#core.queue.singleCursor as
      ByteStreamCursorType | undefined;
    const head: PullIntoDescriptor | undefined = cursor?.headPullInto;
    if (head?.readerType === 'byob') head.byobRequestSpent = true;
    const read = this.#sharedPullIntoRead;
    if (read !== undefined) read.byobRequestSpent = true;
  }

  // enqueue()'s steps from the queue entry on: the chunk is validated and
  // the entry holds a buffer no other code can reach. With `notify` false
  // the consumers are not notified and pull is not called
  // (byteControllerEnqueueBatch does both with its last chunk).
  #enqueueEntry(entry: ByteQueueEntry, notify: boolean): void {
    // Spec step 8.2, before anything below changes state: the refused
    // chunk counts toward no expectedLength, and the byobRequest stays.
    this.#requirePullIntoBuffersAttached();
    // EXPECTED-LENGTH CONTRACT: overflow check before the entry reaches
    // the queue. (The buffer was already transferred above - a refused
    // overflow chunk's buffer is detached. Contract violators lose the
    // buffer; the stream errors via the pull-rejection path anyway.)
    this.#accountDelivery(entry.byteLength);
    // Per spec, enqueue invalidates the outstanding byobRequest (a fresh
    // one over the updated remainder is minted on next access).
    this.#invalidateByobRequest();
    this.#core.markReadAnswered();
    const shared = this.#sharedPullInto;
    if (shared !== undefined) {
      // As for a head descriptor below: the view the source holds detaches.
      this.#dropSharedPullInto();
      transferPullIntoBuffer(shared.buffer);
    }
    const released = this.#releasedHead;
    if (released !== undefined) {
      // Spec steps 8.4-8.5 for the controller's released head: its buffer
      // is transferred, and the cursors' copies of its bytes go ahead of
      // the chunk below.
      this.#releasedHead = undefined;
      if (!released.settledAtEndOfData) {
        released.buffer = transferPullIntoBuffer(released.buffer);
      }
    }
    const queue = this.#core.queue;
    const drainCursor = queue.singleCursor as ByteStreamCursorType | undefined;
    if (drainCursor !== undefined) {
      const head = drainCursor.headPullInto;
      if (head !== undefined) {
        // Spec step 8.4: transfer the head descriptor's buffer so that
        // old captured views are detached.
        head.buffer = transferPullIntoBuffer(head.buffer);
      }
      // Spec step 8.5: a released head's bytes go ahead of the chunk.
      drainCursor.flushReleasedHead();
      // Spec step 9.3: if the head descriptor is an auto-allocate
      // (readerType 'default'), discard it and fulfill the pending default
      // read directly from the enqueued chunk. The auto-allocate buffer is
      // abandoned - the result uses the chunk's (smaller) buffer.
      const autoDesc = drainCursor.shiftAutoAllocateDescriptor();
      if (autoDesc !== undefined) {
        const view = new Uint8Array(
          entry.buffer,
          entry.byteOffset,
          entry.byteLength
        );
        autoDesc.resolve(createReadResult(view, false));
        if (notify) this.#core.callPullIfNeeded();
        return;
      }
    } else {
      // Step 8.5 on a shared queue: each cursor keeps its own released bytes.
      queue.forEachLiveCursor((cursor) => {
        (cursor as unknown as ByteStreamCursorType).flushReleasedHead();
      });
    }
    queue.enqueue({ value: entry, size: entry.byteLength }, notify);
    // The cursors' notify() (run by queue.enqueue) services pending
    // pull-intos and default reads alike.
    if (notify) this.#core.callPullIfNeeded();
  }

  // Throws the TypeError of spec ReadableByteStreamControllerEnqueue step
  // 8.2 when a pull-into buffer that #enqueueEntry transfers is detached.
  // cpp-compat (RB-30): C++ throws it too for a resizable buffer that the
  // source shrank below the read, which pullIntoBufferCovers also checks.
  #requirePullIntoBuffersAttached(): void {
    const released = this.#releasedHead;
    const releasedDetached =
      released !== undefined &&
      !released.settledAtEndOfData &&
      !pullIntoBufferCovers(released);
    const shared = this.#sharedPullInto;
    const cursor = this.#core.queue.singleCursor as
      ByteStreamCursorType | undefined;
    const head: PullIntoDescriptor | undefined = cursor?.headPullInto;
    if (
      releasedDetached ||
      (shared !== undefined && !pullIntoBufferCovers(shared)) ||
      (head !== undefined && !pullIntoBufferCovers(head))
    ) {
      throw new TypeError(pullIntoBufferDetached);
    }
  }

  #closeMeetsFractionalFill(): boolean {
    // Whether close() meets a fill that ends partway through an element.
    // Spec: closing with one in a head descriptor is a TypeError that also
    // errors the stream - the bytes to complete the element can never
    // arrive. Only a fill that errors the whole stream counts: a head on
    // the source's own cursor, or on its successor after a detach, which
    // inherits its callback, and a released head taken over from one of
    // those (the source's own pull-into). A tee branch's errors that branch
    // alone (the spec closes each branch through its own controller),
    // which its cursor does itself when the close reaches it, so this
    // close() succeeds and the sibling keeps every byte.
    const released = this.#releasedHead;
    return (
      (released !== undefined &&
        this.#releasedHeadErrorsStream &&
        hasFractionalFill(released)) ||
      this.#core.queue.someLiveCursor((cursor) => {
        const byteCursor = cursor as unknown as ByteStreamCursorType;
        if (byteCursor.errorStreamCallback === errorTeeBranchFromCursor) {
          return false;
        }
        const head: PullIntoDescriptor | undefined = byteCursor.headPullInto;
        return head !== undefined && hasFractionalFill(head);
      })
    );
  }

  close(): void {
    assertIsReadableByteStreamController(this);
    if (!this.#core.canCloseOrEnqueue()) {
      throw new TypeError(byteControllerCloseClosed);
    }
    // cpp-compat (RB-7): a standard byte stream's close() checks no fill
    // (see reproduceCppReads).
    const checksFill = !cppCompat || this.#core.cppInternal;
    const fractional = checksFill && this.#closeMeetsFractionalFill();
    if (fractional) {
      const e = fractionalFillError();
      this.#core.error(e);
      throw e;
    }
    // EXPECTED-LENGTH CONTRACT: closing before delivering the declared
    // total is underflow - error the stream and throw (mirrors the
    // fractional-fill violation above). Data still buffered in the queue
    // counts as delivered: the source produced it.
    const expected = this.#enforcedExpectedLength();
    if (expected !== undefined && this.#bytesDelivered < expected) {
      const e = new RangeError(
        'byte source closed before producing its declared expectedLength'
      );
      this.#core.error(e);
      throw e;
    }
    this.#core.requestClose();
  }

  error(reason: unknown = undefined): void {
    assertIsReadableByteStreamController(this);
    this.#core.error(reason);
  }

  // byobRequest.respond(bytesWritten) - the zero-copy path.
  #respond(bytesWritten: number): void {
    // WebIDL's [EnforceRange], and C++'s conversion, drop the fraction.
    bytesWritten = MathTrunc(+bytesWritten);
    if (!NumberIsFinite(bytesWritten) || bytesWritten < 0) {
      throw new TypeError('bytesWritten must be a non-negative integer');
    }
    if (this.#respondKeptAfterError(bytesWritten, respondNonZeroAfterClose)) {
      return;
    }
    const own = this.#sharedPullInto ?? this.#releasedHead;
    const cursor =
      own === undefined
        ? (this.#core.queue.singleCursor as ByteStreamCursorType | undefined)
        : undefined;
    const head: PullIntoBuffer | undefined = own ?? cursor?.headPullInto;
    if (head === undefined) {
      throw new TypeError('No pending BYOB request');
    }
    if (cppCompat && !head.settledAtEndOfData && !pullIntoBufferCovers(head)) {
      // cpp-compat (RB-18, RB-30): C++ refuses a response before it checks
      // bytesWritten when the byobRequest's view is detached, or out of
      // bounds of a buffer the source shrank. The read stays pending.
      throw new TypeError('Cannot respond with a zero-length or detached view');
    }
    const state = this.#responseState();
    if (state === 'closed') {
      if (bytesWritten !== 0) {
        throw new TypeError(respondNonZeroAfterClose);
      }
    } else {
      if (bytesWritten === 0) {
        throw new TypeError(
          'bytesWritten must be non-zero while the stream is readable'
        );
      }
      if (
        cppCompat &&
        cursor?.headPullInto?.readerType === 'none' &&
        head.bytesFilled === 0
      ) {
        // cpp-compat (RB-10): C++ drops a released read that holds no
        // byte, so the response goes to the next read, and must fit it.
        const next = cursor.nextWaitingPullInto;
        if (
          next !== undefined &&
          bytesWritten > next.byteLength - next.bytesFilled
        ) {
          throw new RangeError(
            `Too many bytes [${bytesWritten}] in response to a BYOB read request.`
          );
        }
      }
      if (head.bytesFilled + bytesWritten > head.byteLength) {
        throw new RangeError(
          'bytesWritten exceeds the remaining space in the view'
        );
      }
    }
    // Spec: the descriptor's buffer is re-transferred on every respond;
    // the result view and any remainder view target the NEW buffer. A
    // descriptor already settled at end-of-data has handed that buffer to
    // the reader's result (see PullIntoDescriptor.settledAtEndOfData), so
    // it is left alone: the commit below has nothing left to resolve.
    if (!head.settledAtEndOfData) {
      head.buffer = transferPullIntoBuffer(head.buffer);
    }
    // cpp-compat (RB-25): C++ answers a released read by detaching the
    // request's view, which then reads as a zero-length view, not null.
    const keepView =
      cppCompat &&
      state !== 'closed' &&
      this.#sharedPullInto === undefined &&
      (cursor === undefined || cursor.headPullInto?.readerType === 'none');
    this.#respondInternal(cursor, bytesWritten, state, keepView);
  }

  // The state a response is checked against. One to #sharedPullInto goes
  // through the queue, which takes nothing once close is requested, while
  // the stream may still have chunks to drain.
  #responseState(): ReadableStreamState {
    if (this.#sharedPullInto !== undefined) {
      return this.#core.canCloseOrEnqueue() ? 'readable' : 'closed';
    }
    return getReadableStreamGetState(this.#stream);
  }

  // The #expectedLength that deliveries and close() are held to, if any.
  // cpp-compat (RB-42): C++ holds no user byte source to one; its internal
  // streams keep theirs.
  #enforcedExpectedLength(): bigint | undefined {
    if (cppCompat && !this.#core.cppInternal) return undefined;
    return this.#expectedLength;
  }

  // Exact-total accounting (see #expectedLength). On overflow (more bytes
  // than declared), errors the readable side and throws - the throw
  // propagates to the enqueue/respond caller. The readable must be
  // errored explicitly here because when the caller is an external sink
  // (e.g. IdentityTransformStream.sinkWrite), the throw only errors the
  // writable side; without erroring here the readable would hang forever.
  #accountDelivery(byteLength: number): void {
    const expected = this.#enforcedExpectedLength();
    if (expected === undefined) return;
    const delivered = this.#bytesDelivered + BigInt(byteLength);
    if (delivered > expected) {
      const e = new RangeError(
        'byte source delivered more bytes than its declared expectedLength'
      );
      this.#core.error(e);
      throw e;
    }
    this.#bytesDelivered = delivered;
  }

  // byobRequest.respondWithNewView(view), given the metadata the request
  // read from the view at its trust boundary (getUnsharedViewInfo).
  #respondWithNewView(info: ViewInfo): void {
    if (
      this.#respondKeptAfterError(
        info.byteLength,
        'The view must be zero-length after the stream is closed'
      )
    ) {
      return;
    }
    const own = this.#sharedPullInto ?? this.#releasedHead;
    const cursor =
      own === undefined
        ? (this.#core.queue.singleCursor as ByteStreamCursorType | undefined)
        : undefined;
    const head: PullIntoBuffer | undefined = own ?? cursor?.headPullInto;
    if (head === undefined) {
      throw new TypeError('No pending BYOB request');
    }
    const state = this.#responseState();
    if (state === 'closed') {
      if (info.byteLength !== 0) {
        throw new TypeError(
          'The view must be zero-length after the stream is closed'
        );
      }
    } else if (info.byteLength === 0) {
      throw new TypeError(
        'The view must be non-zero-length while the stream is readable'
      );
    }
    if (head.byteOffset + head.bytesFilled !== info.byteOffset) {
      throw new RangeError(
        'The view byteOffset must match the bytes already filled'
      );
    }
    // Spec step: "If firstDescriptor's buffer byte length !=
    // view.[[ViewedArrayBuffer]].[[ArrayBufferByteLength]], throw a
    // RangeError."  We compare against the stored bufferByteLength (not
    // head.buffer.byteLength, which may be 0 if the buffer was transferred).
    if (
      head.bufferByteLength !== ArrayBufferPrototypeByteLengthGet(info.buffer)
    ) {
      throw new RangeError(newViewBufferWrongLength);
    }
    if (head.bytesFilled + info.byteLength > head.byteLength) {
      throw new RangeError('The view exceeds the remaining space');
    }
    if (cppCompat) {
      // cpp-compat (RB-15): C++ adopts the view's type and element size
      // for the rest of the read, once they fit the read's view.
      if (head.byteLength % info.elementSize !== 0) {
        throw new RangeError(
          "The view's element size must divide the destination size."
        );
      }
      if (head.byteOffset % info.elementSize !== 0) {
        throw new RangeError('The view has an invalid byte offset.');
      }
    }
    // Same settled-descriptor exemption as respond(): the reader already
    // owns the delivered buffer, so the replacement view's buffer is not
    // adopted in its place.
    if (!head.settledAtEndOfData) {
      head.buffer = transferPullIntoBuffer(info.buffer);
    }
    if (cppCompat) {
      head.elementSize = info.elementSize;
      head.viewCtor = info.viewCtor;
    }
    this.#respondInternal(cursor, info.byteLength, state, false);
  }

  // Spec ReadableByteStreamControllerRespondInternal: respond() and
  // respondWithNewView() once they have validated the response and
  // transferred the head pull-into's buffer. `cursor` is the sole cursor
  // whose head was answered, or undefined for #sharedPullInto and
  // #releasedHead.
  #respondInternal(
    cursor: ByteStreamCursorType | undefined,
    bytesWritten: number,
    state: ReadableStreamState,
    keepRequestView: boolean
  ): void {
    this.#invalidateByobRequest(keepRequestView);
    this.#core.markReadAnswered();
    const shared = this.#sharedPullInto;
    if (shared !== undefined) {
      this.#dropSharedPullInto();
      this.#respondToSharedPullInto(shared, bytesWritten, state);
    } else if (cursor === undefined) {
      this.#respondToReleasedHead(bytesWritten, state);
    } else if (state === 'closed') {
      // A closed-state response (respond(0), or a zero-length view):
      // commit all pending descriptors with { done: true, value:
      // filled-so-far view }.
      cursor.commitPullIntosOnClose();
    } else {
      // EXPECTED-LENGTH CONTRACT: responded bytes count toward the total
      // (the second ingress path alongside enqueue).
      this.#accountDelivery(bytesWritten);
      cursor.respondBYOB(bytesWritten);
      // The respond may have drained the queue with close requested.
      this.#core.maybeCloseStream();
      this.#core.callPullIfNeeded();
    }
  }

  // respond()/respondWithNewView() on #sharedPullInto, validated and
  // dropped, its buffer re-transferred and the request invalidated: the
  // bytes are delivered as an enqueued chunk of just those bytes is, or, once
  // closed, every drained consumer's pending pull-intos commit.
  #respondToSharedPullInto(
    shared: PullIntoBuffer,
    bytesWritten: number,
    state: ReadableStreamState
  ): void {
    if (state === 'closed') {
      // Only a consumer that has drained is at its end: one that a
      // re-entrant close() and respond(0) reach before the queue has
      // notified it still has chunks to read. A commit runs user code (the
      // `then` lookup on its result), which can remove a cursor, so the
      // drained ones are collected first.
      const queue = this.#core.queue;
      const drained: ByteStreamCursorType[] = [];
      queue.forEachLiveCursor((cursor) => {
        if (queue.getEntry(cursor.position) === CLOSE_SENTINEL) {
          ArrayPrototypePush(
            drained,
            cursor as unknown as ByteStreamCursorType
          );
        }
      });
      for (let i = 0; i < drained.length; i++) {
        (drained[i] as ByteStreamCursorType).commitPullIntosOnClose();
      }
      return;
    }
    this.#enqueueEntry(
      {
        // No other code can reach the buffer, so its bytes need no copy.
        buffer: ArrayBufferPrototypeTransferToFixedLength(
          shared.buffer,
          bytesWritten
        ),
        byteOffset: 0,
        byteLength: bytesWritten,
      },
      true
    );
  }

  // respond()/respondWithNewView() on #releasedHead, validated, its buffer
  // re-transferred and the request invalidated (spec RespondInReadableState
  // step 3, EnqueueDetachedPullIntoToQueue; closed: RespondInClosedState,
  // which drops it).
  #respondToReleasedHead(
    bytesWritten: number,
    state: ReadableStreamState
  ): void {
    const head = this.#releasedHead as PullIntoDescriptor;
    this.#releasedHead = undefined;
    if (state === 'closed') return;
    this.#accountDelivery(bytesWritten);
    const filled = head.bytesFilled + bytesWritten;
    const queue = this.#core.queue;
    queue.forEachLiveCursor((cursor) => {
      (cursor as unknown as ByteStreamCursorType).dropReleasedHead();
    });
    queue.enqueue({
      value: {
        buffer: cloneArrayBuffer(head.buffer, head.byteOffset, filled),
        byteOffset: 0,
        byteLength: filled,
      },
      size: filled,
    });
    this.#core.maybeCloseStream();
    this.#core.callPullIfNeeded();
  }

  // cpp-compat (RB-25): the request an error() kept takes only a
  // zero-length response, which retires it, as after close(). Answers
  // whether it took the response.
  #respondKeptAfterError(byteLength: number, nonZeroMessage: string): boolean {
    if (!cppCompat || getReadableStreamGetState(this.#stream) !== 'errored') {
      return false;
    }
    if (byteLength !== 0) throw new TypeError(nonZeroMessage);
    this.#invalidateByobRequest();
    return true;
  }

  // `keepView` leaves the request's view in place (RB-25).
  #invalidateByobRequest(keepView: boolean = false): void {
    if (this.#byobRequest !== null) {
      invalidateByobRequestObject(this.#byobRequest, keepView);
      this.#byobRequest = null;
    }
  }
}

function setupReadableByteStreamControllerFromUnderlyingSource<R>(
  stream: ReadableStream<R>,
  underlyingSource: UnderlyingSource<R>,
  sourceDict: UnderlyingSourceDict<R>,
  highWaterMark: number
): ReadableByteStreamControllerType {
  return new ReadableByteStreamController(
    kPrivateSymbol,
    stream as unknown as ReadableStream<Uint8Array>,
    underlyingSource as UnderlyingByteSource,
    sourceDict as UnderlyingSourceDict<Uint8Array, UnderlyingByteSource>,
    highWaterMark
  );
}

function setupReadableStreamDefaultControllerFromUnderlyingSource<R>(
  stream: ReadableStream<R>,
  underlyingSource: UnderlyingSource<R>,
  sourceDict: UnderlyingSourceDict<R>,
  sizeAlgorithm: (chunk: R) => number,
  highWaterMark: number
): ReadableStreamDefaultControllerType {
  return new ReadableStreamDefaultController<R>(
    kPrivateSymbol,
    stream,
    underlyingSource as UnderlyingDefaultSource<R>,
    sourceDict as UnderlyingSourceDict<R, UnderlyingDefaultSource<R>>,
    sizeAlgorithm,
    highWaterMark
  ) as ReadableStreamDefaultControllerType;
}

export interface DrainingReadResult<R> {
  chunks: R[]; // bulk chunks drained from the queue, in order
  done: boolean; // true if the close sentinel was reached
}

function createDrainResult<R>(
  chunks: R[],
  done: boolean
): DrainingReadResult<R> {
  const result = ObjectCreate(null) as DrainingReadResult<R>;
  result.chunks = chunks;
  result.done = done;
  return result;
}

// The read that waits for one chunk when nothing is buffered: with
// autoAllocateChunkSize set, it goes through the BYOB machinery, so the
// source's pull observes a byobRequest over the auto-allocated buffer, as
// with C++'s BYOB pump. `forPump` marks the read of C++'s draining read,
// which offers the source no byobRequest otherwise (see PendingRead).
function drainingWaitRead(
  reader: object,
  consumer: StreamConsumerType<unknown>,
  controller: AnyReadableController | undefined,
  forPump: boolean
): Promise<ReadableStreamReadResult<unknown>> {
  const autoAllocateChunkSize =
    controller !== undefined
      ? getByteControllerAutoAllocateChunkSize(controller)
      : undefined;
  return autoAllocateChunkSize !== undefined
    ? readViaAutoAllocateDescriptor(
        consumer as unknown as ByteStreamConsumerType,
        autoAllocateChunkSize,
        reader
      )
    : consumer.read(reader, forPump);
}

// cpp-compat (HR-1): the draining read of the C++ streams' pump of a
// JavaScript stream (ValueQueue::Consumer::drainingRead). Having taken
// what is buffered, it pulls once, whatever the queue's desired size, and
// takes what that pull enqueues at once. With nothing to return, it waits
// for one chunk, asking for another pull, which runs once the first has
// settled, and returns that chunk alone, without pulling again. A stream
// C++ implements as an internal one returns what is buffered without the
// pull.
async function cppDrainingRead<R>(
  reader: object,
  stream: ReadableStream<R>,
  consumer: StreamConsumerType<unknown>,
  controller: AnyReadableController,
  maxSize: number | undefined
): Promise<DrainingReadResult<R>> {
  const result = consumer.drain(maxSize) as DrainingReadResult<R>;
  if (result.done) return result;
  // C++ reads such a stream through kj, and a kj tee branch returns what
  // it has buffered without pulling the source.
  if (result.chunks.length > 0 && readableStreamIsCppInternal(stream)) {
    return result;
  }
  controllerForcePull(controller);
  const more = consumer.drain(maxSize) as DrainingReadResult<R>;
  for (let i = 0; i < more.chunks.length; i++) {
    ArrayPrototypePush(result.chunks, more.chunks[i] as R);
  }
  result.done = more.done;
  if (result.chunks.length > 0 || result.done) return result;
  // The pull can error the stream before returning, as a FixedLengthStream
  // closed short of its length does at the read that finds the end. A read
  // submitted to an errored stream never settles.
  if (getReadableStreamGetState(stream) === 'errored') {
    throw getReadableStreamStoredError(stream);
  }
  const promise = drainingWaitRead(reader, consumer, controller, true);
  controllerForcePull(controller);
  const single = await promise;
  return single.done
    ? createDrainResult<R>([], true)
    : createDrainResult<R>([single.value as R], false);
}

// The draining-read core: collect everything buffered at the cursor in one
// shot; when nothing is buffered, fall back to a single pending read and
// then sweep whatever arrived alongside it. After draining, the controller
// is pumped so a synchronous source can immediately refill. With cppPump
// set, it reads as the C++ streams' pump does instead (cppDrainingRead).
async function drainingReaderReadInternal<R>(
  reader: object,
  stream: ReadableStream<R>,
  maxSize?: number,
  cppPump = false
): Promise<DrainingReadResult<R>> {
  if (isReadableStreamPendingClosure(stream)) {
    throw pendingClosureError();
  }
  setReadableStreamDisturbed(stream);
  const state = getReadableStreamGetState(stream);
  if (state === 'closed') return createDrainResult<R>([], true);
  if (state === 'errored') throw getReadableStreamStoredError(stream);
  // BACKEND-BLIND: drains whatever the consumer has buffered (a native
  // consumer never has a backlog beyond its overflow slot - the
  // empty-then-wait fallback below covers it naturally).
  const consumer = getReadableStreamConsumer(stream);
  if (consumer === undefined) return createDrainResult<R>([], true);
  const controller = getReadableStreamController(stream);

  if (cppPump && controller !== undefined) {
    const read = await cppDrainingRead<R>(
      reader,
      stream,
      consumer,
      controller,
      maxSize
    );
    readCompletionSteps(stream, controller, read.done);
    return read;
  }

  let result = consumer.drain(maxSize) as DrainingReadResult<R>;
  if (result.chunks.length === 0 && !result.done) {
    // Nothing buffered - wait for one chunk through the normal pending-read
    // machinery (FIFO with everything else), then sweep the rest.
    //
    // QUEUED-BYTE-SPECIFIC (sanctioned, mirrors defaultReaderReadSteps):
    // see drainingWaitRead.
    const promise = drainingWaitRead(reader, consumer, controller, false);
    if (controller !== undefined) controllerPullIfNeeded(controller);
    const single = await promise;
    if (single.done) {
      result = createDrainResult<R>([], true);
    } else {
      const chunks: R[] = [single.value as R];
      const more = consumer.drain(maxSize) as DrainingReadResult<R>;
      for (let i = 0; i < more.chunks.length; i++) {
        ArrayPrototypePush(chunks, more.chunks[i] as R);
      }
      result = createDrainResult(chunks, more.done);
    }
  }
  // Pump: draining freed queue space, so the source may pull again
  // immediately (synchronous sources refill before we return).
  if (controller !== undefined) controllerPullIfNeeded(controller);
  readCompletionSteps(stream, controller, result.done);
  return result;
}

let assertIsReadableStreamDrainingReader: <R>(
  self: ReadableStreamDrainingReader<R>
) => void;

// Bulk reader for pipeTo and the C++ bridge (design doc "Draining Reads").
// Lock-based exclusivity: while held, no default/BYOB reader can interfere
// with the cursor. Internal-only for now (not exposed via getReader();
// see Open Question 3).
class ReadableStreamDrainingReader<R> {
  #base: ReadableStreamReaderBase<R>;

  static {
    assertIsReadableStreamDrainingReader = function <R>(
      self: ReadableStreamDrainingReader<R>
    ): void {
      if (!isActualObject(self) || !(#base in self))
        throw new TypeError('Illegal invocation');
    };

    const prev = getReaderBase;
    getReaderBase = <R>(reader: object) => {
      if (#base in reader) {
        return reader.#base as unknown as ReadableStreamReaderBase<R>;
      }
      return prev<R>(reader);
    };
  }

  constructor(stream: ReadableStream<R>) {
    markUncloneable(this);
    this.#base = new ReadableStreamReaderBase();
    if (isReadableStreamLocked(stream)) {
      throw new TypeError(readerLocked);
    }
    setReadableStreamReader(
      stream,
      this as unknown as ReadableStreamReaderType<R>
    );
    initializeReadableStreamGenericReader(stream, this.#base);
  }

  get closed(): Promise<void> {
    try {
      assertIsReadableStreamDrainingReader(this);
      return getGenericReaderClosedPromise(this);
    } catch (e) {
      return PromiseReject(e);
    }
  }

  // The non-standard expectedLength: the bytes the stream still has to
  // deliver, if known (undefined = unknown), as the C++ bridge sees it
  // (getReadableStreamExpectedLength). Returns undefined after release.
  get expectedLength(): bigint | undefined {
    assertIsReadableStreamDrainingReader(this);
    const stream = getReaderStream<R>(this);
    if (stream === undefined) return undefined;
    return getReadableStreamExpectedLength(stream);
  }

  cancel(reason?: unknown): Promise<void> {
    try {
      assertIsReadableStreamDrainingReader(this);
      return cancelReadableStreamGenericReader(this, reason);
    } catch (e) {
      return PromiseReject(e);
    }
  }

  // Drains all currently buffered chunks (up to the soft limit maxSize, in
  // strategy size units - bytes for byte streams). Always makes progress:
  // waits for at least one chunk when nothing is buffered.
  async read(
    options: { maxSize?: number } = kNullProtoObject
  ): Promise<DrainingReadResult<R>> {
    assertIsReadableStreamDrainingReader(this);
    const stream = getReaderStream<R>(this);
    if (stream === undefined) {
      throw new TypeError('This reader has been released');
    }
    let maxSize: number | undefined;
    if (options.maxSize !== undefined) {
      maxSize = +options.maxSize;
      if (NumberIsNaN(maxSize) || maxSize <= 0) {
        throw new TypeError('options.maxSize must be a positive number');
      }
    }
    return drainingReaderReadInternal<R>(this, stream, maxSize, cppCompat);
  }

  releaseLock(): void {
    assertIsReadableStreamDrainingReader(this);
    readableStreamReaderGenericRelease(this);
  }
}

// StreamPipeOptions after WebIDL conversion: plain data, no getters. Made
// per pipe, so a record class (see nullPrototypeRecord).
class ConvertedPipeOptions {
  declare preventAbort: boolean;
  declare preventCancel: boolean;
  declare preventClose: boolean;
  declare signal: AbortSignal | undefined;
  constructor(
    preventAbort: boolean,
    preventCancel: boolean,
    preventClose: boolean,
    signal: AbortSignal | undefined
  ) {
    this.preventAbort = preventAbort;
    this.preventCancel = preventCancel;
    this.preventClose = preventClose;
    this.signal = signal;
  }
}
nullPrototypeRecord(ConvertedPipeOptions);

// WebIDL conversion of StreamPipeOptions. Members are read once each in spec
// order (WPT piping/throwing-options.any.js). notObjectMessage is the
// caller's text for a primitive.
function convertPipeOptions(
  options: unknown,
  notObjectMessage: string
): ConvertedPipeOptions {
  const dict = toDictionary(options, notObjectMessage) as StreamPipeOptions;
  const preventAbort = !!dict.preventAbort;
  const preventCancel = !!dict.preventCancel;
  const preventClose = !!dict.preventClose;
  const signal = dict.signal;
  if (signal !== undefined) {
    // Brand check. Under the modern JSG layout the captured `aborted` getter
    // throws for non-AbortSignal receivers; under the instance-property
    // layout (old compat dates) the capture is a plain read that cannot
    // brand-check, so additionally require the boolean a genuine signal's
    // own data property carries. (A forged {aborted: boolean} slips through
    // under old dates only; the native fast path's C++ unwrap rejects it.)
    let aborted: unknown;
    try {
      aborted = AbortSignalAbortedGet(signal);
    } catch {
      throw new TypeError('options.signal must be an AbortSignal');
    }
    if (typeof aborted !== 'boolean') {
      throw new TypeError('options.signal must be an AbortSignal');
    }
  }
  return new ConvertedPipeOptions(
    preventAbort,
    preventCancel,
    preventClose,
    signal
  );
}

// The pipe methods' steps after their brand checks. The options convert
// before the locked checks, so a getter cannot change a lock after it is
// checked, and no user code runs between the checks and the pipe taking
// both endpoints. pipeThrough() throws what this throws; pipeTo() rejects
// with it. optionsNotObjectMessage and destinationLockedMessage are the
// caller's texts for a primitive options argument and a locked
// destination.
function convertAndCheckPipe<R>(
  source: ReadableStream<R>,
  destination: WritableStreamType<R>,
  options: unknown,
  optionsNotObjectMessage: string,
  destinationLockedMessage: string
): ConvertedPipeOptions {
  const converted = convertPipeOptions(options, optionsNotObjectMessage);
  if (isReadableStreamLocked(source)) {
    throw new TypeError(pipeSourceLocked);
  }
  if (writableInternals.isWritableStreamLocked(destination)) {
    throw new TypeError(destinationLockedMessage);
  }
  return converted;
}

// cpp-compat (SK-3): C++ checks the signal of a pipe into an
// internal stream before it takes either endpoint, once it has marked the
// source disturbed: an aborted signal rejects the pipe with its reason and
// leaves both endpoints as they were. Returns that rejection, or undefined
// to go on with the pipe.
function cppAbortedPipeRejection<R>(
  source: ReadableStream<R>,
  destination: WritableStreamType<R>,
  options: ConvertedPipeOptions
): Promise<void> | undefined {
  const signal = options.signal;
  if (
    !cppCompat ||
    signal === undefined ||
    !writableInternals.isInternal(destination) ||
    !AbortSignalAbortedGet(signal)
  ) {
    return undefined;
  }
  setReadableStreamDisturbed(source);
  return PromiseReject(AbortSignalReasonGet(signal)) as Promise<void>;
}

// Finishes a native+native pipe once the sink's pipeFrom hook, which ran it
// at the C++ layer, has settled. Both endpoints were extracted, so neither
// stream's own algorithms took part in the pipe. As pipeToInternal's
// shutdown and finalize would, the destination is closed (the pipe
// succeeded) or aborted with the pipe's error, through the writer
// extraction locked it with; then both endpoints are unlocked. The
// extracted sink's hooks no longer reach the C++ sink, which the pipe has
// already ended or aborted. The source has been closed since its
// extraction (see HANDED-OFF STREAMS in webstreams/AGENTS.md) and stays
// closed, whatever the outcome.
//
// cpp-compat (SK-3): the source has stayed readable instead. As C++ does,
// it closes once the pipe has succeeded, or errors with the pipe's error
// once it has failed, before the destination is closed or aborted.
function finishNativePipe<R>(
  piped: Promise<void>,
  source: ReadableStream<R>,
  reader: object,
  destination: WritableStreamType<R>,
  writer: WritableStreamDefaultWriterType<R>
): Promise<void> {
  const finalize = (): void => {
    writableInternals.writerRelease(writer, kInternalReleaseError);
    readableStreamReaderGenericRelease(reader, kInternalReleaseError);
  };
  return PromisePrototypeThen(
    piped,
    () => {
      if (cppCompat) readableStreamClose(source);
      return PromisePrototypeThen(
        writableInternals.writerCloseWithErrorPropagation(writer),
        finalize,
        (error: unknown) => {
          finalize();
          throw error;
        }
      );
    },
    (error: unknown) => {
      if (cppCompat) readableStreamError(source, error);
      return PromisePrototypeThen(
        writableInternals.writableStreamAbort(destination, error),
        () => {
          finalize();
          throw error;
        },
        (abortError: unknown) => {
          finalize();
          throw abortError;
        }
      );
    }
  ) as Promise<void>;
}

// cpp-compat (PP-23): errors the source of a failed pipe that C++ pumps
// through kj (see pipeToInternal) with the pipe's error. C++ keeps such a
// source readable while the pump runs and errors it if the pump fails,
// leaving a transform's writable half and the other tee branch as they
// are. Here the pipe's reader may already have read the source's end,
// which closed it. As only that reader could see the closure (a Node.js
// interop closed promise excepted, which stays fulfilled), the source
// moves to errored all the same, as does one whose close is requested
// but whose chunks are still queued (C++'s source has not reached its
// end). A native source that is still readable also has its C++ source
// dropped, not cancelled, as a failed pump drops it.
function errorPumpedSource<R>(source: ReadableStream<R>, error: unknown): void {
  const state = getReadableStreamGetState(source);
  if (state === 'errored') return;
  if (state === 'closed') {
    setReadableStreamState(source, 'errored');
    setReadableStreamStoredError(source, error);
    return;
  }
  const controller = getReadableStreamController(source);
  if (controller === undefined) {
    readableStreamError(source, error);
  } else if (isNativeController(controller)) {
    nativeControllerErrorAndRelease(controller, error);
  } else if (controllerStream(controller) === source) {
    queuedCoreOf(controller)?.errorEvenIfClosing(error);
  } else {
    readableStreamErrorBranch(source, error);
  }
}

// cpp-compat (PP-1): what C++'s pipe writes into an internal stream.
function isPipeableBytes(chunk: unknown): boolean {
  return (
    typeof chunk === 'string' ||
    isArrayBuffer(chunk) ||
    isSharedArrayBuffer(chunk) ||
    isArrayBufferView(chunk)
  );
}

// Cycles longer than this share one warning: logWarningOnce() keeps each
// distinct text for the isolate's lifetime, so a worker that makes cycles
// of many lengths must not add one per length.
const kMaxNamedPipeCycleLength = 10;

// The warning for a pipe that made a cycle of `length` transform streams,
// logged once per isolate for each text.
function pipeCycleWarning(length: number): string {
  const size =
    length > kMaxNamedPipeCycleLength
      ? `more than ${kMaxNamedPipeCycleLength} transform streams`
      : `${length} transform stream${length === 1 ? '' : 's'}`;
  return (
    'ReadableStream.pipeTo() or pipeThrough() has made a cycle of ' +
    `${size}: what it writes ` +
    'to its destination is piped back to its source. A chunk written into ' +
    'the cycle circulates forever, and the pipes in it end only when one ' +
    'of them errors or is aborted. To fix this issue, make sure that no ' +
    'chain of pipes leads back to a transform stream earlier in the chain.'
  );
}

// The number of transform streams in the cycle that a pipe from `source`
// into `destination` makes, or 0 if it makes none. A cycle is a chain of
// transform streams T1 -> T2 -> ... -> T1 of any length, through which
// what the pipe writes comes back to `source`: `destination` is the
// writable side of a transform pair whose readable side is `source`, or
// is piped on into another pair, and so on back to `source`. A readable
// is read by one pipe at a time and a writable written by one, so the
// walk follows a single path, which either returns to `source` or ends.
// Called with both locks held and before `source` records its pipe, so no
// earlier pipe's chain can lead into `destination`, and the walk cannot
// enter a cycle that leaves `source` out. Data moved by other means than a
// pipe (a tee(), user code reading one stream and writing another) is not
// followed.
function pipeCycleLength<R>(
  source: ReadableStream<R>,
  destination: WritableStreamType<R>
): number {
  let readable = writableInternals.getPairedReadable(destination);
  let length = 1;
  while (readable !== undefined) {
    if (readable === source) return length;
    const next = getReadableStreamPipeDestination(
      readable as ReadableStream<unknown>
    );
    if (next === undefined) return 0;
    readable = writableInternals.getPairedReadable(next);
    length++;
  }
  return 0;
}

// cpp-compat (ID-15): whether a pipe goes from an identity readable, or a
// tee branch of one, into an identity writable, which C++ refuses (see
// pipeToInternal).
function pipeHitsIdentityWall<R>(
  source: ReadableStream<R>,
  destination: WritableStreamType<R>
): boolean {
  if (!writableInternals.isIdentitySink(destination)) return false;
  const controller = getReadableStreamController(source);
  return (
    controller !== undefined &&
    queuedCoreOf(controller)?.identitySource === true
  );
}

// The pipe (spec ReadableStreamPipeTo). Internal operations only on both
// ends - locks are held for the duration. Chunks are read only while the
// destination desires them: the pump moves buffered chunks until
// desiredSize runs out, and reads the next chunk when none is buffered. It
// resumes from the destination's ready hook when a write completes, and
// when a read delivers, so a buffered backlog moves without a promise per
// wake-up. Writes are not awaited individually (the close path queues
// behind them, and write failures surface through the destination's closed
// promise). A shutdown waits for the writes made before running its
// action, including the write of a chunk that a pending read delivers
// during the wait.
//
// cpp-compat (PP-6, PP-11, PP-13, PP-14): without spec_compliant_streams
// the pipe moves one chunk at a time, as both C++ pipe loops do. It reads
// at once and after each write has settled, through a read promise even
// when a chunk is buffered, whatever the destination's desiredSize, and
// drops a chunk whose read completes after a shutdown has begun.
function pipeToInternal<R>(
  source: ReadableStream<R>,
  destination: WritableStreamType<R>,
  options: ConvertedPipeOptions
): Promise<void> {
  const { preventAbort, preventCancel, preventClose, signal } = options;

  // Lock both ends. The callers have checked both locks; release the reader
  // if the writer still cannot be acquired.
  const reader = new ReadableStreamDefaultReader<R>(source);
  let writer: WritableStreamDefaultWriterType<R>;
  try {
    writer = writableInternals.acquireWriter(destination);
  } catch (e) {
    // The catch here is purely defensive. The acquireWriter
    // should not actually throw.
    readableStreamReaderGenericRelease(reader, kInternalReleaseError);
    throw e;
  }
  setReadableStreamDisturbed(source);

  const { promise, resolve, reject } =
    PromiseWithResolvers() as PromiseWithResolversType<void>;

  let shuttingDown = false;
  let abortRegistration: AbortAlgorithmHandle | undefined;

  // cpp-compat (PP-4, PP-9): C++ pipes into a JavaScript-backed writable
  // with its own loop, which counts the destination as closed only once
  // its close has completed, and closes it with a plain close().
  // cpp-compat (PP-1, PP-2, PP-17): its loop for an internal stream checks
  // that each chunk is bytes, and, reading a JavaScript-backed source,
  // keeps the destination locked once it has closed it. (C++ pumps a
  // native or internal source through kj, which releases both.)
  const destinationIsInternal = writableInternals.isInternal(destination);
  const jsDestination = cppCompat && !destinationIsInternal;
  const internalDestination = cppCompat && destinationIsInternal;
  // Set once the pipe closes an internal destination (PP-2).
  let keepWriterLock = false;
  // cpp-compat: without pipe_to_backward_propagation, C++'s loop for a
  // JavaScript-backed destination settles the pipe differently when the
  // destination errors or closes (see shutDownWithoutBackwardPropagation).
  const legacyBackward = jsDestination && !pipeToBackwardPropagation;
  // Set once the start checks have passed.
  let started = false;
  // With legacyBackward, the error of the pipe's write that failed.
  let failedWrite: { reason: unknown } | undefined;
  // refusedWrite is set from a closing destination's refusal of the pipe's
  // write until the pipe handles it, and holdingClosingDestination while
  // the pipe that refusal failed still holds the destination (see
  // refuseWrite).
  let refusedWrite = false;
  let holdingClosingDestination = false;
  // cpp-compat (ID-U4, PP-23): C++ pumps a native or internal source into
  // an internal stream through kj, once the writes ahead of the pipe have
  // settled (PP-21). An abort by the signal cancels the pump's write in
  // the sink. Once the pump has failed (the abort, or a write the
  // destination fails), the source is errored with the pipe's error,
  // whatever preventCancel says, instead of being cancelled
  // (errorPumpedSource). A JavaScript-backed source is read by a loop that
  // C++ checks the signal in only between its steps, which lets the write
  // in flight complete first, as the spec does.
  const cppPump = internalDestination && readableStreamIsCppInternal(source);
  // Set once a failure has ended such a pump.
  let pumpFailed = false;
  // Records a failure of the pipe, and returns whether it ends a kj pump
  // that has begun.
  const failPump = (): boolean => {
    if (cppPump && started && !heldBehindEarlierWrites) pumpFailed = true;
    return pumpFailed;
  };

  const releaseBoth = (): void => {
    setReadableStreamPipeDestination(source, undefined);
    writableInternals.setReadyHook(destination, undefined);
    if (jsDestination) writableInternals.setCloseHook(destination, undefined);
    writableInternals.writerRelease(writer, kInternalReleaseError);
    readableStreamReaderGenericRelease(reader, kInternalReleaseError);
    abortRegistration?.remove();
  };

  const finalize = (error?: { reason: unknown }): void => {
    if (error === undefined && keepWriterLock) {
      setReadableStreamPipeDestination(source, undefined);
      readableStreamReaderGenericRelease(reader, kInternalReleaseError);
      abortRegistration?.remove();
      resolve();
      return;
    }
    releaseBoth();
    if (error !== undefined) {
      reject(error.reason);
    } else {
      resolve();
    }
  };

  // The pipe's writes not yet settled, so that shutdownWithAction can wait
  // for every write to be acknowledged.
  let unsettledWrites = 0;

  // cpp-compat (PP-21): C++ queues a pipe into an internal stream behind
  // the writes already pending there, such as one a released writer left
  // in flight. The pipe reads nothing, and a shutdown, as by an abort,
  // takes effect only once they have settled.
  const earlierWrites = internalDestination
    ? writableInternals.lastWritePromise(destination)
    : undefined;
  let heldBehindEarlierWrites = earlierWrites !== undefined;

  // Whether a shutdown is waiting for the pipe's writes before its action.
  let waitingForWrites = false;
  // What the shutdown runs once the writes have settled.
  let afterWrites: (() => void) | undefined;

  // Runs afterWrites a microtask later, unless a write made meanwhile is
  // still unsettled; its settlement checks again.
  const checkWritesSettled = (): void => {
    PromisePrototypeThen(PromiseResolve(), () => {
      const then = afterWrites;
      if (then === undefined || unsettledWrites > 0) return;
      if (heldBehindEarlierWrites) return;
      afterWrites = undefined;
      then();
    });
  };

  // Calls `then` once every write made so far, and every write made
  // meanwhile, has settled.
  const waitForWrites = (then: () => void): void => {
    afterWrites = then;
    if (unsettledWrites === 0) checkWritesSettled();
  };

  // Set when a write rejects NON-FATALLY (dest still writable - the
  // internal transforms' invalid-chunk contract) while a clean shutdown
  // is already waiting for write acknowledgment; runAction upgrades the
  // clean close into a pipe failure with this reason. See
  // onWriteRejectedNonFatally.
  let pendingNonFatalWriteFailure: { reason: unknown } | undefined;

  const shutdownWithAction = (
    action: (() => Promise<unknown>) | undefined,
    error?: { reason: unknown }
  ): void => {
    if (shuttingDown) return;
    shuttingDown = true;

    const runAction = (): void => {
      waitingForWrites = false;
      // A non-fatal tail-write rejection recorded during the
      // acknowledgment wait upgrades a CLEAN shutdown into a failure
      // (the C++ pipe, which awaits each write, can never reach its
      // close step past a failed write). Shutdowns that already carry
      // an error keep it - first cause wins.
      const upgrade =
        error === undefined ? pendingNonFatalWriteFailure : undefined;
      const finalError = upgrade ?? error;
      if (upgrade !== undefined) failPump();
      const finalAction =
        upgrade === undefined ? action : failureAction(upgrade.reason);
      if (finalAction === undefined) {
        finalize(finalError);
        return;
      }
      PromisePrototypeThen(
        finalAction(),
        () => finalize(finalError),
        (actionError: unknown) => finalize({ reason: actionError })
      );
    };

    // Spec: if dest is writable with no close queued or in flight, write
    // the chunks that have been read and wait until every chunk that has
    // been read has been written. A read pending now can still deliver a
    // chunk; readNextChunk writes it while the wait lasts.
    const destState = writableInternals.getState(destination);
    if (
      destState === 'writable' &&
      !writableInternals.closeQueuedOrInFlight(destination)
    ) {
      waitingForWrites = true;
      waitForWrites(runAction);
    } else {
      runAction();
    }
  };

  const onSourceErrored = (e: unknown): void => {
    shutdownWithAction(
      preventAbort
        ? undefined
        : () => writableInternals.writableStreamAbort(destination, e),
      { reason: e }
    );
  };

  // Whether the cancel just asked of the source failed to convert its reason,
  // which leaves the source readable (ID-31). C++ rejects a pipe under way
  // with the reason itself then, and one still starting with what the
  // conversion threw.
  const cancelRefused = (): boolean =>
    getReadableStreamGetState(source) === 'readable';

  // cpp-compat: without pipe_to_backward_propagation, C++ cancels the
  // source (unless preventCancel) and releases both streams at once,
  // ignoring the cancel's outcome. An error found at the pipe's start, or
  // after the pipe's write failed, rejects the pipe at once, with the
  // write's error in the latter case. Otherwise C++ leaves the pipe to its
  // loop, which settles it once its pending read or write settles: with the
  // write's error if that fails, and otherwise by resolving it. Here the
  // release rejects a pending read at once, so with no write in flight the
  // pipe resolves now; C++ leaves the read to the source, so with
  // preventCancel a source that never settles it leaves the pipe pending
  // forever.
  const shutDownWithoutBackwardPropagation = (reason: unknown): void => {
    if (shuttingDown) return;
    shuttingDown = true;
    if (!preventCancel) {
      const cancelled = readableStreamCancel(source, reason);
      if (cancelRefused()) {
        releaseBoth();
        PromisePrototypeThen(cancelled, undefined, (e: unknown) =>
          reject(started ? reason : e)
        );
        return;
      }
      markPromiseHandled(cancelled);
    }
    releaseBoth();
    if (!started) {
      reject(reason);
      return;
    }
    const settle = (): void => {
      if (failedWrite === undefined) resolve();
      else reject(failedWrite.reason);
    };
    if (unsettledWrites > 0 && failedWrite === undefined) waitForWrites(settle);
    else settle();
  };

  const onDestErrored = (e: unknown): void => {
    if (legacyBackward) {
      shutDownWithoutBackwardPropagation(e);
      return;
    }
    if (jsDestination) {
      endWithJsDestination(e);
      return;
    }
    if (failPump()) {
      shutdownWithAction(failureAction(e), { reason: e });
      return;
    }
    shutdownWithAction(
      preventCancel ? undefined : () => readableStreamCancel(source, e),
      { reason: e }
    );
  };

  const onDestClosedEarly = (): void => {
    onDestErrored(new TypeError(pipeDestinationClosed));
  };

  // cpp-compat (PP-4): once a JavaScript-backed destination has closed or
  // errored, C++ cancels the source (unless preventCancel) and releases both
  // streams at once, before pipeTo() returns if it was closed or errored
  // already, and rejects the pipe once the cancel settles.
  // cpp-compat (PP-20): a failed cancel rejects the pipe with its error.
  const endWithJsDestination = (reason: unknown): void => {
    if (shuttingDown) return;
    shuttingDown = true;
    const cancelled = preventCancel
      ? PromiseResolve()
      : readableStreamCancel(source, reason);
    const refused = started && !preventCancel && cancelRefused();
    releaseBoth();
    PromisePrototypeThen(
      cancelled,
      () => reject(reason),
      (e: unknown) => reject(refused ? reason : e)
    );
  };

  // cpp-compat (PP-4): C++ notices a JavaScript-backed destination's close
  // as it completes.
  const onJsDestinationClosed = (): void => {
    if (holdingClosingDestination) {
      releaseClosingDestination();
      return;
    }
    const reason = new TypeError(pipeDestinationClosed);
    if (legacyBackward) {
      shutDownWithoutBackwardPropagation(reason);
      return;
    }
    endWithJsDestination(reason);
  };

  // cpp-compat (PP-22): when a JavaScript-backed destination's close,
  // queued or in flight since before the pipe, refuses the pipe's write,
  // C++ fails the pipe with the write's error as the write's promise
  // settles, a microtask later, doing nothing else meanwhile. A close that
  // completes first ends the pipe as onJsDestinationClosed does, which
  // without pipe_to_backward_propagation rejects it with the write's error.
  // Otherwise C++ releases the source, canceling it with that error unless
  // preventCancel, but not the destination, which stays locked until it
  // closes or errors. Without pipe_to_backward_propagation the pipe rejects
  // at once, and otherwise once the cancel settles, or with the cancel's
  // error if it fails.
  const refuseWrite = (e: unknown): void => {
    refusedWrite = true;
    if (legacyBackward) failedWrite = { reason: e };
    PromisePrototypeThen(PromiseResolve(), () => {
      refusedWrite = false;
      unsettledWrites--;
      if (!shuttingDown) failOnClosingJsDestination(e);
    });
  };

  const failOnClosingJsDestination = (e: unknown): void => {
    shuttingDown = true;
    const cancelled = preventCancel
      ? undefined
      : readableStreamCancel(source, e);
    if (cancelled !== undefined) markPromiseHandled(cancelled);
    setReadableStreamPipeDestination(source, undefined);
    readableStreamReaderGenericRelease(reader, kInternalReleaseError);
    abortRegistration?.remove();
    holdingClosingDestination = true;
    if (legacyBackward || cancelled === undefined) {
      reject(e);
      return;
    }
    PromisePrototypeThen(
      cancelled,
      () => reject(e),
      (cancelError: unknown) => reject(cancelError)
    );
  };

  const releaseClosingDestination = (): void => {
    holdingClosingDestination = false;
    writableInternals.setReadyHook(destination, undefined);
    writableInternals.setCloseHook(destination, undefined);
    writableInternals.writerRelease(writer, kInternalReleaseError);
  };

  // cpp-compat (PP-9): a plain close() rejects on a closed destination.
  const closeDestination = jsDestination
    ? () => writableInternals.writerClose(writer)
    : () => writableInternals.writerCloseWithErrorPropagation(writer);

  const onSourceDone = (): void => {
    if (preventClose) {
      shutdownWithAction(undefined);
      return;
    }
    keepWriterLock =
      internalDestination &&
      !readableStreamIsCppInternal(source) &&
      writableInternals.getState(destination) === 'writable' &&
      !writableInternals.closeQueuedOrInFlight(destination);
    shutdownWithAction(closeDestination);
  };

  // Runs `actions` in parallel and settles when all have settled,
  // rejecting with the first failure (spec: shutdown actions run in
  // parallel).
  const combineShutdownActions = (
    actions: (() => Promise<unknown>)[]
  ): Promise<void> => {
    let remaining = actions.length;
    let failed: { reason: unknown } | undefined;
    const all = PromiseWithResolvers() as PromiseWithResolversType<void>;
    for (let i = 0; i < actions.length; i++) {
      const action = actions[i] as () => Promise<unknown>;
      let settled: Promise<unknown>;
      try {
        settled = action();
      } catch (e) {
        settled = PromiseReject(e);
      }
      PromisePrototypeThen(
        settled,
        () => {
          if (--remaining === 0) {
            if (failed !== undefined) {
              all.reject(failed.reason);
            } else {
              all.resolve();
            }
          }
        },
        (e: unknown) => {
          failed ??= { reason: e };
          if (--remaining === 0) all.reject(failed.reason);
        }
      );
    }
    return all.promise;
  };

  // The shutdown action of an abort signal's abort algorithm (spec step
  // 14.1), which a non-fatal write rejection shares, as the C++ pipe
  // treats a rejected write: abort the destination (unless preventAbort)
  // and cancel the source (unless preventCancel) with `reason`, in
  // parallel. Undefined when both are prevented. A failed kj pump errors
  // the source first instead (PP-23).
  const failureAction = (
    reason: unknown
  ): (() => Promise<unknown>) | undefined => {
    const actions: (() => Promise<unknown>)[] = [];
    if (pumpFailed) {
      ArrayPrototypePush(actions, () => {
        errorPumpedSource(source, reason);
        return PromiseResolve(undefined);
      });
    }
    if (!preventAbort) {
      ArrayPrototypePush(actions, () =>
        // Spec step 14.1.3: only abort if dest is still writable.
        writableInternals.getState(destination) === 'writable'
          ? writableInternals.writableStreamAbort(destination, reason)
          : PromiseResolve(undefined)
      );
    }
    if (!preventCancel && !pumpFailed) {
      ArrayPrototypePush(actions, () =>
        // Spec step 14.1.4: only cancel if source is still readable.
        getReadableStreamGetState(source) === 'readable'
          ? readableStreamCancel(source, reason)
          : PromiseResolve(undefined)
      );
    }
    return actions.length === 0
      ? undefined
      : () => combineShutdownActions(actions);
  };

  // Workerd extension: the internal transforms (identity, compression)
  // reject an invalid chunk's write NON-FATALLY, leaving the destination
  // writable - a state unreachable under pure WHATWG semantics, where any
  // sink rejection errors the destination (and the closed-promise
  // observer handles it). Without this, the failed chunk would be
  // silently dropped and the pipe would complete. Match the C++ pipe
  // outcome instead: treat the rejection as a pipe failure.
  const onWriteRejectedNonFatally = (e: unknown): void => {
    failPump();
    shutdownWithAction(failureAction(e), { reason: e });
  };

  // Every write's request. The writable settles it from inside its own
  // steps, where a fatal rejection has yet to error the destination, so
  // the rejection is handled a microtask later, as a reaction to a write
  // promise would be; and ahead of the shutdown's check for settled
  // writes.
  const writeRequest = {
    resolve(): void {
      if (--unsettledWrites === 0 && afterWrites !== undefined) {
        checkWritesSettled();
      }
      // cpp-compat: C++ reads the next chunk once the write's promise has
      // settled.
      if (cppCompat) PromisePrototypeThen(PromiseResolve(), pump);
    },
    reject(e: unknown): void {
      // While the pipe runs, only the pipe can close its destination, and
      // it does so once shutting down. A close queued or in flight here
      // was requested before the pipe, and refused this write.
      if (
        jsDestination &&
        !shuttingDown &&
        writableInternals.closeQueuedOrInFlight(destination)
      ) {
        refuseWrite(e);
        return;
      }
      if (legacyBackward) failedWrite = { reason: e };
      PromisePrototypeThen(PromiseResolve(), () => {
        onWriteRejected(e);
      });
      if (--unsettledWrites === 0 && afterWrites !== undefined) {
        checkWritesSettled();
      }
    },
  };

  // Spec: an abort algorithm, not an 'abort' listener, so a synthetic event
  // cannot abort the pipe and a user listener cannot prevent it.
  if (signal !== undefined) {
    const abortAlgorithm = (): void => {
      const abortReason = AbortSignalReasonGet(signal);
      // cpp-compat (ID-U4): C++ cancels the kj pump's write in an internal
      // sink, which the shutdown would otherwise wait for.
      if (!shuttingDown && failPump()) {
        writableInternals.callPipeAbortHook(destination, writeRequest);
      }
      shutdownWithAction(failureAction(abortReason), { reason: abortReason });
    };
    if (AbortSignalAbortedGet(signal)) {
      abortAlgorithm();
    } else {
      abortRegistration = addAbortAlgorithm(signal, abortAlgorithm);
    }
  }

  // The spec's shutdown conditions, "applied in order":
  //   1. Source errored  ->  abort dest
  //   2. Dest errored   ->  cancel source
  //   3. Source closed   ->  close dest
  //   4. Dest close-queued/closed  ->  TypeError + cancel source
  // Checked at pipe start (terminal states shut down synchronously in this
  // priority) and before the pump reads. Returns whether the pipe is
  // shutting down.
  // cpp-compat: C++'s loop for a JavaScript-backed destination also counts
  // an erroring destination as errored at the pipe's start.
  const checkConditions = (): boolean => {
    if (shuttingDown) return true;
    const srcState = getReadableStreamGetState(source);
    if (srcState === 'errored') {
      onSourceErrored(getReadableStreamStoredError(source));
      return true;
    }
    const destState = writableInternals.getState(destination);
    if (
      destState === 'errored' ||
      (!started && jsDestination && destState === 'erroring')
    ) {
      onDestErrored(writableInternals.getStoredError(destination));
      return true;
    }
    if (srcState === 'closed') {
      onSourceDone();
      return true;
    }
    if (
      destState === 'closed' ||
      (!jsDestination && writableInternals.closeQueuedOrInFlight(destination))
    ) {
      onDestClosedEarly();
      return true;
    }
    return false;
  };
  checkConditions();
  started = true;

  // cpp-compat (ID-15): C++ does not pump an identity readable, or a tee
  // branch of one, into an identity writable. The pipe fails once it has
  // taken both locks and passed its start checks, and the locks stay held.
  // Callers turn the throw into the promise's rejection, except
  // pipeThrough(), which throws it as C++ does.
  if (cppCompat && !shuttingDown && pipeHitsIdentityWall(source, destination)) {
    abortRegistration?.remove();
    throw new TypeError(
      'Inter-TransformStream ReadableStream.pipeTo() is not implemented.'
    );
  }

  // A pipe that runs past its start, not aborted and with neither end
  // closed or errored, warns if it closes a cycle, and records its
  // destination for the cycle check of a later pipe (finalize clears it).
  if (!shuttingDown) {
    const cycleLength = pipeCycleLength(source, destination);
    if (cycleLength > 0) logWarningOnce(pipeCycleWarning(cycleLength));
    setReadableStreamPipeDestination(source, destination);
  }

  // A rejection that leaves the destination WRITABLE is the internal
  // transforms' non-fatal invalid-chunk rejection - fail the pipe with it
  // (see onWriteRejectedNonFatally). Fatal rejections error the
  // destination and are handled by the closed-promise observer instead.
  // When a clean shutdown is already waiting for acknowledgment, record
  // the failure for runAction's upgrade path.
  const onWriteRejected = (e: unknown): void => {
    if (writableInternals.getState(destination) !== 'writable') return;
    if (shuttingDown) {
      pendingNonFatalWriteFailure ??= { reason: e };
      return;
    }
    onWriteRejectedNonFatally(e);
  };

  const writeChunk = (chunk: R): void => {
    if (internalDestination && !isPipeableBytes(chunk)) {
      PromisePrototypeThen(
        writableInternals.writableStreamAbort(
          destination,
          new TypeError(pipeChunkNotBytes)
        ),
        undefined,
        () => {}
      );
      return;
    }
    unsettledWrites++;
    writableInternals.writerWriteWithRequest(writer, chunk, writeRequest);
  };

  // Spec: no reads while the writer's desiredSize is <= 0 or null.
  // cpp-compat: C++ reads whenever no write is in flight.
  const destinationDesiresChunks = (): boolean =>
    writableInternals.getState(destination) === 'writable' &&
    (jsDestination || !writableInternals.closeQueuedOrInFlight(destination)) &&
    (cppCompat
      ? unsettledWrites === 0
      : !writableInternals.hasBackpressure(destination));

  let pumping = false;
  let readPending = false;

  // Moves buffered chunks while the destination desires them, then reads
  // the next chunk if none is buffered. A write ends the batch
  // synchronously when a size() or sink callback errors the destination or
  // aborts the pipe; an asynchronous write rejection shuts the pipe down
  // when it arrives. Write completions reach the pump through the ready
  // hook, never while it runs.
  const pump = (): void => {
    if (pumping || readPending || heldBehindEarlierWrites || refusedWrite) {
      return;
    }
    // cpp-compat (PP-24): C++ pipes into an internal stream one step at a
    // time, and finds that the source has closed only once the write in
    // flight has settled, after checking the signal (a kj pump reads the
    // source's end only then). Until then an abort or a failed write fails
    // the pipe.
    if (internalDestination && unsettledWrites > 0) return;
    pumping = true;
    try {
      while (!checkConditions() && destinationDesiresChunks()) {
        // cpp-compat: C++ waits for a read promise even for a buffered
        // chunk.
        const result = cppCompat
          ? undefined
          : pipeReadBuffered<R>(reader, source);
        if (result === undefined) {
          readNextChunk();
          return;
        }
        if (result.done) {
          onSourceDone();
          return;
        }
        writeChunk(result.value as R);
      }
    } finally {
      pumping = false;
    }
  };

  const readNextChunk = (): void => {
    readPending = true;
    PromisePrototypeThen(
      defaultReaderReadInternal<R>(reader, source),
      (result: ReadableStreamReadResult<R>) => {
        readPending = false;
        if (shuttingDown) {
          // A chunk read while the shutdown waits for writes is written,
          // and the wait extends to its write. Once the wait is over the
          // chunk is dropped. The result arrives asynchronously, so when
          // the shutdown has no write to wait for, even a chunk enqueued
          // in the shutdown's turn arrives too late. cpp-compat: C++
          // drops it whenever the read completes after the shutdown began.
          if (
            !cppCompat &&
            waitingForWrites &&
            !result.done &&
            writableInternals.willAcceptWrite(destination)
          ) {
            writeChunk(result.value as R);
          }
          return;
        }
        if (result.done) {
          onSourceDone();
          return;
        }
        writeChunk(result.value as R);
        pump();
      },
      (e: unknown) => {
        readPending = false;
        if (!shuttingDown) onSourceErrored(e);
      }
    );
  };

  // ---- Reactive shutdown triggers (spec: "in parallel") ----
  // Forward close/error propagation from the source. A close reaches the
  // pump, which propagates it once the chunk of a pending read is written.
  PromisePrototypeThen(
    getGenericReaderClosedPromise(reader),
    pump,
    (e: unknown) => {
      if (!shuttingDown) onSourceErrored(e);
    }
  );

  // Backward error propagation: destination errors cancel the source.
  PromisePrototypeThen(
    writableInternals.getWriterClosedPromise(writer),
    undefined,
    (e: unknown) => {
      if (holdingClosingDestination) {
        releaseClosingDestination();
      } else if (!shuttingDown) {
        onDestErrored(e);
      }
    }
  );

  if (earlierWrites !== undefined) {
    const release = (): void => {
      heldBehindEarlierWrites = false;
      if (afterWrites !== undefined) {
        checkWritesSettled();
      } else {
        pump();
      }
    };
    PromisePrototypeThen(earlierWrites, release, release);
  }

  // The first pump runs once the writer is ready; later ones from the
  // ready hook and from reads. cpp-compat: C++ reads at once, and then
  // after each write.
  if (!shuttingDown) {
    if (jsDestination) {
      writableInternals.setCloseHook(destination, onJsDestinationClosed);
    }
    if (cppCompat) {
      pump();
    } else {
      writableInternals.setReadyHook(destination, pump);
      PromisePrototypeThen(
        writableInternals.getWriterReadyPromise(writer),
        pump,
        () => {}
      );
    }
  }

  return promise;
}

// ---------------------------------------------------------------------------
// ReadableStream.from(): spec ReadableStreamFromIterable over WebIDL's
// async_sequence<any> (conversion, "open", "get the next value", "close"),
// with ECMA-262's CreateAsyncFromSyncIterator for a sync iterable. The
// user's methods are read exactly when the spec reads them: @@asyncIterator
// and @@iterator through GetMethod (a Get; no `in` checks), `next` once when
// the iterator is opened, `return` at each cancel.
//
// INTENTIONAL SPEC DIVERGENCE (readable ledger #29): for a sync iterable, the
// operations run in spec order but not on the spec's schedule. The spec
// reacts to "a promise resolved with" the async-from-sync wrapper's
// next()/return() promise; here the wrapper's continuation is reacted to
// directly. A read or cancel thus settles two microtasks earlier than the
// spec has it, and one whose sync next()/return() throws settles in the same
// tick as an async iterator's, where the spec has it two microtasks later.
// Nothing looks up `then` on the wrapper's promise. Matching the spec would
// cost two microtasks and a Promise.prototype.then lookup per chunk on the
// from(array) path.

const kFromStrategy = ObjectFreeze({
  __proto__: kNullProtoObject,
  highWaterMark: 0,
});

type IteratorMethod = (this: unknown, ...args: unknown[]) => unknown;

// Spec GetMethod: undefined and null both mean "absent".
function getIteratorMethod(
  value: object,
  key: PropertyKey,
  message: string
): IteratorMethod | undefined {
  const method = (value as Record<PropertyKey, unknown>)[key];
  if (method == null) return undefined;
  if (typeof method !== 'function') throw new TypeError(message);
  return method as IteratorMethod;
}

// Spec GetIteratorFromMethod: the iterator must be an object, and its
// `next` is read once, here. A `next` that is not callable fails each pull
// (Call), not the open.
type BoundNext = ((iterator: object) => unknown) | undefined;
function openIterator(
  iterable: object,
  method: IteratorMethod
): { iterator: object; next: BoundNext } {
  const iterator: unknown = FunctionPrototypeCall(method, iterable);
  if (!isObject(iterator)) {
    throw new TypeError('The iterator method must return an object');
  }
  const next = (iterator as { next?: unknown }).next;
  return {
    iterator,
    next:
      typeof next === 'function'
        ? (uncurryThis(next as IteratorMethod) as BoundNext)
        : undefined,
  };
}

// Spec IteratorNext without a value: the result must be an object.
function iteratorNext(iterator: object, next: BoundNext): object {
  if (next === undefined) {
    throw new TypeError('The iterator next method is not a function');
  }
  const result = next(iterator);
  if (!isObject(result)) {
    throw new TypeError('The result of next() must be an object');
  }
  return result;
}

// Spec IteratorClose with a throw completion: return() runs, and anything
// thrown while reading or calling it is dropped in favor of the original
// error.
function closeSyncIteratorAfterError(iterator: object): void {
  try {
    const returnMethod = getIteratorMethod(
      iterator,
      'return',
      iteratorReturnNotFunction
    );
    if (returnMethod !== undefined)
      FunctionPrototypeCall(returnMethod, iterator);
  } catch {
    // The original error wins.
  }
}

// The %AsyncFromSyncIteratorPrototype% continuation: `done` is read before
// `value`, and the value is awaited through PromiseResolve. With
// closeOnRejection (next(), not return()), a value that cannot be resolved
// or that rejects while `done` is false closes the sync iterator.
// cpp-compat (RS-28): jsg::AsyncGenerator leaves the sync iterator open,
// so the flag-off caller passes closeOnRejection false.
function asyncFromSyncContinuation(
  iterator: object,
  result: object,
  closeOnRejection: boolean,
  onFulfilled: (value: unknown, done: boolean) => void
): Promise<void> {
  let done: boolean;
  let valueWrapper: Promise<unknown>;
  try {
    done = !!(result as { done?: unknown }).done;
    const value = (result as { value?: unknown }).value;
    try {
      valueWrapper = PromiseResolve(value);
    } catch (e) {
      if (!done && closeOnRejection) closeSyncIteratorAfterError(iterator);
      throw e;
    }
  } catch (e) {
    return PromiseReject(e);
  }
  return PromisePrototypeThen(
    valueWrapper,
    (value: unknown) => onFulfilled(value, done),
    done || !closeOnRejection
      ? undefined
      : (e: unknown) => {
          closeSyncIteratorAfterError(iterator);
          throw e;
        }
  ) as Promise<void>;
}

// The steps of WebIDL "close an async iterator" up to calling the
// iterator's return() with the reason: without a return() the close
// resolves at once, and a throw from looking it up or calling it rejects
// the close. `settle` continues from what return() returned.
function closeIterator(
  iterator: object,
  reason: unknown,
  settle: (returnResult: unknown) => Promise<void>
): Promise<void> {
  let returnResult: unknown;
  try {
    const returnMethod = getIteratorMethod(
      iterator,
      'return',
      iteratorReturnNotFunction
    );
    if (returnMethod === undefined) {
      return PromiseResolve(undefined);
    }
    returnResult = FunctionPrototypeCall(returnMethod, iterator, reason);
  } catch (e) {
    return PromiseReject(e);
  }
  return settle(returnResult);
}

// WebIDL "close an async iterator" on the user's async iterator.
function closeAsyncIterator(iterator: object, reason: unknown): Promise<void> {
  return closeIterator(
    iterator,
    reason,
    (returnResult) =>
      PromisePrototypeThen(
        promiseResolvedWith(returnResult),
        (iterResult: unknown) => {
          if (!isObject(iterResult)) {
            throw new TypeError(asyncIteratorReturnNotObject);
          }
        }
      ) as Promise<void>
  );
}

// WebIDL "close an async iterator" on the async-from-sync wrapper of the
// user's sync iterator: the wrapper's return() calls the sync return() with
// the reason, checks for an object, and resolves its `value` (after reading
// `done`); the wrapper's own result is always an object. As for next(), the
// continuation is reacted to directly (ledger #29).
function closeSyncIterator(iterator: object, reason: unknown): Promise<void> {
  return closeIterator(iterator, reason, (result) => {
    if (!isObject(result)) {
      return PromiseReject(new TypeError(syncIteratorReturnNotObject));
    }
    if (cppCompat) return closeSyncIteratorAsCpp(result);
    return asyncFromSyncContinuation(iterator, result, false, () => {});
  });
}

// Reads `key` of `object`, running any getter, for jsg's lookups whose
// value is not used.
function readProperty(object: object, key: string): unknown {
  return (object as Record<string, unknown>)[key];
}

// cpp-compat (RS-28, RS-29): jsg::AsyncGenerator reads `done` and `value`
// of the sync return()'s result, but does not resolve the value, and
// settles the cancel a tick after it returns.
function closeSyncIteratorAsCpp(result: object): Promise<void> {
  try {
    readProperty(result, 'done');
    readProperty(result, 'value');
  } catch (e) {
    return PromiseReject(e);
  }
  return PromisePrototypeThen(
    PromisePrototypeThen(PromiseResolve(), () => {}),
    () => {}
  ) as Promise<void>;
}

function readableStreamFromIterable<R>(
  asyncIterable: unknown
): ReadableStream<R> {
  // WebIDL async_sequence conversion.
  if (!isObject(asyncIterable)) {
    throw new TypeError('The argument must be sync or async iterable');
  }
  const iterable = asyncIterable;
  const asyncMethod = getIteratorMethod(
    iterable,
    SymbolAsyncIterator,
    'The @@asyncIterator method is not a function'
  );
  let source: UnderlyingDefaultSource<R>;
  if (asyncMethod !== undefined) {
    const { iterator, next } = openIterator(iterable, asyncMethod);
    // WebIDL "get the next value".
    const pull = (
      controller: ReadableStreamDefaultControllerType
    ): Promise<void> => {
      // cpp-compat (RS-28): jsg::AsyncGenerator ends the stream when
      // `next` is not callable.
      if (cppCompat && next === undefined) {
        defaultControllerClose(controller);
        return PromiseResolve();
      }
      let nextResult: object;
      try {
        nextResult = iteratorNext(iterator, next);
      } catch (e) {
        return PromiseReject(e);
      }
      return PromisePrototypeThen(
        promiseResolvedWith(nextResult),
        (iterResult: unknown) => {
          if (!isObject(iterResult)) {
            throw new TypeError('The result of next() must be an object');
          }
          const done = (iterResult as { done?: unknown }).done;
          // cpp-compat (RS-28): jsg::AsyncGenerator reads the final
          // result's value too.
          const value =
            done && !cppCompat
              ? undefined
              : (iterResult as { value?: unknown }).value;
          if (done) {
            defaultControllerClose(controller);
          } else {
            defaultControllerEnqueue(controller, value);
          }
        }
      ) as Promise<void>;
    };
    const cancel = (reason: unknown): Promise<void> => {
      return closeAsyncIterator(iterator, reason);
    };
    source = new UnderlyingSourceRecord<R, UnderlyingDefaultSource<R>>(
      undefined, // autoAllocateChunkSize
      cancel, // cancel
      undefined, // expectedLength
      pull, // pull
      undefined, // start
      undefined // type
    ) as UnderlyingDefaultSource<R>;
  } else {
    const syncMethod = getIteratorMethod(
      iterable,
      SymbolIterator,
      'The @@iterator method is not a function'
    );
    if (syncMethod === undefined) {
      throw new TypeError('The argument must be sync or async iterable');
    }
    const { iterator, next } = openIterator(iterable, syncMethod);
    // The async-from-sync wrapper's next(), then "get the next value" on
    // its result, which is always an object: nothing more to check. The
    // continuation is reacted to directly (ledger #29; see above).
    const pull = (
      controller: ReadableStreamDefaultControllerType
    ): Promise<void> => {
      // cpp-compat (RS-28): as for an async iterator.
      if (cppCompat && next === undefined) {
        defaultControllerClose(controller);
        return PromiseResolve();
      }
      let result: object;
      try {
        result = iteratorNext(iterator, next);
      } catch (e) {
        return PromiseReject(e);
      }
      const deliver = (value: unknown, done: boolean): void => {
        if (done) {
          defaultControllerClose(controller);
        } else {
          defaultControllerEnqueue(controller, value);
        }
      };
      // cpp-compat (RS-29): jsg::AsyncGenerator hands a sync iterator's
      // result over a tick later.
      return asyncFromSyncContinuation(
        iterator,
        result,
        !cppCompat,
        cppCompat
          ? (value: unknown, done: boolean) =>
              PromisePrototypeThen(PromiseResolve(), () => {
                deliver(value, done);
              })
          : deliver
      );
    };
    const cancel = (reason: unknown): Promise<void> => {
      return closeSyncIterator(iterator, reason);
    };
    source = new UnderlyingSourceRecord<R, UnderlyingDefaultSource<R>>(
      undefined, // autoAllocateChunkSize
      cancel, // cancel
      undefined, // expectedLength
      pull, // pull
      undefined, // start
      undefined // type
    ) as UnderlyingDefaultSource<R>;
  }
  // C++ gates from() with the constructor's Error, once the argument has
  // converted: a non-iterable throws TypeError, and the iterator is opened.
  requireStreamConstructors('ReadableStream');
  return new ReadableStream<R>(source, kFromStrategy as QueuingStrategy<R>);
}

// Forks `from`, the consumer of a queued stream that tee() or detach() hands
// off, into a cursor for each of `owners` at from's exact position and byte
// offset, so partial entry consumption survives the fork. On a byte stream
// they are byte cursors, which take BYOB reads; they copy from's undelivered
// released bytes and take `onError` as their error callback (from's own when
// omitted: a detach moves the consumer, keeping its role); and the
// controller hears of the fork while from still holds its head. The caller
// removes `from` afterwards: removing the queue's only cursor before the new
// ones joined it would fire the all-cursors-gone hook, dropping the buffered
// entries and releasing the source.
function forkQueuedCursors<R>(
  controller: AnyReadableController | undefined,
  from: QueueCursorType<R, R>,
  owners: ReadableStream<R>[],
  onError?: ErrorStreamCallback
): QueueCursorType<R, R>[] {
  const queue = from.queue;
  const isBytes =
    controller !== undefined && isByteStreamController(controller);
  const wasSole = queue.singleCursor === from;
  const cursors: QueueCursorType<R, R>[] = [];
  for (let i = 0; i < owners.length; i++) {
    const owner = owners[i] as ReadableStream<R>;
    ArrayPrototypePush(
      cursors,
      isBytes
        ? new ByteStreamCursor(
            queue,
            owner,
            from as unknown as ByteStreamCursorType
          )
        : new QueueCursor(queue, owner, from)
    );
  }
  if (isBytes) {
    const fromBytes = from as unknown as ByteStreamCursorType;
    const errorCallback = onError ?? fromBytes.errorStreamCallback;
    for (let i = 0; i < cursors.length; i++) {
      const to = cursors[i] as unknown as ByteStreamCursorType;
      to.adoptReleasedBytes(fromBytes);
      to.errorStreamCallback = errorCallback;
    }
    byteControllerOnFork(
      controller as ReadableByteStreamController,
      fromBytes,
      wasSole
    );
  }
  return cursors;
}

// Marks a stream whose data has moved to another stream (tee, detach,
// extraction; see HANDED-OFF STREAMS in webstreams/AGENTS.md). It is
// disturbed, as the legacy C++ streams leave it, so a body that was teed
// reports bodyUsed and cannot become another body. It is locked by an
// internal reader that is never exposed: for good, except after a
// native+native pipe, which releases it once the pipe settles
// (finishNativePipe), as a pipe releases its reader.
function markHandedOff<R>(stream: ReadableStream<R>): void {
  setReadableStreamDisturbed(stream);
  acquireReadableStreamDefaultReader(stream);
}

let assertIsReadableStream: <W>(self: ReadableStream<W>) => void;

// Under legacyInstanceProperties, the stream's own `locked`.
let readableStreamOwnProperties: PropertyDescriptorMap | undefined = undefined;

class ReadableStream<R> {
  #controller?: AnyReadableController | undefined;
  #reader?:
    | ReadableStreamDefaultReaderType<R>
    | ReadableStreamBYOBReaderType
    | undefined;
  // The stream's own CONSUMER - the backend fence (see queue.ts and
  // webstreams/AGENTS.md). A QueueCursor/ByteStreamCursor for
  // queued (JS-backed) streams; a NativePullConduit for native streams.
  // The stream owns it (readers only borrow it while locked); created
  // during controller setup, removed on cancel/tee. A queued stream that
  // has been teed (the source's own stream, or a branch teed again) keeps
  // none: its former consumer's place in the queue went to the two
  // branches, and it is left permanently locked and disturbed. The
  // source's own stream still closes and errors with the source; a branch
  // teed again is closed at the tee (see readableStreamTee).
  #consumer?: StreamConsumerType<R> | undefined;
  #disturbed: boolean = false;
  // Whether this stream is a tee branch or detached copy (makeShell) of a
  // stream that had been read from, or was itself such a copy, before the
  // fork (see getReadableStreamExpectedLength).
  #forkedAfterRead: boolean = false;
  // For a husk, whether its dropped controller was C++-internal, and for a
  // shell made without a controller, whether the stream it copies is (see
  // readableStreamIsCppInternal). Unset on every other stream, which
  // consults its controller.
  #cppInternal?: boolean | undefined;
  #state: ReadableStreamState = 'readable';
  #storedError?: unknown;
  // The Node.js interop closed-promise (see kIsClosedPromise), created on
  // first request and settled by readableStreamClose/readableStreamError.
  // Terminal-state shells (tee and detach copies) never transition, so a
  // request against one is settled immediately from its state.
  #closedPromise?: PromiseWithResolversType<void> | undefined;
  // A transform pair's notification when the Node.js interop hook errors
  // this half (internalsForTransform.setInteropErrorHook). Dropped when the
  // stream leaves 'readable', so a settled half does not retain the pair.
  #interopErrorHook?: ((reason: unknown) => void) | undefined;
  // The destination of the pipe (pipeToInternal) reading this stream, for
  // the cycle check of a later pipe. Set while the pipe holds both locks.
  #pipeDestination?: WritableStreamType<R> | undefined;
  // The pending-closure gate (JsReadableStream::setPendingClosure): set by
  // the stream's owning object (a Socket) the moment its closure begins, so
  // that new reads, pipes, and tees fail fast with a descriptive error
  // instead of racing the teardown. Mirrors the legacy internal controller's
  // isPendingClosure checks; cancel and the teardown's own operations are
  // deliberately not gated. Carried by detach() to the detached stream.
  #pendingClosure: boolean = false;
  // The C++ bridge's EOF-signal resolver (JsReadableStream::onEof), armed by
  // getReadableStreamOnEof and fired by the native backend's source-driven
  // close hook (see the closeStream wiring in the constructor's native
  // branch). Only native-backed streams ever fire it: the legacy JS
  // controller never signals EOF, and the queued backend matches that.
  // Not carried by detach(): the husk's subscription stays dormant, like the
  // legacy eofResolverPair, which remains with the husk after a detach.
  #onEofResolver?: (() => void) | undefined;

  static {
    isReadableStream = (value: unknown) => {
      return isActualObject(value) && #state in value;
    };

    assertIsReadableStream = function <W>(self: ReadableStream<W>): void {
      if (!isReadableStream(self)) throw new TypeError('Illegal invocation');
    };

    setReadableStreamPendingClosure = <R>(stream: ReadableStream<R>) => {
      stream.#pendingClosure = true;
    };

    setReadableStreamInteropErrorHook = (stream, hook) => {
      stream.#interopErrorHook = hook;
    };

    getReadableStreamPipeDestination = (stream) => stream.#pipeDestination;
    setReadableStreamPipeDestination = (stream, destination) => {
      stream.#pipeDestination = destination;
    };

    dropReadableStreamController = (stream) => {
      stream.#cppInternal = readableStreamIsCppInternal(stream);
      stream.#controller = undefined;
      stream.#consumer = undefined;
    };

    closeReadableStreamHusk = (stream) => {
      dropReadableStreamController(stream);
      readableStreamClose(stream);
    };

    isReadableStreamPendingClosure = <R>(stream: ReadableStream<R>) => {
      return stream.#pendingClosure;
    };

    takeReadableStreamOnEof = <R>(stream: ReadableStream<R>) => {
      const resolve = stream.#onEofResolver;
      stream.#onEofResolver = undefined;
      return resolve;
    };

    getReadableStreamOnEof = <R>(stream: ReadableStream<R>) => {
      // The EOF signal for the sockets API (allowHalfOpen: false teardown):
      // resolves when a native source's EOF is observed through the conduit
      // (see the closeStream hook wiring in the constructor's native
      // branch). At most one subscription per stream (the C++ caller's
      // precondition); arming after the stream already closed never
      // resolves, matching the legacy signalEof/eofResolverPair behavior.
      // Queued streams never fire it (the legacy JS controller never
      // signals EOF).
      const { promise, resolve } =
        PromiseWithResolvers() as PromiseWithResolversType<void>;
      stream.#onEofResolver = resolve;
      return promise;
    };

    // The total the stream still has to deliver, if known: the C++ bridge's
    // length query (a body's Content-Length). A queued source's declaration
    // is its stream's total, and the controller, shared by every tee branch,
    // does not count what a stream has already passed. So a queued stream
    // reports it only while nothing has been read from it, nor, for a tee
    // branch or detached copy, before the fork. A native stream's forks are
    // fresh streams over sources that count what is left, and a disturbed
    // native stream cannot be pumped (extraction rejects it).
    getReadableStreamExpectedLength = <R>(stream: ReadableStream<R>) => {
      const controller = stream.#controller;
      if (controller === undefined) return undefined;
      if (cppCompat) {
        // cpp-compat (RB-44, RS-35): C++ gives a tee branch of a
        // standard stream no length; its internal streams' branches keep
        // theirs.
        const core = queuedCoreOf(controller);
        if (core?.teed === true && !core.cppInternal) return undefined;
        // cpp-compat (ID-26): C++'s FixedLengthStream counts down what is
        // read from it, and a tee branch adds what it holds unread, so a
        // stream, or a branch teed after a read, carries what it has left.
        if (core?.cppInternal === true) {
          return controllerLengthLeft(
            controller,
            stream.#consumer as StreamConsumerType<unknown> | undefined
          );
        }
      }
      if (
        !isNativeController(controller) &&
        (stream.#disturbed || stream.#forkedAfterRead)
      ) {
        return undefined;
      }
      return getControllerExpectedLength(controller);
    };

    getReadableStreamNativeSource = <R>(stream: ReadableStream<R>) => {
      const controller = stream.#controller;
      if (controller !== undefined && isNativeController(controller)) {
        return nativeControllerPeekSource(controller);
      }
      return undefined;
    };

    isReadableStreamLocked = <R>(stream: ReadableStream<R>) => {
      // The spec definition (a reader is attached) works unchanged for this
      // implementation: tee() keeps the parent locked permanently via a
      // real, never-exposed internal reader, and the pipe/draining paths
      // hold ordinary reader locks.
      return stream.#reader !== undefined;
    };

    isReadableStreamUnusable = <R>(stream: ReadableStream<R>) => {
      assertIsReadableStream(stream);
      return stream.#disturbed || isReadableStreamLocked(stream);
    };

    readableStreamCancel = <R>(stream: ReadableStream<R>, reason?: unknown) => {
      stream.#disturbed = true;
      const state = stream.#state;
      if (state === 'closed') {
        return PromiseResolve();
      }
      if (state === 'errored') {
        return PromiseReject(stream.#storedError);
      }
      // cpp-compat (ID-20, CP-12): C++'s internal streams reject the reads
      // pending at the cancel with the reason, which reaches them through a
      // KJ exception ("Stream was cancelled." for none). The conversion can
      // run user code, a getter on the reason: if that throws, the cancel
      // rejects with what it threw and the stream stays as it was (ID-31).
      let pendingReadRejection: (() => unknown) | undefined;
      let sourceReason = reason;
      if (cppCompat && readableStreamIsCppInternal(stream)) {
        const internal = stream.#controller;
        const native = internal !== undefined && isNativeController(internal);
        let rejection: unknown;
        try {
          if (native) sourceReason = convertStreamReason(reason);
          rejection = tunnelStreamReason(sourceReason, true);
        } catch (e) {
          return PromiseReject(e);
        }
        // The getter may have ended the stream itself.
        if (stream.#state !== 'readable') {
          return readableStreamCancel(stream, reason);
        }
        pendingReadRejection = () => rejection;
        // The identity and compression streams' source takes the converted
        // reason too, so that the getters run once.
        if (!native) sourceReason = rejection;
      }
      // Close FIRST (spec ReadableStreamCancel): transitions state and
      // resolves the attached reader's closedPromise.
      readableStreamClose(stream);
      const consumer = stream.#consumer;
      const controller = stream.#controller;
      let cancelPromise: Promise<void> = PromiseResolve();
      // BACKEND-BLIND: the STREAM layer owns the source-cancel POLICY (the
      // controller's consumer-leaving rule: only the last consumer of a
      // teed queue cancels the source, with every departed consumer's
      // reason; the others wait for it) and hands it to the consumer, which
      // owns the teardown MECHANICS (resolve reads as done, ordering vs
      // removal, last-consumer determination). See
      // StreamConsumer.cancelStream in queue.ts.
      const decideSourceCancel = (isLastConsumer: boolean): Promise<void> => {
        if (controller === undefined) {
          return PromiseResolve();
        }
        return controllerConsumerLeaving(
          controller,
          sourceReason,
          isLastConsumer
        );
      };
      if (consumer !== undefined) {
        cancelPromise = consumer.cancelStream(
          reason,
          decideSourceCancel,
          pendingReadRejection
        );
        stream.#consumer = undefined;
        // With close requested, the consumers that remain may all have
        // drained: the source has then ended, and this cancel, parked for
        // the source's end, settles.
        if (controller !== undefined) controllerMaybeCloseStream(controller);
      }
      // Per spec the returned promise fulfills with undefined.
      return PromisePrototypeThen(
        cancelPromise,
        () => undefined
      ) as Promise<void>;
    };

    acquireReadableStreamDefaultReader = <R>(stream: ReadableStream<R>) => {
      return new ReadableStreamDefaultReader<R>(stream);
    };

    acquireReadableStreamBYOBReader = <R>(stream: ReadableStream<R>) => {
      return new ReadableStreamBYOBReader(
        stream as unknown as ReadableStream<ArrayBufferView>
      );
    };

    readableStreamPipeThroughTo = <R>(
      source: ReadableStream<R>,
      destination: WritableStreamType<R>,
      options: ConvertedPipeOptions
    ) => {
      // The pending-closure gate (see #pendingClosure). The prototype
      // pipeThrough reaches pipeToInternal through here WITHOUT passing
      // readableStreamPipeTo's precondition block, so the gate applies
      // again at this junction. Like the legacy controller's gate (which
      // rejects before any locking), the rejection happens before
      // pipeToInternal locks the endpoints or touches the transform; the
      // prototype method marks the pipe promise handled, so this surfaces
      // exactly like legacy -- endpoints untouched, hidden rejection. It
      // is deliberately a rejection rather than a throw for the same
      // reason. (The pipeTo route re-checks harmlessly; its own gate also
      // guards the native+native fast path, which returns before reaching
      // here.)
      if (source.#pendingClosure) {
        return PromiseReject(pendingClosureError());
      }
      const aborted = cppAbortedPipeRejection(source, destination, options);
      if (aborted !== undefined) return aborted;
      return pipeToInternal(source, destination, options);
    };

    // The shared pipeTo implementation, used by both the prototype method
    // and the C++ bridge entry point (JsReadableStream::pipeTo dispatches
    // here via cppExports rather than through the user-patchable pipeTo
    // property -- the same captured-call discipline as cancel/tee). The
    // brand assert lives in the prototype method; the C++ arm passes
    // genuine handles by construction.
    readableStreamPipeTo = <R>(
      source: ReadableStream<R>,
      destination: WritableStreamType<R>,
      options: unknown = kNullProtoObject
    ): Promise<void> => {
      try {
        // WebIDL argument conversion first: the destination brand check,
        // then the options, all before the locked checks and before the
        // fast path below permanently consumes both endpoints. Both paths
        // receive the converted values and never re-read the user's object.
        if (!writableInternals.isWritableStream(destination)) {
          throw new TypeError(
            "Failed to execute 'pipeTo': destination is not a WritableStream"
          );
        }
        const converted = convertAndCheckPipe(
          source,
          destination,
          options,
          pipeToOptionsNotObject,
          pipeToDestinationLocked
        );
        const { preventAbort, preventCancel, preventClose } = converted;
        if (source.#pendingClosure) {
          throw pendingClosureError();
        }
        const aborted = cppAbortedPipeRejection(source, destination, converted);
        if (aborted !== undefined) return aborted;

        // PIPE DISPATCH: if both source and dest are native-backed, take
        // the fast path -- extract both and let the sink's pipeFrom hook
        // arrange the pipe entirely at the C++ layer. Private-slot reads
        // are non-destructive; extraction happens only
        // after both are confirmed. If both are native, pipeFrom MUST
        // exist (invariant -- its absence is a contract violation, not a
        // fallback trigger).
        //
        // Because extraction permanently consumes both endpoints, the fast
        // path is additionally gated on (a) no prevent* option -- the
        // legacy internal pipe leaves the un-prevented endpoint unlocked
        // and usable after the pipe settles (e.g. the socket-concatenation
        // pattern: body1.pipeTo(sock.writable, {preventClose: true})
        // followed by body2.pipeTo(sock.writable)), which extraction
        // cannot honor -- (b) both endpoints in their normal flowing
        // states, so pipes involving closed/errored endpoints reject with
        // the spec-mandated stored errors, and (c) no write queued or in
        // flight on the destination, since extraction would move the
        // native sink out from under it (e.g. a header written without
        // awaiting it, then the writer released). The JS pump handles all
        // of those cases (its writes queue behind the destination's
        // pending ones, and it releases both locks in its finalize).
        // TODO(streams-ts): revisit extending the fast path to the
        // prevent* options (e.g. reversible extraction) so those pipes can
        // also run entirely at the C++ layer.
        const sourceExtractor = (source as unknown as Record<symbol, unknown>)[
          kExtractNativeSource
        ] as ((this: ReadableStream<R>) => object) | undefined;
        const sinkExtractor = (
          destination as unknown as Record<symbol, unknown>
        )[kExtractNativeSink] as ((this: object) => object) | undefined;
        if (
          sourceExtractor !== undefined &&
          sinkExtractor !== undefined &&
          !preventAbort &&
          !preventCancel &&
          !preventClose &&
          !source.#disturbed &&
          source.#state === 'readable' &&
          writableInternals.getState(destination) === 'writable' &&
          // Closing must be propagated backward (and extraction would move
          // the native sink out from under its in-flight end()): a
          // close-queued destination takes the JS pump, which rejects it.
          !writableInternals.closeQueuedOrInFlight(destination) &&
          // A write queued before the controller started would reach the
          // extracted sink and be dropped, and pipeFrom() refuses a sink
          // with a write in flight.
          !writableInternals.writeQueuedOrInFlight(destination)
        ) {
          // Captured-call discipline: Function.prototype.call is patchable,
          // so call both extractors and the hook through the captured
          // FunctionPrototypeCall instead of .call().
          // cpp-compat (SK-3): C++ leaves the source readable while the pipe
          // runs, then closes it, or errors it with the pipe's error
          // (finishNativePipe).
          const nativeSource = cppCompat
            ? extractReadableStreamNativeSource(source, true)
            : FunctionPrototypeCall(sourceExtractor, source);
          const nativeSink = FunctionPrototypeCall(
            sinkExtractor,
            destination
          ) as Record<string, unknown>;
          const pipeFrom = nativeSink.pipeFrom as
            | ((source: object, opts: ConvertedPipeOptions) => Promise<void>)
            | undefined;
          // Extraction locked both endpoints with internal handles.
          const reader = source.#reader as object;
          const writer = writableInternals.getWriter(
            destination
          ) as WritableStreamDefaultWriterType<R>;
          // A failure to start the pipe ends both, as one of the pipe does.
          let piped: Promise<void>;
          try {
            if (pipeFrom === undefined) {
              throw new TypeError(
                'Native sink is missing the required pipeFrom hook'
              );
            }
            piped = FunctionPrototypeCall(
              pipeFrom,
              nativeSink,
              nativeSource,
              converted
            );
          } catch (e) {
            piped = PromiseReject(e);
          }
          return finishNativePipe(piped, source, reader, destination, writer);
        }
        return readableStreamPipeThroughTo(source, destination, converted);
      } catch (e) {
        return PromiseReject(e);
      }
    };

    readableStreamErrorBranch = <R>(
      stream: ReadableStream<R>,
      reason: unknown
    ) => {
      if (stream.#state !== 'readable') return;
      const controller = stream.#controller;
      if (controller === undefined) return;
      // QUEUED INVARIANT: a tee branch of a queued stream - its consumer is
      // necessarily a QueueCursor (tee precedent); sanctioned cast.
      const cursor = stream.#consumer as QueueCursorType<R, R> | undefined;
      if (cursor === undefined) return;
      stream.#consumer = undefined;
      // The stream errors before its pending reads reject (spec
      // ReadableStreamError).
      readableStreamError(stream, reason);
      cursor.errorAllReads(reason);
      // Decided BEFORE the cursor's removal, for the reasons given at
      // QueuedControllerCore.consumerLeaving (as in QueueCursor.cancelStream).
      // The controller is queued: its branch's consumer is a QueueCursor
      // (above).
      markPromiseHandled(
        controllerConsumerErrored(
          controller as
            | ReadableStreamDefaultControllerType
            | ReadableByteStreamControllerType,
          reason,
          cursor.queue.cursorCount === 1
        )
      );
      cursor.queue.removeCursor(cursor);
      // As after a cancel (readableStreamCancel): the consumers that remain
      // may all have drained.
      controllerMaybeCloseStream(controller);
    };

    // A shell carries another stream's state forward: a tee branch, or the
    // stream detach() moves a body to. It copies the state, stored error and
    // pending closure, records whether anything was read before the fork,
    // and shares `controller`, if any; the caller gives it a consumer when
    // it has data to read. Callers make shells before handing `from` off,
    // which disturbs it.
    const makeShell = <R>(
      from: ReadableStream<R>,
      controller?: AnyReadableController
    ): ReadableStream<R> => {
      const shell = new ReadableStream<R>(kPrivateSymbol as never);
      shell.#state = from.#state;
      shell.#storedError = from.#storedError;
      shell.#pendingClosure = from.#pendingClosure;
      shell.#forkedAfterRead = from.#disturbed || from.#forkedAfterRead;
      shell.#controller = controller;
      if (controller === undefined) {
        shell.#cppInternal = readableStreamIsCppInternal(from);
      }
      return shell;
    };

    // BACKEND-DISPATCH: tee is one of the five sanctioned dispatch points
    // (webstreams/AGENTS.md). The native branch runs first:
    // the source's tee hook produces a PAIR of new native source objects
    // (leaving the original source closed), each wrapped in a fresh
    // ReadableStream via ordinary construction. Branches are fully
    // independent - no shared consumer and no composite-cancel wiring
    // (deliberate divergence from the queued model below: branch cancels
    // go to each branch's OWN source). The parent is left locked,
    // disturbed and closed (markHandedOff, closeReadableStreamHusk).
    readableStreamTee = <R>(stream: ReadableStream<R>) => {
      // The locked precondition lives HERE (not in the prototype method) so that every
      // entry point shares it -- the method after its brand assert, and the C++
      // JsReadableStream::tee arm via cppExports, which calls this directly.
      if (isReadableStreamLocked(stream)) {
        throw new TypeError(teeLockedReadable);
      }
      if (stream.#pendingClosure) {
        throw pendingClosureError();
      }
      const controller = stream.#controller;
      if (isNativeController(controller)) {
        nativeControllerCloseIfEnded(controller); // cpp-compat (RB-38)
        if (stream.#state !== 'readable') {
          // Closed/errored native parents produce two branches in the
          // same state and are locked, mirroring the queued behavior
          // below - without touching the (closed) source.
          const branches = [makeShell(stream), makeShell(stream)];
          markHandedOff(stream);
          return branches as [ReadableStream<R>, ReadableStream<R>];
        }
        // Sources from the tee hook are full native sources; ordinary
        // construction validates and wires each branch.
        const sources = nativeControllerTeeSource(controller);
        const branch1 = new ReadableStream<R>(
          sources[0] as UnderlyingSource<R>
        );
        const branch2 = new ReadableStream<R>(
          sources[1] as UnderlyingSource<R>
        );
        markHandedOff(stream);
        closeReadableStreamHusk(stream);
        return [branch1, branch2] as [ReadableStream<R>, ReadableStream<R>];
      }

      // Branch streams are shells wired to the SHARED controller - same
      // queue, per-branch cursors.
      const branch1 = makeShell(stream, controller);
      const branch2 = makeShell(stream, controller);

      // QUEUED INVARIANT: this branch is queued-backend territory - the
      // consumer is necessarily a QueueCursor (position/byteOffset/queue
      // are cursor-only concepts); sanctioned cast.
      const cursor = stream.#consumer as QueueCursorType<R, R> | undefined;

      if (stream.#state === 'readable' && cursor !== undefined) {
        // A branch shares the controller with its siblings, so a
        // fractional fill at close errors it alone.
        const cursors = forkQueuedCursors(
          controller,
          cursor,
          [branch1, branch2],
          errorTeeBranchFromCursor
        );
        branch1.#consumer = cursors[0];
        branch2.#consumer = cursors[1];
        cursor.queue.removeCursor(cursor);
        stream.#consumer = undefined;
        if (controller !== undefined) {
          controllerMarkTeed(controller);
          // With close already requested, the source's own stream - now
          // consuming nothing - closes here rather than when a branch next
          // reads (see QueuedControllerCore.maybeCloseStream).
          controllerMaybeCloseStream(controller);
        }
      }

      // Cancellation needs no wiring of its own: the branches are now two
      // consumers of the shared queue like any others, and the controller's
      // consumer-leaving rule (controllerConsumerLeaving) cancels the source
      // once the last of them has left - tees of tee branches simply add
      // consumers to the same queue.

      // Locked for good, as the spec has it, and disturbed at once, as C++
      // has it (the spec disturbs the original at the tee's first read).
      markHandedOff(stream);
      // A teed branch (not the source's own stream) consumes nothing now,
      // and no source event would ever reach it: close it.
      if (controller !== undefined && controllerStream(controller) !== stream) {
        closeReadableStreamHusk(stream);
      }

      return [branch1, branch2] as [ReadableStream<R>, ReadableStream<R>];
    };

    // The C++ bridge arm of JsReadableStream::detach(): take over the
    // stream's internal state into a fresh stream, leaving the original a
    // permanently locked, disturbed husk (the "create a proxy" step of the
    // fetch spec, implemented as a state transfer instead of an identity
    // pipe). The transfer mechanics follow tee's: state-copy shells for
    // non-readable streams, cursor transfer on the shared queue for the
    // queued backend, and the extraction machinery for the native backend
    // (a fresh conduit is REQUIRED there -- the old conduit's stream hooks
    // close over the original stream, so moving it would route source
    // close/error to the husk).
    detachReadableStream = <R>(
      stream: ReadableStream<R>,
      ignoreDisturbed: boolean
    ): ReadableStream<R> => {
      assertIsReadableStream(stream);
      // Precondition order and error texts match the legacy
      // ReadableStream::detach().
      if (stream.#disturbed && !ignoreDisturbed) {
        throw new TypeError('The ReadableStream has already been read.');
      }
      if (isReadableStreamLocked(stream)) {
        throw new TypeError('The ReadableStream has been locked to a reader.');
      }

      // Neutralize the original: no consumer, and handed off (disturbed
      // and locked for good) as extraction and tee leave theirs. A native
      // husk is handed off and closed instead (closeReadableStreamHusk
      // drops its consumer), and a queued one is closed below unless it is
      // its controller's own stream, which closes and errors with the
      // source.
      const neutralize = (): void => {
        stream.#consumer = undefined;
        markHandedOff(stream);
      };

      const controller = stream.#controller;
      if (controller !== undefined && isNativeController(controller)) {
        nativeControllerCloseIfEnded(controller); // cpp-compat (RB-38)
      }
      // Closed/errored: the detached stream is a state-copy shell (tee's
      // non-readable precedent); the underlying source is not touched.
      if (stream.#state !== 'readable') {
        const shell = makeShell(stream);
        neutralize();
        return shell;
      }

      if (controller !== undefined && isNativeController(controller)) {
        // Native-backed: extract the source and construct a fresh stream
        // over it through ordinary native construction (fresh conduit,
        // fresh stream hooks capturing the NEW stream; matches the legacy
        // internal controller's detach, which builds a fresh controller
        // over the removed source). expectedLength is re-read live from
        // the source, so residual accounting -- including any stashed
        // bytes -- stays exact.
        const source = nativeControllerExtractSource(controller);
        markHandedOff(stream);
        closeReadableStreamHusk(stream);
        const detached = new ReadableStream<R>(source as UnderlyingSource<R>);
        detached.#pendingClosure = stream.#pendingClosure;
        return detached;
      }

      // Queued (JS-backed): tee's transfer recipe, moving rather than
      // forking -- a fresh shell adopts the SHARED controller and a cursor
      // at the original cursor's exact position (partial entry consumption
      // survives the move).
      const shell = makeShell(stream, controller);

      // QUEUED INVARIANT: this branch is queued-backend territory -- the
      // consumer is necessarily a QueueCursor (position/byteOffset/queue
      // are cursor-only concepts); sanctioned cast (tee precedent).
      const cursor = stream.#consumer as QueueCursorType<R, R> | undefined;
      if (cursor !== undefined) {
        shell.#consumer = forkQueuedCursors(controller, cursor, [shell])[0];
        cursor.queue.removeCursor(cursor);
      }
      neutralize();
      if (controller !== undefined) {
        // As in tee: with close already requested, the husk closes now if
        // it is the source's own stream (see
        // QueuedControllerCore.maybeCloseStream). Any other husk (a tee
        // branch, or the copy an earlier detach made) consumes nothing now,
        // and no source event would ever reach it: close it.
        controllerMaybeCloseStream(controller);
        if (controllerStream(controller) !== stream) {
          closeReadableStreamHusk(stream);
        }
      }
      return shell;
    };

    getReadableStreamGetState = <R>(stream: ReadableStream<R>) => {
      return stream.#state;
    };

    getReadableStreamIsDisturbed = <R>(stream: ReadableStream<R>) => {
      return stream.#disturbed;
    };

    getReadableStreamStoredError = <R>(stream: ReadableStream<R>) => {
      return stream.#storedError;
    };

    setReadableStreamState = <R>(
      stream: ReadableStream<R>,
      state: ReadableStreamState
    ) => {
      stream.#state = state;
    };

    readableStreamIsCppInternal = <R>(stream: ReadableStream<R>) => {
      const controller = stream.#controller;
      return controller !== undefined
        ? controllerIsCppInternal(controller)
        : stream.#cppInternal === true;
    };

    settleReadableStreamClosedPromise = <R>(stream: ReadableStream<R>) => {
      const closed = stream.#closedPromise;
      if (closed === undefined) return;
      if (stream.#state === 'closed') {
        closed.resolve();
      } else if (stream.#state === 'errored') {
        closed.reject(stream.#storedError);
      }
    };

    setReadableStreamDisturbed = <R>(stream: ReadableStream<R>) => {
      stream.#disturbed = true;
    };

    setReadableStreamStoredError = <R>(
      stream: ReadableStream<R>,
      error: unknown
    ) => {
      stream.#storedError = error;
    };

    setReadableStreamReader = <R>(
      stream: ReadableStream<R>,
      reader: ReadableStreamReaderType<R> | undefined
    ) => {
      stream.#reader = reader;
    };

    getReadableStreamController = <R>(stream: ReadableStream<R>) => {
      return stream.#controller;
    };

    getReadableStreamReader = <R>(stream: ReadableStream<R>) => {
      return stream.#reader;
    };

    getReadableStreamConsumer = <R>(stream: ReadableStream<R>) => {
      return stream.#consumer;
    };

    setReadableStreamConsumer = <R>(
      stream: ReadableStream<R>,
      consumer: StreamConsumerType<R> | undefined
    ) => {
      stream.#consumer = consumer;
    };

    // BACKEND-DISPATCH: the native side of the chained-controller-helpers
    // dispatch point (whose canonical marker sits at the default
    // controller's static block). The queued controllers wrap the chain
    // inside their own static blocks because their brands are private
    // names; the native controller's brand lives across the module fence
    // in native.ts, so its predicate and behaviors arrive as exported
    // internals and the wrap happens here instead. This static block is
    // the right host: it runs after both queued controller classes (file
    // order - their static blocks assigned the implementations being
    // wrapped) and before any stream can exist, and a static block (unlike
    // straight-line module code) reads the chain lets without tripping
    // definite-assignment analysis.
    const prevPullIfNeeded = controllerPullIfNeeded;
    controllerPullIfNeeded = (controller) => {
      if (isNativeController(controller)) {
        nativeControllerPullIfNeeded(controller);
      } else {
        prevPullIfNeeded(controller);
      }
    };

    const prevCancelSteps = controllerCancelSteps;
    controllerCancelSteps = (controller, reason) => {
      if (isNativeController(controller)) {
        return nativeControllerCancelSteps(controller, reason);
      }
      return prevCancelSteps(controller, reason);
    };

    // A native conduit has a single consumer: its leaving is its cancel.
    const prevConsumerLeaving = controllerConsumerLeaving;
    controllerConsumerLeaving = (controller, reason, isLastConsumer) => {
      if (isNativeController(controller)) {
        return nativeControllerCancelSteps(controller, reason);
      }
      return prevConsumerLeaving(controller, reason, isLastConsumer);
    };

    const prevMaybeCloseStream = controllerMaybeCloseStream;
    controllerMaybeCloseStream = (controller, readBy) => {
      if (isNativeController(controller)) {
        nativeControllerMaybeCloseStream(controller);
      } else {
        prevMaybeCloseStream(controller, readBy);
      }
    };

    const prevOnReaderRelease = controllerOnReaderRelease;
    controllerOnReaderRelease = (controller) => {
      if (isNativeController(controller)) {
        nativeControllerOnReaderRelease(controller);
      } else {
        prevOnReaderRelease(controller);
      }
    };

    const prevControllerError = controllerError;
    controllerError = (controller, reason) => {
      if (isNativeController(controller)) {
        nativeControllerError(controller, reason);
      } else {
        prevControllerError(controller, reason);
      }
    };

    const prevGetExpectedLength = getControllerExpectedLength;
    getControllerExpectedLength = (controller) => {
      if (isNativeController(controller)) {
        return nativeControllerExpectedLength(controller);
      }
      return prevGetExpectedLength(controller);
    };

    const prevIsCppInternal = controllerIsCppInternal;
    controllerIsCppInternal = (controller) =>
      isNativeController(controller) || prevIsCppInternal(controller);

    // BACKEND-DISPATCH point #4: JS-to-C++ extraction
    // (prepareReadableStreamForCpp in the design doc). A single shared
    // function installed in the kExtractNativeSource private slot of every
    // native-backed stream. The C++ bridge detects the private slot
    // without executing JS and calls the function
    // to extract the native underlying source; absent means "queued,
    // use DrainingReader". One-shot: subsequent calls throw.
    extractReadableStreamNativeSource = <R>(
      stream: ReadableStream<R>,
      keepHuskOpen = false
    ): object => {
      assertIsReadableStream(stream);
      if (isReadableStreamLocked(stream)) {
        throw new TypeError(
          'Cannot extract a native source from a locked stream'
        );
      }
      if (stream.#disturbed) {
        throw new TypeError(
          'Cannot extract a native source from a disturbed stream'
        );
      }
      const controller = stream.#controller;
      if (!isNativeController(controller)) {
        throw new TypeError('This stream is not backed by a native source');
      }
      // Atomic: validate -> extract -> lock+disturb+close. No TOCTOU gap.
      // With keepHuskOpen, the caller closes or errors the stream later.
      const source = nativeControllerExtractSource(controller);
      markHandedOff(stream);
      if (keepHuskOpen) {
        dropReadableStreamController(stream);
      } else {
        closeReadableStreamHusk(stream);
      }
      return source;
    };
    extractNativeSource = function <R>(this: ReadableStream<R>): object {
      return extractReadableStreamNativeSource(this);
    };
  }

  constructor(
    underlyingSource: UnderlyingSource<R> = kNullProtoObject as UnderlyingSource<R>,
    strategy: QueuingStrategy<R> = kNullProtoObject as QueuingStrategy<R>
  ) {
    // The C++-recognition brand (see kReadableStreamBrand). Stamped before
    // the early returns below so every instance carries it: internal
    // shells and native-backed streams included.
    (this as unknown as Record<symbol, unknown>)[kReadableStreamBrand] = true;
    markUncloneable(this, readableStreamUncloneable);
    if (readableStreamOwnProperties !== undefined) {
      ObjectDefineProperties(this, readableStreamOwnProperties);
    }

    // Internal shell creation (makeShell: tee branches, detached copies):
    // skip controller setup entirely - the shell takes over another
    // stream's state and its SHARED controller, if any. The private symbol
    // is unreachable from user code.
    if ((underlyingSource as unknown) === kPrivateSymbol) {
      return;
    }

    if (cppCompat) {
      // cpp-compat (RS-1, RS-U11): jsg converts the source as an optional
      // struct, so null is an empty source, and every other primitive
      // throws before the strategy is read.
      underlyingSource = toDictionary(
        underlyingSource,
        readableSourceNotStruct
      ) as UnderlyingSource<R>;
    } else {
      // WebIDL argument conversion: the source is typed `object`, so null
      // and every other primitive throw before the strategy is read.
      requireObject(underlyingSource, 'underlyingSource must be an object');
    }

    // BACKEND-DISPATCH: stream construction (one of the five sanctioned
    // dispatch points): native vs queued byte vs queued default.
    //
    // The native check runs before any member is read: native sources are
    // forbidden from declaring `type` (enforced during native extraction),
    // so a native-marked source must never fall through to the queued
    // branches. The strategy argument is PERMANENTLY ignored on the
    // native branch: native pacing is purely demand-driven (the source
    // contractually ignores desiredSize).
    if (isNativeUnderlyingSource(underlyingSource)) {
      const { controller, conduit } = createNativeReadableStreamParts(
        underlyingSource,
        {
          // Stream-level transitions for the far side of the module
          // fence. Both helpers are state-guarded, so redundant calls
          // (e.g. the reader layer's done-result close racing the
          // conduit's hook) are harmless.
          closeStream: () => {
            readableStreamClose(this);
            // The C++ bridge's EOF signal (JsReadableStream::onEof): the
            // conduit calls this hook only for SOURCE-driven closes, i.e.
            // whenever the native source's EOF is observed through the
            // conduit -- reader reads, async iteration, and DrainingReader
            // consumption alike. Cancel and error take other paths, and
            // extraction-based pumps detach the source before its EOF could
            // be observed here, so none of those fire the signal.
            const resolveEof = this.#onEofResolver;
            if (resolveEof !== undefined) {
              this.#onEofResolver = undefined;
              resolveEof();
            }
          },
          errorStream: (reason: unknown) => readableStreamError(this, reason),
        }
      );
      this.#controller = controller;
      // Sanctioned cast: the conduit is byte-oriented (Uint8Array), but
      // the stream's R is caller-chosen; same shape as the queued cursor
      // attachments in the controller constructors.
      this.#consumer = conduit as unknown as StreamConsumerType<R>;
      // BACKEND-DISPATCH point #4: the shared, this-bound extractor is
      // accessible only to C++ and bootstrap code, not symbol reflection.
      (this as unknown as Record<symbol, unknown>)[kExtractNativeSource] =
        extractNativeSource;
      return;
    }

    const internal = isInternalRecord(underlyingSource);
    let strategyDict: ReturnType<typeof convertQueuingStrategy>;
    let sourceDict: UnderlyingSourceDict<R>;
    if (cppCompat && !internal) {
      // cpp-compat (RS-2, RS-32, RB-39, RB-40): jsg converts the source,
      // in C++'s member order, then the strategy, as uint64 and int
      // conversions with C++'s texts. C++ checks the type after both.
      const converted = convertUnderlyingSourceCpp<R>(underlyingSource);
      strategyDict = convertQueuingStrategyCpp(
        strategy,
        readableStrategyNotStruct
      );
      requireStreamConstructors('ReadableStream');
      sourceDict = converted.dict;
      sourceDict.type = convertReadableStreamTypeCpp(converted.rawType);
    } else {
      // WebIDL converts the strategy dictionary at the IDL layer, before
      // the constructor body converts the source to an UnderlyingSource
      // dictionary and reads its members.
      strategyDict = convertQueuingStrategy(strategy);
      // The body converts the source before it checks anything, so a bad
      // callback beats a byte stream's size function and an invalid
      // highWaterMark. The conversion rejects any type but 'bytes'.
      sourceDict = convertUnderlyingSource<R>(underlyingSource);
      // As in C++, the flag gates the constructor after its arguments are
      // converted. The implementation's own streams are made from records.
      if (!internal) {
        requireStreamConstructors('ReadableStream');
      }
    }

    if (sourceDict.type === 'bytes') {
      // Byte streams: size() is forbidden, highWaterMark defaults to 0.
      // cpp-compat (RB-1): C++ ignores a size function.
      if (strategyDict.size !== undefined && !cppCompat) {
        throw new RangeError(
          'The strategy for a byte stream cannot have a size function'
        );
      }
      this.#controller = setupReadableByteStreamControllerFromUnderlyingSource(
        this,
        underlyingSource,
        sourceDict,
        extractHighWaterMark(strategyDict, 0)
      );
    } else {
      // Default streams: highWaterMark defaults to 1.
      this.#controller =
        setupReadableStreamDefaultControllerFromUnderlyingSource(
          this,
          underlyingSource,
          sourceDict,
          extractSizeAlgorithm<R>(strategyDict),
          extractHighWaterMark(strategyDict, 1)
        );
    }
  }

  get locked(): boolean {
    assertIsReadableStream(this);
    return isReadableStreamLocked(this);
  }

  cancel(reason: unknown = undefined): Promise<void> {
    try {
      assertIsReadableStream(this);
      if (isReadableStreamLocked(this)) {
        throw new TypeError(cancelLockedReadable);
      }
      return readableStreamCancel(this, reason) as Promise<void>;
    } catch (e) {
      return PromiseReject(e);
    }
  }

  getReader(
    options: { mode?: 'byob' } | null = kNullProtoObject
  ): ReadableStreamReaderType<R> {
    assertIsReadableStream(this);
    const dict = toDictionary(options, readerOptionsNotObject) as {
      mode?: 'byob';
    };

    // WebIDL: the 'mode' member is a string enum - perform ToString() on
    // non-undefined values so that objects with toString()/valueOf() work.
    const rawMode = dict.mode;
    const mode = rawMode === undefined ? undefined : `${rawMode}`;
    if (mode === undefined) {
      return acquireReadableStreamDefaultReader(this);
    }
    if (mode !== 'byob') {
      throw new TypeError(`Invalid reader mode: ${mode}`);
    }
    return acquireReadableStreamBYOBReader(this);
  }

  pipeThrough<T>(
    transform: TransformStreamType<R, T>,
    // WebIDL: optional dictionary - null/undefined both become {}.
    // The default keeps Function.length at 1 (IDL harness check).
    options: StreamPipeOptions = kNullProtoObject as StreamPipeOptions
  ): ReadableStreamType<T> {
    assertIsReadableStream(this);
    // Dictionary members are read in alphabetical order: "readable" is read
    // and brand-checked before "writable" (WPT pipe-through.any.js).
    const readable = transform.readable;
    if (!isReadableStream(readable)) {
      throw new TypeError(
        "Failed to execute 'pipeThrough': readable is not a ReadableStream"
      );
    }
    const writable = transform.writable;
    if (!writableInternals.isWritableStream(writable)) {
      throw new TypeError(
        "Failed to execute 'pipeThrough': writable is not a WritableStream"
      );
    }
    const converted = convertAndCheckPipe(
      this,
      writable,
      options,
      pipeThroughOptionsNotObject,
      pipeThroughDestinationLocked
    );
    const promise = readableStreamPipeThroughTo(this, writable, converted);
    markPromiseHandled(promise);
    return readable;
  }

  pipeTo(
    destination: WritableStream<R>,
    // WebIDL: optional dictionary - null/undefined both become {}.
    // The default keeps Function.length at 1 (IDL harness check).
    options: StreamPipeOptions = kNullProtoObject as StreamPipeOptions
  ): Promise<void> {
    // cpp-compat (PP-5): C++ checks the receiver before the wrapper that
    // turns throws into rejections.
    if (cppCompat) {
      assertIsReadableStream(this);
    } else {
      try {
        assertIsReadableStream(this);
      } catch (e) {
        return PromiseReject(e);
      }
    }
    // The shared implementation (also the C++ bridge entry point) carries
    // the locked/options preconditions and the pipe dispatch.
    return readableStreamPipeTo(this, destination, options);
  }

  tee(): [ReadableStream<R>, ReadableStream<R>] {
    assertIsReadableStream(this);
    // The locked precondition is enforced by readableStreamTee itself (shared with the
    // C++ bridge entry point).
    return readableStreamTee(this);
  }

  static from<R>(
    asyncIterable: Iterable<R> | AsyncIterable<R> | R
  ): ReadableStream<R> {
    // INTENTIONAL SPEC DIVERGENCE: a string or an ArrayBufferView is one
    // chunk. The spec rejects a string primitive (it is not an object),
    // and iterates a typed array element by element and rejects a
    // DataView; C++ iterates both strings and typed arrays (readable
    // ledger #12 and #27). This fails the WPT case "ReadableStream.from
    // throws on invalid iterables; specifically a string".
    // cpp-compat (RS-12, RS-27): jsg::AsyncGenerator converts a string to
    // an object and iterates its code points, iterates a typed array's
    // elements, and rejects a DataView, which has no @@iterator.
    if (cppCompat) {
      return readableStreamFromIterable<R>(
        typeof asyncIterable === 'string'
          ? ObjectCtor(asyncIterable)
          : asyncIterable
      );
    }
    if (typeof asyncIterable === 'string' || isArrayBufferView(asyncIterable)) {
      const chunk = asyncIterable as unknown as R;
      // As in readableStreamFromIterable().
      requireStreamConstructors('ReadableStream');
      return new ReadableStream<R>(
        new UnderlyingSourceRecord<R, UnderlyingDefaultSource<R>>(
          undefined, // autoAllocateChunkSize
          undefined, // cancel
          undefined, // expectedLength
          (controller: ReadableStreamDefaultControllerType) => {
            defaultControllerEnqueue(controller, chunk);
            defaultControllerClose(controller);
          }, // pull
          undefined, // start
          undefined // type
        ) as UnderlyingDefaultSource<R>,
        kFromStrategy as QueuingStrategy<R>
      );
    }
    return readableStreamFromIterable<R>(asyncIterable);
  }

  values(
    options: { preventCancel?: boolean } = kNullProtoObject
  ): AsyncIterableIterator<R> {
    assertIsReadableStream(this);
    const { preventCancel } = toDictionary(options, valuesOptionsNotObject) as {
      preventCancel?: boolean;
    };

    if (isReadableStreamLocked(this)) {
      throw new TypeError(iterateLockedReadable);
    }
    const reader = acquireReadableStreamDefaultReader(this);

    const iter = ObjectCreate(ReadableStreamAsyncIteratorPrototype);
    markUncloneable(iter);
    // cpp-compat (RS-22): the iterator follows JSG's AsyncIteratorBase.
    if (cppCompat) {
      cppIteratorStateMap.set(iter, {
        reader,
        preventCancel: !!preventCancel,
        finished: false,
        returning: false,
        pendingCount: 0,
        latest: undefined,
      });
      return iter;
    }
    iteratorStateMap.set(iter, {
      reader,
      preventCancel: !!preventCancel,
      done: false,
      current: undefined,
    });
    return iter;
  }

  // Node.js interop (see kIsClosedPromise): an object whose promise settles
  // with the stream - fulfilled on close, rejected with the stored error.
  // Nothing may ever look at the rejection, so it is marked handled.
  get [kIsClosedPromise](): { promise: Promise<void> } {
    assertIsReadableStream(this);
    let closed = this.#closedPromise;
    if (closed === undefined) {
      closed = newHandledPending();
      this.#closedPromise = closed;
      settleReadableStreamClosedPromise(this);
    }
    return { promise: closed.promise };
  }

  // Node.js interop (see kControllerErrorFunction): errors a readable stream
  // from outside, as its controller's error() does - pending reads reject
  // and the state becomes errored.
  //
  // The source's own stream errors through its controller, which errors
  // every consumer of the queue (the tee branches, if any); a native-backed
  // stream also cancels its C++ source, which has lost its consumer. A
  // queued source's cancel steps do not run, so a transform pair learns of
  // it through its interop error hook instead, once this half has errored:
  // the entry half always goes first. A queued tee branch shares that
  // controller, so it errors alone: its pending reads reject and it leaves
  // the queue as a cancelled branch would - the source is cancelled once
  // no consumer remains, with the reason of every consumer that left
  // (controllerConsumerLeaving) - unless the source has already requested
  // close, which no cancel follows (controllerConsumerErrored). A branch
  // that has itself been teed was closed by tee() (closeReadableStreamHusk),
  // so the hook does nothing to it.
  [kControllerErrorFunction](reason: unknown): void {
    assertIsReadableStream(this);
    if (this.#state !== 'readable') return;
    const controller = this.#controller;
    if (controller === undefined) {
      // cpp-compat (SK-3): the source of a native-to-native pipe, which the
      // pipe closes or errors once it settles (finishNativePipe).
      if (!cppCompat) readableStreamError(this, reason);
      return;
    }
    if (isNativeController(controller)) {
      controllerError(controller, reason);
      markPromiseHandled(controllerCancelSteps(controller, reason));
      return;
    }
    if (controllerStream(controller) === this) {
      // Taken before the error, which drops the slot (readableStreamError);
      // like the writable's abort hook, it fires once.
      const hook = this.#interopErrorHook;
      this.#interopErrorHook = undefined;
      controllerError(controller, reason);
      if (hook !== undefined) hook(reason);
      return;
    }
    readableStreamErrorBranch(this, reason);
  }
}

// Body consumption for the C++ bridge (arrayBuffer/bytes/text/json). Two
// byte bounds apply: the caller's memory limit, capped at 128 MB, and the
// stream's declared expectedLength, an exact total that a stream closing
// short of also breaches. A breach names its cause and cancels the stream
// with it, as the C++ AllReader does; a declaration the limit cannot hold
// is refused before a byte is read.
const kMaximumAllowedLimit = 128n * 1024n * 1024n;

function acquireReadableStreamDrainingReader<R>(
  stream: ReadableStream<R>
): ReadableStreamDrainingReader<R> {
  return new ReadableStreamDrainingReader<R>(stream);
}

// The collected bytes, copied out of the drained chunks as they arrive so
// that no chunk is retained, other than the large chunks kept as they are
// (below). Small chunks are packed into blocks, each as large as the
// blocks before it together (from the first chunk's size, up to
// kCollectBlockSize); a chunk of kCollectCopySize or more that the current
// block can't hold is taken on its own instead, closing that block, so a
// large chunk never lands in a block mostly left unused. Such a chunk is
// copied, unless the collector owns it (see collectChunks) and it spans
// its whole buffer, in which case it is kept as it is: keeping a view
// keeps its whole buffer alive, and the memory limit counts only the
// view's bytes. A declared length that fits one block is allocated whole
// up front, so a body that meets it fills exactly one block and is handed
// over without a further copy, as is a body of one kept chunk.
const kCollectBlockSize = 1024 * 1024;
const kCollectCopySize = 16 * 1024;

class CollectedBytes {
  #parts: Uint8Array[] = []; // complete, each exactly its bytes
  #block: Uint8Array | undefined = undefined; // being filled
  #filled = 0; // of #block
  #capacity = 0; // of every block so far
  #length = 0;

  // A declared length sizes the first block; without one, the first chunk
  // does.
  constructor(declaredLength: number) {
    if (declaredLength > 0) this.#addBlock(declaredLength);
  }

  get length(): number {
    return this.#length;
  }

  // `owned`: no other code can reach the chunk's buffer or change it.
  append(
    buffer: ArrayBufferLike,
    byteOffset: number,
    byteLength: number,
    owned: boolean
  ): void {
    const source = new Uint8Array(buffer, byteOffset, byteLength);
    let block = this.#block;
    const room =
      block === undefined
        ? 0
        : TypedArrayPrototypeGetByteLength(block) - this.#filled;
    if (byteLength > room && byteLength >= kCollectCopySize) {
      this.#closeBlock();
      const keep =
        owned && ArrayBufferPrototypeByteLengthGet(buffer) === byteLength;
      // Constructing from a view copies without zero-filling first.
      ArrayPrototypePush(this.#parts, keep ? source : new Uint8Array(source));
      this.#length += byteLength;
      return;
    }
    let offset = 0;
    while (offset < byteLength) {
      block ??= this.#addBlock(byteLength - offset);
      const size = TypedArrayPrototypeGetByteLength(block);
      const take = MathMin(byteLength - offset, size - this.#filled);
      TypedArrayPrototypeSet(
        block,
        offset === 0 && take === byteLength
          ? source
          : new Uint8Array(buffer, byteOffset + offset, take),
        this.#filled
      );
      this.#filled += take;
      offset += take;
      if (this.#filled === size) {
        ArrayPrototypePush(this.#parts, block);
        this.#block = block = undefined;
      }
    }
    this.#length += byteLength;
  }

  #addBlock(needed: number): Uint8Array {
    const size = MathMin(kCollectBlockSize, MathMax(this.#capacity, needed));
    const block = new Uint8Array(size);
    this.#block = block;
    this.#filled = 0;
    this.#capacity += size;
    return block;
  }

  // The block being filled becomes a part of the bytes it holds.
  #closeBlock(): void {
    const block = this.#block;
    if (block === undefined) return;
    if (this.#filled > 0) {
      ArrayPrototypePush(
        this.#parts,
        new Uint8Array(TypedArrayPrototypeGetBuffer(block), 0, this.#filled)
      );
    }
    this.#block = undefined;
  }

  toArrayBuffer(): ArrayBuffer {
    this.#closeBlock();
    const parts = this.#parts;
    if (parts.length === 1) {
      const buffer = TypedArrayPrototypeGetBuffer(parts[0] as Uint8Array);
      if (ArrayBufferPrototypeByteLengthGet(buffer) === this.#length) {
        return buffer;
      }
    }
    const result = new ArrayBuffer(this.#length);
    const out = new Uint8Array(result);
    let offset = 0;
    for (let i = 0; i < parts.length; i++) {
      const part = parts[i] as Uint8Array;
      TypedArrayPrototypeSet(out, part, offset);
      offset += TypedArrayPrototypeGetByteLength(part);
    }
    return result;
  }
}
// collectChunks() is async, so its result is resolved through a thenable
// check; off the Object.prototype chain, a patched Object.prototype.then
// cannot intercept it.
ObjectSetPrototypeOf(CollectedBytes.prototype, null);

// Cancels the stream with a consumption failure and rethrows it. A cancel
// that rejects replaces it, as in the C++ AllReader.
async function failCollect(reader: object, error: Error): Promise<never> {
  await cancelReadableStreamGenericReader(reader, error);
  throw error;
}

async function collectChunks<R>(
  stream: ReadableStream<R>,
  limit: bigint
): Promise<CollectedBytes> {
  if (isReadableStreamUnusable(stream)) {
    throw new TypeError('Cannot consume a stream that is locked or disturbed');
  }
  const controller = getReadableStreamController(stream);
  // Whether C++ would hold this stream in a native or internal controller
  // rather than a JavaScript one.
  const cppNative =
    controller !== undefined &&
    (isNativeController(controller) ||
      queuedCoreOf(controller)?.cppInternal === true);
  // cpp-compat (RS-15): C++ consumes a JavaScript stream that is already
  // closed or errored without locking it, and only marks it disturbed.
  if (cppCompat && !cppNative) {
    const state = getReadableStreamGetState(stream);
    if (state === 'closed' || state === 'errored') {
      setReadableStreamDisturbed(stream);
      if (state === 'errored') throw getReadableStreamStoredError(stream);
      return new CollectedBytes(0);
    }
  }
  const reader = acquireReadableStreamDrainingReader(stream);
  if (limit > kMaximumAllowedLimit) limit = kMaximumAllowedLimit;
  // The declaration is the exact total the stream will deliver, so one
  // beyond the limit settles the outcome before a byte is read.
  // cpp-compat (RS-21, BR-7): C++ holds a body to its declared length only
  // when the stream is a native or internal one, whose source enforces it;
  // a JavaScript source's declaration only sets the body's length.
  const bodyDeclares = !cppCompat || cppNative;
  const declared = bodyDeclares
    ? getReadableStreamExpectedLength(stream)
    : undefined;
  if (declared !== undefined && declared > limit) {
    return failCollect(
      reader,
      new TypeError('Memory limit would be exceeded before EOF.')
    );
  }
  const declaredBinds = declared !== undefined;
  const bound = Number(declaredBinds ? declared : limit);
  const collected = new CollectedBytes(
    declaredBinds && bound <= kCollectBlockSize ? bound : 0
  );
  // A queued byte stream's chunks belong to the consumer that drains them:
  // enqueue() transfers each chunk's buffer, the identity streams enqueue
  // copies of their own, and a tee hands every other branch a copy.
  const ownsChunks =
    controller !== undefined && isByteStreamController(controller);
  while (true) {
    const result = await drainingReaderReadInternal<R>(reader, stream);
    const drained = result.chunks as unknown[];
    for (let i = 0; i < drained.length; i++) {
      const chunk = drained[i];
      // Drained chunks are untrusted values: any BufferSource contributes
      // its bytes, with the extent pinned at drain time; anything else
      // fails with the same TypeError the C++ bridge pump uses. Detached
      // or out-of-bounds inputs are skipped with the other empties (see
      // view-extent.ts).
      let buffer: ArrayBufferLike;
      let byteOffset: number;
      let byteLength: number;
      if (isArrayBufferView(chunk)) {
        const extent = viewByteExtent(chunk);
        buffer = extent.buffer;
        byteOffset = extent.byteOffset;
        byteLength = extent.byteLength;
      } else if (isArrayBuffer(chunk)) {
        buffer = chunk;
        byteOffset = 0;
        byteLength = ArrayBufferPrototypeByteLengthGet(chunk);
      } else {
        return failCollect(
          reader,
          new TypeError('This ReadableStream did not return bytes.')
        );
      }
      if (byteLength === 0) continue;
      if (collected.length + byteLength > bound) {
        return failCollect(
          reader,
          declaredBinds
            ? new RangeError(
                'stream delivered more bytes than its declared expectedLength'
              )
            : new TypeError('Memory limit exceeded before EOF.')
        );
      }
      collected.append(buffer, byteOffset, byteLength, ownsChunks);
    }
    if (result.done) {
      if (declaredBinds && collected.length < bound) {
        return failCollect(
          reader,
          new RangeError(
            'stream delivered fewer bytes than its declared expectedLength'
          )
        );
      }
      return collected;
    }
  }
}

// The bytes behind every body consumption of the C++ bridge (arrayBuffer(),
// bytes(), blob(), text(), json()), which builds each result from them
// itself. They resolve in a null-prototype record (see nullPrototypeRecord):
// resolving with the ArrayBuffer itself would look up its then, which a
// patched Object.prototype.then supplies.
class ConsumedBytes {
  declare buffer: ArrayBuffer;
  constructor(buffer: ArrayBuffer) {
    this.buffer = buffer;
  }
}
nullPrototypeRecord(ConsumedBytes);

// A native-backed body that the C++ bridge is about to consume, handed
// over for the bridge to collect from its native source directly
// (collectNativeSource in js-readable-stream.c++): the JS collector would
// pass that source's bytes through unchanged, one pull at a time. Only a
// stream collectChunks() would read straight from its source qualifies:
// native-backed, readable, unlocked, undisturbed, not pending closure, with
// any declared expectedLength within the limit. Anything else, undefined,
// is left to consumeReadableStreamAsArrayBufferRecord, which reports it.
// The stream is handed off like any extracted stream (see HANDED-OFF
// STREAMS in webstreams/AGENTS.md). `bound` and `declared` are the bound
// the JavaScript path enforces: the declared expectedLength, an exact
// total that the native conduit holds the source to, or else the limit,
// capped as collectChunks() caps it. `onEof` is the stream's onEof
// subscription, if any, for the bridge to resolve at the source's EOF, as
// the conduit would have.
class NativeCollection {
  declare source: object;
  declare bound: number;
  declare declared: boolean;
  declare onEof: (() => void) | undefined;
  constructor(
    source: object,
    bound: number,
    declared: boolean,
    onEof: (() => void) | undefined
  ) {
    this.source = source;
    this.bound = bound;
    this.declared = declared;
    this.onEof = onEof;
  }
}
nullPrototypeRecord(NativeCollection);

function extractNativeSourceForCollection<R>(
  stream: ReadableStream<R>,
  limit: bigint
): NativeCollection | undefined {
  if (
    getReadableStreamNativeSource(stream) === undefined ||
    getReadableStreamGetState(stream) !== 'readable' ||
    isReadableStreamUnusable(stream) ||
    isReadableStreamPendingClosure(stream)
  ) {
    return undefined;
  }
  if (limit > kMaximumAllowedLimit) limit = kMaximumAllowedLimit;
  const declared = getReadableStreamExpectedLength(stream);
  if (declared !== undefined && declared > limit) return undefined;
  const onEof = takeReadableStreamOnEof(stream);
  return new NativeCollection(
    extractReadableStreamNativeSource(stream),
    Number(declared !== undefined ? declared : limit),
    declared !== undefined,
    onEof
  );
}

async function consumeReadableStreamAsArrayBufferRecord<R>(
  stream: ReadableStream<R>,
  limit: bigint
): Promise<{ buffer: ArrayBuffer }> {
  return new ConsumedBytes(
    (await collectChunks(stream, limit)).toArrayBuffer()
  );
}

ObjectDefineProperties(ReadableStreamDefaultReader.prototype, {
  __proto__: kNullProtoObject,
  closed: kEnumerable,
  cancel: kEnumerable,
  read: kEnumerable,
  releaseLock: kEnumerable,
  [SymbolToStringTag]: toStringTagProperty('ReadableStreamDefaultReader'),
});
ObjectDefineProperties(ReadableStreamBYOBReader.prototype, {
  __proto__: kNullProtoObject,
  closed: kEnumerable,
  cancel: kEnumerable,
  read: kEnumerable,
  releaseLock: kEnumerable,
  [SymbolToStringTag]: toStringTagProperty('ReadableStreamBYOBReader'),
});
ObjectDefineProperties(ReadableStream, {
  __proto__: kNullProtoObject,
  from: kEnumerable,
});
ObjectDefineProperties(ReadableStream.prototype, {
  __proto__: kNullProtoObject,
  locked: kEnumerable,
  cancel: kEnumerable,
  getReader: kEnumerable,
  pipeThrough: kEnumerable,
  pipeTo: kEnumerable,
  tee: kEnumerable,
  values: kEnumerable,
  // WebIDL: the same function object as values(), not enumerable.
  [SymbolAsyncIterator]: {
    __proto__: kNullProtoObject,
    value: ReadableStream.prototype.values,
    writable: true,
    enumerable: false,
    configurable: true,
  },
  [SymbolToStringTag]: toStringTagProperty('ReadableStream'),
});
// cpp-compat: without workers_api_getters_setters_on_prototype, these are
// own properties of each instance (see legacyInstanceProperties).
if (legacyInstanceProperties) {
  readableStreamOwnProperties = instanceAccessors(ReadableStream.prototype, [
    'locked',
  ]);
  defaultReaderOwnProperties = instanceAccessors(
    ReadableStreamDefaultReader.prototype,
    ['closed']
  );
  byobReaderOwnProperties = instanceAccessors(
    ReadableStreamBYOBReader.prototype,
    ['closed']
  );
}
ObjectDefineProperties(ReadableStreamDefaultController, {
  __proto__: kNullProtoObject,
  length: { __proto__: kNullProtoObject, value: 0 },
});
ObjectDefineProperties(ReadableByteStreamController, {
  __proto__: kNullProtoObject,
  length: { __proto__: kNullProtoObject, value: 0 },
});
ObjectDefineProperties(ReadableStreamBYOBRequest, {
  __proto__: kNullProtoObject,
  length: { __proto__: kNullProtoObject, value: 0 },
});
ObjectDefineProperties(ReadableStreamDefaultController.prototype, {
  __proto__: kNullProtoObject,
  close: kEnumerable,
  enqueue: kEnumerable,
  error: kEnumerable,
  desiredSize: kEnumerable,
  [SymbolToStringTag]: toStringTagProperty('ReadableStreamDefaultController'),
});

// Captured controller operations for INTERNAL stream production (from() and
// the C++ iterable-body arm via the cppExports below). The prototype is
// user-reachable once the class is installed as a global, so internal
// production must not dispatch through it -- per WHATWG, from() uses
// internal controller operations, unaffected by prototype patching.
const defaultControllerEnqueue = uncurryThis(
  ReadableStreamDefaultController.prototype.enqueue
) as (controller: object, chunk: unknown) => void;
const defaultControllerClose = uncurryThis(
  ReadableStreamDefaultController.prototype.close
) as (controller: object) => void;
ObjectDefineProperties(ReadableByteStreamController.prototype, {
  __proto__: kNullProtoObject,
  close: kEnumerable,
  enqueue: kEnumerable,
  error: kEnumerable,
  byobRequest: kEnumerable,
  desiredSize: kEnumerable,
  [SymbolToStringTag]: toStringTagProperty('ReadableByteStreamController'),
});
ObjectDefineProperties(ReadableStreamBYOBRequest.prototype, {
  __proto__: kNullProtoObject,
  respond: kEnumerable,
  respondWithNewView: kEnumerable,
  view: kEnumerable,
  [SymbolToStringTag]: toStringTagProperty('ReadableStreamBYOBRequest'),
});
ObjectDefineProperties(ReadableStreamDefaultController.prototype.enqueue, {
  __proto__: kNullProtoObject,
  length: { __proto__: kNullProtoObject, value: 0 },
});
ObjectDefineProperties(ReadableByteStreamController.prototype.enqueue, {
  __proto__: kNullProtoObject,
  length: { __proto__: kNullProtoObject, value: 1 },
});

// Runtime-owned value streams do not depend on public constructor exposure.
function createInternalReadableStream(
  pull: UnderlyingDefaultSource<unknown>['pull'],
  cancel: UnderlyingDefaultSource<unknown>['cancel']
): ReadableStream<unknown> {
  // Records store absent callbacks as undefined; the public dictionary instead
  // uses exact optional properties. The record constructor checks callback types.
  return new ReadableStream(
    new UnderlyingSourceRecord<unknown, UnderlyingDefaultSource<unknown>>(
      undefined, // autoAllocateChunkSize
      cancel,
      undefined, // expectedLength
      pull,
      undefined, // start
      undefined // type
    ) as UnderlyingDefaultSource<unknown>,
    kFromStrategy
  );
}

// The cppExports are not part of the public API. They are exported to the
// C++ side of the implementation to allow for certain internal operations
// to be performed on ReadableStream instances.
const cppExports = ObjectFreeze({
  ReadableStream,
  createInternalReadableStream,
  acquireReadableStreamDrainingReader,
  // Internal controller operations for the C++ iterable-body arm
  // (JsReadableStream::from): production must not dispatch through the
  // user-patchable controller prototype. See defaultControllerEnqueue.
  readableControllerEnqueue: (controller: object, chunk: unknown): void =>
    defaultControllerEnqueue(controller, chunk),
  readableControllerClose: (controller: object): void =>
    defaultControllerClose(controller),
  consumeReadableStreamAsArrayBufferRecord,
  extractNativeSourceForCollection,
  detachReadableStream,
  getReadableStreamExpectedLength,
  getReadableStreamNativeSource,
  getReadableStreamIsDisturbed,
  getReadableStreamOnEof,
  isReadableStream,
  // Whether C++ implements the stream as an internal one; the bridge's pump
  // reports a destination that went away to such a stream as C++ does.
  isReadableStreamCppInternal: <R>(stream: ReadableStream<R>): boolean =>
    readableStreamIsCppInternal(stream),
  isReadableStreamLocked,
  readableStreamCancel,
  readableStreamPipeTo,
  readableStreamTee,
  // Without spec_compliant_streams, the bridge's pump disturbs the stream as
  // it starts, ahead of its first read.
  setReadableStreamDisturbed: <R>(stream: ReadableStream<R>): void =>
    setReadableStreamDisturbed(stream),
  setReadableStreamPendingClosure,
});

module.exports = {
  ReadableStream,
  ReadableStreamDefaultReader,
  ReadableStreamBYOBReader,
  ReadableStreamDefaultController,
  ReadableByteStreamController,
  ReadableStreamBYOBRequest,
  // Internal-only (not re-exported by streams.ts): the bulk-read path for
  // pipeTo and the C++ bridge. See Open Question 3 in the design doc for
  // possible future public exposure.
  ReadableStreamDrainingReader,
  // Internal operations consumed by the transform pairs (transform.ts,
  // identity.ts, compression.ts): the TransformStream cancel/flush
  // coordination (finishPromise guard) and the interop error hook.
  // Unreachable from user code.
  internalsForTransform: ObjectFreeze({
    getState: <R>(stream: ReadableStream<R>) =>
      getReadableStreamGetState(stream),
    getStoredError: <R>(stream: ReadableStream<R>) =>
      getReadableStreamStoredError(stream),
    // ReadableStreamDefaultControllerCanCloseOrEnqueue, which TransformStream
    // checks before it enqueues into its readable and before it closes it.
    canCloseOrEnqueue: <R>(controller: object) =>
      defaultControllerCanCloseOrEnqueue(
        controller as ReadableStreamDefaultController<R>
      ),
    // The identity streams' delivery (see identity.ts): a batched enqueue
    // with one notification, and the queue's consumption notification.
    enqueueBytesBatch: (controller: object, chunks: Uint8Array[]) =>
      byteControllerEnqueueBatch(
        controller as ReadableByteStreamController,
        chunks
      ),
    setConsumptionHook: (controller: object, hook: (() => void) | undefined) =>
      byteControllerSetConsumptionHook(
        controller as ReadableByteStreamController,
        hook
      ),
    // The identity and compression streams' readables, which C++
    // implements as internal streams: see controllerIsCppInternal.
    // The stream's controller, for an internal source built without a
    // start() to receive it from.
    controllerOf: <R>(stream: ReadableStream<R>): object | undefined =>
      getReadableStreamController(stream),
    markCppInternal: (controller: object) => {
      byteControllerMarkCppInternal(controller as ReadableByteStreamController);
    },
    markIdentitySource: (controller: object) => {
      queuedCoreOf(controller as AnyReadableController)?.markIdentitySource();
    },
    // An internal source's pull returns kPullDone when it has completed
    // synchronously, or kPullParked, and later calls pullSettled once it
    // completes, instead of returning a promise.
    kPullDone,
    kPullParked,
    pullSettled: (controller: object) =>
      byteControllerPullSettled(controller as ReadableByteStreamController),
    // The BYOB read a pull is serving, on a stream whose controller offers
    // no byobRequest for it (a tee branch's): undefined for a default
    // read. For the identity streams, which size what they hand over by
    // it without spec_compliant_streams.
    pullingByobRead: (controller: object) =>
      byteControllerPullingByobRead(controller as ReadableByteStreamController),
    // A transform pair's notification, called synchronously with the
    // reason after the Node.js interop hook has errored this stream (the
    // only external error path that bypasses the source's cancel steps).
    // Fires at most once; the stream drops it on leaving 'readable'.
    // undefined clears it.
    setInteropErrorHook: <R>(
      stream: ReadableStream<R>,
      hook: ((reason: unknown) => void) | undefined
    ): void => setReadableStreamInteropErrorHook(stream, hook),
  }),

  // For streams.ts, which removes its tag without set_tostring_tag.
  ReadableStreamAsyncIteratorPrototype,

  // Part of the internal implementation. Do not re-export to user code
  cppExports,
};
