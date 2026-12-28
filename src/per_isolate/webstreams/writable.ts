'use strict';

// WritableStream, WritableStreamDefaultWriter, WritableStreamDefaultController
// (WHATWG Streams section 5). Unlike the readable side, the writable side has a
// single consumer (the sink), so there is no shared-queue/cursor machinery -
// the controller keeps a simple spec-shaped FIFO of {chunk, size} plus a
// running total for backpressure.
//
// The state machine follows the spec closely: states are 'writable' ->
// ('erroring' ->) 'errored', or 'writable' -> 'closed'; write/close requests
// are promise pairs; at most one sink operation (write or close) is in
// flight at a time.

import type {
  PromiseWithResolvers as PromiseWithResolversType,
  QueuingStrategy,
  UnderlyingSink,
  WritableStreamDefaultController as WritableStreamDefaultControllerType,
  WritableStreamDefaultWriter as WritableStreamDefaultWriterType,
} from './types';
import type {
  RingBuffer as RingBufferType,
  RingBufferConstructor,
} from './ring-buffer';

const {
  ArrayBufferPrototypeByteLengthGet,
  BigInt,
  BigIntAsIntN,
  BigIntAsUintN,
  Number,
  NumberIsNaN,
  ObjectDefineProperties,
  ObjectFreeze,
  PromiseResolve,
  PromiseReject,
  PromiseWithResolvers,
  PromisePrototypeThen,
  RangeError,
  Symbol,
  SymbolFor,
  SymbolToStringTag,
  TypeError,
  FunctionPrototypeCall,
} = primordials;

const { isArrayBuffer, isArrayBufferView } = nativeOps('types');
const { markPromiseHandled } = nativeOps('util');
const { utf8Length } = nativeOps('encoding');
const { getPrivateSymbol } = nativeOps('util');

// The native backend (see the fence conventions in native.ts). The cast
// restores the real shape.
import type { NativeStreamInternals } from './native';
const { nativeStreamInternals } = require('webstreams/native') as {
  nativeStreamInternals: NativeStreamInternals;
};
const { kExtractNativeSink, isNativeUnderlyingSink } = nativeStreamInternals;

import type { CommonHelpers, PromiseSlot, UnderlyingSinkDict } from './common';
import type { SerializationHelpers } from '../serialization';
import type { AbortInternals } from '../abort/abort-internals';
const {
  isActualObject,
  kNullProtoObject,
  kEnumerable,
  toStringTagProperty,
  legacyInstanceProperties,
  instanceAccessors,
  runStartAlgorithm,
  newHandledPending,
  newHandledRejected,
  slotPromise,
  slotRejectedPromise,
  resolveSlot,
  rejectSlot,
  requireObject,
  toDictionary,
  convertQueuingStrategy,
  extractHighWaterMark,
  extractSizeAlgorithm,
  convertUnderlyingSink,
  UnderlyingSinkRecord,
  isInternalRecord,
  requireStreamConstructors,
  nullPrototypeRecord,
  convertStreamReason,
  tunnelStreamReason,
} = require('webstreams/common') as CommonHelpers;

const { markUncloneable } = require('serialization') as SerializationHelpers;
const {
  newAbortController,
  AbortControllerAbort,
  AbortControllerSignalGet,
  signalAbort,
} = require('abort/abort-internals') as AbortInternals;

import type { Messages } from './messages';
const {
  writerLocked,
  writerReleased,
  writeToClosedStream,
  writeToClosingStream,
  closeClosedWritable,
  closeClosingWritable,
  closeErroredWritable,
  abortLockedWritable,
  closeLockedWritable,
  identityChunkNotBytes,
  writableSinkNotStruct,
  writableStrategyNotStruct,
  sinkTypeInvalid,
  writableStreamUncloneable,
} = require('webstreams/messages') as Messages;

import type { CompatFlags } from './compat';
const { captureAsyncApiThrows, cppCompat, pedanticWpt, specCompliantWriter } =
  require('webstreams/compat') as CompatFlags;

// cpp-compat: without writable_stream_spec_compliant_writer, the writer of
// a standard writable keeps C++'s earlier behaviors: its ready at acquire
// follows the stream's start, a releaseLock() from inside size() does not
// doom the write, and a release leaves a settled ready in place. C++'s
// internal writables never consulted the flag.
const legacyWriter = cppCompat && !specCompliantWriter;

// cpp-compat: without capture_async_api_throws, a throw from inside a C++
// promise-returning method escapes synchronously: a second close() of a
// standard writable, and a write of an invalid chunk to an internal one.
// Their other failures, which C++ returns as rejected promises, still
// reject.
const legacyThrows = cppCompat && !captureAsyncApiThrows;

import type { CppConversionHelpers } from './cpp-conversion';
const {
  convertJsgUint64,
  convertQueuingStrategyCpp,
  convertUnderlyingSinkCpp,
} = require('webstreams/cpp-conversion') as CppConversionHelpers;

import type { ViewExtentHelpers } from './view-extent';
const { checkByteChunk, viewByteLength } =
  require('webstreams/view-extent') as ViewExtentHelpers;

const { RingBuffer } = require('webstreams/ring-buffer') as {
  RingBuffer: RingBufferConstructor;
};

const kPrivateSymbol: symbol = Symbol('private');

// Marker for a queued close request in the controller's FIFO.
const kCloseMarker: symbol = Symbol('close');
// Marker for a queued flush request in the controller's FIFO. flush() is a
// workerd extension consumed only by the C++ bridge (cppExports below); it
// resolves once every write queued ahead of it has completed, mirroring the
// legacy WritableStreamInternalController's Flush write-event. Never
// user-visible. When the marker reaches the head of the queue, a native
// sink's flush hook (WritableStreamNativeSink::flush) may return a promise:
// in a Durable Object, the output gate's wait. The marker stays at the head
// until it settles, holding back everything queued behind it, as the legacy
// Flush event does when it waits for its output lock.
const kFlushMarker: symbol = Symbol('flush');

// A sink write() rejection wrapped in this marker rejects the WRITE
// REQUEST but leaves the stream writable - the workerd-internal contract
// for the identity transforms (IdentityTransformStream, FixedLengthStream;
// matching the C++ internal controllers), where an invalid chunk is a
// per-write error, not a stream error. The standard CompressionStream pair
// does NOT use it: per spec an invalid chunk there errors both sides. Under
// pure WHATWG semantics every sink rejection errors the stream, so this
// channel is unreachable for user-provided sinks: the wrapper is minted
// only via internalsForPipe.nonFatalWriteRejection, which user code cannot
// reach. Detection is by private brand.
let isNonFatalWriteRejection: (
  value: unknown
) => value is NonFatalWriteRejection;

class NonFatalWriteRejection {
  #error: unknown;

  static {
    isNonFatalWriteRejection = (value): value is NonFatalWriteRejection =>
      isActualObject(value) && #error in value;
  }

  constructor(error: unknown) {
    this.#error = error;
  }

  get error(): unknown {
    return this.#error;
  }
}

// A chunk's size in the controller's queue: a number, or with cppCompat a
// bigint once it is past the safe integers (see addToCppTotal).
type ChunkSize = number | bigint;

// cpp-compat (WS-9a, WS-15): a size() call that failed and began erroring a
// writable stream (controllerGetChunkSize). C++ then rejects the write with
// the error at once, before it checks the stream's state.
class ChunkSizeFailure {
  declare readonly error: unknown;

  constructor(error: unknown) {
    this.error = error;
  }
}
nullPrototypeRecord(ChunkSizeFailure);

// cpp-compat (WS-9b): C++ keeps a writable's queue total in a size_t, exact
// and wrapping modulo 2 ** 64, and its desired size, the highWaterMark minus
// the total, in an ssize_t. A total is a number while it is a safe integer,
// and a bigint past that.
const kMaxSafeInteger = 2 ** 53 - 1;
const kMaxSafeBigInt = BigInt(kMaxSafeInteger);

// The total plus or minus a chunk's size, as a size_t.
function addToCppTotal(
  total: ChunkSize,
  size: ChunkSize,
  sign: 1 | -1
): ChunkSize {
  if (typeof total === 'number' && typeof size === 'number') {
    // Exact: a sum or difference of integers that rounds into the safe
    // range was in it before rounding.
    const result = sign === 1 ? total + size : total - size;
    if (result >= 0 && result <= kMaxSafeInteger) return result;
  }
  const big = BigIntAsUintN(
    64,
    sign === 1 ? BigInt(total) + BigInt(size) : BigInt(total) - BigInt(size)
  );
  return big <= kMaxSafeBigInt ? Number(big) : big;
}

// The desired size as an ssize_t.
function cppDesiredSize(highWaterMark: number, total: ChunkSize): ChunkSize {
  if (typeof total === 'number' && highWaterMark <= kMaxSafeInteger) {
    return highWaterMark - total;
  }
  return BigIntAsIntN(64, BigInt(highWaterMark) - BigInt(total));
}

function assertPrivateSymbol(symbol: symbol): void {
  if (symbol !== kPrivateSymbol) {
    throw new TypeError('Illegal constructor');
  }
}

type WritableState = 'writable' | 'erroring' | 'errored' | 'closed';

// The shape of most cross-class slots: an operation on a stream, controller
// or writer of any chunk type W, whose further arguments A do not depend on W.
type StreamOp<A extends unknown[], R> = <W>(
  stream: WritableStream<W>,
  ...args: A
) => R;
type ControllerOp<A extends unknown[], R> = <W>(
  controller: WritableStreamDefaultController<W>,
  ...args: A
) => R;
type WriterOp<A extends unknown[], R> = <W>(
  writer: WritableStreamDefaultWriter<W>,
  ...args: A
) => R;

interface PendingAbortRequest {
  promise: Promise<void>;
  resolve: () => void;
  reject: (reason: unknown) => void;
  // What the sink's abort() is passed.
  reason: unknown;
  wasAlreadyErroring: boolean;
}

// ---------------------------------------------------------------------------
// Cross-class accessors (assigned in static blocks).

let getWritableStreamState: StreamOp<[], WritableState>;
let getWritableStreamStoredError: StreamOp<[], unknown>;
let isWritableStreamLocked: StreamOp<[], boolean>;
let setWritableStreamWriter: <W>(
  stream: WritableStream<W>,
  writer: WritableStreamDefaultWriter<W> | undefined
) => void;
let getWritableStreamWriter: <W>(
  stream: WritableStream<W>
) => WritableStreamDefaultWriter<W> | undefined;
let writableStreamAbort: StreamOp<[reason?: unknown], Promise<void>>;
let writableStreamCloseInternal: StreamOp<[], Promise<void>>;
// What a write settles: the promise writer.write() returns, or a pipe's
// own request (see internalsForPipe.writerWriteWithRequest).
interface WriteRequest {
  resolve(): void;
  reject(reason: unknown): void;
}
let writableStreamAddWriteRequest: StreamOp<
  [request: WriteRequest | undefined],
  Promise<void> | undefined
>;
let writableStreamDealWithRejection: StreamOp<[error: unknown], void>;
let writableStreamStartErroring: StreamOp<[reason: unknown], void>;
// cpp-compat (TF-29): see WritableStream's #draining.
let writableStreamErrorAndDrain: StreamOp<[reason: unknown], void>;
let isWritableStreamDraining: StreamOp<[], boolean>;
let writableStreamFinishErroringIfNeeded: StreamOp<[], void>;
let writableStreamMarkFirstWriteRequestInFlight: StreamOp<[], void>;
let writableStreamFinishInFlightWriteWithNonFatalError: StreamOp<
  [error: unknown],
  void
>;
let writableStreamFinishInFlightWrite: StreamOp<[], void>;
let writableStreamFinishInFlightWriteWithError: StreamOp<
  [error: unknown],
  void
>;
let writableStreamMarkCloseRequestInFlight: StreamOp<[], void>;
let writableStreamFinishInFlightClose: StreamOp<[], void>;
let writableStreamFinishInFlightCloseWithError: StreamOp<
  [error: unknown],
  void
>;
let writableStreamCloseQueuedOrInFlight: StreamOp<[], boolean>;
let getPendingWritableStreamClose: StreamOp<[], Promise<void> | undefined>;
let writableStreamWriteQueuedOrInFlight: StreamOp<[], boolean>;
let writableStreamUpdateBackpressure: StreamOp<[backpressure: boolean], void>;
// cpp-compat (WS-13): rejects the writes still queued with `reason`.
let writableStreamCancelPendingWrites: StreamOp<[reason: unknown], void>;
let writableStreamHasOperationMarkedInFlight: StreamOp<[], boolean>;
let getWritableStreamController: <W>(
  stream: WritableStream<W>
) => WritableStreamDefaultController<W> | undefined;
// Boolean brand check for the C++ bridge (jsgTryUnwrap). The assertion form
// (assertIsWritableStream) throws; this one answers.
let isWritableStream: (value: unknown) => boolean;

// C++-recognition brand (JsWritableStream::tryUnwrapTs): a V8-private
// marker stamped on every instance by the constructor, so the C++ bridge
// can recognize TypeScript streams without executing JavaScript.
// That constraint is load-bearing:
// unwrap runs during RPC deserialization, inside V8's no-JS-execution
// scope. Proxies deliberately do not convey it (the C++ check rejects
// proxies up front), matching the #-brand's no-tunneling behavior.
const kWritableStreamBrand = getPrivateSymbol('kWritableStreamBrand');

// The Node.js stream-interop hooks (see readable.ts for the full note):
// node:stream observes completion through `stream[kIsClosedPromise].promise`
// and errors a stream from outside through
// `stream[kControllerErrorFunction](reason)`.
const kIsClosedPromise: symbol = SymbolFor('nodejs.webstream.isClosedPromise');
const kControllerErrorFunction: symbol = SymbolFor(
  'nodejs.webstream.controllerErrorFunction'
);
// Settles the interop closed-promise, if one was requested, once the
// stream's state is terminal.
let settleWritableStreamClosedPromise: StreamOp<[], void>;
let setWritableStreamPendingClosure: StreamOp<[], void>;
let isWritableStreamPendingClosure: StreamOp<[], boolean>;
// Permanently neutralizes a stream on behalf of the C++ bridge (e.g. a
// Socket whose connection is being taken over). See the assignment in the
// static block for the exact precondition/error contract.
let detachWritableStream: StreamOp<[], void>;

