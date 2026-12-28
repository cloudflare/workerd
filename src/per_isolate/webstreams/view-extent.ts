'use strict';

// The byte extent of an ArrayBufferView or any other BufferSource, read
// through captured getters, and copies of such extents, for code that
// consumes caller-supplied bytes (the internal transform pairs' write paths,
// the native conduit's enqueue, the digest stream, byte-counting strategies,
// body collection).
//
// A view whose buffer has been detached, or that a resizable buffer has
// shrunk out from under, has no bytes: the typed-array getters report
// byteOffset and byteLength 0 for it, but the DataView getters throw a
// TypeError. These helpers give a DataView the typed arrays' answer, so
// such a view reads as empty whichever kind it is - as it does in the C++
// implementation, which treats it as zero-length. A detached ArrayBuffer
// is empty too: its byteLength getter reports 0. Requires only records.

import type { RecordHelpers } from './records';

const {
  ArrayBufferPrototypeByteLengthGet,
  DataViewPrototypeGetBuffer,
  DataViewPrototypeGetByteLength,
  DataViewPrototypeGetByteOffset,
  TypedArrayPrototypeGetBuffer,
  TypedArrayPrototypeGetByteLength,
  TypedArrayPrototypeGetByteOffset,
  TypedArrayPrototypeGetSymbolToStringTag,
  TypedArrayPrototypeSet,
  TypeError,
  Uint8Array,
} = primordials;

const { isArrayBuffer, isArrayBufferView, isSharedArrayBuffer } =
  nativeOps('types');

const { nullPrototypeRecord } = require('webstreams/records') as Pick<
  RecordHelpers,
  'nullPrototypeRecord'
>;

// Made for every chunk a write or an enqueue takes, so a record class (see
// nullPrototypeRecord).
class ViewExtent {
  declare buffer: ArrayBufferLike;
  declare byteOffset: number;
  declare byteLength: number;
  constructor(buffer: ArrayBufferLike, byteOffset: number, byteLength: number) {
    this.buffer = buffer;
    this.byteOffset = byteOffset;
    this.byteLength = byteLength;
  }
}
nullPrototypeRecord(ViewExtent);

// PRECONDITION: isArrayBufferView(view). A view without a [[TypedArrayName]]
// is a DataView, whose getters brand-check the receiver; they throw only for
// a detached or out-of-bounds view.
function viewByteLength(view: ArrayBufferView): number {
  if (TypedArrayPrototypeGetSymbolToStringTag(view) !== undefined) {
    return TypedArrayPrototypeGetByteLength(view) as number;
  }
  try {
    return DataViewPrototypeGetByteLength(view as DataView) as number;
  } catch {
    return 0;
  }
}

// PRECONDITION: isArrayBufferView(view). The buffer getters never throw.
function viewByteExtent(view: ArrayBufferView): ViewExtent {
  if (TypedArrayPrototypeGetSymbolToStringTag(view) !== undefined) {
    return new ViewExtent(
      TypedArrayPrototypeGetBuffer(view) as ArrayBufferLike,
      TypedArrayPrototypeGetByteOffset(view) as number,
      TypedArrayPrototypeGetByteLength(view) as number
    );
  }
  const dataView = view as DataView;
  const buffer = DataViewPrototypeGetBuffer(dataView) as ArrayBufferLike;
  let byteOffset = 0;
  let byteLength = 0;
  try {
    byteOffset = DataViewPrototypeGetByteOffset(dataView) as number;
    byteLength = DataViewPrototypeGetByteLength(dataView) as number;
  } catch {
    byteOffset = 0;
    byteLength = 0;
  }
  return new ViewExtent(buffer, byteOffset, byteLength);
}

// The extent of a BufferSource: a view's (see viewByteExtent), or the whole
// of an ArrayBuffer or SharedArrayBuffer. Undefined for anything else.
function bufferSourceExtent(chunk: unknown): ViewExtent | undefined {
  if (isArrayBufferView(chunk)) return viewByteExtent(chunk);
  if (isArrayBuffer(chunk)) {
    return new ViewExtent(
      chunk,
      0,
      ArrayBufferPrototypeByteLengthGet(chunk) as number
    );
  }
  if (isSharedArrayBuffer(chunk)) {
    // ArrayBuffer.prototype.byteLength throws on a SharedArrayBuffer, so read
    // the length through a Uint8Array; shared memory cannot be detached.
    return new ViewExtent(
      chunk,
      0,
      TypedArrayPrototypeGetByteLength(new Uint8Array(chunk)) as number
    );
  }
  return undefined;
}

// Copies byteLength bytes of buffer, from byteOffset, into a new Uint8Array.
// An empty extent never touches buffer: a detached view's extent is empty,
// and constructing a view over a detached buffer throws.
function copyExtent(
  buffer: ArrayBufferLike,
  byteOffset: number,
  byteLength: number
): Uint8Array {
  const copy = new Uint8Array(byteLength);
  if (byteLength > 0) {
    TypedArrayPrototypeSet(
      copy,
      new Uint8Array(buffer, byteOffset, byteLength)
    );
  }
  return copy;
}

// Throws invalidMessage for a chunk that copyByteChunk (identity.ts) does not
// take, without copying: an internal writable's chunk check (see
// refuseInvalidChunk in writable.ts).
function checkByteChunk(chunk: unknown, invalidMessage: string): void {
  if (chunk === undefined || typeof chunk === 'string') return;
  if (bufferSourceExtent(chunk) === undefined) {
    throw new TypeError(invalidMessage);
  }
}

export type ViewExtentHelpers = {
  viewByteLength: typeof viewByteLength;
  viewByteExtent: typeof viewByteExtent;
  bufferSourceExtent: typeof bufferSourceExtent;
  copyExtent: typeof copyExtent;
  checkByteChunk: typeof checkByteChunk;
};

module.exports = {
  viewByteLength,
  viewByteExtent,
  bufferSourceExtent,
  copyExtent,
  checkByteChunk,
};
