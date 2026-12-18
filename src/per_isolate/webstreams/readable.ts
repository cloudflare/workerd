'use strict';

import type { RuntimePrimordials } from '../runtime-primordials';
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
  NumberIsNaN,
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

const {
  AbortSignalAbortedGet,
  AbortSignalReasonGet,
}: RuntimePrimordials = require('runtime-primordials');

const { isArrayBuffer, isArrayBufferView, isSharedArrayBuffer } =
  nativeOps('types');
const { getPrivateSymbol, markPromiseHandled } = nativeOps('util');
const { addAbortAlgorithm } = nativeOps('abort');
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
  promiseResolvedWith,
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
} = require('webstreams/common') as CommonHelpers;

const { markUncloneable } = require('serialization') as SerializationHelpers;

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
  nativeControllerMaybeCloseStream,
  nativeControllerOnReaderRelease,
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
let controllerCancelSteps: (
  controller: AnyReadableController,
  reason: unknown
) => Promise<void>;
// `readBy`, when given, is the stream whose read prompted the check.
let controllerMaybeCloseStream: (
  controller: AnyReadableController,
  readBy?: ReadableStream<unknown>
) => void;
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
let extractReadableStreamNativeSource: <R>(stream: ReadableStream<R>) => object;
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
// Whether a BYOB read() of the controller's stream fills the caller's
// buffer in place in a worker without streams_byob_reader_detaches_buffer
// (see byobReadsInPlace): true for the streams that C++ implements as
// internal streams, the native ones and the readables of the identity and
// compression streams (byteControllerSetReadsInPlaceIfLegacy). Chained:
// the queued byte controller's arm, then native (joined in ReadableStream's
// static block).
let controllerReadsInPlaceIfLegacy: (
  controller: AnyReadableController
) => boolean;
let byteControllerSetReadsInPlaceIfLegacy: (
  controller: ReadableByteStreamController
) => void;
// controllerReadsInPlaceIfLegacy for the stream's controller, or, for a
// stream without one, for the controller it had or copies: a husk
// (closeReadableStreamHusk), or a shell made without one (a closed or
// errored stream's tee branch or detached copy).
let readableStreamReadsInPlaceIfLegacy: <R>(
  stream: ReadableStream<R>
) => boolean;
let byteControllerPullSettled: (
  controller: ReadableByteStreamController
) => void;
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

// WebIDL: next() and return() called on anything but one of these
// iterators return a rejected promise rather than throwing.
const ReadableStreamAsyncIteratorPrototype = ObjectSetPrototypeOf(
  {
    next(this: object) {
      const s = iteratorStateMap.get(this);
      if (s === undefined) {
        return PromiseReject(new TypeError('Illegal invocation'));
      }
      return runAfterOngoing(s, iteratorNextSteps);
    },

    return(this: object, error: unknown) {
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
        return PromiseReject(new TypeError('This reader has been released'));
      }
      return readableStreamCancel(stream, reason);
    };

    readableStreamReaderGenericRelease = (
      reader: object,
      releaseError = new TypeError('This reader has been released')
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
        base.#closedPromise = newHandledRejected(releaseError);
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
function readBufferedSync<R>(
  reader: object,
  stream: ReadableStream<R>,
  consumer: StreamConsumerType<R>,
  controller: AnyReadableController | undefined
): ReadableStreamReadResult<R> | undefined {
  const result = consumer.tryReadSync(reader) as
    ReadableStreamReadResult<R> | undefined;
  if (result === undefined) return undefined;
  if (controller !== undefined) controllerPullIfNeeded(controller);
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
  const syncResult = readBufferedSync<R>(reader, stream, consumer, controller);
  if (syncResult !== undefined) {
    return PromiseResolve(present(syncResult));
  }

  // --- The read waits ---
  // On the consumer (spec PullSteps step 4), or with autoAllocateChunkSize
  // on an allocated pull-into descriptor (step 4 of the byte controller's
  // PullSteps). Either settles the request from the call that answers it.
  const pending = PromiseWithResolvers() as PromiseWithResolversType<
    ReadableStreamReadResult<R>
  >;
  const resolve = (result: ReadableStreamReadResult<unknown>): void => {
    readCompletionSteps(stream, controller, result.done);
    pending.resolve(present(result as ReadableStreamReadResult<R>));
  };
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
        reject: pending.reject,
      }
    );
  } else {
    consumer.submitRead({ resolve, reject: pending.reject, reader });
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
function userReadResult<T>(value: T, done: false): { value: T; done: false };
function userReadResult<T>(
  value: T | undefined,
  done: true
): { value: T | undefined; done: true };
function userReadResult<T>(
  value: T | undefined,
  done: boolean
): ReadableStreamReadResult<T> {
  return { value, done } as ReadableStreamReadResult<T>;
}

function toUserReadResult<T>(
  result: ReadableStreamReadResult<T>
): ReadableStreamReadResult<T> {
  return {
    value: result.value,
    done: result.done,
  } as ReadableStreamReadResult<T>;
}

let assertIsReadableStreamDefaultReader: <R>(
  self: ReadableStreamDefaultReader<R>
) => void;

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
    this.#base = new ReadableStreamReaderBase();
    if (isReadableStreamLocked(stream)) {
      throw new TypeError('Cannot get a reader for a stream that is locked');
    }
    setReadableStreamReader(
      stream,
      this as unknown as ReadableStreamReaderType<R>
    );
    initializeReadableStreamGenericReader(stream, this.#base);
  }

  get closed(): Promise<void> {
    try {
      assertIsReadableStreamDefaultReader(this);
      return getGenericReaderClosedPromise(this);
    } catch (e) {
      return PromiseReject(e);
    }
  }

  cancel(reason: unknown = undefined): Promise<void> {
    try {
      assertIsReadableStreamDefaultReader(this);
      return cancelReadableStreamGenericReader(this, reason);
    } catch (e) {
      return PromiseReject(e);
    }
  }

  read(): Promise<ReadableStreamReadResult<R>> {
    try {
      assertIsReadableStreamDefaultReader(this);
      const stream = getReaderStream<R>(this);
      if (stream === undefined) {
        return PromiseReject(new TypeError('This reader has been released'));
      }
      return defaultReaderRead<R>(this, stream);
    } catch (e) {
      return PromiseReject(e);
    }
  }

  releaseLock(): void {
    assertIsReadableStreamDefaultReader(this);
    readableStreamReaderGenericRelease(this);
  }
}

