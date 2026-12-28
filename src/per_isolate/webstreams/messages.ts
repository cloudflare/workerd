'use strict';

// The texts of the errors whose wording depends on spec_compliant_streams:
// with cppCompat (see compat.ts), the C++ implementation's texts, and
// otherwise the TypeScript implementation's own. Each is chosen once, as
// this module loads, and named after the condition it reports. Requires
// only compat.

import type { CompatFlags } from './compat';

const { cppCompat } = require('webstreams/compat') as CompatFlags;

function pick(spec: string, cpp: string): string {
  return cppCompat ? cpp : spec;
}

// cpp-compat (NS-1): a reader for a locked ReadableStream.
const readerLocked = pick(
  'Cannot get a reader for a stream that is locked',
  'This ReadableStream is currently locked to a reader.'
);

// cpp-compat (NS-1, AT-U5): a writer for a locked WritableStream.
const writerLocked = pick(
  'Cannot get a writer for a stream that is locked',
  'This WritableStream is currently locked to a writer.'
);

// cpp-compat (WS-28): abort() and close() of a locked WritableStream.
const abortLockedWritable = pick(
  'Cannot abort a stream that is locked',
  'This WritableStream is currently locked to a writer.'
);
const closeLockedWritable = pick(
  'Cannot close a stream that is locked',
  'This WritableStream is currently locked to a writer.'
);

// cpp-compat (RS-45): cancel(), tee() and values() of a locked ReadableStream.
// The comma is C++'s.
const cancelLockedReadable = pick(
  'Cannot cancel a stream that is locked',
  'This ReadableStream is currently locked to a reader.'
);
const teeLockedReadable = pick(
  'Cannot tee a stream that is locked',
  'This ReadableStream is currently locked to a reader,'
);
const iterateLockedReadable = pick(
  'Cannot get an iterator for a stream that is locked',
  'This ReadableStream is currently locked to a reader.'
);

// cpp-compat (NS-3): a BYOB reader for a stream that is not a byte stream.
const byobReaderNeedsByteStream = pick(
  'BYOB reader can only be used on a stream with a byte source',
  'This ReadableStream does not support BYOB reads.'
);

// cpp-compat (RB-9): an operation of a released reader, and what releasing
// a reader rejects its pending reads with.
const readerReleased = pick(
  'This reader has been released',
  'This ReadableStream reader has been released.'
);

// cpp-compat (WS-12): an operation of a released writer, and what
// releasing a writer rejects its ready and closed promises with.
const writerReleased = pick(
  'This writer has been released',
  'This WritableStream writer has been released.'
);

// cpp-compat (PP-18): a pipe from a locked ReadableStream.
const pipeSourceLocked = pick(
  'Cannot pipe a stream that is locked',
  'This ReadableStream is currently locked to a reader.'
);

// cpp-compat (PP-4): a pipe whose destination closed before the source
// was done.
const pipeDestinationClosed = pick(
  'Destination closed before the pipe completed',
  'This destination writable stream is closed.'
);

// cpp-compat (PP-1, PP-17): C++'s pipe into an internal stream, for a
// chunk that is not bytes or a string. Only C++ has it.
const pipeChunkNotBytes =
  'This WritableStream only supports writing byte types.';

// cpp-compat (PP-18): pipeThrough() to a locked WritableStream.
const pipeThroughDestinationLocked = pick(
  'Cannot pipe to a locked writable stream',
  'This WritableStream is currently locked to a writer.'
);

// cpp-compat (PP-18): pipeTo() to a locked WritableStream. C++'s text has
// no final period.
const pipeToDestinationLocked = pick(
  'Cannot pipe to a locked writable stream',
  'This WritableStream is currently locked to a writer'
);

// cpp-compat (RS-17): close() of a default controller whose stream is
// closed, closing or errored.
const defaultControllerCloseClosed = pick(
  'Cannot close a stream that is already closed or closing',
  'This ReadableStream is closed.'
);

// cpp-compat (RS-17): enqueue() of a default controller whose stream is
// closed, closing or errored.
const defaultControllerEnqueueClosed = pick(
  'Cannot enqueue a chunk into a stream that is closed or closing',
  'Unable to enqueue'
);