let controllerGetChunkSize: <W>(
  controller: WritableStreamDefaultController<W>,
  chunk: W
) => ChunkSize | ChunkSizeFailure;
let controllerWrite: <W>(
  controller: WritableStreamDefaultController<W>,
  chunk: W,
  chunkSize: ChunkSize
) => void;
let controllerClose: ControllerOp<[], void>;
let controllerGetDesiredSize: ControllerOp<[], number>;
let controllerErrorSteps: ControllerOp<[reason: unknown], void>;
let controllerDetachSteps: ControllerOp<[reason: unknown], void>;
// The controller's error() for internal callers, which must not dispatch
// through the user-patchable prototype method.
let controllerErrorIfNeeded: ControllerOp<[reason: unknown], void>;
let controllerAbortSteps: ControllerOp<[reason: unknown], Promise<void>>;
let controllerSignalAbort: ControllerOp<[reason: unknown], void>;
// Enqueues a flush marker and returns a promise that resolves once every
// write queued ahead of it has completed (rejects if the stream errors
// first). Consumed only via writableStreamFlush (the C++ bridge).
let controllerFlush: ControllerOp<[], Promise<void>>;
// cpp-compat (WS-13): drops the writes still queued (see
// writableStreamCancelPendingWrites).
let controllerDropQueuedWrites: ControllerOp<[], void>;
// cpp-compat (TF-29): drops the sink's algorithms (see
// writableStreamErrorAndDrain).
let controllerClearAlgorithms: ControllerOp<[], void>;

let writerEnsureReadyPromiseRejected: WriterOp<[error: unknown], void>;
let writerRejectPendingReadyPromise: WriterOp<[error: unknown], void>;
let writerEnsureClosedPromiseRejected: WriterOp<[error: unknown], void>;
let writerRejectPendingClosedPromise: WriterOp<[error: unknown], void>;
let writerResolveReadyPromise: WriterOp<[], void>;
let writerResetReadyPromise: WriterOp<[], void>;
let writerResolveClosedPromise: WriterOp<[], void>;
// cpp-compat (ID-9, ID-10): see WritableStreamDefaultWriter's #detached.
let writerDetach: WriterOp<[], void>;
let getWriterStream: <W>(
  writer: WritableStreamDefaultWriter<W>
) => WritableStream<W> | undefined;
let writableStreamBackpressureOf: StreamOp<[], boolean>;
let setWritableStreamReadyHook: StreamOp<
  [hook: (() => void) | undefined],
  void
>;
let writableStreamCallReadyHook: StreamOp<[], void>;
let setWritableStreamQueueDropHook: StreamOp<[hook: () => void], void>;
let writableStreamCallQueueDropHook: StreamOp<[], void>;
let setWritableStreamAbortHook: StreamOp<
  [hook: ((reason: unknown) => void) | undefined],
  void
>;
let setWritableStreamPipeAbortHook: StreamOp<
  [hook: (() => void) | undefined],
  void
>;
let callWritableStreamPipeAbortHook: StreamOp<[request: WriteRequest], void>;
let getWritableStreamLastWritePromise: StreamOp<[], Promise<void> | undefined>;
let setWritableStreamCloseHook: StreamOp<
  [hook: (() => void) | undefined],
  void
>;
let setWritableStreamInteropErrorHook: StreamOp<
  [hook: ((reason: unknown) => void) | undefined],
  void
>;
let setWritableStreamPairedReadable: StreamOp<[readable: object], void>;
let getWritableStreamPairedReadable: StreamOp<[], object | undefined>;
let setWritableStreamInternal: StreamOp<[], void>;
let setWritableStreamChunkCheck: StreamOp<
  [check: (chunk: unknown) => void],
  void
>;
let getWritableStreamChunkCheck: StreamOp<
  [],
  ((chunk: unknown) => void) | undefined
>;
let setWritableStreamIdentitySink: StreamOp<[], void>;
let isWritableStreamIdentitySink: StreamOp<[], boolean>;
let isWritableStreamInternal: StreamOp<[], boolean>;
// Internal writer operations: the pipe implementation must never dispatch
// through the public prototype methods (user-interceptable once the classes
// are installed on the global).
// With a `request`, the write settles it rather than a promise, and the
// call returns undefined.
let writerWriteInternal: <W>(
  writer: WritableStreamDefaultWriter<W>,
  chunk: W,
  request?: WriteRequest
) => Promise<void> | undefined;
let writerCloseInternal: WriterOp<[], Promise<void>>;
let writerAbortInternal: WriterOp<[reason: unknown], Promise<void>>;
// `releaseError` defaults to releasedWriterError(); a pipe's writer
// passes kInternalReleaseError.
let writerReleaseInternal: WriterOp<[releaseError?: TypeError], void>;
let getWriterReadyPromiseInternal: WriterOp<[], Promise<void>>;
let getWriterClosedPromiseInternal: WriterOp<[], Promise<void>>;

// ---------------------------------------------------------------------------
// WritableStream

// The shared extractor function installed in the kExtractNativeSink private slot on
// native-backed WritableStream instances. Assigned in the static block.
// THIS-BOUND, mirroring the
// readable side's kExtractNativeSource calling convention so the C++
// TypeWrapper uses one uniform protocol for both directions.
let extractNativeSink: <W>(this: WritableStream<W>) => object;
let assertIsWritableStream: <W>(self: WritableStream<W>) => void;

// Under legacyInstanceProperties, the stream's own `locked`.
let writableStreamOwnProperties: PropertyDescriptorMap | undefined = undefined;

class WritableStream<W = unknown> {
  #controller?: WritableStreamDefaultController<W> | undefined;
  #writer?: WritableStreamDefaultWriter<W> | undefined;
  #state: WritableState = 'writable';
  #storedError: unknown = undefined;
  readonly #writeRequests: RingBufferType<WriteRequest> = new RingBuffer();
  #inFlightWriteRequest: WriteRequest | undefined;
  #closeRequest: PromiseWithResolversType<void> | undefined;
  #inFlightCloseRequest: PromiseWithResolversType<void> | undefined;
  #pendingAbortRequest: PendingAbortRequest | undefined;
  // cpp-compat (TF-29): set on an 'errored' stream whose queued writes and
  // close still run (see writableStreamErrorAndDrain).
  #draining?: boolean;
  // cpp-compat (WS-6): the first abort's promise (see writableStreamAbort).
  #abortPromise?: Promise<void> | undefined;
  #backpressure: boolean = false;
  // A pipe's wake-up (internalsForPipe.setReadyHook).
  #readyHook: (() => void) | undefined;
  // An internal sink's notification that the queued writes were dropped
  // (internalsForPipe.setQueueDropHook).
  #queueDropHook?: () => void;
  // An internal sink's wake-up on abort (internalsForPipe.setAbortHook).
  #abortHook?: ((reason: unknown) => void) | undefined;
  // cpp-compat (ID-U4): an internal sink's notification that a pipe from a
  // native or internal source into this stream was aborted
  // (internalsForPipe.setPipeAbortHook).
  #pipeAbortHook?: (() => void) | undefined;
  // cpp-compat (PP-4): a pipe's notification that this stream's close has
  // completed (internalsForPipe.setCloseHook).
  #closeHook?: (() => void) | undefined;
  // A transform pair's notification when the Node.js interop hook errors
  // this half (internalsForPipe.setInteropErrorHook). Dropped when the
  // stream reaches 'closed' or 'errored', so a settled half does not retain
  // the pair.
  #interopErrorHook?: ((reason: unknown) => void) | undefined;
  // The readable half of this stream's transform pair, which what is
  // written here reaches (internalsForPipe.setPairedReadable), for a pipe's
  // cycle check. Dropped with the interop error hook: a settled half passes
  // nothing on.
  #pairedReadable?: object | undefined;
  // cpp-compat: for an internal writable, throws for a chunk it does not
  // take (internalsForPipe.setChunkCheck). See refuseInvalidChunk.
  #chunkCheck?: ((chunk: unknown) => void) | undefined;
  // cpp-compat (ID-15): the writable half of an identity or
  // FixedLengthStream (internalsForPipe.markIdentitySink), which C++ refuses
  // to pipe an identity readable into.
  #identitySink?: boolean;
  // The Node.js interop closed-promise (see kIsClosedPromise), created on
  // first request and settled when the stream reaches 'closed' or
  // 'errored'.
  #closedPromise?: PromiseWithResolversType<void> | undefined;
  // Back-reference to the native underlying sink (undefined for
  // JS-backed streams). Kept for extraction - C++ unwraps the backing
  // class from the returned object.
  #nativeSink?: object | undefined;
  // The pending-closure gate (JsWritableStream::setPendingClosure): set by
  // the stream's owning object (a Socket) the moment its closure begins, so
  // that new writes fail fast with a descriptive error instead of racing the
  // teardown's flush-and-close sequence. Mirrors the legacy internal
  // controller's isPendingClosure check, which gates write() and nothing
  // else -- the teardown's own forceFlush/forceClose/abort stay open.
  // Mirrors ReadableStream's #pendingClosure.
  #pendingClosure: boolean = false;
  // Whether C++ implements this stream as an internal stream
  // (WritableStreamInternalController): a native sink's, or the writable
  // half of an identity, FixedLengthStream or compression stream
  // (internalsForPipe.markInternal). Kept after a native sink's extraction.
  #internal: boolean = false;

