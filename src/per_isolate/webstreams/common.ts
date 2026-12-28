'use strict';

// Helpers shared by the webstreams modules, which also exports those of
// records. Requires only records, compat and messages, which requires only
// compat.

import type {
  PromiseWithResolvers as PromiseWithResolversType,
  QueuingStrategy,
  Transformer,
  UnderlyingSink,
  UnderlyingSource,
} from './types';

const {
  BigInt,
  Error,
  ErrorCaptureStackTrace,
  NumberIsFinite,
  NumberIsNaN,
  ObjectDefineProperty,
  ObjectFreeze,
  ObjectGetOwnPropertyDescriptor,
  ObjectGetPrototypeOf,
  PromiseReject,
  PromiseWithResolvers,
  EvalError,
  RangeError,
  ReferenceError,
  SyntaxError,
  TypeError,
  URIError,
  FunctionPrototypeCall,
} = primordials;

const { isPromise } = nativeOps('types');
const { markPromiseHandled } = nativeOps('util');
const { tunnelStreamReason: tunnelStreamReasonOp } = nativeOps('streams');

import type { RecordHelpers } from './records';
const { kNullProtoObject, nullPrototypeRecord } =
  require('webstreams/records') as RecordHelpers;

import type { CompatFlags } from './compat';
const { cppCompat, gettersSettersOnPrototype, streamsEnableConstructors } =
  require('webstreams/compat') as CompatFlags;

import type { Messages } from './messages';
const { invalidReadableStreamType, strategySizeNotFunction } =
  require('webstreams/messages') as Messages;

function isActualObject(value: unknown): value is object {
  return value != null && typeof value === 'object';
}

const kEnumerable: PropertyDescriptor = ObjectFreeze({
  __proto__: kNullProtoObject,
  enumerable: true,
});

// WebIDL "a promise resolved with" a value: a new promise resolved with it.
// For a promise or thenable, its reactions run one microtask after the
// value's (two if the value settles before the resolution job subscribes
// to it), where PromiseResolve adopts a native promise as is. The readable
// and writable controllers settle their start() results this way, as the
// transformer's cancel and flush are (transform.ts); that timing is
// observable, as in WPT transform-streams/cancel.any.js.
function promiseResolvedWith(value: unknown): Promise<void> {
  const { promise, resolve } =
    PromiseWithResolvers() as PromiseWithResolversType<void>;
  resolve(value as void);
  return promise;
}

// Calls a source's or sink's start(), if it has one, and returns the
// promise that the stream starts on. Per spec, a synchronous throw escapes
// the constructor, and the stream settles a new promise with the result.
//
// cpp-compat (RS-6, RS-23, RB-4, RB-33, RB-U1, WS-5, WS-7, WS-14): C++
// calls start() through maybeRunAlgorithm. Without a start(), that starts
// the stream at once, and this returns undefined. A synchronous throw
// becomes a rejection. C++ converts the result to a jsg::Promise, which
// adopts a native promise as is, so the stream's reaction to it runs
// before any chained on it later.
function runStartAlgorithm(
  start: Function | undefined,
  receiver: unknown,
  controller: unknown
): Promise<unknown> | undefined {
  if (!cppCompat) {
    return promiseResolvedWith(
      start === undefined
        ? undefined
        : FunctionPrototypeCall(start, receiver, controller)
    );
  }
  if (start === undefined) return undefined;
  let result: unknown;
  try {
    result = FunctionPrototypeCall(start, receiver, controller);
  } catch (e) {
    return PromiseReject(e);
  }
  return isPromise(result) ? result : promiseResolvedWith(result);
}

// A promise slot (a writer's ready and closed promises, a reader's closed
// promise) holds a still-pending resolvers record, or the settled promise
// it became. The two are told apart with the native isPromise: a
// duck-typed `typeof slot.resolve` would read Object.prototype on the
// promise.
export type PromiseSlot = Promise<void> | PromiseWithResolversType<void>;

