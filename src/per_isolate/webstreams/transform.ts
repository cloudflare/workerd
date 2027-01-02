'use strict';

// TransformStream and TransformStreamDefaultController (WHATWG Streams section 6).
//
// A TransformStream is a {readable, writable} pair: the writable side's sink
// runs the transformer over incoming chunks, which enqueue results onto the
// readable side. Backpressure flows from the readable side to the writable
// side through a change-promise that the sink's write algorithm awaits.
//
// The two inner streams are created with module-owned source/sink objects
// (safe to property-read), and all cross-controller operations dispatch
// through prototype methods CAPTURED at bootstrap - never through the
// user-patchable prototypes.

import type {
  PromiseWithResolvers as PromiseWithResolversType,
  QueuingStrategy,
  ReadableStream as ReadableStreamType,
  Transformer,
  TransformStreamDefaultController as TransformStreamDefaultControllerType,
  WritableStream as WritableStreamType,
} from './types';
import type { CommonHelpers, TransformerDict } from './common';
import type { SerializationHelpers } from '../serialization';
import type { Messages } from './messages';
import type { CompatFlags } from './compat';
import type { CppConversionHelpers } from './cpp-conversion';

const {
  ArrayPrototypePush,
  ObjectDefineProperties,
  ObjectGetOwnPropertyDescriptor,
  ObjectSetPrototypeOf,
  PromiseResolve,
  PromiseReject,
  PromiseWithResolvers,
  PromisePrototypeThen,
  RangeError,
  ReflectDeleteProperty,
  Symbol,
  SymbolToStringTag,
  TypeError,
  getProtoGetter,
  uncurryThis,
  FunctionPrototypeCall,
} = primordials;

const { markPromiseHandled } = nativeOps('util');
const { logWarningOnce } = nativeOps('warnings');

const {
  isActualObject,
  kNullProtoObject,
  kEnumerable,
  QueuingStrategyRecord,
  UnderlyingSinkRecord,
  UnderlyingSourceRecord,
  toStringTagProperty,
  legacyInstanceProperties,
  defineTransformSides,
  promiseResolvedWith,
  runStartAlgorithm,
  newHandledPending,
  requireObject,
  toDictionary,
  convertQueuingStrategy,
  convertTransformer,
  isInternalRecord,
  requireStreamConstructors,
} = require('webstreams/common') as CommonHelpers;

const { markUncloneable } = require('serialization') as SerializationHelpers;
const {
  transformReadableNotReadable,
  transformerNotStruct,
  transformWritableStrategyNotStruct,
  transformReadableStrategyNotStruct,
  transformerReadableTypeDefined,
  transformerWritableTypeDefined,
} = require('webstreams/messages') as Messages;
const {
  cppCompat,
  fixupTransformBackpressure,
  pedanticWpt,
  standardTransformConstructor,
} = require('webstreams/compat') as CompatFlags;
const { convertQueuingStrategyCpp, convertTransformerCpp } =
  require('webstreams/cpp-conversion') as CppConversionHelpers;

const kPrivateSymbol: symbol = Symbol('private');

function assertPrivateSymbol(symbol: symbol): void {
  if (symbol !== kPrivateSymbol) {
    throw new TypeError('Illegal constructor');
  }
}

// --- Inner stream classes + captured internal dispatch -------------------
// Capturing our own prototype methods at bootstrap time gives safe internal
// dispatch with zero refactoring of the inner classes.

const {
  ReadableStream,
  ReadableStreamDefaultController,
  internalsForTransform: readableInternals,
} = require('webstreams/readable');
const {
  WritableStream,
  WritableStreamDefaultController,
  internalsForPipe: writableInternals,
} = require('webstreams/writable');
// The legacy TransformStream (see makeIdentityFallback) takes over an
// identity stream's sides, typed here as the TransformStream's own.
const { IdentityTransformStream, identityReadableOf, identityWritableOf } =
  require('webstreams/identity') as {
    IdentityTransformStream: new () => object;
    identityReadableOf: <O>(stream: object) => ReadableStreamType<O>;
    identityWritableOf: <I>(stream: object) => WritableStreamType<I>;
  };

// C++'s warning for a worker without
// transformstream_enable_standard_constructor that passes the constructor
// any argument.
const kStandardConstructorWarning =
  'To use the new TransformStream() constructor with a custom transformer, ' +
  'enable the transformstream_enable_standard_constructor compatibility ' +
  'flag. Refer to the docs for more information: ' +
  'https://developers.cloudflare.com/workers/platform/compatibility-dates/' +
  '#compatibility-flags';