let assertIsReadableStreamBYOBReader: (self: ReadableStreamBYOBReader) => void;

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
    this.#base = new ReadableStreamReaderBase();
    if (isReadableStreamLocked(stream)) {
      throw new TypeError('Cannot get a reader for a stream that is locked');
    }
    const controller = getReadableStreamController(stream);
    // The byte-CAPABLE gate (see isByteCapableController): queued byte
    // controllers and ALL native controllers pass (native sources are
    // byte-capable by definition). Using the queued-only brand here would
    // wrongly reject getReader({mode:'byob'}) on a native stream. A stream
    // with no controller passes too, as in C++: it is a shell of a closed or
    // errored stream (makeShell), which #read settles without one; the
    // other kind, a handed-off husk, is locked. A closed or errored stream
    // that still has a default controller is refused, as the spec has it,
    // though C++ accepts it.
    if (controller !== undefined && !isByteCapableController(controller)) {
      throw new TypeError(
        'BYOB reader can only be used on a stream with a byte source'
      );
    }
    setReadableStreamReader(
      stream,
      this as unknown as ReadableStreamReaderType<ArrayBufferView>
    );
    initializeReadableStreamGenericReader(stream, this.#base);
  }

  get closed(): Promise<void> {
    try {
      assertIsReadableStreamBYOBReader(this);
      return getGenericReaderClosedPromise(this);
    } catch (e) {
      return PromiseReject(e);
    }
  }

  cancel(reason: unknown = undefined): Promise<void> {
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
      throw new TypeError('view must be an ArrayBufferView');
    }
    options = toDictionary(
      options,
      'options must be an object'
    ) as ReadableStreamBYOBReaderReadOptions;
    const minMember = options.min;
    let min = 1;
    if (minMember !== undefined) {
      min = +minMember;
      if (NumberIsNaN(min) || min % 1 !== 0 || min < 0) {
        throw new TypeError('options.min must be a non-negative integer');
      }
    }
    // --- View validation (spec read(view, options) steps 1-3) ---
    const info = getNonEmptyUnsharedViewInfo(view, 'view');
    // --- min validation (steps 4-6). min is in ELEMENTS for typed arrays
    // (bytes for DataView, where info.length === byteLength). NO clamping:
    // out-of-range is an error, not a request to do less.
    if (min === 0) {
      throw new TypeError('options.min must be greater than 0');
    }
    if (min > info.length) {
      throw new RangeError(
        'options.min must not exceed the length of the view'
      );
    }
    const stream = getReaderStream(this);
    if (stream === undefined) {
      throw new TypeError('This reader has been released');
    }
    if (isReadableStreamPendingClosure(stream)) {
      throw pendingClosureError();
    }
    setReadableStreamDisturbed(stream);
    if (getReadableStreamGetState(stream) === 'errored') {
      throw getReadableStreamStoredError(stream);
    }
    const controller = getReadableStreamController(stream);
    const inPlace = mayReadInPlace && byobReadsInPlace(stream);
    // Transfer the buffer regardless of state (spec step), unless the read
    // leaves it with the caller.
    const transferred = inPlace
      ? info.buffer
      : ArrayBufferPrototypeTransferToFixedLength(info.buffer);
    if (getReadableStreamGetState(stream) === 'closed') {
      // Closed or cancelled alike: a zero-length view over the transferred
      // buffer (spec ReadableByteStreamControllerPullInto "closed" branch),
      // or over the caller's, which an in-place read leaves with it.
      const emptyView = new info.viewCtor(transferred, info.byteOffset, 0);
      return PromiseResolve(userReadResult(emptyView as T, true));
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
    const answer = (result: ReadableStreamReadResult<ArrayBufferView>) => {
      withResolvers.resolve(
        inPlace ? deliverInPlace(info, result) : toUserReadResult(result)
      );
    };
    // Set while readBYOB() runs: a result it hands over then is one answered
    // from the queue, and the spec (PullInto, HandleQueueDrain) pulls before
    // it runs the chunk steps, so it is held until after the pull below. A
    // later result (an enqueue(), a respond(), a close) settles at once, as
    // the spec fulfills the read before that call pulls.
    let submitting = true;
    let answeredFromQueue:
      ReadableStreamReadResult<ArrayBufferView> | undefined;
    const resolve = (result: ReadableStreamReadResult<ArrayBufferView>) => {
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
      answer(result);
    };
    const descriptor: PullIntoDescriptor = {
      buffer,
      bufferByteLength: ArrayBufferPrototypeByteLengthGet(buffer),
      byteOffset: inPlace ? 0 : info.byteOffset,
      byteLength: info.byteLength,
      bytesFilled: 0,
      minimumFill: min * info.elementSize,
      elementSize: info.elementSize,
      viewCtor: info.viewCtor,
      readerType: 'byob',
      settledAtEndOfData: false,
      promise: withResolvers.promise,
      resolve,
      reject: withResolvers.reject,
      reader: this,
    };
    consumer.readBYOB(descriptor);
    submitting = false;
    if (controller !== undefined) controllerPullIfNeeded(controller);
    if (answeredFromQueue !== undefined) answer(answeredFromQueue);
    return withResolvers.promise as unknown as Promise<
      ReadableStreamReadResult<T>
    >;
  }

  readAtLeast<T extends ArrayBufferView>(
    minElements: number,
    view: T
  ): Promise<ReadableStreamReadResult<T>> {
    try {
      assertIsReadableStreamBYOBReader(this);
      return this.#read(view, { min: minElements }, false);
    } catch (e) {
      return PromiseReject(e);
    }
  }

  releaseLock(): void {
    assertIsReadableStreamBYOBReader(this);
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
// view backed by a SharedArrayBuffer, throws. `what` names the argument in
// messages. Every ArrayBufferView is either a typed array (identified via
// the internal [[TypedArrayName]] slot) or a DataView.
function getUnsharedViewInfo(view: unknown, what: string): ViewInfo {
  if (!isArrayBufferView(view)) {
    throw new TypeError(`${what} must be an ArrayBufferView`);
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
    throw new TypeError(`${what} must not be backed by a SharedArrayBuffer`);
  }
  return info;
}

// getUnsharedViewInfo() for a view that must hold bytes (spec read(view)
// steps 1-3, enqueue() steps 1-2): a zero-length view throws. The spec
// also checks that the view's buffer is neither zero-length nor detached,
// because a view's [[ByteLength]] slot keeps its value once the buffer is
// detached. Here the byteLength getters read 0 for a detached or
// out-of-bounds typed array (a DataView's throw), and a view that holds
// bytes lies within its buffer, so those checks cannot fail.
function getNonEmptyUnsharedViewInfo(view: unknown, what: string): ViewInfo {
  const info = getUnsharedViewInfo(view, what);
  if (info.byteLength === 0) {
    throw new TypeError(`${what} must have a non-zero byteLength`);
  }
  return info;
}

// Whether a BYOB read() leaves the caller's buffer attached, filling a
// temporary whose bytes deliverInPlace() copies into it when the read
// completes, rather than transferring it. C++ reads in place in a worker
// without streams_byob_reader_detaches_buffer, from its internal streams
// only (readableStreamReadsInPlaceIfLegacy), closed ones included;
// readAtLeast(), and every other stream, transfer the buffer.
function byobReadsInPlace<R>(stream: ReadableStream<R>): boolean {
  return (
    readableStreamReadsInPlaceIfLegacy(stream) &&
    // Read at each call: this module loads before the flags are known.
    nativeOps('bootstrap').getCompatFlags()[
      'streams_byob_reader_detaches_buffer'
    ] !== true
  );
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
  const read = getUnsharedViewInfo(value, 'value');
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
  // ClearAlgorithms. Only a default controller sizes its chunks.
  #sizeAlgorithm: ((chunk: R) => number) | undefined;
  #sourceHooks: SourceHooks | undefined;
  #started: boolean = false;
  #pulling: boolean = false;
  #pullAgain: boolean = false;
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
  // The owning controller's own end-of-life steps (the byte controller's
  // byobRequest and released head), called where they belong among the
  // core's. Never called when the source ends with every consumer
  // drained: the spec keeps a byobRequest valid then, for respond(0).
  #onEnd: (() => void) | undefined;

  constructor(
    stream: ReadableStream<R>,
    highWaterMark: number,
    sourceHooks: SourceHooks | undefined,
    sizeAlgorithm: ((chunk: R) => number) | undefined,
    onEnd?: () => void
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
      this.#onEnd?.();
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

  get desiredSize(): number | null {
    // null when ERRORED, 0 when CLOSED, computed while readable - including
    // while close-requested-but-still-draining (spec GetDesiredSize).
    switch (getReadableStreamGetState(this.#stream)) {
      case 'errored':
        return null;
      case 'closed':
        return 0;
      default:
        return this.#queue.desiredSize;
    }
  }

  // The source's start() returned `startResult`: pulling starts once it
  // settles, and a rejection errors the stream.
  start(startResult: unknown): void {
    PromisePrototypeThen(
      promiseResolvedWith(startResult),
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
    this.#queue.close(); // pushes the sentinel; notifies all cursors
    // If the stream's own cursor has already drained to the sentinel, the
    // stream closes immediately; otherwise the read paths complete the
    // transition when the cursor reaches the sentinel (drain-then-close).
    this.maybeCloseStream();
  }

  // Internal callers error through here: the prototype's error() is
  // user-patchable.
  error(reason: unknown): void {
    if (this.#done) return;
    this.#done = true;
    this.#onEnd?.();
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
      readableStreamSettleEnded(moved[i] as ReadableStream<R>);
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
      this.#onEnd?.();
      this.#clearAlgorithms();
      this.#pendingCancel?.resolve();
    }
    return PromiseResolve();
  }

  callPullIfNeeded(): void {
    if (!this.#shouldCallPull()) return;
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
    this.#onEnd?.();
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
    // out of the ReadableStream constructor.
    core.start(
      startFn === undefined
        ? undefined
        : FunctionPrototypeCall(startFn, underlyingSource, this)
    );
  }

  get desiredSize(): number | null {
    assertIsReadableStreamDefaultController(this);
    return this.#core.desiredSize;
  }

  enqueue(chunk: R = undefined as R): void {
    assertIsReadableStreamDefaultController(this);
    const core = this.#core;
    if (!core.canCloseOrEnqueue()) {
      throw new TypeError(
        'Cannot enqueue a chunk into a stream that is closed or closing'
      );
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

  close(): void {
    assertIsReadableStreamDefaultController(this);
    if (!this.#core.canCloseOrEnqueue()) {
      throw new TypeError(
        'Cannot close a stream that is already closed or closing'
      );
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
let invalidateByobRequestObject: (request: ReadableStreamBYOBRequest) => void;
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

    invalidateByobRequestObject = (request) => {
      request.#controller = null;
      request.#view = null;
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
      throw new TypeError('This BYOB request has been invalidated');
    }
    byteControllerRespond(this.#controller, bytesWritten);
  }

  respondWithNewView(view: ArrayBufferView): void {
    assertIsReadableStreamBYOBRequest(this);
    // WebIDL converts the view before the method steps run.
    const info = getUnsharedViewInfo(view, 'view');
    if (this.#controller === null) {
      throw new TypeError('This BYOB request has been invalidated');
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
  // See controllerReadsInPlaceIfLegacy.
  #readsInPlaceIfLegacy: boolean = false;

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
    controllerReadsInPlaceIfLegacy = (controller) =>
      #core in controller && controller.#readsInPlaceIfLegacy;
    byteControllerSetReadsInPlaceIfLegacy = (controller) => {
      controller.#readsInPlaceIfLegacy = true;
    };
    byteControllerPullSettled = (controller) => {
      controller.#core.pullSettled();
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
    // the highWaterMark.
    if (autoAllocateChunkSize === 0) {
      throw new TypeError('autoAllocateChunkSize cannot be zero');
    }
    this.#autoAllocateChunkSize = autoAllocateChunkSize;
    // Non-standard extension: the TOTAL bytes this source promises to
    // produce, from which the C++ bridge derives a body's Content-Length.
    // This controller enforces the contract at enqueue/respond (overflow)
    // and close() (underflow).
    this.#expectedLength = expectedLength;

    // Strategy already extracted by caller (WebIDL conversion order).
    const core = new QueuedControllerCore<ByteQueueEntry, Uint8Array>(
      stream,
      highWaterMark,
      makeSourceHooks(underlyingSource, this, pullFn, cancelFn),
      undefined,
      () => {
        // The source has ended other than drained: the request is retired,
        // and none is minted over the released head again.
        this.#invalidateByobRequest();
        this.#releasedHead = undefined;
      }
    );
    this.#core = core;

    // --- The stream's own (byte) cursor ---
    const cursor = new ByteStreamCursor(core.queue, stream);
    // Wire up the fractional-element-at-close error callback so the
    // cursor can error the stream when a BYOB read lands at the close
    // sentinel with a non-element-aligned partial fill.
    cursor.errorStreamCallback = (e: unknown) => {
      this.#core.error(e);
    };
    setReadableStreamConsumer(stream, cursor);

    // --- Start (sync throw propagates out of the ReadableStream ctor) ---
    core.start(
      startFn === undefined
        ? undefined
        : FunctionPrototypeCall(startFn, underlyingSource, this)
    );
  }

  get desiredSize(): number | null {
    assertIsReadableByteStreamController(this);
    return this.#core.desiredSize;
  }

  get byobRequest(): ReadableStreamBYOBRequestType | null {
    assertIsReadableByteStreamController(this);
    if (this.#byobRequest === null) {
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
      // set). Otherwise the source must fall back to enqueue(). The
      // request object is cached for identity until invalidated.
      const cursor = this.#core.queue.singleCursor as
        ByteStreamCursorType | undefined;
      if (cursor === undefined) return null;
      const view = cursor.pendingPullIntoView;
      const head = cursor.headPullInto;
      if (view === undefined || head === undefined) return null;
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

  enqueue(chunk: ArrayBufferView): void {
    assertIsReadableByteStreamController(this);
    this.#enqueueChunk(chunk, true);
  }

  // enqueue()'s steps. With `notify` false the consumers are not notified
  // and pull is not called (byteControllerEnqueueBatch does both with its
  // last chunk).
  #enqueueChunk(chunk: ArrayBufferView, notify: boolean): void {
    // Trust boundary: snapshot metadata via captured getters and validate:
    // WebIDL's conversion and spec steps 1-2 come before the state checks.
    const info = getNonEmptyUnsharedViewInfo(chunk, 'chunk');
    if (!this.#core.canCloseOrEnqueue()) {
      throw new TypeError(
        'Cannot enqueue a chunk into a stream that is closed or closing'
      );
    }
    // Transfer the backing buffer and normalize to a {buffer, byteOffset,
    // byteLength} triple; queue internals never touch the user's view,
    // which is now detached. The transfer is to fixed length (spec
    // TransferArrayBuffer), so a source cannot shrink a buffer we hold.
    this.#enqueueEntry(
      {
        buffer: ArrayBufferPrototypeTransferToFixedLength(info.buffer),
        byteOffset: info.byteOffset,
        byteLength: info.byteLength,
      },
      notify
    );
  }

  // enqueue()'s steps from the queue entry on: the chunk is validated and
  // the entry holds a buffer no other code can reach.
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
    const released = this.#releasedHead;
    if (released !== undefined) {
      // Spec steps 8.4-8.5 for the controller's released head: its buffer
      // is transferred, and the cursors' copies of its bytes go ahead of
      // the chunk below.
      this.#releasedHead = undefined;
      if (!released.settledAtEndOfData) {
        released.buffer = ArrayBufferPrototypeTransferToFixedLength(
          released.buffer
        );
      }
    }
    const queue = this.#core.queue;
    const drainCursor = queue.singleCursor as ByteStreamCursorType | undefined;
    if (drainCursor !== undefined) {
      const head = drainCursor.headPullInto;
      if (head !== undefined) {
        // Spec step 8.4: transfer the head descriptor's buffer so that
        // old captured views are detached.
        head.buffer = ArrayBufferPrototypeTransferToFixedLength(head.buffer);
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
  #requirePullIntoBuffersAttached(): void {
    const released = this.#releasedHead;
    const releasedDetached =
      released !== undefined &&
      !released.settledAtEndOfData &&
      ArrayBufferPrototypeDetachedGet(released.buffer);
    const cursor = this.#core.queue.singleCursor as
      ByteStreamCursorType | undefined;
    const head: PullIntoDescriptor | undefined = cursor?.headPullInto;
    if (
      releasedDetached ||
      (head !== undefined && ArrayBufferPrototypeDetachedGet(head.buffer))
    ) {
      throw new TypeError("The pending read's buffer has been detached");
    }
  }

  close(): void {
    assertIsReadableByteStreamController(this);
    if (!this.#core.canCloseOrEnqueue()) {
      throw new TypeError(
        'Cannot close a stream that is already closed or closing'
      );
    }
    // Spec: closing with a fractional-element partial fill in a head
    // descriptor is a TypeError that also errors the stream - the bytes to
    // complete the element can never arrive. Only a fill that errors the
    // whole stream counts: a head on the source's own cursor, or on its
    // successor after a detach, which inherits its callback, and a released
    // head taken over from one of those (the source's own pull-into). A tee
    // branch's errors that branch alone (the spec closes each branch
    // through its own controller), which its cursor does itself when the
    // close reaches it, so this close() succeeds and the sibling keeps
    // every byte.
    const released = this.#releasedHead;
    const fractional =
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
      });
    if (fractional) {
      const e = fractionalFillError();
      this.#core.error(e);
      throw e;
    }
    // EXPECTED-LENGTH CONTRACT: closing before delivering the declared
    // total is underflow - error the stream and throw (mirrors the
    // fractional-fill violation above). Data still buffered in the queue
    // counts as delivered: the source produced it.
    if (
      this.#expectedLength !== undefined &&
      this.#bytesDelivered < this.#expectedLength
    ) {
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
    bytesWritten = +bytesWritten;
    if (
      NumberIsNaN(bytesWritten) ||
      bytesWritten < 0 ||
      bytesWritten % 1 !== 0
    ) {
      throw new TypeError('bytesWritten must be a non-negative integer');
    }
    const released = this.#releasedHead;
    const cursor =
      released === undefined
        ? (this.#core.queue.singleCursor as ByteStreamCursorType | undefined)
        : undefined;
    const head = released ?? cursor?.headPullInto;
    if (head === undefined) {
      throw new TypeError('No pending BYOB request');
    }
    const state = getReadableStreamGetState(this.#stream);
    if (state === 'closed') {
      if (bytesWritten !== 0) {
        throw new TypeError(
          'bytesWritten must be zero after the stream is closed'
        );
      }
    } else {
      if (bytesWritten === 0) {
        throw new TypeError(
          'bytesWritten must be non-zero while the stream is readable'
        );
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
      head.buffer = ArrayBufferPrototypeTransferToFixedLength(head.buffer);
    }
    this.#respondInternal(cursor, bytesWritten, state);
  }

  // Exact-total accounting (see #expectedLength). On overflow (more bytes
  // than declared), errors the readable side and throws - the throw
  // propagates to the enqueue/respond caller. The readable must be
  // errored explicitly here because when the caller is an external sink
  // (e.g. IdentityTransformStream.sinkWrite), the throw only errors the
  // writable side; without erroring here the readable would hang forever.
  #accountDelivery(byteLength: number): void {
    if (this.#expectedLength === undefined) {
      // When there is no expectedLength, we don't need to perform any accounting.
      return;
    }
    const delivered = this.#bytesDelivered + BigInt(byteLength);
    if (delivered > this.#expectedLength) {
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
    const released = this.#releasedHead;
    const cursor =
      released === undefined
        ? (this.#core.queue.singleCursor as ByteStreamCursorType | undefined)
        : undefined;
    const head = released ?? cursor?.headPullInto;
    if (head === undefined) {
      throw new TypeError('No pending BYOB request');
    }
    const state = getReadableStreamGetState(this.#stream);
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
      throw new RangeError(
        "The view's buffer must have the same byteLength as the request"
      );
    }
    if (head.bytesFilled + info.byteLength > head.byteLength) {
      throw new RangeError('The view exceeds the remaining space');
    }
    // Same settled-descriptor exemption as respond(): the reader already
    // owns the delivered buffer, so the replacement view's buffer is not
    // adopted in its place.
    if (!head.settledAtEndOfData) {
      head.buffer = ArrayBufferPrototypeTransferToFixedLength(info.buffer);
    }
    this.#respondInternal(cursor, info.byteLength, state);
  }

  // Spec ReadableByteStreamControllerRespondInternal: respond() and
  // respondWithNewView() once they have validated the response and
  // transferred the head pull-into's buffer. `cursor` is the sole cursor
  // whose head was answered, or undefined for #releasedHead.
  #respondInternal(
    cursor: ByteStreamCursorType | undefined,
    bytesWritten: number,
    state: ReadableStreamState
  ): void {
    this.#invalidateByobRequest();
    if (cursor === undefined) {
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

  #invalidateByobRequest(): void {
    if (this.#byobRequest !== null) {
      invalidateByobRequestObject(this.#byobRequest);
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

// The draining-read core: collect everything buffered at the cursor in one
// shot; when nothing is buffered, fall back to a single pending read and
// then sweep whatever arrived alongside it. After draining, the controller
// is pumped so a synchronous source can immediately refill.
async function drainingReaderReadInternal<R>(
  reader: object,
  stream: ReadableStream<R>,
  maxSize?: number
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

  let result = consumer.drain(maxSize) as DrainingReadResult<R>;
  if (result.chunks.length === 0 && !result.done) {
    // Nothing buffered - wait for one chunk through the normal pending-read
    // machinery (FIFO with everything else), then sweep the rest.
    //
    // QUEUED-BYTE-SPECIFIC (sanctioned, mirrors defaultReaderReadSteps):
    // with autoAllocateChunkSize set, the wait-read goes through the BYOB
    // machinery so the source's pull observes a byobRequest over the
    // auto-allocated buffer - the body and pipe pumps drive
    // respond()-oriented sources exactly like C++'s BYOB pump.
    const autoAllocateChunkSize =
      controller !== undefined
        ? getByteControllerAutoAllocateChunkSize(controller)
        : undefined;
    const promise: Promise<ReadableStreamReadResult<unknown>> =
      autoAllocateChunkSize !== undefined
        ? readViaAutoAllocateDescriptor(
            consumer as unknown as ByteStreamConsumerType,
            autoAllocateChunkSize,
            reader
          )
        : consumer.read(reader);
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
      throw new TypeError('Cannot get a reader for a stream that is locked');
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
    return drainingReaderReadInternal<R>(this, stream, maxSize);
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
// order (WPT piping/throwing-options.any.js).
function convertPipeOptions(options: unknown): ConvertedPipeOptions {
  const dict = toDictionary(
    options,
    'Pipe options must be an object'
  ) as StreamPipeOptions;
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
// with it.
function convertAndCheckPipe<R>(
  source: ReadableStream<R>,
  destination: WritableStreamType<R>,
  options: unknown
): ConvertedPipeOptions {
  const converted = convertPipeOptions(options);
  if (isReadableStreamLocked(source)) {
    throw new TypeError('Cannot pipe a stream that is locked');
  }
  if (writableInternals.isWritableStreamLocked(destination)) {
    throw new TypeError('Cannot pipe to a locked writable stream');
  }
  return converted;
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
function finishNativePipe<R>(
  piped: Promise<void>,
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
    () =>
      PromisePrototypeThen(
        writableInternals.writerCloseWithErrorPropagation(writer),
        finalize,
        (error: unknown) => {
          finalize();
          throw error;
        }
      ),
    (error: unknown) =>
      PromisePrototypeThen(
        writableInternals.writableStreamAbort(destination, error),
        () => {
          finalize();
          throw error;
        },
        (abortError: unknown) => {
          finalize();
          throw abortError;
        }
      )
  ) as Promise<void>;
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

  const finalize = (error?: { reason: unknown }): void => {
    setReadableStreamPipeDestination(source, undefined);
    writableInternals.setReadyHook(destination, undefined);
    writableInternals.writerRelease(writer, kInternalReleaseError);
    readableStreamReaderGenericRelease(reader, kInternalReleaseError);
    abortRegistration?.remove();
    if (error !== undefined) {
      reject(error.reason);
    } else {
      resolve();
    }
  };

  // The pipe's writes not yet settled, so that shutdownWithAction can wait
  // for every write to be acknowledged.
  let unsettledWrites = 0;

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

  const onDestErrored = (e: unknown): void => {
    shutdownWithAction(
      preventCancel ? undefined : () => readableStreamCancel(source, e),
      { reason: e }
    );
  };

  const onDestClosedEarly = (): void => {
    onDestErrored(
      new TypeError('Destination closed before the pipe completed')
    );
  };

  const onSourceDone = (): void => {
    shutdownWithAction(
      preventClose
        ? undefined
        : () => writableInternals.writerCloseWithErrorPropagation(writer)
    );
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
      PromisePrototypeThen(
        action(),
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
  // parallel. Undefined when both are prevented.
  const failureAction = (
    reason: unknown
  ): (() => Promise<unknown>) | undefined => {
    const actions: (() => Promise<unknown>)[] = [];
    if (!preventAbort) {
      ArrayPrototypePush(actions, () =>
        // Spec step 14.1.3: only abort if dest is still writable.
        writableInternals.getState(destination) === 'writable'
          ? writableInternals.writableStreamAbort(destination, reason)
          : PromiseResolve(undefined)
      );
    }
    if (!preventCancel) {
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
    shutdownWithAction(failureAction(e), { reason: e });
  };

  // Spec: an abort algorithm, not an 'abort' listener, so a synthetic event
  // cannot abort the pipe and a user listener cannot prevent it.
  if (signal !== undefined) {
    const abortAlgorithm = (): void => {
      const abortReason = AbortSignalReasonGet(signal);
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
  const checkConditions = (): boolean => {
    if (shuttingDown) return true;
    const srcState = getReadableStreamGetState(source);
    if (srcState === 'errored') {
      onSourceErrored(getReadableStreamStoredError(source));
      return true;
    }
    const destState = writableInternals.getState(destination);
    if (destState === 'errored') {
      onDestErrored(writableInternals.getStoredError(destination));
      return true;
    }
    if (srcState === 'closed') {
      onSourceDone();
      return true;
    }
    if (
      writableInternals.closeQueuedOrInFlight(destination) ||
      destState === 'closed'
    ) {
      onDestClosedEarly();
      return true;
    }
    return false;
  };
  checkConditions();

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
    },
    reject(e: unknown): void {
      PromisePrototypeThen(PromiseResolve(), () => {
        onWriteRejected(e);
      });
      if (--unsettledWrites === 0 && afterWrites !== undefined) {
        checkWritesSettled();
      }
    },
  };

  const writeChunk = (chunk: R): void => {
    unsettledWrites++;
    writableInternals.writerWriteWithRequest(writer, chunk, writeRequest);
  };

  // Spec: no reads while the writer's desiredSize is <= 0 or null.
  const destinationDesiresChunks = (): boolean =>
    writableInternals.getState(destination) === 'writable' &&
    !writableInternals.closeQueuedOrInFlight(destination) &&
    !writableInternals.hasBackpressure(destination);

  let pumping = false;
  let readPending = false;

  // Moves buffered chunks while the destination desires them, then reads
  // the next chunk if none is buffered. A write ends the batch
  // synchronously when a size() or sink callback errors the destination or
  // aborts the pipe; an asynchronous write rejection shuts the pipe down
  // when it arrives. Write completions reach the pump through the ready
  // hook, never while it runs.
  const pump = (): void => {
    if (pumping || readPending) return;
    pumping = true;
    try {
      while (!checkConditions() && destinationDesiresChunks()) {
        const result = pipeReadBuffered<R>(reader, source);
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
          // in the shutdown's turn arrives too late.
          if (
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
      if (!shuttingDown) onDestErrored(e);
    }
  );

  // The first pump runs once the writer is ready; later ones from the
  // ready hook and from reads.
  if (!shuttingDown) {
    writableInternals.setReadyHook(destination, pump);
    PromisePrototypeThen(
      writableInternals.getWriterReadyPromise(writer),
      pump,
      () => {}
    );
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
      'Iterator return() is not a function'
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
      'Iterator return() is not a function'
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
            throw new TypeError('The return method must return an object');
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
  return closeIterator(iterator, reason, (result) =>
    isObject(result)
      ? asyncFromSyncContinuation(iterator, result, false, () => {})
      : PromiseReject(new TypeError('The return method must return an object'))
  );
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
          if ((iterResult as { done?: unknown }).done) {
            defaultControllerClose(controller);
          } else {
            defaultControllerEnqueue(
              controller,
              (iterResult as { value?: unknown }).value
            );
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
      let result: object;
      try {
        result = iteratorNext(iterator, next);
      } catch (e) {
        return PromiseReject(e);
      }
      return asyncFromSyncContinuation(
        iterator,
        result,
        true,
        (value: unknown, done: boolean) => {
          if (done) {
            defaultControllerClose(controller);
          } else {
            defaultControllerEnqueue(controller, value);
          }
        }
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
  // For a husk, whether its dropped controller read in place, and for a
  // shell made without a controller, whether the stream it copies does
  // (see readableStreamReadsInPlaceIfLegacy). Unset on every other
  // stream, which consults its controller.
  #readsInPlaceIfLegacy?: boolean | undefined;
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

    closeReadableStreamHusk = (stream) => {
      stream.#readsInPlaceIfLegacy = readableStreamReadsInPlaceIfLegacy(stream);
      stream.#controller = undefined;
      stream.#consumer = undefined;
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
        return controllerConsumerLeaving(controller, reason, isLastConsumer);
      };
      if (consumer !== undefined) {
        cancelPromise = consumer.cancelStream(reason, decideSourceCancel);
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
        const converted = convertAndCheckPipe(source, destination, options);
        const { preventAbort, preventCancel, preventClose } = converted;
        if (source.#pendingClosure) {
          throw pendingClosureError();
        }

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
          const nativeSource = FunctionPrototypeCall(sourceExtractor, source);
          const nativeSink = FunctionPrototypeCall(
            sinkExtractor,
            destination
          ) as Record<string, unknown>;
          const pipeFrom = nativeSink.pipeFrom as
            | ((source: object, opts: ConvertedPipeOptions) => Promise<void>)
            | undefined;
          if (pipeFrom === undefined) {
            throw new TypeError(
              'Native sink is missing the required pipeFrom hook'
            );
          }
          // Extraction locked both endpoints with internal handles.
          const reader = source.#reader as object;
          const writer = writableInternals.getWriter(
            destination
          ) as WritableStreamDefaultWriterType<R>;
          return finishNativePipe(
            FunctionPrototypeCall(
              pipeFrom,
              nativeSink,
              nativeSource,
              converted
            ),
            reader,
            destination,
            writer
          );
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
        shell.#readsInPlaceIfLegacy = readableStreamReadsInPlaceIfLegacy(from);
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
        throw new TypeError('Cannot tee a stream that is locked');
      }
      if (stream.#pendingClosure) {
        throw pendingClosureError();
      }
      const controller = stream.#controller;
      if (isNativeController(controller)) {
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
        // With close already requested, the source's own stream - now
        // consuming nothing - closes here rather than when a branch next
        // reads (see QueuedControllerCore.maybeCloseStream).
        if (controller !== undefined) controllerMaybeCloseStream(controller);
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

      // Closed/errored: the detached stream is a state-copy shell (tee's
      // non-readable precedent); the underlying source is not touched.
      if (stream.#state !== 'readable') {
        const shell = makeShell(stream);
        neutralize();
        return shell;
      }

      const controller = stream.#controller;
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

    readableStreamReadsInPlaceIfLegacy = <R>(stream: ReadableStream<R>) => {
      const controller = stream.#controller;
      return controller !== undefined
        ? controllerReadsInPlaceIfLegacy(controller)
        : stream.#readsInPlaceIfLegacy === true;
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

    const prevReadsInPlaceIfLegacy = controllerReadsInPlaceIfLegacy;
    controllerReadsInPlaceIfLegacy = (controller) =>
      isNativeController(controller) || prevReadsInPlaceIfLegacy(controller);

    // BACKEND-DISPATCH point #4: JS-to-C++ extraction
    // (prepareReadableStreamForCpp in the design doc). A single shared
    // function installed in the kExtractNativeSource private slot of every
    // native-backed stream. The C++ bridge detects the private slot
    // without executing JS and calls the function
    // to extract the native underlying source; absent means "queued,
    // use DrainingReader". One-shot: subsequent calls throw.
    extractReadableStreamNativeSource = <R>(
      stream: ReadableStream<R>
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
      const source = nativeControllerExtractSource(controller);
      markHandedOff(stream);
      closeReadableStreamHusk(stream);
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
    markUncloneable(this);

    // Internal shell creation (makeShell: tee branches, detached copies):
    // skip controller setup entirely - the shell takes over another
    // stream's state and its SHARED controller, if any. The private symbol
    // is unreachable from user code.
    if ((underlyingSource as unknown) === kPrivateSymbol) {
      return;
    }

    // WebIDL argument conversion: the source is typed `object`, so null and
    // every other primitive throw before the strategy is read.
    requireObject(underlyingSource, 'underlyingSource must be an object');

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

    // WebIDL converts the strategy dictionary at the IDL layer, before the
    // constructor body converts the source to an UnderlyingSource
    // dictionary and reads its members.
    const strategyDict = convertQueuingStrategy(strategy);
    // The body converts the source before it checks anything, so a bad
    // callback beats a byte stream's size function and an invalid
    // highWaterMark. The conversion rejects any type but 'bytes'.
    const sourceDict = convertUnderlyingSource<R>(underlyingSource);
    // As in C++, the flag gates the constructor after its arguments are
    // converted. The implementation's own streams are made from records.
    if (!isInternalRecord(underlyingSource)) {
      requireStreamConstructors('ReadableStream');
    }

    if (sourceDict.type === 'bytes') {
      // Byte streams: size() is forbidden, highWaterMark defaults to 0.
      if (strategyDict.size !== undefined) {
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
        throw new TypeError('Cannot cancel a stream that is locked');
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
    const dict = toDictionary(options, 'Reader options must be an object') as {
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
    const converted = convertAndCheckPipe(this, writable, options);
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
    try {
      assertIsReadableStream(this);
    } catch (e) {
      return PromiseReject(e);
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
    const { preventCancel } = toDictionary(
      options,
      'Options must be an object'
    ) as { preventCancel?: boolean };

    if (isReadableStreamLocked(this)) {
      throw new TypeError('Cannot get an iterator for a stream that is locked');
    }
    const reader = acquireReadableStreamDefaultReader(this);

    const iter = ObjectCreate(ReadableStreamAsyncIteratorPrototype);
    markUncloneable(iter);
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
      readableStreamError(this, reason);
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
  const reader = acquireReadableStreamDrainingReader(stream);
  if (limit > kMaximumAllowedLimit) limit = kMaximumAllowedLimit;
  // The declaration is the exact total the stream will deliver, so one
  // beyond the limit settles the outcome before a byte is read.
  const declared = getReadableStreamExpectedLength(stream);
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
  const controller = getReadableStreamController(stream);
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
  isReadableStreamLocked,
  readableStreamCancel,
  readableStreamPipeTo,
  readableStreamTee,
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
    // implements as internal streams: see controllerReadsInPlaceIfLegacy.
    setReadsInPlaceIfLegacy: (controller: object) => {
      byteControllerSetReadsInPlaceIfLegacy(
        controller as ReadableByteStreamController
      );
    },
    // An internal source's pull returns kPullDone when it has completed
    // synchronously, or kPullParked, and later calls pullSettled once it
    // completes, instead of returning a promise.
    kPullDone,
    kPullParked,
    pullSettled: (controller: object) =>
      byteControllerPullSettled(controller as ReadableByteStreamController),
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