// A new resolvers record whose promise is marked handled, so nothing need
// ever look at its rejection. A slot starts pending as one.
function newHandledPending(): PromiseWithResolversType<void> {
  const pending = PromiseWithResolvers() as PromiseWithResolversType<void>;
  markPromiseHandled(pending.promise);
  return pending;
}

// A promise rejected with error, marked handled before it rejects: a
// promise from PromiseReject would be reported as unhandled first.
function newHandledRejected(error: unknown): Promise<void> {
  const pending = newHandledPending();
  pending.reject(error);
  return pending.promise;
}

// A slot is settled in two steps: its field takes the promise the slot
// settles to (slotPromise, or slotRejectedPromise), and then
// resolveSlot() or rejectSlot() settles the old value. Settling can run
// user code (a warning about a promise settled from another request runs
// a patched Error.prototype.name setter), which must find the field
// already settled, and whose replacement of it, by releasing the reader
// or writer, must not be overwritten afterward.
function slotPromise(slot: PromiseSlot): Promise<void> {
  return isPromise(slot) ? slot : slot.promise;
}

// The promise a slot holds once rejected with error: a pending slot's own,
// or, for a settled slot, a new handled promise rejected with error, as
// the spec's writer EnsureReadyPromiseRejected and
// EnsureClosedPromiseRejected make.
function slotRejectedPromise(slot: PromiseSlot, error: unknown): Promise<void> {
  return isPromise(slot) ? newHandledRejected(error) : slot.promise;
}

// Settles a pending slot's promise; a settled slot is left as it is.
function resolveSlot(slot: PromiseSlot): void {
  if (!isPromise(slot)) slot.resolve();
}

function rejectSlot(slot: PromiseSlot, error: unknown): void {
  if (!isPromise(slot)) slot.reject(error);
}

// What releasing an internal reader or writer, one that no code outside
// this implementation can reach, rejects its promises with: the reader
// of an async iterator or of a pipe, and the writer of a pipe. Nothing
// observes those rejections (the iterator has no read pending at release,
// and the pipe has begun shutting down, so it ignores them), so one error
// serves every release, sparing the stack trace that a new error
// captures.
const kInternalReleaseError = new TypeError(
  'This internal reader or writer has been released'
);

function toStringTagProperty(tag: string): PropertyDescriptor {
  return {
    __proto__: kNullProtoObject,
    value: tag,
    writable: false,
    enumerable: false,
    configurable: true,
  } as PropertyDescriptor;
}

// cpp-compat: without workers_api_getters_setters_on_prototype, JSG makes
// each attribute a stream class registers with
// JSG_READONLY_INSTANCE_PROPERTY an own property of every instance, not an
// accessor of the prototype: enumerable, configurable and read-only. The
// classes then define those properties on every instance they construct,
// and streams.ts removes the prototype accessors, once every module has
// captured the getters it uses. V8 lists such properties in the reverse of
// the order JSG registers them, which the classes follow.
const legacyInstanceProperties = cppCompat && !gettersSettersOnPrototype;

// The descriptors that define the accessors `names` of `proto` on an
// instance, as own enumerable accessors, in the order given. They are for
// an attribute whose value changes: JSG's property is a data property
// whose getter runs on every read, which no JavaScript property can be.
// Called once, as the module loads, before streams.ts removes the
// accessors.
function instanceAccessors(
  proto: object,
  names: readonly string[]
): PropertyDescriptorMap {
  const descriptors = { __proto__: null } as unknown as PropertyDescriptorMap;
  for (let i = 0; i < names.length; i++) {
    const name = names[i] as string;
    const get = ObjectGetOwnPropertyDescriptor(proto, name)?.get;
    if (get === undefined) {
      throw new TypeError(`The prototype has no ${name} getter`);
    }
    descriptors[name] = ObjectFreeze({
      __proto__: kNullProtoObject,
      get,
      set: undefined,
      enumerable: true,
      configurable: true,
    } as unknown as PropertyDescriptor);
  }
  return ObjectFreeze(descriptors);
}

