'use strict';

// The C++ implementation's conversion of its arguments, which jsg performs
// (jsg/value.h for numbers, jsg/struct.h for dictionaries), for the
// TypeScript implementation without spec_compliant_streams (cppCompat; see
// compat.ts). jsg converts a struct's members in their declared order, each
// as it is read, and an argument struct before the next argument. Requires
// only common and messages.

import type {
  QueuingStrategy,
  Transformer,
  UnderlyingSink,
  UnderlyingSource,
} from './types';
import type {
  CommonHelpers,
  TransformerDict,
  UnderlyingSinkDict,
  UnderlyingSourceDict,
} from './common';
import type { Messages } from './messages';

const { BigInt, Number, NumberIsFinite, ObjectFreeze, TypeError } = primordials;

const {
  QueuingStrategyRecord,
  TransformerRecord,
  UnderlyingSinkRecord,
  UnderlyingSourceRecord,
  toDictionary,
} = require('webstreams/common') as CommonHelpers;
const { invalidReadableStreamType, strategySizeNotFunction } =
  require('webstreams/messages') as Messages;

type QueuingStrategyDict = InstanceType<typeof QueuingStrategyRecord>;

// jsg's conversion of a value to a C++ int, which the C++ implementation
// applies to its int arguments, such as readAtLeast()'s minimum and a
// source's autoAllocateChunkSize: ToNumber, a non-finite value converts to
// 0, a fraction truncates, and a value outside int32 throws TypeError.
function convertJsgInt(value: unknown): number {
  // Unary plus is ToNumber (see normalizeExpectedLength in common.ts).
  const number = +(value as number);
  if (!NumberIsFinite(number)) return 0;
  // Truncates, and turns -0 into 0.
  const truncated = number - (number % 1);
  if (truncated < -2147483648 || truncated > 2147483647) {
    throw new TypeError(
      'Value out of range. Must be between -2147483648 and 2147483647 ' +
        '(inclusive).'
    );
  }
  return truncated;
}

// jsg's conversion of a value to a C++ uint64_t, such as a highWaterMark or
// an expectedLength. A bigint must fit, and is returned as is. Anything else
// goes through ToNumber, must be finite, not negative (checked before the
// fraction truncates, so -0.5 throws) and below 2 ** 64, and is returned
// truncated. Every failure is a TypeError.
function convertJsgUint64(value: unknown): number | bigint {
  if (typeof value === 'bigint') {
    if (value < 0n || value > 0xffff_ffff_ffff_ffffn) {
      throw new TypeError(
        'The value cannot be converted because it is either negative and ' +
          'this API expects a positive bigint, or the value would be ' +
          'truncated.'
      );
    }
    return value;
  }
  const number = +(value as number);
  if (!NumberIsFinite(number)) {
    throw new TypeError(
      'The value cannot be converted because it is not an integer.'
    );
  }
  if (number < 0) {
    throw new TypeError(
      'The value cannot be converted because it is negative and this API ' +
        'expects a positive bigint.'
    );
  }
  if (number >= 2 ** 64) {
    throw new TypeError(
      'Value out of range. Must be less than or equal to ' +
        '18446744073709551615.'
    );
  }
  return number - (number % 1);
}

// jsg's conversion of an optional function member `field` of the struct
// `struct`: undefined means none, and anything else, null included, must be
// callable.
function convertJsgCallback<F>(
  value: F | undefined,
  field: string,
  struct: string
): F | undefined {
  if (value !== undefined && typeof value !== 'function') {
    throw new TypeError(
      `Incorrect type for the '${field}' field on '${struct}': the provided ` +
        "value is not of type 'function'."
    );
  }
  return value;
}

// cpp-compat (RS-3, QS-7, RB-1, RB-40): a strategy as jsg converts a
// StreamQueuingStrategy: undefined and null mean an empty one, any other
// primitive throws notStructMessage, and then highWaterMark converts as a
// uint64 and size must be callable. The highWaterMark is then a finite,
// non-negative integer, which extractHighWaterMark keeps.
function convertQueuingStrategyCpp(
  value: unknown,
  notStructMessage: string
): QueuingStrategyDict {
  const strategy = toDictionary(
    value,
    notStructMessage
  ) as QueuingStrategy<unknown>;
  const rawHighWaterMark: unknown = strategy.highWaterMark;
  const highWaterMark =
    rawHighWaterMark === undefined
      ? undefined
      : Number(convertJsgUint64(rawHighWaterMark));
  const size: unknown = strategy.size;
  if (size !== undefined && typeof size !== 'function') {
    throw new TypeError(strategySizeNotFunction);
  }
  return new QueuingStrategyRecord(
    highWaterMark,
    size as QueuingStrategyDict['size']
  );
}