// cpp-compat (RB-49): close() of a byte controller whose stream is closed,
// closing or errored.
const byteControllerCloseClosed = pick(
  'Cannot close a stream that is already closed or closing',
  'This ReadableStream is closed.'
);

// cpp-compat (RB-49): enqueue() of a byte controller whose stream is
// closed, closing or errored.
const byteControllerEnqueueClosed = pick(
  'Cannot enqueue a chunk into a stream that is closed or closing',
  'This ReadableByteStreamController is closed.'
);

// cpp-compat (RS-17, WS-12): a queuing strategy whose size is not a
// function.
const strategySizeNotFunction = pick(
  'strategy.size must be a function',
  "Incorrect type for the 'size' field on 'StreamQueuingStrategy': the " +
    "provided value is not of type 'function'."
);

// cpp-compat (RS-17): a from() iterator whose return is not callable.
const iteratorReturnNotFunction = pick(
  'Iterator return() is not a function',
  "Property 'return' is not a function"
);

// cpp-compat (RS-17): a from() async iterator's return() that fulfills
// with a non-object.
const asyncIteratorReturnNotObject = pick(
  'The return method must return an object',
  "Incorrect type for Promise: the Promise did not resolve to 'GeneratorNext'."
);

// cpp-compat (RS-17): a from() sync iterator's return() that returns a
// non-object.
const syncIteratorReturnNotObject = pick(
  'The return method must return an object',
  "Callback returned incorrect type; expected 'Promise'"
);

// cpp-compat (RS-U3): an underlying source type other than 'bytes', after
// its conversion to a string.
function invalidReadableStreamType(type: string): string {
  return cppCompat
    ? `"${type}" is not a valid type of ReadableStream.`
    : `Invalid underlying source type: ${type}`;
}

// cpp-compat (RB-16): an operation of an invalidated BYOB request.
const byobRequestInvalidated = pick(
  'This BYOB request has been invalidated',
  'This ReadableStreamBYOBRequest has been invalidated.'
);

// cpp-compat (RB-U3): respond() with a non-zero bytesWritten once the
// stream has closed.
const respondNonZeroAfterClose = pick(
  'bytesWritten must be zero after the stream is closed',
  'The bytesWritten must be zero after the stream is closed.'
);

// cpp-compat (RB-18, RB-30): enqueue() while a pending read's buffer is
// detached, or shrunk below the read.
const pullIntoBufferDetached = pick(
  "The pending read's buffer has been detached",
  'The byobRequest.view is zero-length or was detached'
);

// cpp-compat (RB-18): respondWithNewView() with a view whose buffer's
// length differs from the request's.
const newViewBufferWrongLength = pick(
  "The view's buffer must have the same byteLength as the request",
  'The underlying ArrayBuffer is not the correct length.'
);

// cpp-compat (RB-U4, RB-18, RB-8): read(view), enqueue() and
// respondWithNewView() with a view over a SharedArrayBuffer, over a buffer
// that cannot be detached, or with no bytes. C++ checks detachability,
// which a SharedArrayBuffer fails; its read(view) text has a typo.
const readViewShared = pick(
  'view must not be backed by a SharedArrayBuffer',
  'Unabled to use non-detachable ArrayBuffer.'
);
const readViewNotDetachable = 'Unabled to use non-detachable ArrayBuffer.';
const readViewEmpty = pick(
  'view must have a non-zero byteLength',
  'You must call read() on a "byob" reader with a positive-sized TypedArray ' +
    'object.'
);
const enqueueChunkShared = pick(
  'chunk must not be backed by a SharedArrayBuffer',
  'The provided ArrayBuffer must be detachable.'
);
const enqueueChunkNotDetachable =
  'The provided ArrayBuffer must be detachable.';
const enqueueChunkEmpty = pick(
  'chunk must have a non-zero byteLength',
  'Cannot enqueue a zero-length ArrayBuffer.'
);
const newViewShared = pick(
  'view must not be backed by a SharedArrayBuffer',
  'Unable to use non-detachable ArrayBuffer.'
);