// A descriptor of a read-only, enumerable, configurable data property. JSG's
// instance property looks like one when its value never changes.
class InstanceDataProperty {
  declare value: unknown;
  declare writable: boolean;
  declare enumerable: boolean;
  declare configurable: boolean;

  constructor(value: unknown) {
    this.value = value;
    this.writable = false;
    this.enumerable = true;
    this.configurable = true;
  }
}
nullPrototypeRecord(InstanceDataProperty);

// Defines `readable` and `writable` as own data properties of `self`,
// under legacyInstanceProperties, as JSG does for a TransformStream and
// every class derived from it. They never change, so the values are the
// ones the getters return. JSG registers readable first, so V8 lists
// writable first.
function defineTransformSides(
  self: object,
  readable: unknown,
  writable: unknown
): void {
  ObjectDefineProperty(self, 'writable', new InstanceDataProperty(writable));
  ObjectDefineProperty(self, 'readable', new InstanceDataProperty(readable));
}

const kMaxUint64 = 0xffff_ffff_ffff_ffffn;

// Converts the non-standard expectedLength extension: the total bytes a
// source or a transformer promises, or a FixedLengthStream's length. It
// converts as the C++ implementation converts a uint64_t, so the two accept
// the same values and agree on what they mean. undefined means no length. A
// bigint must fit in a uint64. Anything else goes through ToNumber (so '5' is
// 5, null is 0, and an object's valueOf runs), must be finite and
// non-negative, and is truncated (1.5 is 1). Every failure is a TypeError.
function normalizeExpectedLength(value: unknown): bigint | undefined {
  if (value === undefined) return undefined;
  if (typeof value === 'bigint') {
    if (value < 0n || value > kMaxUint64) {
      throw new TypeError('expectedLength must fit in a uint64');
    }
    return value;
  }
  // Unary plus is ToNumber. Number() would differ for an object whose
  // valueOf returns a bigint: it converts that, where ToNumber throws.
  const length = +(value as number);
  if (!NumberIsFinite(length) || length < 0 || length >= 2 ** 64) {
    throw new TypeError(
      'expectedLength must be a non-negative number that fits in a uint64'
    );
  }
  // Truncates, as length is finite and non-negative.
  return BigInt(length - (length % 1));
}

// Converts a source's autoAllocateChunkSize as WebIDL converts an
// [EnforceRange] unsigned long long: ToNumber, then NaN, +/-Infinity and a
// result outside [0, 2^53 - 1] are a TypeError, and a fraction truncates.
// undefined means none. Zero passes: the byte controller rejects it itself,
// after the highWaterMark, as the spec does.
function convertAutoAllocateChunkSize(value: unknown): number | undefined {
  if (value === undefined) return undefined;
  // Unary plus is ToNumber (see normalizeExpectedLength).
  const size = +(value as number);
  // The truncated value lies in [0, 2^53 - 1] exactly when the value lies
  // in (-1, 2^53). NaN fails both comparisons.
  if (!(size > -1 && size < 2 ** 53)) {
    throw new TypeError(
      'autoAllocateChunkSize must be a finite number from 0 to 2^53 - 1'
    );
  }
  // Truncates, and turns -0 into 0.
  return size - (size % 1);
}

// WebIDL's check that a value is an object, a function included: null and
// every other primitive throw. Nothing is read. It converts an argument typed
// `object` (an underlying source or sink, a transformer), and a dictionary
// with a required member, which undefined and null cannot be.
function requireObject(value: unknown, message: string): void {
  if (!isActualObject(value) && typeof value !== 'function') {
    throw new TypeError(message);
  }
}

// WebIDL conversion of an optional dictionary argument (a strategy, an
// options bag), as in C++: undefined and null mean an empty dictionary, and
// anything else must pass requireObject.
function toDictionary(value: unknown, message: string): object {
  if (value == null) return kNullProtoObject;
  requireObject(value, message);
  return value as object;
}