// Without transformstream_enable_standard_constructor, C++'s TransformStream
// constructor ignores its arguments, warning if there are any (`warn`), and
// makes an IdentityTransformStream, which it wraps as a TransformStream: what
// is written comes out as bytes, a string as its UTF-8 encoding, and no
// transformer runs. The TransformStream takes over the sides of the stream
// this returns (identityReadableOf, identityWritableOf), so it is no
// IdentityTransformStream either, and it has no controller: none of its own
// algorithms run.
function makeIdentityFallback(warn: boolean): object {
  if (warn) logWarningOnce(kStandardConstructorWarning);
  return new IdentityTransformStream();
}

const readableControllerEnqueue = uncurryThis(
  ReadableStreamDefaultController.prototype.enqueue
) as (controller: object, chunk: unknown) => void;
const readableControllerClose = uncurryThis(
  ReadableStreamDefaultController.prototype.close
) as (controller: object) => void;
const readableControllerError = uncurryThis(
  ReadableStreamDefaultController.prototype.error
) as (controller: object, reason: unknown) => void;
const readableControllerDesiredSizeGet = getProtoGetter<
  (controller: object) => number | null
>(ReadableStreamDefaultController.prototype, 'desiredSize');
const writableControllerError = uncurryThis(
  WritableStreamDefaultController.prototype.error
) as (controller: object, reason: unknown) => void;

interface TransformerAlgorithms<I> {
  transform: ((chunk: I) => Promise<void>) | undefined;
  flush: (() => Promise<void>) | undefined;
  cancel: ((reason: unknown) => Promise<void>) | undefined;
}

// SetUpTransformStreamDefaultControllerFromTransformer's algorithms. Built
// outside the TransformStream constructor so that `transformer` is captured
// only by these closures, not by the constructor's shared context (which
// every closure the constructor creates keeps alive): once ClearAlgorithms
// drops them, the transformer is collectable. cancel and flush settle the
// transformer's results in a new promise (promiseResolvedWith); that timing
// decides whether a same-turn error has reached the other side when they
// settle.
function makeTransformerAlgorithms<I, O>(
  transformer: Transformer<I, O>,
  controller: TransformStreamDefaultController<I, O>,
  transformFn: Transformer<I, O>['transform'],
  flushFn: Transformer<I, O>['flush'],
  cancelFn: Transformer<I, O>['cancel']
): TransformerAlgorithms<I> {
  let transform: TransformerAlgorithms<I>['transform'];
  if (transformFn !== undefined) {
    // Adopts the result (PromiseResolve) rather than settling a new
    // promise with it as cancel and flush do: on the per-chunk path
    // that would cost an allocation and a microtask or two per write.
    // A returned promise therefore settles the write earlier than in
    // the spec.
    transform = (chunk: I) => {
      try {
        return PromiseResolve(
          FunctionPrototypeCall(transformFn, transformer, chunk, controller)
        );
      } catch (e) {
        return PromiseReject(e);
      }
    };
  }
  let flush: TransformerAlgorithms<I>['flush'];
  if (flushFn !== undefined) {
    flush = () => {
      try {
        return promiseResolvedWith(
          FunctionPrototypeCall(flushFn, transformer, controller)
        );
      } catch (e) {
        return PromiseReject(e);
      }
    };
  }
  let cancel: TransformerAlgorithms<I>['cancel'];
  if (cancelFn !== undefined) {
    // cpp-compat (TF-16, TF-19): C++ adopts the hook's result.
    const settle = cppCompat ? PromiseResolve : promiseResolvedWith;
    cancel = (reason: unknown) => {
      try {
        return settle(FunctionPrototypeCall(cancelFn, transformer, reason));
      } catch (e) {
        return PromiseReject(e);
      }
    };
  }
  return { transform, flush, cancel };
}

// ---------------------------------------------------------------------------

let transformStreamEnqueue: <I, O>(
  stream: TransformStream<I, O>,
  chunk: O
) => void;
let transformStreamError: <I, O>(
  stream: TransformStream<I, O>,
  reason: unknown
) => void;
let transformStreamTerminate: <I, O>(stream: TransformStream<I, O>) => void;
let transformStreamDesiredSize: <I, O>(
  stream: TransformStream<I, O>
) => number | null;

let assertIsTransformStreamDefaultController: <I, O>(
  self: TransformStreamDefaultController<I, O>
) => void;

class TransformStreamDefaultController<
  I = unknown,
  O = unknown,