// cpp-compat (RB-41): read(view), readAtLeast(), enqueue() and
// respondWithNewView() with a value that is not a view. jsg names the
// parameter, which C++ types as a BufferSource for enqueue() and
// respondWithNewView().
const readViewNotView = pick(
  'view must be an ArrayBufferView',
  "Failed to execute 'read' on 'ReadableStreamBYOBReader': parameter 1 is " +
    "not of type 'ArrayBufferView'."
);
const readAtLeastViewNotView = pick(
  'view must be an ArrayBufferView',
  "Failed to execute 'readAtLeast' on 'ReadableStreamBYOBReader': " +
    "parameter 2 is not of type 'ArrayBufferView'."
);
const enqueueChunkNotView = pick(
  'chunk must be an ArrayBufferView',
  "Failed to execute 'enqueue' on 'ReadableByteStreamController': " +
    "parameter 1 is not of type 'BufferSource'."
);
const newViewNotView = pick(
  'view must be an ArrayBufferView',
  "Failed to execute 'respondWithNewView' on 'ReadableStreamBYOBRequest': " +
    "parameter 1 is not of type 'BufferSource'."
);

// cpp-compat (RS-U7, WS-U1): the DataCloneError message of a stream that
// structuredClone() is given, or undefined for the default message.
const readableStreamUncloneable = cppCompat
  ? 'ReadableStream can only be serialized for RPC.'
  : undefined;
const writableStreamUncloneable = cppCompat
  ? 'WritableStream can only be serialized for RPC.'
  : undefined;

// cpp-compat (RB-11): read(view) with a min of 0.
const readMinZero = pick(
  'options.min must be greater than 0',
  'Requested invalid minimum number of bytes to read (0).'
);

// cpp-compat (QS-4): a queuing strategy constructor's init that is not an
// object. jsg names the class for a missing argument or a primitive, and
// the dictionary for an explicit undefined or null.
function strategyInitNotObject(
  className: string,
  givenNullish: boolean
): string {
  if (!cppCompat) return 'init must be an object';
  if (givenNullish) {
    return (
      'Cannot initialize QueuingStrategyInit with required members from an ' +
      'undefined or null value.'
    );
  }
  return (
    `Failed to construct '${className}': constructor parameter 1 is not ` +
    "of type 'QueuingStrategyInit'."
  );
}

// cpp-compat (RS-U11): jsg's texts for a ReadableStream constructor
// argument that is a primitive other than undefined or null.
const readableSourceNotStruct =
  "Failed to construct 'ReadableStream': constructor parameter 1 is not of " +
  "type 'UnderlyingSource'.";
const readableStrategyNotStruct =
  "Failed to construct 'ReadableStream': constructor parameter 2 is not of " +
  "type 'StreamQueuingStrategy'.";

// cpp-compat (RS-U1, RS-U2, RB-U2): an options argument that is a
// primitive other than undefined or null. jsg names the method and the
// dictionary.
const readerOptionsNotObject = pick(
  'Reader options must be an object',
  "Failed to execute 'getReader' on 'ReadableStream': parameter 1 is not " +
    "of type 'GetReaderOptions'."
);
const valuesOptionsNotObject = pick(
  'Options must be an object',
  "Failed to execute 'values' on 'ReadableStream': parameter 1 is not of " +
    "type 'ValuesOptions'."
);
const byobReadOptionsNotObject = pick(
  'options must be an object',
  "Failed to execute 'read' on 'ReadableStreamBYOBReader': parameter 2 is " +
    "not of type 'ReadableStreamBYOBReaderReadOptions'."
);
const pipeToOptionsNotObject = pick(
  'Pipe options must be an object',
  "Failed to execute 'pipeTo' on 'ReadableStream': parameter 2 is not of " +
    "type 'PipeToOptions'."
);
const pipeThroughOptionsNotObject = pick(
  'Pipe options must be an object',
  "Failed to execute 'pipeThrough' on 'ReadableStream': parameter 2 is not " +
    "of type 'PipeToOptions'."
);

// cpp-compat (WS-16): jsg's texts for a WritableStream constructor
// argument that is a primitive other than undefined or null.
const writableSinkNotStruct =
  "Failed to construct 'WritableStream': constructor parameter 1 is not of " +
  "type 'UnderlyingSink'.";
const writableStrategyNotStruct =
  "Failed to construct 'WritableStream': constructor parameter 2 is not of " +
  "type 'StreamQueuingStrategy'.";

// cpp-compat (TF-25, TF-27): jsg's texts for a TransformStream constructor
// argument that is a primitive other than undefined or null.
const transformerNotStruct =
  "Failed to construct 'TransformStream': constructor parameter 1 is not " +
  "of type 'Transformer'.";