function toStrategyDictionary(value: unknown): QueuingStrategy<unknown> {
  return toDictionary(
    value,
    'The queuing strategy must be an object.'
  ) as QueuingStrategy<unknown>;
}

// A strategy argument as WebIDL converts a QueuingStrategy dictionary: each
// member read once, in lexicographic order. highWaterMark has been through
// ToNumber; size is a function. An absent member is undefined.
//
// The record class doubles as the strategy of an internal stream pair, which
// the inner stream converts again, reading its data properties.
class QueuingStrategyRecord {
  declare highWaterMark: number | undefined;
  declare size: ((chunk: unknown) => number) | undefined;
  constructor(
    highWaterMark: number | undefined,
    size: ((chunk: unknown) => number) | undefined
  ) {
    this.highWaterMark = highWaterMark;
    this.size = size;
  }
}
nullPrototypeRecord(QueuingStrategyRecord);
type QueuingStrategyDict = QueuingStrategyRecord;

function convertQueuingStrategy(value: unknown): QueuingStrategyDict {
  const strategy = toStrategyDictionary(value);
  const rawHighWaterMark: unknown = strategy.highWaterMark;
  // Unary plus is ToNumber (see normalizeExpectedLength).
  const highWaterMark =
    rawHighWaterMark === undefined ? undefined : +(rawHighWaterMark as number);
  const size: unknown = strategy.size;
  if (size !== undefined && typeof size !== 'function') {
    throw new TypeError(strategySizeNotFunction);
  }
  return new QueuingStrategyRecord(
    highWaterMark,
    size as QueuingStrategyDict['size']
  );
}

// ToNumber and the range check of the spec's ExtractHighWaterMark: NaN and
// negative numbers are a RangeError; Infinity and fractions are kept.
// Converting a number again has no side effects.
function convertHighWaterMark(value: unknown): number {
  const highWaterMark = +(value as number);
  if (NumberIsNaN(highWaterMark) || highWaterMark < 0) {
    throw new RangeError('Invalid highWaterMark');
  }
  return highWaterMark;
}

// The spec's ExtractHighWaterMark, on a converted strategy.
function extractHighWaterMark(
  strategy: QueuingStrategyDict,
  defaultHighWaterMark: number
): number {
  const { highWaterMark } = strategy;
  return highWaterMark === undefined
    ? defaultHighWaterMark
    : convertHighWaterMark(highWaterMark);
}

// The spec's ExtractSizeAlgorithm, on a converted strategy: size() runs with
// an undefined receiver and the chunk as its only argument. Without one,
// every chunk counts 1.
function extractSizeAlgorithm<T>(
  strategy: QueuingStrategyDict
): (chunk: T) => number {
  const { size } = strategy;
  if (size === undefined) return () => 1;
  return (chunk: T) => FunctionPrototypeCall(size, undefined, chunk);
}

// WebIDL's conversion of an optional callback member of a source, sink or
// transformer: undefined means none, and anything else must be callable.
// `name` names the member in the TypeError.
function convertCallback<F>(value: F | undefined, name: string): F | undefined {
  if (value !== undefined && typeof value !== 'function') {
    throw new TypeError(`${name} must be a function`);
  }
  return value;
}

// An underlying sink as WebIDL converts it to an UnderlyingSink dictionary,
// before the constructor checks anything: every member read once, in
// lexicographic order, each callback checked. type is kept as read, for the
// WritableStream constructor to check. The callbacks still run with the
// sink itself as their receiver.
//
// The record class doubles as the sink of an internal stream pair.
class UnderlyingSinkRecord<W> {
  // Tested by isInternalRecord.
  #brand: undefined;
  static isInstance(value: object): boolean {
    return #brand in value;
  }
  declare abort: UnderlyingSink<W>['abort'];
  declare close: UnderlyingSink<W>['close'];
  declare start: UnderlyingSink<W>['start'];
  declare type: unknown;
  declare write: UnderlyingSink<W>['write'];
  constructor(
    abort: UnderlyingSink<W>['abort'],
    close: UnderlyingSink<W>['close'],
    start: UnderlyingSink<W>['start'],
    type: unknown,
    write: UnderlyingSink<W>['write']
  ) {
    this.abort = abort;
    this.close = close;
    this.start = start;
    this.type = type;
    this.write = write;
  }
}
nullPrototypeRecord(UnderlyingSinkRecord);
export type UnderlyingSinkDict<W> = UnderlyingSinkRecord<W>;

