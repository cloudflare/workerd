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

import type { RuntimePrimordials } from '../runtime-primordials';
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

const {
  AbortController,
  AbortControllerAbort,
  AbortControllerSignalGet,
}: RuntimePrimordials = require('runtime-primordials');

const { isArrayBuffer, isArrayBufferView } = nativeOps('types');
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
const {
  isActualObject,
  kNullProtoObject,
  kEnumerable,
  toStringTagProperty,
  promiseResolvedWith,
  newHandledPending,
  newHandledRejected,
  slotPromise,
  slotRejectedPromise,
  resolveSlot,
  rejectSlot,
  requireObject,
  convertQueuingStrategy,
  extractHighWaterMark,
  extractSizeAlgorithm,
  convertUnderlyingSink,
  UnderlyingSinkRecord,
  isInternalRecord,
  requireStreamConstructors,
} = require('webstreams/common') as CommonHelpers;

const { markUncloneable } = require('serialization') as SerializationHelpers;

import type { ViewExtentHelpers } from './view-extent';
const { viewByteLength } =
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
) => number;
let controllerWrite: <W>(
  controller: WritableStreamDefaultController<W>,
  chunk: W,
  chunkSize: number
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

let writerEnsureReadyPromiseRejected: WriterOp<[error: unknown], void>;
let writerEnsureClosedPromiseRejected: WriterOp<[error: unknown], void>;
let writerResolveReadyPromise: WriterOp<[], void>;
let writerResetReadyPromise: WriterOp<[], void>;
let writerResolveClosedPromise: WriterOp<[], void>;
let getWriterStream: <W>(
  writer: WritableStreamDefaultWriter<W>
) => WritableStream<W> | undefined;
let writableStreamBackpressureOf: StreamOp<[], boolean>;
let setWritableStreamReadyHook: StreamOp<
  [hook: (() => void) | undefined],
  void
>;
let writableStreamCallReadyHook: StreamOp<[], void>;
let setWritableStreamAbortHook: StreamOp<
  [hook: (() => void) | undefined],
  void
>;
let setWritableStreamInteropErrorHook: StreamOp<
  [hook: ((reason: unknown) => void) | undefined],
  void
>;
let setWritableStreamPairedReadable: StreamOp<[readable: object], void>;
let getWritableStreamPairedReadable: StreamOp<[], object | undefined>;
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
  #backpressure: boolean = false;
  // A pipe's wake-up (internalsForPipe.setReadyHook).
  #readyHook: (() => void) | undefined;
  // An internal sink's wake-up on abort (internalsForPipe.setAbortHook).
  #abortHook?: (() => void) | undefined;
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
    setWritableStreamAbortHook = (stream, hook) => {
      stream.#abortHook = hook;
    };
    setWritableStreamInteropErrorHook = (stream, hook) => {
      stream.#interopErrorHook = hook;
    };
    setWritableStreamPairedReadable = (stream, readable) => {
      stream.#pairedReadable = readable;
    };
    getWritableStreamPairedReadable = (stream) => stream.#pairedReadable;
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
    // and never reach the sink.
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
      if (inFlight !== undefined) {
        stream.#inFlightWriteRequest = undefined;
        inFlight.reject(reason);
      }
      stream.#writeRequests.drain((request) => request.reject(reason));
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
        abortHook();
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
        reason: abortReason,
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
      if (writableStreamCloseQueuedOrInFlight(stream)) {
        return PromiseReject(new TypeError('Stream is already closing'));
      }
      const state = stream.#state;
      if (state === 'closed' || state === 'errored') {
        return PromiseReject(
          new TypeError('Cannot close a stream that is closed or errored')
        );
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
      const state = stream.#state;
      if (state === 'writable') {
        writableStreamStartErroring(stream, error);
        return;
      }
      // state is 'erroring'
      writableStreamFinishErroring(stream);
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
        writerEnsureReadyPromiseRejected(writer, reason);
      }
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
    markUncloneable(this);

    // WebIDL converts the arguments at the IDL layer, before the constructor
    // body runs: the sink is typed `object` (null and every other primitive
    // throw, nothing is read), the strategy is a QueuingStrategy dictionary.
    requireObject(underlyingSink, 'underlyingSink must be an object');
    const strategyDict = convertQueuingStrategy(strategy);

    // The body converts the sink to an UnderlyingSink dictionary before it
    // checks anything, so a bad callback beats an invalid type.
    const sinkDict = convertUnderlyingSink(underlyingSink);
    // As in C++, the flag gates the constructor after its arguments are
    // converted. The implementation's own streams are made from records,
    // and a C++ native sink makes a stream of the runtime's.
    if (
      !isInternalRecord(underlyingSink) &&
      !isNativeUnderlyingSink(underlyingSink)
    ) {
      requireStreamConstructors('WritableStream');
    }
    if (sinkDict.type !== undefined) {
      throw new RangeError('Invalid underlying sink type');
    }
    const sizeAlgorithm = extractSizeAlgorithm<W>(strategyDict);
    const highWaterMark = extractHighWaterMark(strategyDict, 1);

    // Native sink detection: the standard WritableStream machinery
    // drives the sink via start/write/close/abort as-is. The marker
    // exists for pipe dispatch and extraction only.
    if (isNativeUnderlyingSink(underlyingSink)) {
      this.#nativeSink = underlyingSink;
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
        throw new TypeError('Cannot abort a stream that is locked');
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
        throw new TypeError('Cannot close a stream that is locked');
      }
      return writableStreamCloseInternal(this);
    } catch (e) {
      return PromiseReject(e);
    }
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
// Whether the controller's queue holds nothing, writes or markers.
let controllerQueueIsEmpty: ControllerOp<[], boolean>;