const transformWritableStrategyNotStruct =
  "Failed to construct 'TransformStream': constructor parameter 2 is not " +
  "of type 'StreamQueuingStrategy'.";
const transformReadableStrategyNotStruct =
  "Failed to construct 'TransformStream': constructor parameter 3 is not " +
  "of type 'StreamQueuingStrategy'.";

// cpp-compat (TF-5): a transformer's readableType or writableType other
// than undefined. C++'s texts end with a period.
const transformerReadableTypeDefined = pick(
  'transformer.readableType must be undefined',
  'transformer.readableType must be undefined.'
);
const transformerWritableTypeDefined = pick(
  'transformer.writableType must be undefined',
  'transformer.writableType must be undefined.'
);

// cpp-compat (WS-2): an underlying sink's type other than undefined, which
// C++ refuses only under pedantic_wpt.
const sinkTypeInvalid = pick(
  'Invalid underlying sink type',
  'Invalid underlying sink type. Only undefined is valid.'
);

// cpp-compat (RB-2): a byte source's autoAllocateChunkSize of zero or less.
const autoAllocateChunkSizeZero = pick(
  'autoAllocateChunkSize cannot be zero',
  'The autoAllocateChunkSize option cannot be zero.'
);

// cpp-compat (PP-3, NS-2): a write to a closed WritableStream.
const writeToClosedStream = pick(
  'Cannot write to a stream that is closing or closed',
  'This WritableStream has been closed.'
);

// cpp-compat (WS-22): a write to a standard WritableStream whose close is
// queued or in flight. C++'s text names a ReadableStream.
const writeToClosingStream = pick(
  'Cannot write to a stream that is closing or closed',
  'This ReadableStream is closed.'
);

// cpp-compat (WS-19): close() on a closed WritableStream (and with
// spec_compliant_streams on an errored one), and on one whose close is
// requested already.
const closeClosedWritable = pick(
  'Cannot close a stream that is closed or errored',
  'This WritableStream has been closed.'
);
const closeClosingWritable = pick(
  'Stream is already closing',
  'Cannot close a writer that is already being closed'
);
// cpp-compat (WS-19): C++'s text, under pedantic_wpt, for close() on an
// errored WritableStream.
const closeErroredWritable = 'This WritableStream has been errored.';

// cpp-compat (EN-7): a TransformStream controller's enqueue() once the
// readable side can no longer take chunks.
const transformReadableNotReadable = pick(
  'Cannot enqueue a chunk into a stream that is closed or has been errored',
  'The readable side of this TransformStream is no longer readable.'
);

// cpp-compat (EN-4, EN-8): a TextDecoderStream chunk that is not a
// BufferSource.
const textDecoderChunkNotBufferSource = pick(
  'TextDecoderStream: chunk must be a BufferSource',
  'This TransformStream is being used as a byte stream, but received a ' +
    'value that is not a BufferSource.'
);

// A chunk written to an identity stream that is not bytes or a string:
// C++'s internal writable's text (WritableStreamInternalController::write).
const identityChunkNotBytes = pick(
  'IdentityTransformStream: chunk must be a BufferSource or string',
  'This TransformStream is being used as a byte stream, but received an ' +
    'object of non-ArrayBuffer/ArrayBufferView type on its writable side.'
);

// cpp-compat (CP-3): a CompressionStream or DecompressionStream chunk that
// is not an ArrayBuffer or a view.
const compressionChunkNotBufferSource = pick(
  'The provided value is not of type (ArrayBuffer or ArrayBufferView)',
  'This TransformStream is being used as a byte stream, but received an ' +
    'object of non-ArrayBuffer/ArrayBufferView type on its writable side.'
);

// cpp-compat (CP-7): jsg's text for a CompressionStream or
// DecompressionStream constructed without a format, or with undefined: the
// one value its string parameter does not convert.
function compressionFormatMissing(className: string): string {
  return (
    `Failed to construct '${className}': constructor parameter 1 is not ` +
    "of type 'string'."
  );
}