function convertUnderlyingSink<W>(
  sink: UnderlyingSink<W>
): UnderlyingSinkDict<W> {
  // The members are read in the order listed: arguments evaluate in order.
  return new UnderlyingSinkRecord<W>(
    convertCallback(sink.abort, 'underlyingSink.abort'),
    convertCallback(sink.close, 'underlyingSink.close'),
    convertCallback(sink.start, 'underlyingSink.start'),
    (sink as { type?: unknown }).type,
    convertCallback(sink.write, 'underlyingSink.write')
  );
}

// A transformer as WebIDL converts it to a Transformer dictionary, before
// the constructor checks anything: every member read once, in
// lexicographic order, each callback checked, and the expectedLength
// extension converted. readableType and writableType are kept as read, for
// the TransformStream constructor to check. The callbacks still run with
// the transformer itself as their receiver.
//
// The record class doubles as the transformer of an internal
// TransformStream.
class TransformerRecord<I, O> {
  // Tested by isInternalRecord.
  #brand: undefined;
  static isInstance(value: object): boolean {
    return #brand in value;
  }
  declare cancel: Transformer<I, O>['cancel'];
  declare expectedLength: bigint | undefined;
  declare flush: Transformer<I, O>['flush'];
  declare readableType: unknown;
  declare start: Transformer<I, O>['start'];
  declare transform: Transformer<I, O>['transform'];
  declare writableType: unknown;
  constructor(
    cancel: Transformer<I, O>['cancel'],
    expectedLength: bigint | undefined,
    flush: Transformer<I, O>['flush'],
    readableType: unknown,
    start: Transformer<I, O>['start'],
    transform: Transformer<I, O>['transform'],
    writableType: unknown
  ) {
    this.cancel = cancel;
    this.expectedLength = expectedLength;
    this.flush = flush;
    this.readableType = readableType;
    this.start = start;
    this.transform = transform;
    this.writableType = writableType;
  }
}
nullPrototypeRecord(TransformerRecord);
export type TransformerDict<I, O> = TransformerRecord<I, O>;

function convertTransformer<I, O>(
  transformer: Transformer<I, O>
): TransformerDict<I, O> {
  const members = transformer as {
    expectedLength?: unknown;
    readableType?: unknown;
    writableType?: unknown;
  };
  // The members are read in the order listed: arguments evaluate in order.
  return new TransformerRecord<I, O>(
    convertCallback(transformer.cancel, 'transformer.cancel'),
    normalizeExpectedLength(members.expectedLength),
    convertCallback(transformer.flush, 'transformer.flush'),
    members.readableType,
    convertCallback(transformer.start, 'transformer.start'),
    convertCallback(transformer.transform, 'transformer.transform'),
    members.writableType
  );
}

// WebIDL's conversion of the ReadableStreamType enum, whose one value is
// 'bytes': ToString, so an object's toString() runs, then any other string
// is a TypeError. undefined means absent.
function convertReadableStreamType(value: unknown): 'bytes' | undefined {
  if (value === undefined) return undefined;
  const type = `${value as string}`;
  if (type !== 'bytes') {
    throw new TypeError(invalidReadableStreamType(type));
  }
  return type;
}

// An underlying source as WebIDL converts it to an UnderlyingSource
// dictionary, before the constructor checks anything: every member read
// once, in lexicographic order, each callback checked, type converted as
// its enum, the expectedLength extension converted, and
// autoAllocateChunkSize converted on a default source too, although only a
// byte source uses it. The callbacks still run with the source itself as
// their receiver.
// S narrows the callbacks to one kind of source, once type is known.
//
// The record class doubles as the source of an internal stream pair.
class UnderlyingSourceRecord<
  R,
  S extends UnderlyingSource<R> = UnderlyingSource<R>,