// cpp-compat (RS-2, RS-34, RS-U8, RS-U9, RB-2, RB-39): a source, already
// converted to an object, as jsg converts an UnderlyingSource, in its
// declared order: type (ToString), autoAllocateChunkSize (an int), start,
// pull, cancel, then expectedLength (a uint64). The record's type is left
// undefined: C++ checks the type only after it converts the strategy, and
// rawType is what convertReadableStreamTypeCpp() checks.
function convertUnderlyingSourceCpp<R>(source: UnderlyingSource<R>): {
  dict: UnderlyingSourceDict<R>;
  rawType: string | undefined;
} {
  const members = source as {
    autoAllocateChunkSize?: unknown;
    expectedLength?: unknown;
    type?: unknown;
  };
  const type = members.type;
  const rawType = type === undefined ? undefined : `${type as string}`;
  const autoAllocateChunkSize = members.autoAllocateChunkSize;
  const chunkSize =
    autoAllocateChunkSize === undefined
      ? undefined
      : convertJsgInt(autoAllocateChunkSize);
  const start = convertJsgCallback(source.start, 'start', 'UnderlyingSource');
  const pull = convertJsgCallback(source.pull, 'pull', 'UnderlyingSource');
  const cancel = convertJsgCallback(
    source.cancel,
    'cancel',
    'UnderlyingSource'
  );
  const expectedLength = members.expectedLength;
  const length =
    expectedLength === undefined
      ? undefined
      : BigInt(convertJsgUint64(expectedLength));
  return {
    dict: new UnderlyingSourceRecord<R>(
      chunkSize,
      cancel,
      length,
      pull,
      start,
      undefined
    ),
    rawType,
  };
}

// cpp-compat (WS-3, WS-18): a sink, already converted to an object, as jsg
// converts an UnderlyingSink, in its declared order: type (ToString), start,
// write, abort, then close. The record keeps the converted type, which C++
// checks only under pedantic_wpt, after it converts the strategy.
function convertUnderlyingSinkCpp<W>(
  sink: UnderlyingSink<W>
): UnderlyingSinkDict<W> {
  const type = (sink as { type?: unknown }).type;
  const rawType = type === undefined ? undefined : `${type as string}`;
  const start = convertJsgCallback(sink.start, 'start', 'UnderlyingSink');
  const write = convertJsgCallback(sink.write, 'write', 'UnderlyingSink');
  const abort = convertJsgCallback(sink.abort, 'abort', 'UnderlyingSink');
  const close = convertJsgCallback(sink.close, 'close', 'UnderlyingSink');
  return new UnderlyingSinkRecord<W>(abort, close, start, rawType, write);
}

// cpp-compat (TF-24, TF-27): a transformer, already converted to an object,
// as jsg converts a Transformer, in its declared order: readableType and
// writableType (ToString), start, transform, flush, cancel, then
// expectedLength (a uint64). The record keeps the converted types, which C++
// checks after it converts both strategies and builds both sides.
function convertTransformerCpp<I, O>(
  transformer: Transformer<I, O>
): TransformerDict<I, O> {
  const members = transformer as {
    expectedLength?: unknown;
    readableType?: unknown;
    writableType?: unknown;
  };
  const readable = members.readableType;
  const readableType =
    readable === undefined ? undefined : `${readable as string}`;
  const writable = members.writableType;
  const writableType =
    writable === undefined ? undefined : `${writable as string}`;
  const start = convertJsgCallback(transformer.start, 'start', 'Transformer');
  const transform = convertJsgCallback(
    transformer.transform,
    'transform',
    'Transformer'
  );
  const flush = convertJsgCallback(transformer.flush, 'flush', 'Transformer');
  const cancel = convertJsgCallback(
    transformer.cancel,
    'cancel',
    'Transformer'
  );
  const expectedLength = members.expectedLength;
  const length =
    expectedLength === undefined
      ? undefined
      : BigInt(convertJsgUint64(expectedLength));
  return new TransformerRecord<I, O>(
    cancel,
    length,
    flush,
    readableType,
    start,
    transform,
    writableType
  );
}

// cpp-compat (RS-U3): C++'s check of a source's type, once the strategy has
// converted: 'bytes', or a value stream for no type or an empty one.
function convertReadableStreamTypeCpp(
  rawType: string | undefined
): 'bytes' | undefined {
  if (rawType === undefined || rawType === '') return undefined;
  if (rawType !== 'bytes') {
    throw new TypeError(invalidReadableStreamType(rawType));
  }
  return rawType;
}

export type CppConversionHelpers = {
  convertJsgInt: typeof convertJsgInt;
  convertJsgUint64: typeof convertJsgUint64;
  convertJsgCallback: typeof convertJsgCallback;
  convertQueuingStrategyCpp: typeof convertQueuingStrategyCpp;
  convertUnderlyingSourceCpp: typeof convertUnderlyingSourceCpp;
  convertReadableStreamTypeCpp: typeof convertReadableStreamTypeCpp;
  convertUnderlyingSinkCpp: typeof convertUnderlyingSinkCpp;
  convertTransformerCpp: typeof convertTransformerCpp;
};

module.exports = ObjectFreeze({
  convertJsgInt,
  convertJsgUint64,
  convertJsgCallback,
  convertQueuingStrategyCpp,
  convertUnderlyingSourceCpp,
  convertReadableStreamTypeCpp,
  convertUnderlyingSinkCpp,
  convertTransformerCpp,
});