export type Messages = {
  readerLocked: string;
  writerLocked: string;
  abortLockedWritable: string;
  cancelLockedReadable: string;
  teeLockedReadable: string;
  iterateLockedReadable: string;
  closeLockedWritable: string;
  byobReaderNeedsByteStream: string;
  readerReleased: string;
  writerReleased: string;
  pipeSourceLocked: string;
  pipeDestinationClosed: string;
  pipeChunkNotBytes: string;
  pipeThroughDestinationLocked: string;
  pipeToDestinationLocked: string;
  defaultControllerCloseClosed: string;
  defaultControllerEnqueueClosed: string;
  byteControllerCloseClosed: string;
  byteControllerEnqueueClosed: string;
  strategySizeNotFunction: string;
  iteratorReturnNotFunction: string;
  asyncIteratorReturnNotObject: string;
  syncIteratorReturnNotObject: string;
  invalidReadableStreamType: typeof invalidReadableStreamType;
  byobRequestInvalidated: string;
  respondNonZeroAfterClose: string;
  pullIntoBufferDetached: string;
  newViewBufferWrongLength: string;
  readViewShared: string;
  readViewNotDetachable: string;
  readViewEmpty: string;
  enqueueChunkShared: string;
  enqueueChunkNotDetachable: string;
  enqueueChunkEmpty: string;
  newViewShared: string;
  readViewNotView: string;
  readAtLeastViewNotView: string;
  enqueueChunkNotView: string;
  newViewNotView: string;
  readMinZero: string;
  readableStreamUncloneable: string | undefined;
  writableStreamUncloneable: string | undefined;
  strategyInitNotObject: typeof strategyInitNotObject;
  readerOptionsNotObject: string;
  valuesOptionsNotObject: string;
  byobReadOptionsNotObject: string;
  pipeToOptionsNotObject: string;
  pipeThroughOptionsNotObject: string;
  readableSourceNotStruct: string;
  readableStrategyNotStruct: string;
  writableSinkNotStruct: string;
  writableStrategyNotStruct: string;
  transformerNotStruct: string;
  transformWritableStrategyNotStruct: string;
  transformReadableStrategyNotStruct: string;
  transformerReadableTypeDefined: string;
  transformerWritableTypeDefined: string;
  sinkTypeInvalid: string;
  autoAllocateChunkSizeZero: string;
  writeToClosedStream: string;
  writeToClosingStream: string;
  closeClosedWritable: string;
  closeClosingWritable: string;
  closeErroredWritable: string;
  transformReadableNotReadable: string;
  textDecoderChunkNotBufferSource: string;
  compressionChunkNotBufferSource: string;
  identityChunkNotBytes: string;
  compressionFormatMissing: (className: string) => string;
};

module.exports = {
  readerLocked,
  writerLocked,
  abortLockedWritable,
  cancelLockedReadable,
  teeLockedReadable,
  iterateLockedReadable,
  closeLockedWritable,
  byobReaderNeedsByteStream,
  readerReleased,
  writerReleased,
  pipeSourceLocked,
  pipeDestinationClosed,
  pipeChunkNotBytes,
  pipeThroughDestinationLocked,
  pipeToDestinationLocked,
  defaultControllerCloseClosed,
  defaultControllerEnqueueClosed,
  byteControllerCloseClosed,
  byteControllerEnqueueClosed,
  strategySizeNotFunction,
  iteratorReturnNotFunction,
  asyncIteratorReturnNotObject,
  syncIteratorReturnNotObject,
  invalidReadableStreamType,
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
  writableStreamUncloneable,
  strategyInitNotObject,
  readerOptionsNotObject,
  valuesOptionsNotObject,
  byobReadOptionsNotObject,
  pipeToOptionsNotObject,
  pipeThroughOptionsNotObject,
  readableSourceNotStruct,
  readableStrategyNotStruct,
  writableSinkNotStruct,
  writableStrategyNotStruct,
  transformerNotStruct,
  transformWritableStrategyNotStruct,
  transformReadableStrategyNotStruct,
  transformerReadableTypeDefined,
  transformerWritableTypeDefined,
  sinkTypeInvalid,
  autoAllocateChunkSizeZero,
  writeToClosedStream,
  writeToClosingStream,
  closeClosedWritable,
  closeClosingWritable,
  closeErroredWritable,
  transformReadableNotReadable,
  textDecoderChunkNotBufferSource,
  compressionChunkNotBufferSource,
  identityChunkNotBytes,
  compressionFormatMissing,
};