> implements TransformStreamDefaultControllerType<O> {
  #stream: TransformStream<I, O>;

  static {
    assertIsTransformStreamDefaultController = function <I, O>(
      self: TransformStreamDefaultController<I, O>
    ): void {
      if (!isActualObject(self) || !(#stream in self))
        throw new TypeError('Illegal invocation');
    };
  }

  constructor(privateSymbol: symbol, stream: TransformStream<I, O>) {
    markUncloneable(this);
    assertPrivateSymbol(privateSymbol);
    this.#stream = stream;
  }

  get desiredSize(): number | null {
    assertIsTransformStreamDefaultController(this);
    return transformStreamDesiredSize(this.#stream);
  }

  enqueue(chunk: O = undefined as O): void {
    assertIsTransformStreamDefaultController(this);
    transformStreamEnqueue(this.#stream, chunk);
  }

  error(reason: unknown = undefined): void {
    assertIsTransformStreamDefaultController(this);
    transformStreamError(this.#stream, reason);
  }

  terminate(): void {
    assertIsTransformStreamDefaultController(this);
    transformStreamTerminate(this.#stream);
  }
}

class TransformStream<I = unknown, O = unknown> {
  #readable: ReadableStreamType<O>;
  #writable: WritableStreamType<I>;
  // Undefined for ELIDED (zero-algorithm) transforms - no controller is
  // allocated when there are no transformer callbacks to receive it.
  // @ts-expect-error -- retained for debugging/future use
  #controller?: TransformStreamDefaultController<I, O> | undefined;
  // Recorded by the inner streams' start algorithms, which run while the
  // constructor builds the pair, before any user code can reach it.
  #readableController!: object;
  #writableController!: object;
  // Backpressure starts ON: the readable side must pull once before the
  // sink transforms the first chunk.
  #backpressure: boolean = true;
  #backpressureChange: PromiseWithResolversType<void>;
  // The transformer's algorithms (undefined when the transformer has
  // none, or once cleared; see makeTransformerAlgorithms), and the spec's
  // [[finishPromise]]: whichever of close, abort and cancel runs first
  // settles it, and the others return it.
  #transformAlgorithm: ((chunk: I) => Promise<void>) | undefined;
  #cancelAlgorithm: ((reason: unknown) => Promise<void>) | undefined;
  #flushAlgorithm: (() => Promise<void>) | undefined;
  #finishPromise: Promise<void> | undefined;
  // cpp-compat (TF-13, TF-15, TF-16, TF-19): C++'s controller lets go of
  // its readable in error(), in terminate() and when a cancel settles, and
  // of its writable whenever it errors it (#errorWritableAndUnblockWrite).
  // terminate() then leaves the readable alone, an abort does not read its
  // state, and a write released from backpressure skips its erroring check.
  #readableDropped: boolean = false;
  #writableDropped: boolean = false;

  static {
    transformStreamDesiredSize = (stream) =>
      readableControllerDesiredSizeGet(stream.#readableController);

    transformStreamEnqueue = <I, O>(
      stream: TransformStream<I, O>,
      chunk: O
    ) => {
      const readableController = stream.#readableController;
      // Spec TransformStreamDefaultControllerEnqueue step 4:
      // if ReadableStreamDefaultControllerCanCloseOrEnqueue is false
      // (close requested, or the readable no longer readable), throw a
      // TypeError.  The readable controller's own enqueue() makes the
      // same check, but its TypeError would land in the catch below,
      // which treats every error as size()'s and errors the writable.
      // cpp-compat (EN-7): C++'s text.
      if (!readableInternals.canCloseOrEnqueue(readableController)) {
        throw new TypeError(transformReadableNotReadable);
      }
      try {
        readableControllerEnqueue(readableController, chunk);
      } catch (e) {
        // size() threw - error the writable side and unblock backpressure.
        stream.#errorWritableAndUnblockWrite(e);
        // Spec step 5.2: throw stream.[[readable]].[[storedError]], not
        // the caught exception.  When size() calls controller.error(e1)
        // then throws e2, the storedError is e1 - the first error wins.
        // When size() closed the readable first (readable.cancel(),
        // terminate()), the readable has no stored error and this throws
        // undefined, as the spec and Node do.
        throw readableInternals.getStoredError(stream.#readable);
      }
      // cpp-compat (TF-20): the readable's enqueue() returns when size()
      // fails, having errored the readable, and C++ returns too. But C++
      // then leaves the writable as it was, so writer.closed never
      // settles; error it with the readable's error instead.
      if (
        cppCompat &&
        readableInternals.getState(stream.#readable) === 'errored'
      ) {
        stream.#errorWritableAndUnblockWrite(
          readableInternals.getStoredError(stream.#readable)
        );
        return;
      }
      // Mirror the readable side's backpressure state.
      //
      // cpp-compat: without fixup-transform-stream-backpressure, C++ never
      // sets it here, so writes past a full readable queue complete at once.
      if (cppCompat && !fixupTransformBackpressure) return;
      const desiredSize = readableControllerDesiredSizeGet(readableController);
      const backpressure = desiredSize !== null && desiredSize <= 0;
      if (backpressure !== stream.#backpressure) {
        stream.#setBackpressure(backpressure);
      }
    };

    transformStreamError = <I, O>(
      stream: TransformStream<I, O>,
      reason: unknown
    ) => {
      readableControllerError(stream.#readableController, reason);
      if (cppCompat) stream.#readableDropped = true;
      stream.#errorWritableAndUnblockWrite(reason);
    };

    transformStreamTerminate = <I, O>(stream: TransformStream<I, O>) => {
      if (!cppCompat) {
        stream.#closeReadable();
      } else if (!stream.#readableDropped) {
        // cpp-compat (TF-13, TF-16): C++ closes a readable it still holds,
        // throwing if the readable can no longer close.
        readableControllerClose(stream.#readableController);
        stream.#readableDropped = true;
      }
      stream.#errorWritableAndUnblockWrite(
        new TypeError('The transform stream has been terminated')
      );
    };
  }

  #setBackpressure(backpressure: boolean): void {
    // Resolve the previous change promise and mint a fresh one - anyone
    // awaiting the old promise (the sink's write algorithm) proceeds.
    this.#backpressureChange.resolve();
    this.#backpressureChange = newHandledPending();
    this.#backpressure = backpressure;
  }

  // Spec: TransformStreamDefaultControllerClearAlgorithms.
  #clearAlgorithms(): void {
    this.#transformAlgorithm = undefined;
    this.#cancelAlgorithm = undefined;
    this.#flushAlgorithm = undefined;
  }

  // Spec: ReadableStreamDefaultControllerClose, which returns at once when
  // the readable can no longer close or enqueue (close requested, closed or
  // errored); the captured close() throws then.
  #closeReadable(): void {
    const readableController = this.#readableController;
    if (readableInternals.canCloseOrEnqueue(readableController)) {
      readableControllerClose(readableController);
    }
  }

  // Spec: TransformStreamDefaultSinkCloseAlgorithm ('close'),
  // TransformStreamDefaultSinkAbortAlgorithm ('abort') and
  // TransformStreamDefaultSourceCancelAlgorithm ('cancel'). They differ in
  // the algorithm they run, flush or cancel, and in the half they end: the
  // sink's close and abort end the readable, the source's cancel the
  // writable. Whichever runs first sets the finish promise before its
  // algorithm runs, so one started from inside flush() or cancel() returns
  // it, as does any started later. The ended half's state is read when the
  // algorithm settles (step 7.1.1): an abort, a terminate() or an error that
  // reached it by then rejects the finish with its stored error.
  #finish(kind: 'close' | 'abort' | 'cancel', reason?: unknown): Promise<void> {
    // cpp-compat (TF-30): without pedantic_wpt, C++ shares the promise only
    // of an earlier abort or cancel, and only with an abort.
    const sharesAll = !cppCompat || pedanticWpt;
    if (this.#finishPromise !== undefined && (sharesAll || kind === 'abort')) {
      return this.#finishPromise;
    }
    const { promise, resolve, reject } =
      PromiseWithResolvers() as PromiseWithResolversType<void>;
    const algorithm: ((reason: unknown) => Promise<void>) | undefined =
      kind === 'close' ? this.#flushAlgorithm : this.#cancelAlgorithm;
    if (!sharesAll) {
      this.#finishAsCpp(kind, reason, algorithm, resolve, reject);
      if (kind !== 'close') this.#finishPromise = promise;
      return promise;
    }
    this.#finishPromise = promise;
    if (cppCompat) {
      this.#finishAsCpp(kind, reason, algorithm, resolve, reject);
      return promise;
    }
    const result =
      algorithm !== undefined ? algorithm(reason) : PromiseResolve();
    this.#clearAlgorithms();
    const endsWritable = kind === 'cancel';
    const internals = endsWritable ? writableInternals : readableInternals;
    const ended = endsWritable ? this.#writable : this.#readable;
    const errorEnded = endsWritable
      ? (e: unknown): void => {
          this.#errorWritableAndUnblockWrite(e);
        }
      : (e: unknown): void => {
          readableControllerError(this.#readableController, e);
        };
    markPromiseHandled(
      PromisePrototypeThen(
        result,
        () => {
          if (internals.getState(ended) === 'errored') {
            reject(internals.getStoredError(ended));
            return;
          }
          if (kind === 'close') {
            this.#closeReadable();
          } else {
            errorEnded(reason);
          }
          resolve();
        },
        (r: unknown) => {
          errorEnded(r);
          reject(r);
        }
      )
    );
    return promise;
  }

  // cpp-compat (TF-3, TF-10, TF-11, TF-13, TF-16, TF-19): C++'s
  // non-pedantic close, abort and cancel. Without a flush or cancel hook,
  // the steps run inside the call and the finish fulfills, whatever they
  // find. A hook's result is adopted, and the algorithms stay until the
  // writable is errored or a close settles.
  #finishAsCpp(
    kind: 'close' | 'abort' | 'cancel',
    reason: unknown,
    algorithm: ((reason: unknown) => Promise<void>) | undefined,
    resolve: () => void,
    reject: (reason: unknown) => void
  ): void {
    if (algorithm === undefined) {
      this.#finishedAsCpp(kind, reason);
      resolve();
      return;
    }
    markPromiseHandled(
      PromisePrototypeThen(
        algorithm(reason),
        () => {
          if (this.#finishedAsCpp(kind, reason)) {
            resolve();
          } else {
            reject(readableInternals.getStoredError(this.#readable));
          }
        },
        (e: unknown) => {
          if (kind === 'cancel') {
            this.#readableDropped = true;
            this.#errorWritableAndUnblockWrite(e);
          } else {
            transformStreamError(this, e);
          }
          reject(e);
        }
      )
    );
  }

  // The steps of a C++ finish whose hook, if any, fulfilled (see
  // #finishAsCpp). A cancel errors the writable and reads no state; an
  // abort errors both sides, unless it finds the readable errored, when it
  // rejects with that error instead (answers false); a close closes the
  // readable if it can.
  #finishedAsCpp(kind: 'close' | 'abort' | 'cancel', reason: unknown): boolean {
    if (kind === 'cancel') {
      this.#readableDropped = true;
      this.#errorWritableAndUnblockWrite(reason);
    } else if (kind === 'abort') {
      if (
        !this.#readableDropped &&
        readableInternals.getState(this.#readable) === 'errored'
      ) {
        return false;
      }
      transformStreamError(this, reason);
    } else {
      this.#closeReadable();
      this.#clearAlgorithms();
    }
    return true;
  }

  #errorWritableAndUnblockWrite(reason: unknown): void {
    // Spec: TransformStreamErrorWritableAndUnblockWrite step 1 -
    // TransformStreamDefaultControllerClearAlgorithms.  Prevents a
    // later readable.cancel() from invoking the transformer's cancel
    // callback after the stream has already errored/terminated.
    this.#clearAlgorithms();
    if (cppCompat && !pedanticWpt) {
      // cpp-compat (TF-29): what is written already still completes.
      writableInternals.errorAndDrain(this.#writable, reason);
    } else {
      writableControllerError(this.#writableController, reason);
    }
    if (cppCompat) this.#writableDropped = true;
    if (this.#backpressure) {
      this.#setBackpressure(false);
    }
  }

  // A write released from backpressure rejects with the writable's stored
  // error if the writable has errored meanwhile. cpp-compat (TF-15,
  // TF-19): C++ checks only a writable it still holds, and only for
  // erroring.
  #rejectReleasedWriteIfErrored(): void {
    const state = writableInternals.getState(this.#writable);
    const errored = cppCompat
      ? !this.#writableDropped && state === 'erroring'
      : state === 'erroring' || state === 'errored';
    if (errored) throw writableInternals.getStoredError(this.#writable);
  }

  constructor(
    transformer: Transformer<I, O> = kNullProtoObject as Transformer<I, O>,
    writableStrategy: QueuingStrategy<I> = kNullProtoObject as QueuingStrategy<I>,
    readableStrategy: QueuingStrategy<O> = kNullProtoObject as QueuingStrategy<O>
  ) {
    markUncloneable(this);
    // The implementation's own transforms are made from records. Whether
    // an argument was given counts null, before a conversion makes it an
    // empty dictionary.
    const internal = isInternalRecord(transformer);
    const readableStrategyGiven = readableStrategy !== kNullProtoObject;
    const anyGiven =
      transformer !== kNullProtoObject ||
      writableStrategy !== kNullProtoObject ||
      readableStrategyGiven;
    let transformerDict: TransformerDict<I, O>;
    let writableStrategyDict: ReturnType<typeof convertQueuingStrategy>;
    let readableStrategyDict: ReturnType<typeof convertQueuingStrategy>;
    if (cppCompat && !internal) {
      // cpp-compat (TF-6, TF-9, TF-24, TF-25, TF-27): jsg converts the
      // transformer as an optional struct, so null is an empty one, in
      // C++'s member order, then each strategy, the writable's first,
      // whose highWaterMark converts as a uint64.
      transformer = toDictionary(
        transformer,
        transformerNotStruct
      ) as Transformer<I, O>;
      transformerDict = convertTransformerCpp<I, O>(transformer);
      writableStrategyDict = convertQueuingStrategyCpp(
        writableStrategy,
        transformWritableStrategyNotStruct
      );
      readableStrategyDict = convertQueuingStrategyCpp(
        readableStrategy,
        transformReadableStrategyNotStruct
      );
    } else {
      // WebIDL converts the arguments at the IDL layer, before the
      // constructor body runs: the transformer is typed `object` (null and
      // every other primitive throw, nothing is read), and each strategy
      // is a QueuingStrategy dictionary, the writable's first.
      requireObject(transformer, 'transformer must be an object');
      writableStrategyDict = convertQueuingStrategy(writableStrategy);
      readableStrategyDict = convertQueuingStrategy(readableStrategy);
      // The body converts the transformer to a Transformer dictionary
      // before it checks anything, so a bad callback beats readableType
      // and writableType.
      transformerDict = convertTransformer(transformer);
    }
    const {
      cancel: cancelFn,
      expectedLength,
      flush: flushFn,
      readableType,
      start: startFn,
      transform: transformFn,
      writableType,
    } = transformerDict;
    this.#backpressureChange = newHandledPending();

    // The flags select C++'s constructor once the arguments have converted.
    // The implementation's own transforms are always standard.
    if (!internal) {
      if (!standardTransformConstructor) {
        const identity = makeIdentityFallback(anyGiven);
        this.#readable = identityReadableOf<O>(identity);
        this.#writable = identityWritableOf<I>(identity);
        if (legacyInstanceProperties) {
          defineTransformSides(this, this.#readable, this.#writable);
        }
        return;
      }
      // C++'s standard TransformStream builds its readable through the
      // ReadableStream constructor, which streams_enable_constructors gates.
      requireStreamConstructors('ReadableStream');
    }

    // cpp-compat (TF-5): C++ throws a TypeError.
    if (readableType !== undefined) {
      throw cppCompat
        ? new TypeError(transformerReadableTypeDefined)
        : new RangeError(transformerReadableTypeDefined);
    }
    if (writableType !== undefined) {
      throw cppCompat
        ? new TypeError(transformerWritableTypeDefined)
        : new RangeError(transformerWritableTypeDefined);
    }

    // Both inner streams' start algorithms return THIS promise, so
    // neither side processes anything until transformer.start()
    // settles.
    const startHolder =
      PromiseWithResolvers() as PromiseWithResolversType<void>;
    const startPromise = startHolder.promise;

    // --- ELISION CHECK ---
    // A transformer with ZERO algorithms (no transform/flush/start/cancel)
    // is semantically equivalent to no transformer: every write enqueues
    // the chunk unchanged into the readable queue. The elided path skips
    // controller allocation and per-write algorithm wrappers while
    // preserving the spec-observable backpressure handshake
    // (writer.desiredSize, writer.ready, write-settlement timing) and the
    // close/abort/cancel coordination. An empty transformer {} is
    // equivalent to undefined.
    const isElided =
      cancelFn === undefined &&
      flushFn === undefined &&
      startFn === undefined &&
      transformFn === undefined;

    let controller: TransformStreamDefaultController<I, O> | undefined;
    let sinkWrite: (chunk: I) => Promise<void>;
    if (isElided) {
      // ---- ELIDED PATH ----
      // No controller and no algorithm wrappers.

      sinkWrite = async (chunk: I): Promise<void> => {
        if (this.#backpressure) {
          await this.#backpressureChange.promise;
          this.#rejectReleasedWriteIfErrored();
        }
        // With the finish promise set, a readable.cancel() started before
        // this write reached the sink; close and abort wait for this
        // write. The cancel errors the writable when it settles, so
        // reject as the standard path's cleared-algorithms check does.
        // cpp-compat (TF-19): C++ enqueues the chunk, into a readable that
        // the cancel has closed.
        const finishPromise = this.#finishPromise;
        if (!cppCompat && finishPromise !== undefined) {
          await PromisePrototypeThen(finishPromise, undefined, () => {});
          throw writableInternals.getStoredError(this.#writable);
        }
        // Enqueue as the default transform algorithm does: a throwing
        // size() then settles the write as on the standard path.
        transformStreamEnqueue(this, chunk as unknown as O);
      };
    } else {
      // ---- STANDARD PATH (transformer has algorithms) ----

      controller = new TransformStreamDefaultController<I, O>(
        kPrivateSymbol,
        this
      );
      this.#controller = controller;

      const algorithms = makeTransformerAlgorithms(
        transformer,
        controller,
        transformFn,
        flushFn,
        cancelFn
      );
      // No transform hook: enqueue the chunk unchanged (spec step 2's
      // default transformAlgorithm).
      this.#transformAlgorithm =
        algorithms.transform ??
        ((chunk: I) => {
          try {
            transformStreamEnqueue(this, chunk as unknown as O);
            return PromiseResolve();
          } catch (e) {
            return PromiseReject(e);
          }
        });
      this.#flushAlgorithm = algorithms.flush;
      this.#cancelAlgorithm = algorithms.cancel;

      sinkWrite = async (chunk: I): Promise<void> => {
        if (this.#backpressure) {
          await this.#backpressureChange.promise;
          this.#rejectReleasedWriteIfErrored();
        }
        // Cleared algorithms: a write that reached the sink after
        // readable.cancel() cleared them, before the cancel settles and
        // errors the writable (or after controller.error(), terminate() or
        // a size() error, which error it at once). The spec leaves this
        // undefined. The chunk is not transformed, and the write rejects
        // with the writable's stored error once the finish promise has
        // settled; every settlement of the cancel's errors the writable
        // first. (Node fulfills the write, dropping the chunk; C++ rejects
        // it with a TypeError.)
        const transformAlgorithm = this.#transformAlgorithm;
        if (transformAlgorithm === undefined) {
          if (cppCompat) {
            // cpp-compat (TF-15, TF-19): C++ passes the chunk on as a
            // transformer without transform() does, into a readable that is
            // no longer readable, so the write rejects with enqueue()'s
            // TypeError.
            transformStreamEnqueue(this, chunk as unknown as O);
            return;
          }
          const finishPromise = this.#finishPromise;
          if (finishPromise !== undefined) {
            await PromisePrototypeThen(finishPromise, undefined, () => {});
          }
          throw writableInternals.getStoredError(this.#writable);
        }
        // Spec TransformStreamDefaultControllerPerformTransform: a
        // rejection from the transform algorithm errors BOTH sides
        // (TransformStreamError), then rethrows to reject the write.
        return PromisePrototypeThen(
          transformAlgorithm(chunk),
          undefined,
          (e: unknown) => {
            transformStreamError(this, e);
            throw e;
          }
        ) as Promise<void>;
      };
    }

    // --- The inner streams (both paths) ---
    const makeWritable = (): WritableStreamType<I> =>
      new WritableStream(
        new UnderlyingSinkRecord<I>(
          (reason: unknown) => this.#finish('abort', reason), // abort
          () => this.#finish('close'), // close
          (c: object) => {
            this.#writableController = c;
            return startPromise;
          }, // start
          undefined, // type
          sinkWrite // write
        ),
        // Converted already: the inner stream reads its own data properties,
        // and its default highWaterMark (1) is the TransformStream's.
        writableStrategyDict as QueuingStrategy<I>
      );

    const sourcePull = (): Promise<void> => {
      this.#setBackpressure(false);
      return this.#backpressureChange.promise;
    };
    const makeReadable = (): ReadableStreamType<O> =>
      new ReadableStream(
        new UnderlyingSourceRecord<O>(
          undefined, // autoAllocateChunkSize
          (reason: unknown) => this.#finish('cancel', reason), // cancel
          // Non-standard workerd extension: the TOTAL bytes the readable
          // side will produce (undefined = unknown), from which the C++
          // bridge derives a Content-Length for bodies built from this
          // transform.
          expectedLength, // expectedLength
          sourcePull, // pull
          (c: object) => {
            this.#readableController = c;
            return startPromise;
          }, // start
          undefined // type
        ),
        new QueuingStrategyRecord(
          // The TransformStream default, where the ReadableStream's is 1.
          // cpp-compat (TF-26): C++ applies it only when the readable
          // strategy is omitted, so a given one without a highWaterMark
          // takes the ReadableStream's.
          readableStrategyDict.highWaterMark ??
            (cppCompat && !internal && readableStrategyGiven ? 1 : 0), // highWaterMark
          readableStrategyDict.size // size
        )
      );
    if (cppCompat) {
      // cpp-compat (TF-17): C++ makes the readable first, so its start
      // reaction runs first, and its first pull lifts the backpressure
      // before the writable's start lets a queued write reach transform().
      this.#readable = makeReadable();
      this.#writable = makeWritable();
    } else {
      this.#writable = makeWritable();
      this.#readable = makeReadable();
    }
    if (legacyInstanceProperties) {
      defineTransformSides(this, this.#readable, this.#writable);
    }

    // What is written comes out of the readable, which a pipe's cycle check
    // follows. Recorded before the transformer starts: a start() that errors
    // the pair drops it again.
    writableInternals.setPairedReadable(this.#writable, this.#readable);

    // --- Start the transformer (the elided path has none to start) ---
    if (controller === undefined) {
      startHolder.resolve();
    } else if (cppCompat) {
      // cpp-compat (TF-1, TF-17): C++ settles the pair's start promise in
      // one reaction to start()'s result (see runStartAlgorithm), so a
      // synchronous throw errors both halves rather than escaping.
      const starting = runStartAlgorithm(startFn, transformer, controller);
      if (starting === undefined) {
        startHolder.resolve();
      } else {
        PromisePrototypeThen(
          starting,
          () => {
            startHolder.resolve();
          },
          (e: unknown) => {
            startHolder.reject(e);
          }
        );
      }
    } else {
      const startResult: unknown =
        startFn === undefined
          ? undefined
          : FunctionPrototypeCall(startFn, transformer, controller);
      startHolder.resolve(startResult as void | PromiseLike<void>);
    }

    // The Node.js interop hook errors one half without running the sink's
    // abort or the source's cancel; error the pair as controller.error()
    // would (TransformStreamError).
    const errorPair = (reason: unknown): void => {
      transformStreamError(this, reason);
    };
    writableInternals.setInteropErrorHook(this.#writable, errorPair);
    readableInternals.setInteropErrorHook(this.#readable, errorPair);
  }

  get readable(): ReadableStreamType<O> {
    if (isActualObject(this) && #readable in this) return this.#readable;
    return derivedTransformSide(this, 'readable') as ReadableStreamType<O>;
  }

  get writable(): WritableStreamType<I> {
    if (isActualObject(this) && #writable in this) return this.#writable;
    return derivedTransformSide(this, 'writable') as WritableStreamType<I>;
  }
}

// cpp-compat (ID-4, ID-5, CP-5, EN-2, EN-3): the internal transform classes
// given C++'s TransformStream-derived shape (see inheritTransformStream),
// each with its brand check and its own readable and writable getters.
type DerivedTransform = {
  is: (value: unknown) => boolean;
  readable: () => unknown;
  writable: () => unknown;
};
const kDerivedTransforms: DerivedTransform[] = [];

// TransformStream's getters for a receiver that is not a TransformStream:
// an instance of a class in kDerivedTransforms answers through that class's
// getter, and anything else is an illegal receiver.
function derivedTransformSide(
  self: unknown,
  side: 'readable' | 'writable'
): unknown {
  for (let i = 0; i < kDerivedTransforms.length; i++) {
    const derived = kDerivedTransforms[i] as DerivedTransform;
    if (derived.is(self)) return FunctionPrototypeCall(derived[side], self);
  }
  throw new TypeError('Illegal invocation');
}

// cpp-compat (ID-4, ID-5, CP-5, EN-2, EN-3): C++ derives the internal
// transform classes from TransformStream, so their instances take readable
// and writable from TransformStream.prototype. This gives `Ctor` that shape:
// its prototype inherits TransformStream's, and its own getters move behind
// TransformStream's, which use them for an instance of the class (`is`).
// The constructor itself does not inherit TransformStream, as in C++: V8's
// FunctionTemplate::Inherit links only the prototypes. The instances are
// unchanged. Called once per class, at flag time (streams.ts).
function inheritTransformStream(
  Ctor: abstract new (...args: never[]) => object,
  is: (value: unknown) => boolean
): void {
  const proto = Ctor.prototype as object;
  const readable = ObjectGetOwnPropertyDescriptor(proto, 'readable')?.get;
  const writable = ObjectGetOwnPropertyDescriptor(proto, 'writable')?.get;
  if (readable === undefined || writable === undefined) {
    throw new TypeError('The class has no readable and writable getters');
  }
  ReflectDeleteProperty(proto, 'readable');
  ReflectDeleteProperty(proto, 'writable');
  ObjectSetPrototypeOf(proto, TransformStream.prototype);
  ArrayPrototypePush(kDerivedTransforms, { is, readable, writable });
}

ObjectDefineProperties(TransformStream, {
  __proto__: kNullProtoObject,
  length: { __proto__: kNullProtoObject, value: 0 },
});
ObjectDefineProperties(TransformStreamDefaultController, {
  __proto__: kNullProtoObject,
  length: { __proto__: kNullProtoObject, value: 0 },
});
ObjectDefineProperties(TransformStream.prototype, {
  __proto__: kNullProtoObject,
  readable: kEnumerable,
  writable: kEnumerable,
  [SymbolToStringTag]: toStringTagProperty('TransformStream'),
});
ObjectDefineProperties(TransformStreamDefaultController.prototype, {
  __proto__: kNullProtoObject,
  desiredSize: kEnumerable,
  enqueue: kEnumerable,
  error: kEnumerable,
  terminate: kEnumerable,
  [SymbolToStringTag]: toStringTagProperty('TransformStreamDefaultController'),
});

module.exports = {
  TransformStream,
  TransformStreamDefaultController,
  inheritTransformStream,
};