> {
  // Tested by isInternalRecord.
  #brand: undefined;
  static isInstance(value: object): boolean {
    return #brand in value;
  }
  declare autoAllocateChunkSize: number | undefined;
  declare cancel: S['cancel'];
  declare expectedLength: bigint | undefined;
  declare pull: S['pull'];
  declare start: S['start'];
  declare type: 'bytes' | undefined;
  constructor(
    autoAllocateChunkSize: number | undefined,
    cancel: S['cancel'],
    expectedLength: bigint | undefined,
    pull: S['pull'],
    start: S['start'],
    type: 'bytes' | undefined
  ) {
    this.autoAllocateChunkSize = autoAllocateChunkSize;
    this.cancel = cancel;
    this.expectedLength = expectedLength;
    this.pull = pull;
    this.start = start;
    this.type = type;
  }
}
nullPrototypeRecord(UnderlyingSourceRecord);
export type UnderlyingSourceDict<
  R,
  S extends UnderlyingSource<R> = UnderlyingSource<R>,
> = UnderlyingSourceRecord<R, S>;

function convertUnderlyingSource<R>(
  source: UnderlyingSource<R>
): UnderlyingSourceDict<R> {
  const members = source as {
    autoAllocateChunkSize?: unknown;
    expectedLength?: unknown;
    type?: unknown;
  };
  // The members are read in the order listed: arguments evaluate in order.
  return new UnderlyingSourceRecord<R>(
    convertAutoAllocateChunkSize(members.autoAllocateChunkSize),
    convertCallback(source.cancel, 'underlyingSource.cancel'),
    normalizeExpectedLength(members.expectedLength),
    convertCallback(source.pull, 'underlyingSource.pull'),
    convertCallback(source.start, 'underlyingSource.start'),
    convertReadableStreamType(members.type)
  );
}

// Whether `value` is a source, sink or transformer record the
// implementation built itself, for one of its own streams, rather than a
// dictionary user code passed. User code holds no record, so it cannot make
// an object with a record's private brand. Unlike reading the prototype,
// testing the brand runs no trap of a Proxy that user code passes.
function isInternalRecord(value: unknown): boolean {
  if (!isActualObject(value)) return false;
  return (
    UnderlyingSourceRecord.isInstance(value) ||
    UnderlyingSinkRecord.isInstance(value) ||
    TransformerRecord.isInstance(value)
  );
}

// Throws C++'s Error for a JavaScript-backed ReadableStream or
// WritableStream (`name`) that user code constructs in a worker without
// streams_enable_constructors.
function requireStreamConstructors(
  name: 'ReadableStream' | 'WritableStream'
): void {
  if (streamsEnableConstructors) return;
  throw new Error(
    `To use the new ${name}() constructor, enable the ` +
      'streams_enable_constructors compatibility flag. Refer to the docs ' +
      'for more information: https://developers.cloudflare.com/workers/' +
      'platform/compatibility-dates/#compatibility-flags'
  );
}

// cpp-compat (ID-31): `reason` converted to a KJ exception and back, for a
// native source or sink, which converts what it is given to a KJ exception
// itself. The getters on the reason so run only here, before the stream
// changes, and the exception still reports the reason's own stack. A
// primitive has no getters, and the conversion would make it an Error.
function convertStreamReason(reason: unknown): unknown {
  if (!isActualObject(reason)) return reason;
  return tunnelStreamReasonOp(reason, false);
}

// Never called, so never on the stack.
function notOnStack(): void {}