  static {
    assertIsWritableStream = function <W>(self: WritableStream<W>): void {
      if (!isActualObject(self) || !(#state in self))
        throw new TypeError('Illegal invocation');
    };

    isWritableStream = (value: unknown) => {
      return isActualObject(value) && #state in value;
    };

    settleWritableStreamClosedPromise = (stream) => {
      const closed = stream.#closedPromise;
      if (closed === undefined) return;
      if (stream.#state === 'closed') {
        closed.resolve();
      } else if (stream.#state === 'errored') {
        closed.reject(stream.#storedError);
      }
    };

    // Enters 'closed' or 'errored', settling the interop closed-promise and
    // dropping the interop error hook (see the fields).
    const enterTerminalState = <W>(
      stream: WritableStream<W>,
      state: 'closed' | 'errored'
    ): void => {
      stream.#state = state;
      settleWritableStreamClosedPromise(stream);
      stream.#interopErrorHook = undefined;
      stream.#pairedReadable = undefined;
      detachWriterOfInternal(stream);
    };

    // cpp-compat (ID-9, ID-10): C++ detaches the writer of an internal writable
    // when the stream closes or errors. Its internal writables error at
    // once, so the detach comes when the stream starts erroring.
    const detachWriterOfInternal = <W>(stream: WritableStream<W>): void => {
      const writer = stream.#writer;
      if (cppCompat && stream.#internal && writer !== undefined) {
        writerDetach(writer);
      }
    };

    setWritableStreamPendingClosure = <W>(stream: WritableStream<W>) => {
      stream.#pendingClosure = true;
    };

    isWritableStreamPendingClosure = <W>(stream: WritableStream<W>) => {
      return stream.#pendingClosure;
    };
    getWritableStreamState = (stream) => stream.#state;
    getWritableStreamStoredError = (stream) => stream.#storedError;
    isWritableStreamLocked = (stream) => stream.#writer !== undefined;
    writableStreamBackpressureOf = (stream) => stream.#backpressure;
    setWritableStreamReadyHook = (stream, hook) => {
      stream.#readyHook = hook;
    };
    writableStreamCallReadyHook = (stream) => {
      const hook = stream.#readyHook;
      if (hook !== undefined && !stream.#backpressure) hook();
    };
    setWritableStreamQueueDropHook = (stream, hook) => {
      stream.#queueDropHook = hook;
    };
    writableStreamCallQueueDropHook = (stream) => {
      stream.#queueDropHook?.();
    };
    setWritableStreamAbortHook = (stream, hook) => {
      stream.#abortHook = hook;
    };
    setWritableStreamPipeAbortHook = (stream, hook) => {
      stream.#pipeAbortHook = hook;
    };
    callWritableStreamPipeAbortHook = (stream, request) => {
      if (stream.#inFlightWriteRequest === request) stream.#pipeAbortHook?.();
    };
    getWritableStreamLastWritePromise = (stream) => {
      const requests = stream.#writeRequests;
      const last =
        requests.length > 0
          ? requests.get(requests.length - 1)
          : stream.#inFlightWriteRequest;
      // A request writer.write() made carries the promise it returned; a
      // pipe's has none. Reacting to that promise would mark it handled, and
      // the write's rejection would go unreported.
      if (
        last === undefined ||
        (last as Partial<PromiseWithResolversType<void>>).promise === undefined
      ) {
        return undefined;
      }
      const settled = PromiseWithResolvers() as PromiseWithResolversType<void>;
      const { resolve, reject } = last;
      last.resolve = () => {
        resolve();
        settled.resolve();
      };
      last.reject = (reason) => {
        reject(reason);
        settled.resolve();
      };
      return settled.promise;
    };
    setWritableStreamCloseHook = (stream, hook) => {
      stream.#closeHook = hook;
    };
    setWritableStreamInteropErrorHook = (stream, hook) => {
      stream.#interopErrorHook = hook;
    };
    setWritableStreamPairedReadable = (stream, readable) => {
      stream.#pairedReadable = readable;
    };
    getWritableStreamPairedReadable = (stream) => stream.#pairedReadable;
    setWritableStreamChunkCheck = (stream, check) => {
      stream.#chunkCheck = check;
    };
    getWritableStreamChunkCheck = (stream) => stream.#chunkCheck;
    setWritableStreamIdentitySink = (stream) => {
      stream.#identitySink = true;
    };
    isWritableStreamIdentitySink = (stream) => stream.#identitySink === true;
    setWritableStreamInternal = (stream) => {
      stream.#internal = true;
    };
    isWritableStreamInternal = (stream) => stream.#internal;
    setWritableStreamWriter = (stream, writer) => {
      stream.#writer = writer;
    };
    getWritableStreamWriter = (stream) => stream.#writer;
    getWritableStreamController = (stream) => stream.#controller;

    // JS-to-C++ extraction for native-backed writable streams.
    // Mirrors extractNativeSource on the readable side: atomic
    // validate -> extract -> lock. No "disturbed" concept on writable.
    extractNativeSink = function <W>(this: WritableStream<W>): object {
      assertIsWritableStream(this);
      if (isWritableStreamLocked(this)) {
        throw new TypeError(
          'Cannot extract a native sink from a locked stream'
        );
      }
      const sink = this.#nativeSink;
      if (sink === undefined) {
        throw new TypeError('This stream is not backed by a native sink');
      }
      // Lock via an internal writer, never exposed. The native+native pipe,
      // which extracts the sink, closes or aborts the stream through it and
      // releases it once the pipe settles (readableStreamPipeTo).
      new WritableStreamDefaultWriter<W>(this);
      return sink;
    };

    // C++ bridge detach (JsWritableStream::detach's TS arm): permanently
    // neutralize the stream because its underlying connection is being
    // taken over (e.g. Socket startTls / takeConnectionStream). The
    // precondition errors match the legacy C++ arm EXACTLY
    // (WritableStreamInternalController::detach, internal.c++) - they are
    // user-visible through the sockets API:
    //   locked            -> TypeError, text below (with trailing period)
    //   closed or closing -> TypeError "This WritableStream is closed."
    //   errored (and its 'erroring' precursor, which the legacy
    //   implementation does not distinguish) -> throw the stored error
    // Otherwise the stream closes at once, as the legacy one does, and is
    // left locked. The stream is unlocked here, but writes made through a
    // writer released before the detach may still be pending: the one in
    // flight and the queued ones reject with the native sink's disconnect
    // error ("Network connection lost.", as in the legacy implementation)
    // and never reach the sink. With cppCompat they reject once the write
    // in flight settles, as in the legacy implementation (see below).
    detachWritableStream = <W>(stream: WritableStream<W>): void => {
      assertIsWritableStream(stream);
      if (isWritableStreamLocked(stream)) {
        throw new TypeError(
          'This WritableStream is currently locked to a writer.'
        );
      }
      if (isWritableStreamClosedOrClosing(stream)) {
        throw new TypeError('This WritableStream is closed.');
      }
      const state = stream.#state;
      if (state === 'errored' || state === 'erroring') {
        throw stream.#storedError;
      }
      // Release a native sink's C++ state FIRST: the controller's stored
      // hook algorithms close over the sink object, which would otherwise
      // keep the taken-over connection's C++ sink alive until the stream is
      // GC'd (the legacy controller's detach drops its sink immediately);
      // and extraction must never hand out a sink whose connection has been
      // taken over. The hook drops the owned sink without ending or
      // aborting it -- the takeover owns the connection now -- cancels an
      // in-flight write's I/O, and returns the error to reject the pending
      // writes with.
      let reason: unknown;
      const nativeSink = stream.#nativeSink;
      if (nativeSink !== undefined) {
        const detachFn = (nativeSink as { detach: (this: object) => unknown })
          .detach;
        reason = FunctionPrototypeCall(detachFn, nativeSink);
        stream.#nativeSink = undefined;
      } else {
        reason = new TypeError('This WritableStream has been detached.');
      }
      const controller = stream.#controller;
      if (controller !== undefined) {
        controllerDetachSteps(controller, reason);
      }
      const inFlight = stream.#inFlightWriteRequest;
      stream.#inFlightWriteRequest = undefined;
      // cpp-compat (SK-2): C++ rejects the pending writes once the canceled
      // write's I/O reports back, at least a turn after the detach, rather
      // than at once. With no write in flight, it rejects them at once.
      let sinkWrite: Promise<void> | undefined;
      if (cppCompat && inFlight !== undefined && controller !== undefined) {
        sinkWrite = controllerInFlightSinkWrite(controller);
      }
      if (sinkWrite === undefined) {
        inFlight?.reject(reason);
        stream.#writeRequests.drain((request) => request.reject(reason));
      } else {
        const pending: WriteRequest[] = [inFlight as WriteRequest];
        stream.#writeRequests.drain((request) => {
          pending[pending.length] = request;
        });
        const rejectPending = () => {
          for (let i = 0; i < pending.length; i++) {
            (pending[i] as WriteRequest).reject(reason);
          }
        };
        PromisePrototypeThen(sinkWrite, rejectPending, rejectPending);
      }
      enterTerminalState(stream, 'closed');
      // Permanently lock via an internal writer (never exposed, never
      // released), leaving the stream unusable for further writes.
      new WritableStreamDefaultWriter<W>(stream);
    };

    writableStreamCloseQueuedOrInFlight = (stream) => {
      return (
        stream.#closeRequest !== undefined ||
        stream.#inFlightCloseRequest !== undefined
      );
    };

    getPendingWritableStreamClose = (stream) =>
      stream.#inFlightCloseRequest?.promise ?? stream.#closeRequest?.promise;

    // Includes writes queued before the controller has started. Ignores
    // flush markers, which do no sink I/O; a native sink's flush can be
    // pending with no write ahead of it (see kFlushMarker).
    writableStreamWriteQueuedOrInFlight = (stream) => {
      return (
        stream.#writeRequests.length > 0 ||
        stream.#inFlightWriteRequest !== undefined
      );
    };

    writableStreamHasOperationMarkedInFlight = (stream) => {
      return (
        stream.#inFlightWriteRequest !== undefined ||
        stream.#inFlightCloseRequest !== undefined
      );
    };

    writableStreamAddWriteRequest = (stream, request) => {
      // Caller guarantees: locked and state 'writable'.
      if (request !== undefined) {
        stream.#writeRequests.push(request);
        return undefined;
      }
      const pending = PromiseWithResolvers() as PromiseWithResolversType<void>;
      stream.#writeRequests.push(pending);
      return pending.promise;
    };

    writableStreamAbort = <W>(stream: WritableStream<W>, reason?: unknown) => {
      if (!cppCompat) return writableStreamAbortSteps(stream, reason);
      if (stream.#internal) {
        // cpp-compat (ID-31): C++ converts the reason to a KJ exception
        // before it aborts an open internal stream. The conversion can run
        // user code, a getter on the reason: if that throws, the abort
        // rejects with what it threw and the stream stays as it was.
        // The abort hook and the sink get the converted reason, so that the
        // getters run once.
        const state = stream.#state;
        let converted: unknown;
        if (
          (state === 'writable' || state === 'erroring') &&
          stream.#pendingAbortRequest === undefined
        ) {
          try {
            converted =
              stream.#nativeSink === undefined
                ? tunnelStreamReason(reason, false)
                : convertStreamReason(reason);
          } catch (e) {
            return PromiseReject(e);
          }
        }
        return writableStreamAbortSteps(stream, reason, converted);
      }
      // cpp-compat (WS-6, WS-6b): C++ keeps a standard stream's first
      // abort() promise for the stream's life, whatever its outcome, and
      // every call returns a new promise derived from it.
      let abortPromise = stream.#abortPromise;
      if (abortPromise === undefined) {
        abortPromise = writableStreamAbortSteps(stream, reason);
        stream.#abortPromise = abortPromise;
      }
      return PromisePrototypeThen(abortPromise);
    };

    const writableStreamAbortSteps = <W>(
      stream: WritableStream<W>,
      reason: unknown,
      sinkReason: unknown = reason
    ): Promise<void> => {
      const state = stream.#state;
      if (state === 'closed' || state === 'errored') {
        return PromiseResolve(undefined);
      }
      const controller = stream.#controller;
      if (controller !== undefined) {
        // The controller's AbortSignal fires as soon as an abort is
        // requested, letting in-flight sink writes cancel their work.
        controllerSignalAbort(controller, reason);
      }
      // An internal sink's counterpart to an 'abort' listener on the
      // controller's signal, without an event listener's per-stream cost.
      // Like the signal, it fires once.
      const abortHook = stream.#abortHook;
      if (abortHook !== undefined) {
        stream.#abortHook = undefined;
        abortHook(sinkReason);
      }
      // signalAbort dispatches 'abort' events SYNCHRONOUSLY - the sink may
      // have registered listeners on controller.signal, and that user code
      // can re-enter (write/error/close). Re-read the state, per spec.
      const stateNow = stream.#state;
      if (stateNow === 'closed' || stateNow === 'errored') {
        return PromiseResolve(undefined);
      }
      if (stream.#pendingAbortRequest !== undefined) {
        return stream.#pendingAbortRequest.promise;
      }
      const wasAlreadyErroring = stateNow === 'erroring';
      const abortReason = wasAlreadyErroring ? undefined : reason;
      const { promise, resolve, reject } =
        PromiseWithResolvers() as PromiseWithResolversType<void>;
      stream.#pendingAbortRequest = {
        promise,
        resolve,
        reject,
        reason: wasAlreadyErroring ? undefined : sinkReason,
        wasAlreadyErroring,
      };
      if (!wasAlreadyErroring) {
        writableStreamStartErroring(stream, abortReason);
      }
      return promise;
    };

    // Both close() methods' closing check, then WritableStreamClose. The
    // closing check comes first: a close queued ahead of an abort stays
    // queued after the stream has become 'errored', until the sink's
    // abort() settles.
    writableStreamCloseInternal = <W>(stream: WritableStream<W>) => {
      const state = stream.#state;
      if (cppCompat && !stream.#internal) {
        // cpp-compat (WS-19): C++ checks a standard stream for 'closed',
        // then for 'errored', rejecting with the stored error, and only
        // then for a close already requested. Under pedantic_wpt, C++
        // rejects an errored stream's close with a TypeError instead, once
        // a sink's abort() has settled; flag-off does that from the moment
        // the stream becomes 'errored'.
        if (state === 'closed') {
          return PromiseReject(new TypeError(closeClosedWritable));
        }
        if (state === 'errored') {
          return PromiseReject(
            pedanticWpt
              ? new TypeError(closeErroredWritable)
              : stream.#storedError
          );
        }
        if (writableStreamCloseQueuedOrInFlight(stream)) {
          return PromiseReject(new TypeError(closeClosingWritable));
        }
      } else if (cppCompat) {
        // cpp-compat (WS-25): C++ fulfills an internal stream's close once
        // the stream is closed or closing, and rejects an errored one's
        // with the stored error.
        if (state === 'errored') return PromiseReject(stream.#storedError);
        if (state === 'closed' || writableStreamCloseQueuedOrInFlight(stream)) {
          return PromiseResolve();
        }
      } else {
        if (writableStreamCloseQueuedOrInFlight(stream)) {
          return PromiseReject(new TypeError(closeClosingWritable));
        }
        if (state === 'closed' || state === 'errored') {
          return PromiseReject(new TypeError(closeClosedWritable));
        }
      }
      const request = PromiseWithResolvers() as PromiseWithResolversType<void>;
      stream.#closeRequest = request;
      const writer = stream.#writer;
      if (
        writer !== undefined &&
        stream.#backpressure &&
        state === 'writable'
      ) {
        // Close relieves backpressure waits.
        writerResolveReadyPromise(writer);
      }
      const controller = stream.#controller;
      if (controller !== undefined) {
        controllerClose(controller);
      }
      return request.promise;
    };

    writableStreamDealWithRejection = <W>(
      stream: WritableStream<W>,
      error: unknown
    ) => {
      if (stream.#draining === true) {
        writableStreamFailDrain(stream, error);
        return;
      }
      const state = stream.#state;
      if (state === 'writable') {
        writableStreamStartErroring(stream, error);
        return;
      }
      // state is 'erroring'
      writableStreamFinishErroring(stream);
    };

    // cpp-compat (TF-29): errors a standard stream as C++'s TransformStream
    // does without pedantic_wpt. C++ errors the WritableStream and drops the
    // sink's algorithms, and the controller underneath, which stays
    // writable, runs what it holds: the write or close in flight settles
    // with its own outcome, and those queued behind it, having no algorithm
    // left, fulfill. If one of them fails, its error rejects the rest
    // (writableStreamFailDrain).
    writableStreamErrorAndDrain = (stream, reason) => {
      if (stream.#state !== 'writable') return;
      const controller = stream.#controller;
      if (controller !== undefined) controllerClearAlgorithms(controller);
      stream.#draining = true;
      stream.#storedError = reason;
      enterTerminalState(stream, 'errored');
      const writer = stream.#writer;
      if (writer !== undefined) {
        writerRejectPendingClosedPromise(writer, reason);
        writerResolveReadyPromise(writer);
      }
    };

    isWritableStreamDraining = (stream) => stream.#draining === true;

    // cpp-compat (TF-29)
    const writableStreamFailDrain = <W>(
      stream: WritableStream<W>,
      error: unknown
    ) => {
      stream.#draining = false;
      const controller = stream.#controller;
      if (controller !== undefined) controllerErrorSteps(controller, error);
      const closeRequest = stream.#closeRequest;
      stream.#closeRequest = undefined;
      stream.#writeRequests.drain((request) => request.reject(error));
      closeRequest?.reject(error);
    };

    writableStreamStartErroring = <W>(
      stream: WritableStream<W>,
      reason: unknown
    ) => {
      // assert: storedError undefined, state 'writable'
      stream.#state = 'erroring';
      stream.#storedError = reason;
      const writer = stream.#writer;
      if (writer !== undefined) {
        if (cppCompat && stream.#internal) {
          // cpp-compat (WS-26): C++ resolves ready when an internal stream
          // errors.
          writerResolveReadyPromise(writer);
        } else {
          writerEnsureReadyPromiseRejected(writer, reason);
        }
      }
      detachWriterOfInternal(stream);
      const controller = stream.#controller;
      if (
        !writableStreamHasOperationMarkedInFlight(stream) &&
        controller !== undefined &&
        controllerStartedOf(controller)
      ) {
        writableStreamFinishErroring(stream);
      }
    };

    writableStreamFinishErroringIfNeeded = <W>(stream: WritableStream<W>) => {
      if (
        stream.#state === 'erroring' &&
        !writableStreamHasOperationMarkedInFlight(stream)
      ) {
        writableStreamFinishErroring(stream);
      }
    };

    const writableStreamFinishErroring = <W>(stream: WritableStream<W>) => {
      // assert: state 'erroring', no operations in flight
      enterTerminalState(stream, 'errored');
      const storedError = stream.#storedError;
      const controller = stream.#controller;
      if (controller !== undefined) {
        controllerErrorSteps(controller, storedError); // reset the controller queue
      }
      stream.#writeRequests.drain((request) => request.reject(storedError));
      const abortRequest = stream.#pendingAbortRequest;
      if (abortRequest === undefined) {
        writableStreamRejectCloseAndClosedPromiseIfNeeded(stream);
        return;
      }
      stream.#pendingAbortRequest = undefined;
      if (abortRequest.wasAlreadyErroring) {
        abortRequest.reject(storedError);
        writableStreamRejectCloseAndClosedPromiseIfNeeded(stream);
        return;
      }
      const promise =
        controller !== undefined
          ? controllerAbortSteps(controller, abortRequest.reason)
          : PromiseResolve();
      PromisePrototypeThen(
        promise,
        () => {
          abortRequest.resolve();
          writableStreamRejectCloseAndClosedPromiseIfNeeded(stream);
        },
        (e: unknown) => {
          abortRequest.reject(e);
          writableStreamRejectCloseAndClosedPromiseIfNeeded(stream);
        }
      );
    };

    const writableStreamRejectCloseAndClosedPromiseIfNeeded = <W>(
      stream: WritableStream<W>
    ) => {
      // assert: state 'errored'
      const storedError = stream.#storedError;
      const closeRequest = stream.#closeRequest;
      if (closeRequest !== undefined) {
        // assert: no in-flight close
        closeRequest.reject(storedError);
        stream.#closeRequest = undefined;
      }
      const writer = stream.#writer;
      if (writer !== undefined) {
        writerEnsureClosedPromiseRejected(writer, storedError);
        // cpp-compat (WS-21): C++ then resolves a standard stream's ready if
        // it is still pending, as it can be for a writer acquired, without
        // writable_stream_spec_compliant_writer, while the stream was
        // erroring before it had started.
        if (cppCompat && !stream.#internal) writerResolveReadyPromise(writer);
      }
    };

    writableStreamMarkFirstWriteRequestInFlight = (stream) => {
      // assert: no in-flight write; writeRequests non-empty
      stream.#inFlightWriteRequest =
        stream.#writeRequests.shift() as WriteRequest;
    };

    writableStreamFinishInFlightWrite = (stream) => {
      // assert: in-flight write request is set (caller guarantee)
      const request = stream.#inFlightWriteRequest as WriteRequest;
      stream.#inFlightWriteRequest = undefined;
      request.resolve();
    };

    writableStreamFinishInFlightWriteWithError = (stream, error) => {
      // assert: in-flight write request is set (caller guarantee)
      const request = stream.#inFlightWriteRequest as WriteRequest;
      stream.#inFlightWriteRequest = undefined;
      request.reject(error);
      writableStreamDealWithRejection(stream, error);
    };

    // The non-fatal variant (see NonFatalWriteRejection): rejects the
    // in-flight write's request WITHOUT the deal-with-rejection state
    // transition - the stream stays writable and the queue keeps going.
    writableStreamFinishInFlightWriteWithNonFatalError = (stream, error) => {
      // assert: in-flight write request is set (caller guarantee)
      const request = stream.#inFlightWriteRequest as WriteRequest;
      stream.#inFlightWriteRequest = undefined;
      request.reject(error);
    };

    writableStreamMarkCloseRequestInFlight = (stream) => {
      // assert: no in-flight close; closeRequest set
      stream.#inFlightCloseRequest = stream.#closeRequest;
      stream.#closeRequest = undefined;
    };

    writableStreamFinishInFlightClose = (stream) => {
      // assert: in-flight close request is set (caller guarantee)
      const request = stream
        .#inFlightCloseRequest as PromiseWithResolversType<void>;
      stream.#inFlightCloseRequest = undefined;
      request.resolve();
      if (stream.#draining === true) return; // it stays 'errored'
      // assert: state 'writable' or 'erroring'
      if (stream.#state === 'erroring') {
        // The close succeeded - the abort (if any) is moot.
        stream.#storedError = undefined;
        const abortRequest = stream.#pendingAbortRequest;
        if (abortRequest !== undefined) {
          abortRequest.resolve();
          stream.#pendingAbortRequest = undefined;
        }
      }
      enterTerminalState(stream, 'closed');
      const writer = stream.#writer;
      if (writer !== undefined) {
        writerResolveClosedPromise(writer);
      }
      // assert: pendingAbortRequest undefined, storedError undefined
      const closeHook = stream.#closeHook;
      if (closeHook !== undefined) {
        stream.#closeHook = undefined;
        closeHook();
      }
    };

    writableStreamFinishInFlightCloseWithError = (stream, error) => {
      // assert: in-flight close request is set (caller guarantee)
      const request = stream
        .#inFlightCloseRequest as PromiseWithResolversType<void>;
      stream.#inFlightCloseRequest = undefined;
      request.reject(error);
      const abortRequest = stream.#pendingAbortRequest;
      if (abortRequest !== undefined) {
        abortRequest.reject(error);
        stream.#pendingAbortRequest = undefined;
      }
      writableStreamDealWithRejection(stream, error);
    };

    // C++'s cancelPendingWrites: the write in flight is left to complete.
    // The queue is emptied before the first rejection can run user code.
    writableStreamCancelPendingWrites = (stream, reason) => {
      const requests = stream.#writeRequests;
      if (requests.length === 0) return;
      const controller = stream.#controller;
      if (controller !== undefined) controllerDropQueuedWrites(controller);
      requests.drain((request) => request.reject(reason));
    };

    writableStreamUpdateBackpressure = (stream, backpressure) => {
      // assert: state 'writable', close not queued or in flight
      const writer = stream.#writer;
      if (writer !== undefined && backpressure !== stream.#backpressure) {
        if (backpressure) {
          writerResetReadyPromise(writer);
        } else {
          writerResolveReadyPromise(writer);
        }
      }
      stream.#backpressure = backpressure;
    };
  }

  constructor(
    underlyingSink: UnderlyingSink<W> = kNullProtoObject as UnderlyingSink<W>,
    strategy: QueuingStrategy<W> = kNullProtoObject as QueuingStrategy<W>
  ) {
    // The C++-recognition brand (see kWritableStreamBrand). Stamped first
    // so every instance carries it regardless of construction path.
    (this as unknown as Record<symbol, unknown>)[kWritableStreamBrand] = true;
    markUncloneable(this, writableStreamUncloneable);
    if (writableStreamOwnProperties !== undefined) {
      ObjectDefineProperties(this, writableStreamOwnProperties);
    }

    if (cppCompat) {
      // cpp-compat (WS-16): jsg converts the sink as an optional struct, so
      // null is an empty sink, and every other primitive throws before the
      // strategy is read.
      underlyingSink = toDictionary(
        underlyingSink,
        writableSinkNotStruct
      ) as UnderlyingSink<W>;
    } else {
      // WebIDL converts the arguments at the IDL layer, before the
      // constructor body runs: the sink is typed `object` (null and every
      // other primitive throw, nothing is read).
      requireObject(underlyingSink, 'underlyingSink must be an object');
    }
    // The implementation's own streams are made from records, and a C++
    // native sink makes a stream of the runtime's.
    const userSink =
      !isInternalRecord(underlyingSink) &&
      !isNativeUnderlyingSink(underlyingSink);
    let strategyDict: ReturnType<typeof convertQueuingStrategy>;
    let sinkDict: UnderlyingSinkDict<W>;
    if (cppCompat && userSink) {
      // cpp-compat (WS-1, WS-3, WS-18): jsg converts the sink in C++'s
      // member order, then the strategy, whose highWaterMark converts as a
      // uint64.
      sinkDict = convertUnderlyingSinkCpp(underlyingSink);
      strategyDict = convertQueuingStrategyCpp(
        strategy,
        writableStrategyNotStruct
      );
    } else {
      // The strategy is a QueuingStrategy dictionary, converted at the IDL
      // layer. The body converts the sink to an UnderlyingSink dictionary
      // before it checks anything, so a bad callback beats an invalid type.
      strategyDict = convertQueuingStrategy(strategy);
      sinkDict = convertUnderlyingSink(underlyingSink);
    }
    // As in C++, the flag gates the constructor after its arguments are
    // converted.
    if (userSink) {
      requireStreamConstructors('WritableStream');
    }
    // cpp-compat (WS-2): C++ checks the type only under pedantic_wpt.
    if (sinkDict.type !== undefined && (!cppCompat || pedanticWpt)) {
      throw new RangeError(sinkTypeInvalid);
    }
    const sizeAlgorithm = extractSizeAlgorithm<W>(strategyDict);
    const highWaterMark = extractHighWaterMark(strategyDict, 1);

    // Native sink detection: the standard WritableStream machinery
    // drives the sink via start/write/close/abort as-is. The marker
    // exists for pipe dispatch and extraction only.
    if (isNativeUnderlyingSink(underlyingSink)) {
      this.#nativeSink = underlyingSink;
      this.#internal = true;
      (this as unknown as Record<symbol, unknown>)[kExtractNativeSink] =
        extractNativeSink;
    }

    this.#controller = new WritableStreamDefaultController<W>(
      kPrivateSymbol,
      this,
      underlyingSink,
      sinkDict,
      sizeAlgorithm,
      highWaterMark
    );
  }

  get locked(): boolean {
    assertIsWritableStream(this);
    return isWritableStreamLocked(this);
  }

  abort(reason: unknown = undefined): Promise<void> {
    try {
      assertIsWritableStream(this);
      if (isWritableStreamLocked(this)) {
        throw new TypeError(abortLockedWritable);
      }
      return writableStreamAbort(this, reason);
    } catch (e) {
      return PromiseReject(e);
    }
  }

  close(): Promise<void> {
    try {
      assertIsWritableStream(this);
      if (isWritableStreamLocked(this)) {
        throw new TypeError(closeLockedWritable);
      }
    } catch (e) {
      return PromiseReject(e);
    }
    if (legacyThrows) legacyCloseThrows(this);
    return writableStreamCloseInternal(this);
  }

  getWriter(): WritableStreamDefaultWriterType<W> {
    assertIsWritableStream(this);
    return new WritableStreamDefaultWriter<W>(this);
  }

  // Node.js interop (see kIsClosedPromise): an object whose promise settles
  // with the stream - fulfilled on close, rejected with the stored error.
  // Nothing may ever look at the rejection, so it is marked handled.
  get [kIsClosedPromise](): { promise: Promise<void> } {
    assertIsWritableStream(this);
    let closed = this.#closedPromise;
    if (closed === undefined) {
      closed = newHandledPending();
      this.#closedPromise = closed;
      settleWritableStreamClosedPromise(this);
    }
    return { promise: closed.promise };
  }

  // Node.js interop (see kControllerErrorFunction): errors a writable
  // stream from outside, as its controller's error() does. The sink's abort
  // algorithm does not run, so a transform pair learns of it through its
  // interop error hook, once this half is erroring: the entry half always
  // goes first, so the pair's rejections land writable-then-readable here
  // (TransformStreamError's land readable-then-writable; nothing depends on
  // the order). The 'writable' check is what gates the hook - the
  // controller's errorIfNeeded is already a no-op past 'writable' - so that
  // an 'erroring' writable, whose pair is already being torn down, does not
  // fire it again with a second reason.
  [kControllerErrorFunction](reason: unknown): void {
    assertIsWritableStream(this);
    if (this.#state !== 'writable') return;
    // Taken before the error, which may reach 'errored' synchronously and
    // drop the slot; like the abort hook, it fires once.
    const hook = this.#interopErrorHook;
    this.#interopErrorHook = undefined;
    const controller = this.#controller;
    if (controller !== undefined) controllerErrorIfNeeded(controller, reason);
    if (hook !== undefined) hook(reason);
  }
}

// Started-flag peek used by the stream's erroring machinery; assigned in
// the controller's static block.
let controllerStartedOf: ControllerOp<[], boolean>;
// cpp-compat (SK-2): the sink's promise for the write in flight, if any.
let controllerInFlightSinkWrite: ControllerOp<[], Promise<void> | undefined>;
// Whether the controller's queue holds nothing, writes or markers.
let controllerQueueIsEmpty: ControllerOp<[], boolean>;

// ---------------------------------------------------------------------------
// WritableStreamDefaultController

interface QueuedWrite<W> {
  value: W | typeof kCloseMarker | typeof kFlushMarker;
  size: ChunkSize;
  // Present only on kFlushMarker entries: settled when the marker reaches
  // the queue head (resolve) or the stream errors (reject).
  flushRequest?: PromiseWithResolversType<void>;
}

let assertIsWritableStreamDefaultController: <W>(
  self: WritableStreamDefaultController<W>
) => void;

class WritableStreamDefaultController<
  W = unknown,
> implements WritableStreamDefaultControllerType {
  #stream: WritableStream<W>;
  readonly #queue: RingBufferType<QueuedWrite<W>> = new RingBuffer();
  // A number, but a bigint past the safe integers with #cppCounts.
  #queueTotalSize: ChunkSize = 0;
  // cpp-compat (WS-9a, WS-9b): sizes convert as C++'s uint64_t does, and
  // the total and desired size are kept as C++ keeps them (addToCppTotal).
  // Set when the highWaterMark is an integer, as it always is once
  // converted with cppCompat; some internal streams' is not.
  readonly #cppCounts: boolean;
  #started: boolean = false;
  #strategyHWM: number;
  #sizeAlgorithm: ((chunk: W) => number) | undefined;
  // The write, close and abort algorithms are these hooks, uncurried, called
  // with the sink as `this` by #callWrite, #callClose and #callAbort. The
  // sink lives in a field ClearAlgorithms clears, never in a closure: a
  // closure's context can stay reachable after the closure is dropped (from
  // JIT-compiled code), and the sink with it.
  #underlyingSink: UnderlyingSink<W> | undefined;
  // The sink's write, close and abort members, called on the sink.
  #writeHook: Function | undefined;
  #closeHook: Function | undefined;
  #abortHook: Function | undefined;
  // A native sink's flush member (see kFlushMarker), called on the sink by
  // #callFlush. Never read from a user sink: flush is not an UnderlyingSink
  // member.
  #flushHook: Function | undefined;
  // Set while the flush marker at the head of the queue waits on the flush
  // hook's promise. Nothing queued behind the marker reaches the sink until
  // the wait ends.
  #flushPending = false;
  // The controller behind `signal`, created when `signal` is first read:
  // until then no code can hold the signal, listen to it, or read its
  // reason, so an abort only records that it happened. An AbortController
  // costs an allocation per stream, and aborting one with no reason
  // builds an AbortError, with its stack trace, and dispatches an event.
  #abortController: AbortController | undefined = undefined;
  #signalAborted = false;
  #signalAbortReason: unknown = undefined;
  // cpp-compat (SK-2): the sink's promise for the write in flight, which a
  // detach waits on. Set only with cppCompat.
  #inFlightSinkWrite: Promise<void> | undefined = undefined;

  static {
    assertIsWritableStreamDefaultController = function <W>(
      self: WritableStreamDefaultController<W>
    ): void {
      if (!isActualObject(self) || !(#stream in self))
        throw new TypeError('Illegal invocation');
    };
    controllerStartedOf = (controller) => controller.#started;
    controllerInFlightSinkWrite = (controller) => controller.#inFlightSinkWrite;

    controllerQueueIsEmpty = (controller) => controller.#queue.length === 0;

    controllerGetDesiredSize = (controller) => {
      const total = controller.#queueTotalSize;
      if (!controller.#cppCounts) {
        return controller.#strategyHWM - (total as number);
      }
      // cpp-compat (WS-9b): C++ returns the desired size as an int, which
      // narrows as ToInt32 does.
      const desiredSize = cppDesiredSize(controller.#strategyHWM, total);
      return typeof desiredSize === 'number'
        ? desiredSize | 0
        : Number(BigIntAsIntN(32, desiredSize));
    };

    controllerSignalAbort = (controller, reason) => {
      const ac = controller.#abortController;
      if (ac !== undefined) {
        controller.#abortSignal(ac, reason);
      } else if (!controller.#signalAborted) {
        // Signaling abort a second time is a no-op, as for the signal.
        controller.#signalAborted = true;
        controller.#signalAbortReason = reason;
      }
    };

    // Drops the queue, rejecting any queued flush requests with `reason`:
    // the writes ahead of them can no longer complete.
    controllerErrorSteps = <W>(
      controller: WritableStreamDefaultController<W>,
      reason: unknown
    ) => {
      controller.#queueTotalSize = 0;
      controller.#queue.drain((entry) => {
        if (entry.value === kFlushMarker) {
          (entry.flushRequest as PromiseWithResolversType<void>).reject(reason);
        }
      });
      writableStreamCallQueueDropHook(controller.#stream);
    };

    // detachWritableStream's controller half: nothing reaches the sink
    // again. The algorithms are cleared, releasing the sink, and the queue
    // is dropped as by the error steps, with the detach's reason.
    controllerDetachSteps = <W>(
      controller: WritableStreamDefaultController<W>,
      reason: unknown
    ) => {
      controller.#clearAlgorithms();
      controllerErrorSteps(controller, reason);
    };

    controllerClearAlgorithms = (controller) => {
      controller.#clearAlgorithms();
    };

    controllerErrorIfNeeded = (controller, reason) => {
      controller.#errorIfNeeded(reason);
    };

    // [[AbortSteps]]: the algorithms are cleared after the abort algorithm
    // returns, so a write made from inside sink.abort() still consults
    // size() (WritableStreamDefaultWriterWrite step 4) before it rejects.
    controllerAbortSteps = (controller, reason) => {
      const result = controller.#callAbort(reason);
      controller.#clearAlgorithms();
      return result;
    };

    controllerClose = (controller) => {
      // Enqueue the close marker (size 0) and advance.
      controller.#queue.push({ value: kCloseMarker, size: 0 });
      controller.#advanceQueueIfNeeded();
    };

    // The flush extension (C++ bridge only; see kFlushMarker). Positional
    // semantics, mirroring the legacy controller's Flush write-event: the
    // returned promise settles once every write queued AHEAD of the marker
    // has completed and the sink's flush hook, if any, has finished waiting.
    // Writes enqueued after the flush do not delay it.
    controllerFlush = <W>(
      controller: WritableStreamDefaultController<W>
    ): Promise<void> => {
      // An empty queue means nothing is in flight either: a write stays at
      // the queue head until it settles, and the caller
      // (writableStreamFlush) has already rejected the queued/in-flight
      // close cases. A flush hook still runs, from the head of the queue.
      if (
        controller.#queue.length === 0 &&
        controller.#flushHook === undefined
      ) {
        return PromiseResolve();
      }
      const request = PromiseWithResolvers() as PromiseWithResolversType<void>;
      controller.#queue.push({
        value: kFlushMarker,
        size: 0,
        flushRequest: request,
      });
      controller.#advanceQueueIfNeeded();
      return request.promise;
    };

    // Keeps the write in flight, which is the head of the queue until it
    // completes, and the close and flush markers. Then updates
    // backpressure, as C++ does.
    controllerDropQueuedWrites = <W>(
      controller: WritableStreamDefaultController<W>
    ) => {
      const stream = controller.#stream;
      const queue = controller.#queue;
      const keepHead = writableStreamHasOperationMarkedInFlight(stream);
      const length = queue.length;
      for (let i = 0; i < length; i++) {
        const entry = queue.shift() as QueuedWrite<W>;
        if (
          (i === 0 && keepHead) ||
          entry.value === kCloseMarker ||
          entry.value === kFlushMarker
        ) {
          queue.push(entry);
        } else {
          controller.#subtractFromQueueTotal(entry.size);
        }
      }
      if (
        getWritableStreamState(stream) === 'writable' &&
        !writableStreamCloseQueuedOrInFlight(stream)
      ) {
        writableStreamUpdateBackpressure(stream, controller.#hasBackpressure());
      }
    };

    // WritableStreamDefaultControllerGetChunkSize (spec section 5.5.4)
    // Runs the strategy size algorithm; if it throws, errors the stream and
    // returns 1 (spec step 3).  Called BEFORE state checks / write-request
    // enqueue per WritableStreamDefaultWriterWrite step 4. The result is
    // validated only on enqueue (controllerWrite), so a write the state
    // checks reject never errors the stream with an invalid size.
    controllerGetChunkSize = <W>(
      controller: WritableStreamDefaultController<W>,
      chunk: W
    ): ChunkSize | ChunkSizeFailure => {
      const sizeAlgorithm = controller.#sizeAlgorithm;
      if (sizeAlgorithm === undefined) return 1;
      if (!cppCompat) {
        try {
          return +sizeAlgorithm(chunk);
        } catch (e) {
          controller.#errorIfNeeded(e);
          return 1;
        }
      }
      // cpp-compat (WS-9a, WS-15): the result converts as a uint64_t, and
      // a failure of either errors a writable stream and fails the write
      // at once. On a stream that is no longer writable, C++ fails an
      // assertion (writable ledger WS-U2); the write then fails the state
      // checks, as in the spec.
      try {
        const size = convertJsgUint64(sizeAlgorithm(chunk));
        return controller.#cppCounts ? size : Number(size);
      } catch (e) {
        if (getWritableStreamState(controller.#stream) !== 'writable') {
          return 1;
        }
        controller.#errorIfNeeded(e);
        return new ChunkSizeFailure(e);
      }
    };

    // WritableStreamDefaultControllerWrite (spec section 5.5.4)
    // Enqueues chunk with pre-computed chunkSize (from controllerGetChunkSize),
    // updates backpressure, and advances the queue.
    controllerWrite = <W>(
      controller: WritableStreamDefaultController<W>,
      chunk: W,
      chunkSize: ChunkSize
    ) => {
      // EnqueueValueWithSize: an invalid size errors the stream, which
      // rejects the write request just added. A size converted with
      // cppCompat is always valid.
      if (
        typeof chunkSize === 'number' &&
        (NumberIsNaN(chunkSize) || chunkSize < 0 || chunkSize === Infinity)
      ) {
        controller.#errorIfNeeded(new RangeError('Invalid chunk size'));
        return;
      }
      controller.#queue.push({ value: chunk, size: chunkSize });
      controller.#queueTotalSize = controller.#cppCounts
        ? addToCppTotal(controller.#queueTotalSize, chunkSize, 1)
        : (controller.#queueTotalSize as number) + (chunkSize as number);
      const stream = controller.#stream;
      if (
        !writableStreamCloseQueuedOrInFlight(stream) &&
        getWritableStreamState(stream) === 'writable'
      ) {
        writableStreamUpdateBackpressure(stream, controller.#hasBackpressure());
      }
      controller.#advanceQueueIfNeeded();
    };
  }

  constructor(
    privateSymbol: symbol,
    stream: WritableStream<W>,
    // The hooks' receiver, and its members as the constructor converted
    // them.
    underlyingSink: UnderlyingSink<W>,
    sinkDict: UnderlyingSinkDict<W>,
    sizeAlgorithm: (chunk: W) => number,
    highWaterMark: number
  ) {
    markUncloneable(this);
    assertPrivateSymbol(privateSymbol);
    this.#stream = stream;

    const {
      abort: abortFn,
      close: closeFn,
      start: startFn,
      write: writeFn,
    } = sinkDict;
    this.#underlyingSink = underlyingSink;
    this.#writeHook = writeFn;
    this.#closeHook = closeFn;
    this.#abortHook = abortFn;
    if (isNativeUnderlyingSink(underlyingSink)) {
      this.#flushHook = (underlyingSink as { flush?: Function }).flush;
    }

    // Strategy already extracted by caller (WebIDL conversion order).
    this.#sizeAlgorithm = sizeAlgorithm;
    this.#strategyHWM = highWaterMark;
    this.#cppCounts = cppCompat && highWaterMark % 1 === 0;

    // Initial backpressure signal.
    writableStreamUpdateBackpressure(stream, this.#hasBackpressure());

    // --- Start (a sync throw propagates out of the WritableStream ctor,
    // except as runStartAlgorithm says) ---
    const starting = runStartAlgorithm(startFn, underlyingSink, this);
    if (starting === undefined) {
      // cpp-compat (WS-7, WS-8): there is no start(), so the stream starts
      // now, and the first write reaches the sink inside write().
      this.#started = true;
      return;
    }
    PromisePrototypeThen(
      starting,
      () => {
        if (cppCompat) this.#settleReadyAtStart(false, undefined);
        this.#started = true;
        this.#advanceQueueIfNeeded();
      },
      (e: unknown) => {
        if (cppCompat) this.#settleReadyAtStart(true, e);
        this.#started = true;
        writableStreamDealWithRejection(this.#stream, e);
      }
    );
  }

  // cpp-compat (WS-21): C++ settles the writer's ready as start() settles.
  // A success resolves it while the stream is writable, whatever the
  // backpressure. A failure rejects it with start()'s reason if it is still
  // pending, even while the stream is erroring, before the stream errors.
  // The internal writables have no start step.
  #settleReadyAtStart(failed: boolean, reason: unknown): void {
    const stream = this.#stream;
    if (isWritableStreamInternal(stream)) return;
    const writer = getWritableStreamWriter(stream);
    if (writer === undefined) return;
    if (failed) {
      writerRejectPendingReadyPromise(writer, reason);
    } else if (getWritableStreamState(stream) === 'writable') {
      writerResolveReadyPromise(writer);
    }
  }

  get signal(): AbortSignal {
    assertIsWritableStreamDefaultController(this);
    let ac = this.#abortController;
    if (ac === undefined) {
      ac = newAbortController();
      this.#abortController = ac;
      if (this.#signalAborted) {
        this.#abortSignal(ac, this.#signalAbortReason);
        this.#signalAbortReason = undefined;
      }
    }
    return AbortControllerSignalGet(ac);
  }

  error(reason: unknown = undefined): void {
    assertIsWritableStreamDefaultController(this);
    this.#errorIfNeeded(reason);
  }

  // Aborts the signal with the abort's reason.
  #abortSignal(ac: AbortController, reason: unknown): void {
    // cpp-compat (WS-10): C++ aborts a standard stream's signal with the
    // reason as given, so an abort() without one leaves signal.reason
    // undefined, unless pedantic_wpt is set. AbortController.abort()
    // replaces undefined with an AbortError.
    if (
      reason === undefined &&
      cppCompat &&
      !pedanticWpt &&
      !isWritableStreamInternal(this.#stream)
    ) {
      signalAbort(AbortControllerSignalGet(ac), undefined);
      return;
    }
    AbortControllerAbort(ac, reason);
  }

  #errorIfNeeded(error: unknown): void {
    if (getWritableStreamState(this.#stream) !== 'writable') return;
    // WritableStreamDefaultControllerError: clear algorithms, start erroring.
    // Note: the queue is NOT cleared here - it is cleared later during
    // WritableStreamFinishErroring (via controllerErrorSteps).
    this.#clearAlgorithms();
    writableStreamStartErroring(this.#stream, error);
  }

  // Whether the desired size is 0 or less. With #cppCounts, C++ compares
  // its ssize_t, so the narrowing of controllerGetDesiredSize does not
  // apply (writable ledger WS-9b).
  #hasBackpressure(): boolean {
    if (!this.#cppCounts) {
      return this.#strategyHWM - (this.#queueTotalSize as number) <= 0;
    }
    return cppDesiredSize(this.#strategyHWM, this.#queueTotalSize) <= 0;
  }

  #clearAlgorithms(): void {
    this.#underlyingSink = undefined;
    this.#writeHook = undefined;
    this.#closeHook = undefined;
    this.#abortHook = undefined;
    this.#flushHook = undefined;
    this.#sizeAlgorithm = undefined;
  }

  // The sink algorithms: each calls its hook, if the sink has one and the
  // algorithms are not cleared, as a promise, a sync throw becoming a
  // rejection.
  #callWrite(chunk: W): Promise<void> {
    const hook = this.#writeHook;
    if (hook === undefined) return PromiseResolve();
    try {
      return PromiseResolve(
        FunctionPrototypeCall(hook, this.#underlyingSink, chunk, this)
      ) as Promise<void>;
    } catch (e) {
      return PromiseReject(e);
    }
  }

  #callClose(): Promise<void> {
    const hook = this.#closeHook;
    if (hook === undefined) return PromiseResolve();
    try {
      return PromiseResolve(
        FunctionPrototypeCall(hook, this.#underlyingSink)
      ) as Promise<void>;
    } catch (e) {
      return PromiseReject(e);
    }
  }

  #callAbort(reason: unknown): Promise<void> {
    const hook = this.#abortHook;
    if (hook === undefined) return PromiseResolve();
    try {
      return PromiseResolve(
        FunctionPrototypeCall(hook, this.#underlyingSink, reason)
      ) as Promise<void>;
    } catch (e) {
      return PromiseReject(e);
    }
  }

  // Unlike the others, returns undefined when there is nothing to wait for,
  // so that such a flush completes in the same turn.
  #callFlush(): Promise<void> | undefined {
    const hook = this.#flushHook;
    if (hook === undefined) return undefined;
    try {
      return FunctionPrototypeCall(hook, this.#underlyingSink) as
        Promise<void> | undefined;
    } catch (e) {
      return PromiseReject(e);
    }
  }

  #advanceQueueIfNeeded(): void {
    if (!this.#started) return;
    const stream = this.#stream;
    if (writableStreamHasOperationMarkedInFlight(stream)) return;
    const state = getWritableStreamState(stream);
    if (state === 'closed') return;
    if (state === 'errored' && !isWritableStreamDraining(stream)) return;
    if (state === 'erroring') {
      writableStreamFinishErroringIfNeeded(stream);
      return;
    }
    if (this.#flushPending) return;
    const head = this.#queue.peek();
    if (head === undefined) return;
    if (head.value === kCloseMarker) {
      this.#processClose();
    } else if (head.value === kFlushMarker) {
      this.#processFlush();
    } else {
      this.#processWrite(head.value as W);
    }
  }

  #processFlush(): void {
    // Every write ahead of the marker has completed (queue processing is
    // strictly serial).
    const entry = this.#queue.peek() as QueuedWrite<W>;
    const request = entry.flushRequest as PromiseWithResolversType<void>;
    const wait = this.#callFlush();
    if (wait === undefined) {
      this.#completeFlush(request.resolve);
      return;
    }
    // The marker stays at the head while the hook waits. An error, abort or
    // detach meanwhile drops it with the queue, rejecting the request, and
    // the wait's settlement is then ignored.
    this.#flushPending = true;
    PromisePrototypeThen(
      wait,
      () => {
        this.#flushPending = false;
        if (this.#queue.peek() === entry) {
          this.#completeFlush(request.resolve);
        }
      },
      (e: unknown) => {
        this.#flushPending = false;
        if (this.#queue.peek() === entry) {
          this.#completeFlush(() => {
            request.reject(e);
          });
        }
      }
    );
  }

  // Dequeues the flush marker at the head and settles its request before
  // anything queued behind it can reach the sink.
  #completeFlush(settle: () => void): void {
    this.#queue.shift();
    settle();
    // Consecutive markers (or a close queued behind the flush) continue
    // processing in the same turn.
    this.#advanceQueueIfNeeded();
  }

  #processClose(): void {
    const stream = this.#stream;
    writableStreamMarkCloseRequestInFlight(stream);
    // Dequeue the close marker; the queue must then be empty.
    this.#queue.shift();
    this.#queueTotalSize = 0;
    // cpp-compat (WS-23): without pedantic_wpt, C++ completes the close of
    // a standard stream whose sink has no close() at once, inside the
    // close() that reaches it, or inside the settlement that started the
    // stream or completed the write before it.
    if (
      cppCompat &&
      !pedanticWpt &&
      this.#closeHook === undefined &&
      !isWritableStreamInternal(stream)
    ) {
      this.#clearAlgorithms();
      writableStreamFinishInFlightClose(stream);
      return;
    }
    // As in [[AbortSteps]], the algorithms are cleared after the close
    // algorithm returns: a write made from inside sink.close() consults
    // size() before it rejects.
    //
    // cpp-compat (WS-7c): C++ clears them once the close settles
    // (finishInFlightClose), so a write made while it is in flight
    // consults size() too.
    const promise = this.#callClose();
    if (!cppCompat) this.#clearAlgorithms();
    PromisePrototypeThen(
      promise,
      () => {
        if (cppCompat) this.#clearAlgorithms();
        writableStreamFinishInFlightClose(stream);
      },
      (e: unknown) => {
        if (cppCompat) this.#clearAlgorithms();
        writableStreamFinishInFlightCloseWithError(stream, e);
      }
    );
  }

  #processWrite(chunk: W): void {
    const stream = this.#stream;
    writableStreamMarkFirstWriteRequestInFlight(stream);
    // cpp-compat (WS-24): without pedantic_wpt, C++ completes a write to a
    // standard stream whose sink has no write() at once, as it does the
    // close (WS-23).
    if (
      cppCompat &&
      !pedanticWpt &&
      this.#writeHook === undefined &&
      !isWritableStreamInternal(stream)
    ) {
      this.#completeInFlightWrite(() => {
        writableStreamFinishInFlightWrite(stream);
      }, true);
      writableStreamCallReadyHook(stream);
      return;
    }
    const promise = this.#callWrite(chunk);
    if (cppCompat) this.#inFlightSinkWrite = promise;
    // A detach (detachWritableStream) closes the stream with this write in
    // flight, and has already taken its request and dropped the queue, whose
    // requests it rejects: the sink's settlement is then ignored. Nothing
    // else closes a stream while a write is in flight.
    PromisePrototypeThen(
      promise,
      () => {
        this.#inFlightSinkWrite = undefined;
        if (getWritableStreamState(stream) === 'closed') return;
        this.#completeInFlightWrite(() => {
          writableStreamFinishInFlightWrite(stream);
        });
        // Not part of #completeInFlightWrite: a pipe woken after a
        // non-fatal rejection would read and write the next chunk before
        // its rejection reaction shuts the pipe down.
        writableStreamCallReadyHook(stream);
      },
      (e: unknown) => {
        this.#inFlightSinkWrite = undefined;
        if (getWritableStreamState(stream) === 'closed') return;
        // Workerd-internal non-fatal rejection (identity-stream invalid
        // chunks): reject THIS write's request but keep the stream
        // writable and continue with the queue - the fulfillment
        // bookkeeping with the request rejected instead of resolved.
        if (isNonFatalWriteRejection(e)) {
          this.#completeInFlightWrite(() => {
            writableStreamFinishInFlightWriteWithNonFatalError(stream, e.error);
          });
          return;
        }
        this.#inFlightSinkWrite = undefined;
        if (getWritableStreamState(stream) === 'writable') {
          this.#clearAlgorithms();
        }
        writableStreamFinishInFlightWriteWithError(stream, e);
      }
    );
  }

  // A size_t total takes no clamp: it is exact.
  #subtractFromQueueTotal(size: ChunkSize): void {
    if (this.#cppCounts) {
      this.#queueTotalSize = addToCppTotal(this.#queueTotalSize, size, -1);
      return;
    }
    const total = (this.#queueTotalSize as number) - (size as number);
    this.#queueTotalSize = total < 0 ? 0 : total;
  }

  // Settles the in-flight write request via `finish`, then does the
  // bookkeeping the stream needs regardless of how the request settled:
  // dequeue AFTER the write completes (spec ordering), refresh
  // backpressure, and advance the queue.
  //
  // cpp-compat (WS-24): for a write C++ completed at once, it advances to
  // a write queued behind it a microtask later, which keeps a queue of
  // such writes from recursing.
  #completeInFlightWrite(finish: () => void, completedAtOnce = false): void {
    const stream = this.#stream;
    this.#inFlightSinkWrite = undefined;
    finish();
    const state = getWritableStreamState(stream);
    const entry = this.#queue.shift() as QueuedWrite<W>;
    this.#subtractFromQueueTotal(entry.size);
    if (!writableStreamCloseQueuedOrInFlight(stream) && state === 'writable') {
      writableStreamUpdateBackpressure(stream, this.#hasBackpressure());
    }
    const next = this.#queue.peek();
    if (
      completedAtOnce &&
      (state === 'writable' || isWritableStreamDraining(stream)) &&
      next !== undefined &&
      next.value !== kCloseMarker &&
      next.value !== kFlushMarker
    ) {
      PromisePrototypeThen(PromiseResolve(), () => {
        this.#advanceQueueIfNeeded();
      });
      return;
    }
    this.#advanceQueueIfNeeded();
  }
}

// ---------------------------------------------------------------------------
// WritableStreamDefaultWriter

// A write that fails before it is queued: rejects its promise, or its
// request.
function writeFailed(
  request: WriteRequest | undefined,
  reason: unknown
): Promise<void> | undefined {
  if (request === undefined) return PromiseReject(reason);
  request.reject(reason);
  return undefined;
}

// What a released writer's operations reject or throw with, and what
// releaseLock() rejects the writer's ready and closed promises with.
function releasedWriterError(): TypeError {
  return new TypeError(writerReleased);
}

let assertIsWritableStreamDefaultWriter: <W>(
  self: WritableStreamDefaultWriter<W>
) => void;

// Under legacyInstanceProperties, the writer's own `desiredSize`, `ready`
// and `closed`.
let writerOwnProperties: PropertyDescriptorMap | undefined = undefined;

class WritableStreamDefaultWriter<
  W = unknown,
> implements WritableStreamDefaultWriterType<W> {
  #stream: WritableStream<W> | undefined;
  #readyPromise!: PromiseSlot;
  #closedPromise!: PromiseSlot;
  // cpp-compat (WS-4): what the ready getter returns, and the promise of
  // #readyPromise it derives from.
  #readyDerived?: Promise<void> | undefined;
  #readyDerivedFrom?: Promise<void> | undefined;
  // cpp-compat (ID-9, ID-10): set when this writer's internal writable
  // closes or errors, as C++ detaches its writer then. The public write() and
  // close() then reject as for a closed stream, and abort() resolves. A
  // pipe's or an RPC transfer's writer dispatches to the internal operations,
  // which ignore it: in C++ neither holds a writer. (Not reproduced: C++
  // keeps the stream locked, where releaseLock() here unlocks it.)
  #detached?: boolean;

  static {
    getWriterStream = (writer) => writer.#stream;

    writerDetach = (writer) => {
      writer.#detached = true;
    };

    assertIsWritableStreamDefaultWriter = function <W>(
      self: WritableStreamDefaultWriter<W>
    ): void {
      if (!isActualObject(self) || !(#stream in self))
        throw new TypeError('Illegal invocation');
    };

    getWriterReadyPromiseInternal = (writer) =>
      slotPromise(writer.#readyPromise);

    getWriterClosedPromiseInternal = (writer) =>
      slotPromise(writer.#closedPromise);

    // WritableStreamDefaultWriterWrite (spec section 5.3.4)
    // Step order is critical: size algorithm runs BEFORE state re-checks,
    // because size() can re-entrantly call close()/releaseLock()/error().
    writerWriteInternal = <W>(
      writer: WritableStreamDefaultWriter<W>,
      chunk: W,
      request?: WriteRequest
    ) => {
      const stream = writer.#stream;
      if (stream === undefined) {
        return writeFailed(request, releasedWriterError());
      }
      // The pending-closure gate (see #pendingClosure): checked before the
      // size algorithm runs, so no user code executes for a write against a
      // closing socket. The text matches the legacy internal controller's
      // exactly.
      if (isWritableStreamPendingClosure(stream)) {
        return writeFailed(
          request,
          new TypeError(
            'This WritableStream belongs to an object that is closing.'
          )
        );
      }
      const controller = getWritableStreamController(stream);

      // Step 4: GetChunkSize - runs size() which may re-entrantly mutate
      // stream state (e.g. writer.close() called from size()).
      const chunkSize =
        controller !== undefined
          ? controllerGetChunkSize(controller, chunk)
          : 1;
      if (typeof chunkSize === 'object') {
        // cpp-compat (WS-9a, WS-15)
        return writeFailed(request, chunkSize.error);
      }

      // Step 5: Re-check writer.[[stream]] - size() may have called
      // releaseLock(). cpp-compat: C++ makes no such check without
      // writable_stream_spec_compliant_writer, so the write goes on.
      if (writer.#stream !== stream && !legacyWriter) {
        return writeFailed(request, releasedWriterError());
      }

      // Steps 6-9: State checks (AFTER size ran).
      const state = getWritableStreamState(stream);
      if (state === 'errored') {
        return writeFailed(request, getWritableStreamStoredError(stream));
      }
      if (state === 'closed') {
        // cpp-compat (PP-3, NS-2): C++'s text for a closed stream.
        return writeFailed(request, new TypeError(writeToClosedStream));
      }
      if (writableStreamCloseQueuedOrInFlight(stream)) {
        // cpp-compat (ID-U5, WS-22): once a close is queued, an internal
        // writable gives C++'s text for a closed stream, and a standard one
        // the text of C++'s WritableImpl::write().
        const closing =
          cppCompat && isWritableStreamInternal(stream)
            ? writeToClosedStream
            : writeToClosingStream;
        return writeFailed(request, new TypeError(closing));
      }
      if (state === 'erroring') {
        return writeFailed(request, getWritableStreamStoredError(stream));
      }

      // Step 11: Add write request.
      const promise = writableStreamAddWriteRequest(stream, request);

      // Step 12: ControllerWrite (with pre-computed chunkSize, no size()
      // call - that already happened in step 4).
      if (controller !== undefined) {
        controllerWrite(controller, chunk, chunkSize);
      }
      return promise;
    };

    writerAbortInternal = <W>(
      writer: WritableStreamDefaultWriter<W>,
      reason: unknown
    ) => {
      const stream = writer.#stream;
      if (stream === undefined) {
        return PromiseReject(releasedWriterError());
      }
      return writableStreamAbort(stream, reason);
    };

    writerCloseInternal = <W>(writer: WritableStreamDefaultWriter<W>) => {
      const stream = writer.#stream;
      if (stream === undefined) {
        return PromiseReject(releasedWriterError());
      }
      return writableStreamCloseInternal(stream);
    };

    writerReleaseInternal = <W>(
      writer: WritableStreamDefaultWriter<W>,
      releaseError = releasedWriterError()
    ) => {
      const stream = writer.#stream;
      if (stream === undefined) return;
      // The release is complete before anything settles, as for a reader:
      // settling can run user code, which may lock the stream to another
      // writer.
      writer.#stream = undefined;
      if (getWritableStreamWriter(stream) === writer) {
        setWritableStreamWriter(stream, undefined);
      }
      if (!cppCompat) {
        writerEnsureReadyPromiseRejected(writer, releaseError);
        writerEnsureClosedPromiseRejected(writer, releaseError);
        return;
      }
      // cpp-compat (WS-26): C++ leaves an internal writer's ready as it is,
      // and a settled closed promise in place. Without
      // writable_stream_spec_compliant_writer, it leaves a settled ready in
      // place too.
      if (!isWritableStreamInternal(stream)) {
        if (legacyWriter) writerRejectPendingReadyPromise(writer, releaseError);
        else writerEnsureReadyPromiseRejected(writer, releaseError);
      }
      writerRejectPendingClosedPromise(writer, releaseError);
    };

    // Each stores the settled promise before it settles the slot; see
    // slotPromise in common.ts.
    writerResolveReadyPromise = (writer) => {
      const slot = writer.#readyPromise;
      writer.#readyPromise = slotPromise(slot);
      resolveSlot(slot);
    };

    writerResetReadyPromise = (writer) => {
      writer.#readyPromise = newHandledPending();
    };

    writerEnsureReadyPromiseRejected = (writer, error) => {
      const slot = writer.#readyPromise;
      writer.#readyPromise = slotRejectedPromise(slot, error);
      rejectSlot(slot, error);
    };

    // cpp-compat: rejects ready if it is still pending, and leaves a
    // settled one in place.
    writerRejectPendingReadyPromise = (writer, error) => {
      const slot = writer.#readyPromise;
      writer.#readyPromise = slotPromise(slot);
      rejectSlot(slot, error);
    };

    writerResolveClosedPromise = (writer) => {
      const slot = writer.#closedPromise;
      writer.#closedPromise = slotPromise(slot);
      resolveSlot(slot);
    };

    writerEnsureClosedPromiseRejected = (writer, error) => {
      const slot = writer.#closedPromise;
      writer.#closedPromise = slotRejectedPromise(slot, error);
      rejectSlot(slot, error);
    };

    // cpp-compat: rejects closed if it is still pending, and leaves a
    // settled one in place.
    writerRejectPendingClosedPromise = (writer, error) => {
      const slot = writer.#closedPromise;
      writer.#closedPromise = slotPromise(slot);
      rejectSlot(slot, error);
    };
  }

  constructor(stream: WritableStream<W>) {
    markUncloneable(this);
    if (writerOwnProperties !== undefined) {
      ObjectDefineProperties(this, writerOwnProperties);
    }
    if (!isActualObject(stream)) {
      throw new TypeError('stream must be a WritableStream');
    }
    // The locked check doubles as the brand check: the private-field access
    // inside isWritableStreamLocked throws TypeError for non-WritableStream
    // objects.
    if (isWritableStreamLocked(stream)) {
      throw new TypeError(writerLocked);
    }
    this.#stream = stream;
    setWritableStreamWriter(stream, this);

    const state = getWritableStreamState(stream);
    if (
      legacyWriter &&
      !isWritableStreamInternal(stream) &&
      (state === 'writable' || state === 'erroring')
    ) {
      // cpp-compat: without writable_stream_spec_compliant_writer, C++
      // resolves a new writer's ready once the stream has started, even
      // under backpressure or while erroring, and otherwise leaves it
      // pending for start() to settle (WS-21).
      const controller = getWritableStreamController(stream);
      const started =
        controller === undefined || controllerStartedOf(controller);
      this.#readyPromise = started ? PromiseResolve() : newHandledPending();
      this.#closedPromise = newHandledPending();
      return;
    }
    switch (state) {
      case 'writable': {
        this.#closedPromise = newHandledPending();
        // cpp-compat (WS-26): C++ resolves the ready of a new writer of an
        // open internal stream, whatever the backpressure.
        if (
          !writableStreamCloseQueuedOrInFlight(stream) &&
          writableStreamBackpressureOf(stream) &&
          !(cppCompat && isWritableStreamInternal(stream))
        ) {
          this.#readyPromise = newHandledPending();
        } else {
          this.#readyPromise = PromiseResolve();
        }
        break;
      }
      case 'erroring': {
        this.#readyPromise = newHandledRejected(
          getWritableStreamStoredError(stream)
        );
        this.#closedPromise = newHandledPending();
        break;
      }
      case 'closed': {
        this.#readyPromise = PromiseResolve();
        this.#closedPromise = PromiseResolve();
        break;
      }
      default: {
        // 'errored'
        const storedError = getWritableStreamStoredError(stream);
        this.#readyPromise = newHandledRejected(storedError);
        this.#closedPromise = newHandledRejected(storedError);
        break;
      }
    }
  }

  get closed(): Promise<void> {
    try {
      assertIsWritableStreamDefaultWriter(this);
      return slotPromise(this.#closedPromise);
    } catch (e) {
      return PromiseReject(e);
    }
  }

  get ready(): Promise<void> {
    try {
      assertIsWritableStreamDefaultWriter(this);
      const promise = slotPromise(this.#readyPromise);
      if (!cppCompat) return promise;
      // cpp-compat (WS-4): C++ returns a promise derived from the ready
      // promise, the same one until that is replaced, so it settles a
      // microtask later. It is marked handled, as the ready promise is.
      if (this.#readyDerivedFrom !== promise) {
        const derived = PromisePrototypeThen(promise);
        markPromiseHandled(derived);
        this.#readyDerived = derived;
        this.#readyDerivedFrom = promise;
      }
      return this.#readyDerived as Promise<void>;
    } catch (e) {
      return PromiseReject(e);
    }
  }

  get desiredSize(): number | null {
    assertIsWritableStreamDefaultWriter(this);
    const stream = this.#stream;
    if (stream === undefined) {
      throw releasedWriterError();
    }
    // cpp-compat (ID-9, ID-10): the writer of an internal stream that has
    // closed or errored reports what C++'s detached writer does.
    if (this.#detached === true) return 0;
    const state = getWritableStreamState(stream);
    if (state === 'errored') return null;
    if (state === 'erroring') {
      // cpp-compat (WS-11): C++ reports null while a stream is erroring
      // only under pedantic_wpt. Its internal writables error at once.
      if (!cppCompat || pedanticWpt || isWritableStreamInternal(stream)) {
        return null;
      }
    }
    if (state === 'closed') return 0;
    const controller = getWritableStreamController(stream);
    if (controller === undefined) return 0;
    const desiredSize = controllerGetDesiredSize(controller);
    // cpp-compat (ID-24): C++'s internal writables compute it in 64 bits
    // and return it as an int, which narrows as ToInt32 does.
    if (cppCompat && isWritableStreamInternal(stream)) return desiredSize | 0;
    return desiredSize;
  }

  abort(reason: unknown = undefined): Promise<void> {
    try {
      assertIsWritableStreamDefaultWriter(this);
      // cpp-compat (ID-9, ID-10)
      if (this.#detached === true) return PromiseResolve();
      return writerAbortInternal(this, reason);
    } catch (e) {
      return PromiseReject(e);
    }
  }

  close(): Promise<void> {
    try {
      assertIsWritableStreamDefaultWriter(this);
      if (this.#detached === true) {
        // cpp-compat (ID-9, ID-10)
        return PromiseReject(new TypeError(closeClosedWritable));
      }
    } catch (e) {
      return PromiseReject(e);
    }
    const stream = this.#stream;
    if (legacyThrows && stream !== undefined) legacyCloseThrows(stream);
    return writerCloseInternal(this);
  }

  write(chunk: W = undefined as W): Promise<void> {
    try {
      assertIsWritableStreamDefaultWriter(this);
      if (this.#detached === true) {
        // cpp-compat (ID-9, ID-10)
        return PromiseReject(new TypeError(writeToClosedStream));
      }
    } catch (e) {
      return PromiseReject(e);
    }
    const stream = this.#stream;
    if (cppCompat && stream !== undefined) {
      const refused = refuseInvalidChunk(stream, chunk);
      if (refused !== undefined) return refused;
    }
    return writerWriteInternal(this, chunk) as Promise<void>;
  }

  releaseLock(): void {
    assertIsWritableStreamDefaultWriter(this);
    const stream = this.#stream;
    if (
      cppCompat &&
      stream !== undefined &&
      !isWritableStreamInternal(stream) &&
      !isWritableStreamDraining(stream)
    ) {
      // cpp-compat (WS-13): C++ unlocks a standard stream, then rejects the
      // writes still queued, before it rejects ready and closed. Unlocked
      // first, the stream's backpressure update leaves ready to them. It
      // leaves the writes of an errored stream, which still run (TF-29).
      setWritableStreamWriter(stream, undefined);
      writableStreamCancelPendingWrites(stream, releasedWriterError());
    }
    writerReleaseInternal(this);
  }
}

// cpp-compat: see legacyThrows. C++ checks a standard stream for 'closed'
// and 'errored' first (WS-19), and rejects for those.
function legacyCloseThrows<W>(stream: WritableStream<W>): void {
  if (isWritableStreamInternal(stream)) return;
  const state = getWritableStreamState(stream);
  if (
    state !== 'closed' &&
    state !== 'errored' &&
    writableStreamCloseQueuedOrInFlight(stream)
  ) {
    throw new TypeError(closeClosingWritable);
  }
}

// cpp-compat: C++'s internal writable checks the chunk inside
// write(), once its own checks have passed. An invalid chunk fails only its
// own write, which never reaches the sink, and the stream stays writable.
// Returns the rejected promise, or throws (see legacyThrows); undefined if
// the write is to go on.
function refuseInvalidChunk<W>(
  stream: WritableStream<W>,
  chunk: W
): Promise<void> | undefined {
  const check = getWritableStreamChunkCheck(stream);
  if (
    check === undefined ||
    isWritableStreamPendingClosure(stream) ||
    getWritableStreamState(stream) !== 'writable' ||
    writableStreamCloseQueuedOrInFlight(stream)
  ) {
    return undefined;
  }
  try {
    check(chunk);
  } catch (e) {
    if (legacyThrows) throw e;
    return PromiseReject(e);
  }
  return undefined;
}

// Spec WritableStreamDefaultWriterCloseWithErrorPropagation - the pipe's
// close path: an already-closing/closed destination is success, an errored
// one propagates its stored error.
function writerCloseWithErrorPropagation<W>(
  writer: WritableStreamDefaultWriter<W>
): Promise<void> {
  const stream = getWriterStream(writer);
  if (stream === undefined) {
    return PromiseReject(releasedWriterError());
  }
  const state = getWritableStreamState(stream);
  if (writableStreamCloseQueuedOrInFlight(stream) || state === 'closed') {
    return PromiseResolve();
  }
  if (state === 'errored') {
    return PromiseReject(getWritableStreamStoredError(stream));
  }
  return writerCloseInternal(writer);
}

ObjectDefineProperties(WritableStream, {
  __proto__: kNullProtoObject,
  length: { __proto__: kNullProtoObject, value: 0 },
});
ObjectDefineProperties(WritableStreamDefaultController, {
  __proto__: kNullProtoObject,
  length: { __proto__: kNullProtoObject, value: 0 },
});
ObjectDefineProperties(WritableStream.prototype, {
  __proto__: kNullProtoObject,
  locked: kEnumerable,
  abort: kEnumerable,
  close: kEnumerable,
  getWriter: kEnumerable,
  [SymbolToStringTag]: toStringTagProperty('WritableStream'),
});
ObjectDefineProperties(WritableStreamDefaultWriter.prototype, {
  __proto__: kNullProtoObject,
  closed: kEnumerable,
  ready: kEnumerable,
  desiredSize: kEnumerable,
  abort: kEnumerable,
  close: kEnumerable,
  write: kEnumerable,
  releaseLock: kEnumerable,
  [SymbolToStringTag]: toStringTagProperty('WritableStreamDefaultWriter'),
});
// cpp-compat: without workers_api_getters_setters_on_prototype, these are
// own properties of each instance (see legacyInstanceProperties).
if (legacyInstanceProperties) {
  writableStreamOwnProperties = instanceAccessors(WritableStream.prototype, [
    'locked',
  ]);
  writerOwnProperties = instanceAccessors(
    WritableStreamDefaultWriter.prototype,
    ['desiredSize', 'ready', 'closed']
  );
}
ObjectDefineProperties(WritableStreamDefaultController.prototype, {
  __proto__: kNullProtoObject,
  signal: kEnumerable,
  error: kEnumerable,
  [SymbolToStringTag]: toStringTagProperty('WritableStreamDefaultController'),
});

// ---------------------------------------------------------------------------
// C++ bridge composites (backing the cppExports below). These compose the
// internal operations; they are never reachable from user code.

// The C++ JsWritableStream::isClosedOrClosing query. Parity target is
// WritableStreamInternalController::isClosedOrClosing(): closed, or a close
// is queued / in flight. Deliberate deltas from the legacy heuristic, both
// confined to the flag-guarded TS path:
//  - errored / erroring answer false (both C++ controllers agree);
//  - a PENDING FLUSH does not count (the legacy internal controller's
//     queue.back().isCloseOrFlush() quirk treats it as "closing");
//  - #pendingClosure does not enter the query (matches C++, where the
//     pending-closure flag is separate state).
function isWritableStreamClosedOrClosing<W>(
  stream: WritableStream<W>
): boolean {
  return (
    getWritableStreamState(stream) === 'closed' ||
    writableStreamCloseQueuedOrInFlight(stream)
  );
}

// The forcible close (JsWritableStream::forceClose's TS arm): the internal
// close algorithm, deliberately blind to the writer lock:
// already closed resolves, an existing close is awaited, and errored rejects
// with the stored error. Public close() still rejects a repeated close.
function writableStreamClose<W>(stream: WritableStream<W>): Promise<void> {
  const pendingClose = getPendingWritableStreamClose(stream);
  if (pendingClose !== undefined) return pendingClose;
  if (isWritableStreamClosedOrClosing(stream)) {
    return PromiseResolve();
  }
  const state = getWritableStreamState(stream);
  if (state === 'errored' || state === 'erroring') {
    return PromiseReject(getWritableStreamStoredError(stream));
  }
  return writableStreamCloseInternal(stream);
}

// The forcible flush (JsWritableStream::forceFlush's TS arm; the
// lock-checked flavor composes C++-side from the isLocked query + this
// hook). flush() is a workerd extension -- not in the WHATWG spec, not
// JS-exposed. Contract mirrors WritableStreamInternalController::flush:
//   closed or closing -> reject TypeError "This WritableStream has been
//     closed." (exact text);
//   errored / erroring -> reject with the stored error;
//   otherwise resolve once every write queued at call time has completed
//   and, for a native sink, the Durable Object output gate has opened (see
//   kFlushMarker), rejecting if the stream errors or is aborted first.
// Delta from legacy (flag-guarded): no "currently being piped to" rejection
// -- the TS pipe holds an ordinary writer lock rather than a queue-level
// pipe event, so a mid-pipe forceFlush simply parks behind the pipe's
// queued writes.
function writableStreamFlush<W>(stream: WritableStream<W>): Promise<void> {
  if (isWritableStreamClosedOrClosing(stream)) {
    return PromiseReject(new TypeError('This WritableStream has been closed.'));
  }
  const state = getWritableStreamState(stream);
  if (state === 'errored' || state === 'erroring') {
    return PromiseReject(getWritableStreamStoredError(stream));
  }
  const controller = getWritableStreamController(stream);
  if (controller === undefined) {
    // Defensive: the controller is assigned in the constructor and never
    // cleared.
    return PromiseResolve();
  }
  return controllerFlush(controller);
}

// Strategy size algorithm for native-backed streams: byte-based
// backpressure, for parity with the legacy WritableStreamInternalController
// (whose highWaterMark is measured in bytes and observable through
// writer.desiredSize / writer.ready on e.g. socket writables). Sizing runs
// BEFORE the sink's own chunk validation, so unknown chunk types count as 1
// here and produce the byte-types error at the sink instead of a strategy
// RangeError. Strings count the UTF-8 bytes the sink writes for them, as the
// legacy controller does.
function byteSizeOf(chunk: unknown): number {
  if (isArrayBufferView(chunk)) {
    // A detached or out-of-bounds view counts 0 (see view-extent.ts).
    return viewByteLength(chunk);
  }
  if (isArrayBuffer(chunk)) {
    return ArrayBufferPrototypeByteLengthGet(chunk);
  }
  if (typeof chunk === 'string') {
    return utf8Length(chunk);
  }
  // Unknown chunk type (including SharedArrayBuffer, whose byteLength getter
  // is not captured): count 1 and let the sink's validation produce the
  // proper error.
  return 1;
}

// Backing for JsWritableStream::create()'s TypeScript arm: constructs a
// WritableStream over a C++ WritableStreamNativeSink (an object carrying the
// kNativeSink marker; the constructor detects it and installs the extraction
// marker). The strategy policy lives here rather than in C++. With a
// highWaterMark, the stream gets byte-based sizing, as in C++ (see
// byteSizeOf). Without one, the constructor's defaults apply (highWaterMark
// 1, counting chunks), so desiredSize is 0 and ready pending while a write is
// queued or in flight.
//
// cpp-compat (WS-27): C++ does no accounting at all without a highWaterMark:
// desiredSize stays 1, and ready is never replaced.
function createNativeWritableStream(
  sink: object,
  highWaterMark?: number
): WritableStream<unknown> {
  let strategy: QueuingStrategy<unknown> | undefined;
  if (highWaterMark !== undefined) {
    strategy = { highWaterMark, size: byteSizeOf };
  } else if (cppCompat) {
    strategy = { highWaterMark: 1, size: () => 0 };
  }
  const stream = new WritableStream(sink as UnderlyingSink<unknown>, strategy);
  if (cppCompat) {
    setWritableStreamChunkCheck(stream, (chunk) => {
      checkByteChunk(chunk, identityChunkNotBytes);
    });
  }
  return stream;
}

// Runtime-owned value streams do not depend on public constructor exposure.
function createInternalWritableStream(
  write: UnderlyingSink<unknown>['write'],
  close: UnderlyingSink<unknown>['close']
): WritableStream<unknown> {
  // Records store absent callbacks as undefined; the public dictionary instead
  // uses exact optional properties. The record constructor checks callback types.
  return new WritableStream(
    new UnderlyingSinkRecord<unknown>(
      undefined, // abort
      close,
      undefined, // start
      undefined, // type
      write
    ) as UnderlyingSink<unknown>
  );
}

// The cppExports are not part of the public API. They are exported to the
// C++ side of the implementation to allow for certain internal operations
// to be performed on WritableStream instances.
const cppExports = ObjectFreeze({
  WritableStream,
  createInternalWritableStream,
  createNativeWritableStream,
  detachWritableStream,
  isWritableStream,
  isWritableStreamClosedOrClosing,
  isWritableStreamLocked,
  setWritableStreamPendingClosure,
  writableStreamAbort,
  writableStreamClose,
  writableStreamFlush,
  // The RPC-transfer writer operations (JsWritableStream::serialize's
  // TsWriterSink): acquisition and per-operation dispatch go through these
  // internal algorithms rather than the public prototype methods, which are
  // user-patchable - a replaced getWriter/write/close/abort must not be able
  // to intercept or fake a stream's RPC transfer. Acquisition has the public
  // getWriter's exact semantics (the locked TypeError comes from the same
  // constructor path).
  acquireWritableStreamWriter<W>(
    stream: WritableStream<W>
  ): WritableStreamDefaultWriter<W> {
    return new WritableStreamDefaultWriter<W>(stream);
  },
  writableStreamWriterWrite: <W>(
    writer: WritableStreamDefaultWriter<W>,
    chunk: W
  ): Promise<void> => writerWriteInternal(writer, chunk) as Promise<void>,
  writableStreamWriterClose: <W>(
    writer: WritableStreamDefaultWriter<W>
  ): Promise<void> => writerCloseInternal(writer),
  writableStreamWriterAbort: <W>(
    writer: WritableStreamDefaultWriter<W>,
    reason: unknown
  ): Promise<void> => writerAbortInternal(writer, reason),
  // The spec's release: queued writes still proceed to the sink, under either
  // setting of the flag (JsWritableStream::writeForTest).
  writableStreamWriterRelease: <W>(
    writer: WritableStreamDefaultWriter<W>
  ): void => {
    writerReleaseInternal(writer);
  },
});

module.exports = {
  WritableStream,
  WritableStreamDefaultWriter,
  WritableStreamDefaultController,
  // Internal operations consumed by the pipe implementation in readable.ts.
  // Unreachable from user code: the bootstrap require() is not exposed, and
  // streams.ts deliberately does not re-export this.
  // Private-slot label for the pipe dispatch in readable.ts.
  kExtractNativeSink,
  internalsForPipe: {
    isWritableStream,
    isWritableStreamLocked,
    acquireWriter<W>(
      stream: WritableStream<W>
    ): WritableStreamDefaultWriter<W> {
      return new WritableStreamDefaultWriter<W>(stream);
    },
    // A pipe's write: settles `request`, synchronously from the writable's
    // steps, rather than a promise. A request may serve every write.
    writerWriteWithRequest: <W>(
      writer: WritableStreamDefaultWriter<W>,
      chunk: W,
      request: WriteRequest
    ): void => {
      writerWriteInternal(writer, chunk, request);
    },
    writerCloseWithErrorPropagation,
    // cpp-compat (PP-9): a plain close(), which rejects on a closed or
    // closing stream. C++'s pipe checks for an errored destination before
    // closing it, so its stored error wins over pedantic_wpt's TypeError.
    writerClose: <W>(writer: WritableStreamDefaultWriter<W>) => {
      const stream = getWriterStream(writer);
      if (
        stream !== undefined &&
        getWritableStreamState(stream) === 'errored'
      ) {
        return PromiseReject(getWritableStreamStoredError(stream));
      }
      return writerCloseInternal(writer);
    },
    writerRelease: <W>(
      writer: WritableStreamDefaultWriter<W>,
      releaseError?: TypeError
    ) => writerReleaseInternal(writer, releaseError),
    // The writer holding the stream's lock, if any.
    getWriter: <W>(stream: WritableStream<W>) =>
      getWritableStreamWriter(stream),
    writableStreamAbort: <W>(stream: WritableStream<W>, reason: unknown) =>
      writableStreamAbort(stream, reason),
    getState: <W>(stream: WritableStream<W>) => getWritableStreamState(stream),
    getStoredError: <W>(stream: WritableStream<W>) =>
      getWritableStreamStoredError(stream),
    // cpp-compat (TF-29): errors a transform pair's writable, leaving what
    // is queued in it to run (see writableStreamErrorAndDrain).
    errorAndDrain: <W>(stream: WritableStream<W>, reason: unknown): void =>
      writableStreamErrorAndDrain(stream, reason),
    closeQueuedOrInFlight: <W>(stream: WritableStream<W>) =>
      writableStreamCloseQueuedOrInFlight(stream),
    writeQueuedOrInFlight: <W>(stream: WritableStream<W>) =>
      writableStreamWriteQueuedOrInFlight(stream),
    // desiredSize <= 0 (the writer's ready promise is pending). Current only
    // while the stream is writable and no close is queued or in flight.
    hasBackpressure: <W>(stream: WritableStream<W>): boolean =>
      writableStreamBackpressureOf(stream),
    // The pipe's wake-up: called synchronously once a successful write has
    // completed and left the stream without backpressure, instead of
    // through the ready promise's reactions. One hook per stream (the pipe
    // holds the writer lock); undefined clears it.
    setReadyHook: <W>(
      stream: WritableStream<W>,
      hook: (() => void) | undefined
    ): void => setWritableStreamReadyHook(stream, hook),
    // An internal sink's wake-up for abort: called synchronously, once, by
    // the first abort requested on a stream that is not closed or errored,
    // right after the controller's signal fires and before the abort moves
    // the stream to erroring. It is passed the reason, which without
    // spec_compliant_streams has come through a KJ exception, as C++'s does.
    // undefined clears it.
    setAbortHook: <W>(
      stream: WritableStream<W>,
      hook: ((reason: unknown) => void) | undefined
    ): void => setWritableStreamAbortHook(stream, hook),
    // cpp-compat (ID-U4): an internal sink's notification that a pipe from
    // a native or internal source into the stream was aborted by its
    // signal, called before the pipe waits for its writes. C++ cancels the
    // write of its kj pump in the sink then. The
    // pipe passes the request of its writes, and the hook runs only while
    // the write in flight is the pipe's, not one a released writer left.
    setPipeAbortHook: <W>(
      stream: WritableStream<W>,
      hook: (() => void) | undefined
    ): void => setWritableStreamPipeAbortHook(stream, hook),
    callPipeAbortHook: <W>(
      stream: WritableStream<W>,
      request: WriteRequest
    ): void => callWritableStreamPipeAbortHook(stream, request),
    // A promise that fulfills once the last write queued or in flight has
    // settled, either way, if writer.write() made it. Writes settle in order,
    // so every write before it has settled too.
    lastWritePromise: <W>(stream: WritableStream<W>) =>
      getWritableStreamLastWritePromise(stream),
    // cpp-compat (PP-4): a pipe's notification, called synchronously, once,
    // when the stream's close completes, after the writer's closed promise
    // has resolved. undefined clears it.
    setCloseHook: <W>(
      stream: WritableStream<W>,
      hook: (() => void) | undefined
    ): void => setWritableStreamCloseHook(stream, hook),
    // A transform pair's notification, called synchronously with the
    // reason after the Node.js interop hook has errored this stream (the
    // only external error path that bypasses the sink). Fires at most once;
    // the stream drops it on reaching 'closed' or 'errored'. undefined
    // clears it.
    setInteropErrorHook: <W>(
      stream: WritableStream<W>,
      hook: ((reason: unknown) => void) | undefined
    ): void => setWritableStreamInteropErrorHook(stream, hook),
    // Records `readable` as the other half of the transform pair whose
    // writable side `stream` is: what is written to `stream` comes out of
    // `readable`. A pipe into `stream` reads it to find a cycle. Kept until
    // the stream reaches 'closed' or 'errored'.
    setPairedReadable: <W>(stream: WritableStream<W>, readable: object): void =>
      setWritableStreamPairedReadable(stream, readable),
    // The readable recorded by setPairedReadable, or undefined.
    getPairedReadable: <W>(stream: WritableStream<W>): object | undefined =>
      getWritableStreamPairedReadable(stream),
    // An internal sink's notification that the stream, erroring, has dropped
    // the writes still queued, which never reach the sink: a sink that
    // copies chunks as they are written drops its copies of them.
    setQueueDropHook: <W>(stream: WritableStream<W>, hook: () => void): void =>
      setWritableStreamQueueDropHook(stream, hook),
    // Marks `stream` as one that C++ implements as an internal stream: the
    // writable half of an identity, FixedLengthStream or compression stream.
    // (The constructor marks a native sink's stream itself.)
    markInternal: <W>(stream: WritableStream<W>): void =>
      setWritableStreamInternal(stream),
    // Sets the chunk check of an internal writable (see refuseInvalidChunk):
    // it throws for a chunk that C++'s internal writable throws for.
    setChunkCheck: <W>(
      stream: WritableStream<W>,
      check: (chunk: unknown) => void
    ): void => setWritableStreamChunkCheck(stream, check),
    // The stream's controller, for an internal sink built without a start()
    // to receive it from.
    controllerOf: <W>(stream: WritableStream<W>): object | undefined =>
      getWritableStreamController(stream),
    isInternal: <W>(stream: WritableStream<W>): boolean =>
      isWritableStreamInternal(stream),
    // Marks `stream` as the writable half of an identity or
    // FixedLengthStream (see pipeToInternal's ID-15 wall).
    markIdentitySink: <W>(stream: WritableStream<W>): void =>
      setWritableStreamIdentitySink(stream),
    isIdentitySink: <W>(stream: WritableStream<W>): boolean =>
      isWritableStreamIdentitySink(stream),
    // Whether a writer.write() issued NOW would be accepted (enqueued for a
    // sink step) rather than rejected by the state checks. The writer
    // machinery runs the strategy size() callback BEFORE those checks, so
    // sinks that snapshot chunks in size() (identity, compression) consult
    // this to skip copying for doomed writes - the FIFO stays aligned
    // because everything between size() and the checks is synchronous, so
    // the answer cannot change before the machinery re-asks.
    willAcceptWrite: <W>(stream: WritableStream<W>): boolean =>
      getWritableStreamState(stream) === 'writable' &&
      !writableStreamCloseQueuedOrInFlight(stream),
    // Whether a writer.write() issued NOW, if accepted, reaches the sink's
    // write() before it returns: the sink has started, and nothing is in
    // flight or queued ahead of it. Like willAcceptWrite, for size()
    // callbacks; the answer cannot change before the write is enqueued.
    sinkTakesWriteNow: <W>(stream: WritableStream<W>): boolean => {
      const controller = getWritableStreamController(stream);
      return (
        controller !== undefined &&
        controllerStartedOf(controller) &&
        controllerQueueIsEmpty(controller) &&
        !writableStreamHasOperationMarkedInFlight(stream)
      );
    },
    // Wraps a sink write() rejection so it rejects only ITS write request,
    // leaving the stream writable (the identity streams' invalid-chunk
    // contract - see NonFatalWriteRejection). The sink throws (or rejects
    // with) the wrapper; the write request rejects with `error`.
    nonFatalWriteRejection: (error: unknown): NonFatalWriteRejection =>
      new NonFatalWriteRejection(error),
    getWriterReadyPromise: <W>(writer: WritableStreamDefaultWriter<W>) =>
      getWriterReadyPromiseInternal(writer),
    getWriterClosedPromise: <W>(writer: WritableStreamDefaultWriter<W>) =>
      getWriterClosedPromiseInternal(writer),
  },

  // Part of the internal implementation. Do not re-export to user code
  cppExports,
};