// ---------------------------------------------------------------------------
// WritableStreamDefaultController

interface QueuedWrite<W> {
  value: W | typeof kCloseMarker | typeof kFlushMarker;
  size: number;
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
  #queueTotalSize: number = 0;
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

  static {
    assertIsWritableStreamDefaultController = function <W>(
      self: WritableStreamDefaultController<W>
    ): void {
      if (!isActualObject(self) || !(#stream in self))
        throw new TypeError('Illegal invocation');
    };
    controllerStartedOf = (controller) => controller.#started;

    controllerQueueIsEmpty = (controller) => controller.#queue.length === 0;

    controllerGetDesiredSize = (controller) => {
      return controller.#strategyHWM - controller.#queueTotalSize;
    };

    controllerSignalAbort = (controller, reason) => {
      const ac = controller.#abortController;
      if (ac !== undefined) {
        AbortControllerAbort(ac, reason);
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

    // WritableStreamDefaultControllerGetChunkSize (spec section 5.5.4)
    // Runs the strategy size algorithm; if it throws, errors the stream and
    // returns 1 (spec step 3).  Called BEFORE state checks / write-request
    // enqueue per WritableStreamDefaultWriterWrite step 4. The result is
    // validated only on enqueue (controllerWrite), so a write the state
    // checks reject never errors the stream with an invalid size.
    controllerGetChunkSize = <W>(
      controller: WritableStreamDefaultController<W>,
      chunk: W
    ): number => {
      const sizeAlgorithm = controller.#sizeAlgorithm;
      if (sizeAlgorithm === undefined) return 1;
      try {
        return +sizeAlgorithm(chunk);
      } catch (e) {
        controller.#errorIfNeeded(e);
        return 1;
      }
    };

    // WritableStreamDefaultControllerWrite (spec section 5.5.4)
    // Enqueues chunk with pre-computed chunkSize (from controllerGetChunkSize),
    // updates backpressure, and advances the queue.
    controllerWrite = <W>(
      controller: WritableStreamDefaultController<W>,
      chunk: W,
      chunkSize: number
    ) => {
      // EnqueueValueWithSize: an invalid size errors the stream, which
      // rejects the write request just added.
      if (NumberIsNaN(chunkSize) || chunkSize < 0 || chunkSize === Infinity) {
        controller.#errorIfNeeded(new RangeError('Invalid chunk size'));
        return;
      }
      controller.#queue.push({ value: chunk, size: chunkSize });
      controller.#queueTotalSize += chunkSize;
      const stream = controller.#stream;
      if (
        !writableStreamCloseQueuedOrInFlight(stream) &&
        getWritableStreamState(stream) === 'writable'
      ) {
        writableStreamUpdateBackpressure(
          stream,
          controllerGetDesiredSize(controller) <= 0
        );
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

    // Initial backpressure signal.
    writableStreamUpdateBackpressure(
      stream,
      controllerGetDesiredSize(this) <= 0
    );

    // --- Start (sync throw propagates out of the WritableStream ctor) ---
    const startResult: unknown =
      startFn === undefined
        ? undefined
        : FunctionPrototypeCall(startFn, underlyingSink, this);
    PromisePrototypeThen(
      promiseResolvedWith(startResult),
      () => {
        this.#started = true;
        this.#advanceQueueIfNeeded();
      },
      (e: unknown) => {
        this.#started = true;
        writableStreamDealWithRejection(this.#stream, e);
      }
    );
  }

  get signal(): AbortSignal {
    assertIsWritableStreamDefaultController(this);
    let ac = this.#abortController;
    if (ac === undefined) {
      ac = new AbortController();
      this.#abortController = ac;
      if (this.#signalAborted) {
        AbortControllerAbort(ac, this.#signalAbortReason);
        this.#signalAbortReason = undefined;
      }
    }
    return AbortControllerSignalGet(ac);
  }

  error(reason: unknown = undefined): void {
    assertIsWritableStreamDefaultController(this);
    this.#errorIfNeeded(reason);
  }

  #errorIfNeeded(error: unknown): void {
    if (getWritableStreamState(this.#stream) !== 'writable') return;
    // WritableStreamDefaultControllerError: clear algorithms, start erroring.
    // Note: the queue is NOT cleared here - it is cleared later during
    // WritableStreamFinishErroring (via controllerErrorSteps).
    this.#clearAlgorithms();
    writableStreamStartErroring(this.#stream, error);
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
    if (state === 'closed' || state === 'errored') return;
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
    // As in [[AbortSteps]], the algorithms are cleared after the close
    // algorithm returns: a write made from inside sink.close() consults
    // size() before it rejects.
    const promise = this.#callClose();
    this.#clearAlgorithms();
    PromisePrototypeThen(
      promise,
      () => {
        writableStreamFinishInFlightClose(stream);
      },
      (e: unknown) => {
        writableStreamFinishInFlightCloseWithError(stream, e);
      }
    );
  }

  #processWrite(chunk: W): void {
    const stream = this.#stream;
    writableStreamMarkFirstWriteRequestInFlight(stream);
    const promise = this.#callWrite(chunk);
    // A detach (detachWritableStream) closes the stream with this write in
    // flight, and has already rejected its request and dropped the queue:
    // the sink's settlement is then ignored. Nothing else closes a stream
    // while a write is in flight.
    PromisePrototypeThen(
      promise,
      () => {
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
        if (getWritableStreamState(stream) === 'writable') {
          this.#clearAlgorithms();
        }
        writableStreamFinishInFlightWriteWithError(stream, e);
      }
    );
  }

  // Settles the in-flight write request via `finish`, then does the
  // bookkeeping the stream needs regardless of how the request settled:
  // dequeue AFTER the write completes (spec ordering), refresh
  // backpressure, and advance the queue.
  #completeInFlightWrite(finish: () => void): void {
    const stream = this.#stream;
    finish();
    const state = getWritableStreamState(stream);
    const entry = this.#queue.shift() as QueuedWrite<W>;
    this.#queueTotalSize -= entry.size;
    if (this.#queueTotalSize < 0) this.#queueTotalSize = 0;
    if (!writableStreamCloseQueuedOrInFlight(stream) && state === 'writable') {
      writableStreamUpdateBackpressure(
        stream,
        controllerGetDesiredSize(this) <= 0
      );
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
  return new TypeError('This writer has been released');
}

let assertIsWritableStreamDefaultWriter: <W>(
  self: WritableStreamDefaultWriter<W>
) => void;

class WritableStreamDefaultWriter<
  W = unknown,
> implements WritableStreamDefaultWriterType<W> {
  #stream: WritableStream<W> | undefined;
  #readyPromise!: PromiseSlot;
  #closedPromise!: PromiseSlot;

  static {
    getWriterStream = (writer) => writer.#stream;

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

      // Step 5: Re-check writer.[[stream]] - size() may have called
      // releaseLock().
      if (writer.#stream !== stream) {
        return writeFailed(request, releasedWriterError());
      }

      // Steps 6-9: State checks (AFTER size ran).
      const state = getWritableStreamState(stream);
      if (state === 'errored') {
        return writeFailed(request, getWritableStreamStoredError(stream));
      }
      if (writableStreamCloseQueuedOrInFlight(stream) || state === 'closed') {
        return writeFailed(
          request,
          new TypeError('Cannot write to a stream that is closing or closed')
        );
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
      writerEnsureReadyPromiseRejected(writer, releaseError);
      writerEnsureClosedPromiseRejected(writer, releaseError);
      setWritableStreamWriter(stream, undefined);
      writer.#stream = undefined;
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
  }

  constructor(stream: WritableStream<W>) {
    markUncloneable(this);
    if (!isActualObject(stream)) {
      throw new TypeError('stream must be a WritableStream');
    }
    // The locked check doubles as the brand check: the private-field access
    // inside isWritableStreamLocked throws TypeError for non-WritableStream
    // objects.
    if (isWritableStreamLocked(stream)) {
      throw new TypeError('Cannot get a writer for a stream that is locked');
    }
    this.#stream = stream;
    setWritableStreamWriter(stream, this);

    const state = getWritableStreamState(stream);
    switch (state) {
      case 'writable': {
        this.#closedPromise = newHandledPending();
        if (
          !writableStreamCloseQueuedOrInFlight(stream) &&
          writableStreamBackpressureOf(stream)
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
      return slotPromise(this.#readyPromise);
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
    const state = getWritableStreamState(stream);
    if (state === 'errored' || state === 'erroring') return null;
    if (state === 'closed') return 0;
    const controller = getWritableStreamController(stream);
    return controller === undefined ? 0 : controllerGetDesiredSize(controller);
  }

  abort(reason: unknown = undefined): Promise<void> {
    try {
      assertIsWritableStreamDefaultWriter(this);
      return writerAbortInternal(this, reason);
    } catch (e) {
      return PromiseReject(e);
    }
  }

  close(): Promise<void> {
    try {
      assertIsWritableStreamDefaultWriter(this);
      return writerCloseInternal(this);
    } catch (e) {
      return PromiseReject(e);
    }
  }

  write(chunk: W = undefined as W): Promise<void> {
    try {
      assertIsWritableStreamDefaultWriter(this);
      return writerWriteInternal(this, chunk) as Promise<void>;
    } catch (e) {
      return PromiseReject(e);
    }
  }

  releaseLock(): void {
    assertIsWritableStreamDefaultWriter(this);
    writerReleaseInternal(this);
  }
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
// marker). The strategy policy lives here rather than in C++: with a
// highWaterMark the stream gets byte-based sizing (legacy parity, see
// byteSizeOf); without one the constructor's defaults apply (highWaterMark 1,
// chunk counting). That default is a deliberate, flag-guarded delta from the
// legacy controller, which does no backpressure accounting at all when no
// highWaterMark is configured (desiredSize pinned at 1, ready never pending);
// the spec-default strategy instead signals backpressure (desiredSize 0,
// ready pending) whenever a write is queued or in flight.
function createNativeWritableStream(
  sink: object,
  highWaterMark?: number
): WritableStream<unknown> {
  if (highWaterMark === undefined) {
    return new WritableStream(sink as UnderlyingSink<unknown>);
  }
  return new WritableStream(sink as UnderlyingSink<unknown>, {
    highWaterMark,
    size: byteSizeOf,
  });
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
    // the stream to erroring. undefined clears it.
    setAbortHook: <W>(
      stream: WritableStream<W>,
      hook: (() => void) | undefined
    ): void => setWritableStreamAbortHook(stream, hook),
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