// cpp-compat (ID-8): `reason` re-created as the C++ implementation delivers a
// reason it passes through a KJ exception; for a cancel, undefined becomes an
// Error "Stream was cancelled.". C++ re-creates it as it settles a promise
// from KJ, with no JavaScript on the stack, so an error it re-creates has no
// frames in its stack.
function tunnelStreamReason(reason: unknown, isCancel: boolean): unknown {
  const tunneled = tunnelStreamReasonOp(reason, isCancel);
  if (tunneled === reason || !isActualObject(tunneled)) return tunneled;
  const prototype = ObjectGetPrototypeOf(tunneled);
  if (
    prototype === Error.prototype ||
    prototype === TypeError.prototype ||
    prototype === RangeError.prototype ||
    prototype === EvalError.prototype ||
    prototype === ReferenceError.prototype ||
    prototype === SyntaxError.prototype ||
    prototype === URIError.prototype
  ) {
    // Skips every frame up to a call of notOnStack(), which there is none of.
    ErrorCaptureStackTrace(tunneled, notOnStack);
  }
  return tunneled;
}

export type CommonHelpers = {
  isActualObject: typeof isActualObject;
  kNullProtoObject: typeof kNullProtoObject;
  kEnumerable: typeof kEnumerable;
  nullPrototypeRecord: typeof nullPrototypeRecord;
  QueuingStrategyRecord: typeof QueuingStrategyRecord;
  UnderlyingSinkRecord: typeof UnderlyingSinkRecord;
  TransformerRecord: typeof TransformerRecord;
  UnderlyingSourceRecord: typeof UnderlyingSourceRecord;
  toStringTagProperty: typeof toStringTagProperty;
  legacyInstanceProperties: boolean;
  instanceAccessors: typeof instanceAccessors;
  defineTransformSides: typeof defineTransformSides;
  promiseResolvedWith: typeof promiseResolvedWith;
  runStartAlgorithm: typeof runStartAlgorithm;
  newHandledPending: typeof newHandledPending;
  newHandledRejected: typeof newHandledRejected;
  slotPromise: typeof slotPromise;
  slotRejectedPromise: typeof slotRejectedPromise;
  resolveSlot: typeof resolveSlot;
  rejectSlot: typeof rejectSlot;
  kInternalReleaseError: typeof kInternalReleaseError;
  convertCallback: typeof convertCallback;
  normalizeExpectedLength: typeof normalizeExpectedLength;
  requireObject: typeof requireObject;
  toDictionary: typeof toDictionary;
  toStrategyDictionary: typeof toStrategyDictionary;
  convertQueuingStrategy: typeof convertQueuingStrategy;
  convertHighWaterMark: typeof convertHighWaterMark;
  extractHighWaterMark: typeof extractHighWaterMark;
  extractSizeAlgorithm: typeof extractSizeAlgorithm;
  convertUnderlyingSink: typeof convertUnderlyingSink;
  convertTransformer: typeof convertTransformer;
  convertUnderlyingSource: typeof convertUnderlyingSource;
  isInternalRecord: typeof isInternalRecord;
  requireStreamConstructors: typeof requireStreamConstructors;
  convertStreamReason: typeof convertStreamReason;
  tunnelStreamReason: typeof tunnelStreamReason;
};

module.exports = ObjectFreeze({
  isActualObject,
  kNullProtoObject,
  kEnumerable,
  nullPrototypeRecord,
  QueuingStrategyRecord,
  UnderlyingSinkRecord,
  TransformerRecord,
  UnderlyingSourceRecord,
  toStringTagProperty,
  legacyInstanceProperties,
  instanceAccessors,
  defineTransformSides,
  promiseResolvedWith,
  runStartAlgorithm,
  newHandledPending,
  newHandledRejected,
  slotPromise,
  slotRejectedPromise,
  resolveSlot,
  rejectSlot,
  kInternalReleaseError,
  convertCallback,
  normalizeExpectedLength,
  requireObject,
  toDictionary,
  toStrategyDictionary,
  convertQueuingStrategy,
  convertHighWaterMark,
  extractHighWaterMark,
  extractSizeAlgorithm,
  convertUnderlyingSink,
  convertTransformer,
  convertUnderlyingSource,
  isInternalRecord,
  requireStreamConstructors,
  convertStreamReason,
  tunnelStreamReason,
});
