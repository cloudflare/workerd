'use strict';

// IdentityTransformStream and FixedLengthStream - non-standard
// byte-capable identity transforms.
//
// IdentityTransformStream is semantically equivalent to
// `new TransformStream()` (no-op, elided) except:
//  - The readable side is a BYTE STREAM (BYOB, min/atLeast, draining,
//     extraction - all inherited from ReadableByteStreamController).
//  - The writable side only accepts BYTES (ArrayBuffer, ArrayBufferView,
//     SharedArrayBuffer) and STRINGS (-> UTF-8 via TextEncoder).
//     Everything else: TypeError.
//  - All writes COPY the data (never transfer/detach the input buffer),
//     and the copy is taken SYNCHRONOUSLY inside writer.write() - via the
//     strategy size callback, the one hook the writable machinery runs
//     before control returns to the caller - so resizing or detaching the
//     buffer after write() cannot change or destroy what gets delivered.
//     SAB input forces copying anyway; uniform copy avoids a behavioral
//     split and matches legacy parity with the old C++ ITS (whose
//     processChunk copies inside write() for exactly these hazards).
//  - Zero-length writes are accepted as NO-OPS: the write resolves
//     immediately without touching the readable queue (no zero-length
//     chunk enqueued, no backpressure interaction, no pull). A detached
//     ArrayBuffer, and a view whose buffer is detached or out of bounds,
//     is zero-length, as in C++.
//
// See /src/tests/streams/identity/AGENTS.md for the IdentityTransformStream
// and FixedLengthStream specification.
//
// RENDEZVOUS MODEL
//
// A write's promise settles only once reads have CONSUMED its bytes, not
// when they are queued. Nothing moves to the readable side until a read
// asks: the readable uses highWaterMark 0, so its pull fires only while a
// read is pending. Each pull hands over everything already written, in
// order (#deliver): the rest of the write the sink is on, then the writes
// queued behind it, whose bytes were snapshotted when they were written
// (#snapshots). A direct BYOB read takes as much as fits in its view,
// across writes, through its byobRequest; a read with a minimum waits for
// it, then takes everything available, up to its view. Otherwise (a
// default read, or any read on a tee branch) each write's bytes are
// enqueued as one chunk, in a batch that notifies the readers once, so a
// branch's BYOB read spans them and a default read takes one write. A pull
// that finds nothing written parks until a write arrives (#parkedPull).
//
// The write the sink is on settles once the SLOWEST consumer (the sole
// reader, or the slowest tee branch) has read its last byte, tracked
// through the readable queue's consumption notification
// (#checkSettlement), so its bytes stay counted in the writer's
// desiredSize until then. A starved consumer (a pull that finds nothing
// more) releases a fully delivered write, as a pending read overrides
// backpressure in the queue's pull rule: an idle tee branch buffers rather
// than stalling the writer. A write read before the writable reaches it
// settles when its sink step runs.
//
// With spec_compliant_streams, this deliberately differs from the C++
// IdentityTransformStream, which also settles writes on consumption but
// answers a BYOB read with the bytes of one write at most, stops a read
// with a minimum once it is met, and settles a write once one tee branch
// has read it (the identity suite's ledger #22 and #23). Without the flag,
// the stream does as C++ does: a pull hands over one write's bytes, up to
// the room of the read it serves (its byobRequest's view, or a tee
// branch's BYOB read), and the next write's only while the read's minimum
// is unmet; and a write settles once its last byte has been handed over,
// whichever branch pulled it, but only after the read that took it has
// settled, so user code that the read's resolution runs can still abort
// it.
//
// writer.write() therefore does not resolve until reads consume it -
// callers must not `await writer.write()` before starting a read, or the
// result is a deadlock. Aborting the writable or cancelling the readable
// also wakes the waiting write, which then rejects.
//
// Correct usage:
//   const readPromise = reader.read();  // pull parks, waiting for data
//   await writer.write(chunk);          // delivered to the read
//   const { value } = await readPromise;
//
// Deadlock:
//   await writer.write(chunk);  // waits forever - no read pending
//   reader.read();              // never reached
//
// FixedLengthStream extends IdentityTransformStream with an
// `expectedLength` that flows through to the readable byte controller,
// giving `new Response(fixedLengthStream.readable)` its Content-Length
// header via the existing expectedLength machinery.
//
// Not a subclass of the standard TransformStream: the byte-stream
// readable, the write-side validation, and the copy-not-transfer
// semantics make it a distinct class with its own wiring.

import type {
  PromiseWithResolvers as PromiseWithResolversType,
  QueuingStrategy,
  ReadableStream as ReadableStreamType,
  WritableStream as WritableStreamType,
} from './types';
import type {
  RingBuffer as RingBufferType,
  RingBufferConstructor,
} from './ring-buffer';
import type { CommonHelpers } from './common';
import type { CompatFlags } from './compat';
import type { CppConversionHelpers } from './cpp-conversion';
import type { Messages } from './messages';
import type { SerializationHelpers } from '../serialization';
import type { ViewExtentHelpers } from './view-extent';

const {
  ArrayPrototypePush,
  BigInt,
  Error,
  Number,
  ObjectDefineProperties,
  ObjectDefineProperty,
  PromisePrototypeThen,
  PromiseResolve,
  PromiseWithResolvers,
  RangeError,
  StringPrototypeIndexOf,
  StringPrototypeSlice,
  Symbol,
  SymbolToStringTag,
  TypeError,
  TypedArrayPrototypeGetBuffer,
  TypedArrayPrototypeGetByteLength,
  TypedArrayPrototypeGetByteOffset,
  TypedArrayPrototypeSet,
  Uint8Array,
  getProtoGetter,
  uncurryThis,
} = primordials;

const { encode: encodeUtf8 } = nativeOps('encoding').TextEncoderUtil;

const {
  ReadableStream,
  ReadableByteStreamController,
  ReadableStreamBYOBRequest,
  internalsForTransform: readableInternals,
} = require('webstreams/readable');
const {
  WritableStream,
  WritableStreamDefaultController,
  internalsForPipe: writableInternals,
} = require('webstreams/writable');
const {
  isActualObject,
  kNullProtoObject,
  kEnumerable,
  normalizeExpectedLength,
  nullPrototypeRecord,
  QueuingStrategyRecord,
  UnderlyingSinkRecord,
  UnderlyingSourceRecord,
  toStringTagProperty,
  toStrategyDictionary,
  convertHighWaterMark,
  legacyInstanceProperties,
  defineTransformSides,
} = require('webstreams/common') as CommonHelpers;
const { abortClearsQueue, cppCompat } =
  require('webstreams/compat') as CompatFlags;
const { convertJsgUint64 } =
  require('webstreams/cpp-conversion') as CppConversionHelpers;

const { markUncloneable } = require('serialization') as SerializationHelpers;
const { identityChunkNotBytes } = require('webstreams/messages') as Messages;
const { bufferSourceExtent, checkByteChunk, copyExtent } =
  require('webstreams/view-extent') as ViewExtentHelpers;
const { RingBuffer } = require('webstreams/ring-buffer') as {
  RingBuffer: RingBufferConstructor;
};

const writableControllerError = uncurryThis(
  WritableStreamDefaultController.prototype.error
) as (controller: object, reason: unknown) => void;

// --- Bootstrap captures (byte controller methods + TextEncoder) ----------

const byteControllerClose = uncurryThis(
  ReadableByteStreamController.prototype.close
) as (controller: object) => void;
const byteControllerError = uncurryThis(
  ReadableByteStreamController.prototype.error
) as (controller: object, reason: unknown) => void;
const byteControllerByobRequestGet = getProtoGetter<
  (controller: object) => object | null
>(ReadableByteStreamController.prototype, 'byobRequest');
const byobRequestViewGet = getProtoGetter<
  (request: object) => Uint8Array | null
>(ReadableStreamBYOBRequest.prototype, 'view');
const byobRequestAtLeastGet = getProtoGetter<
  (request: object) => number | null
>(ReadableStreamBYOBRequest.prototype, 'atLeast');
const byteControllerDesiredSizeGet = getProtoGetter<
  (controller: object) => number | null
>(ReadableByteStreamController.prototype, 'desiredSize');
const byobRequestRespond = uncurryThis(
  ReadableStreamBYOBRequest.prototype.respond
) as (request: object, bytesWritten: number) => void;

// ---------------------------------------------------------------------------
// Chunk validation and copy
//
// Returns a COPIED Uint8Array for byte inputs, UTF-8 bytes for strings, or
// undefined for zero-length inputs (write no-op). An undefined chunk
// (`write()`, `write(undefined)`) is a no-op too, as in C++, where the
// internal controller's chunk argument is optional. Throws TypeError for
// anything else. Never detaches the input buffer.

function validateAndCopyChunk(chunk: unknown): Uint8Array | undefined {
  return copyByteChunk(chunk, identityChunkNotBytes);
}

// The bytes a write of `chunk` sends through C++'s internal writables
// (WritableStreamInternalController::write's processChunk), copied:
// undefined for none. Without spec_compliant_streams, the compression
// streams' writables take chunks this way too (compression.ts).
function copyByteChunk(
  chunk: unknown,
  invalidMessage: string
): Uint8Array | undefined {
  if (chunk === undefined) return undefined;
  if (typeof chunk === 'string') {
    // cpp-compat (ID-25): C++ writes a string's bytes up to its first NUL.
    // UTF-8 encodes U+0000 alone as a 0 byte, so cut the string there.
    const nul = cppCompat ? StringPrototypeIndexOf(chunk, '\0') : -1;
    const text = nul < 0 ? chunk : StringPrototypeSlice(chunk, 0, nul);
    if (text.length === 0) return undefined;
    return encodeUtf8(text);
  }
  // A detached or out-of-bounds input is empty (see view-extent.ts).
  const extent = bufferSourceExtent(chunk);
  if (extent === undefined) throw new TypeError(invalidMessage);
  const { buffer, byteOffset, byteLength } = extent;
  if (byteLength === 0) return undefined;
  return copyExtent(buffer, byteOffset, byteLength);
}

let assertIsIdentityTransformStream: (self: IdentityTransformStream) => void;
// Whether `value` is an IdentityTransformStream (a FixedLengthStream too).
let isIdentityTransformStream: (value: unknown) => boolean;
// An IdentityTransformStream's two sides, read without the prototype's
// getters, which user code can patch: the TransformStream constructor of
// a worker without transformstream_enable_standard_constructor takes them
// over (transform.ts).
let identityReadableOf: (
  stream: IdentityTransformStream
) => ReadableStreamType<Uint8Array>;
let identityWritableOf: (
  stream: IdentityTransformStream
) => WritableStreamType<unknown>;

// ---------------------------------------------------------------------------

const kPrivateSymbol: symbol = Symbol('private');

// A write accepted by the writable, snapshotted in its size() callback (see
// sizeAndSnapshot). Entries are tagged with an own `ok` data property rather
// than discriminated with an `in` check so that a polluted Object.prototype
// cannot forge or mask the discriminant. The snapshot entries and the
// in-flight write are made per write, so they are record classes (see
// nullPrototypeRecord).
class AcceptedWrite {
  declare ok: true;
  // The write's bytes; undefined for a zero-length write.
  declare copied: Uint8Array | undefined;
  // How many of them have been handed to the readable side.
  declare delivered: number;
  // Whether they are counted against a FixedLengthStream's budget.
  declare budgeted: boolean;
  // The offset, in the delivered byte stream, just past the write's last
  // byte; -1 until all of it has been delivered.
  declare end: number;
  constructor(copied: Uint8Array | undefined) {
    this.ok = true;
    this.copied = copied;
    this.delivered = 0;
    this.budgeted = false;
    this.end = -1;
  }
}
nullPrototypeRecord(AcceptedWrite);
// A write whose chunk sizeAndSnapshot rejected, with the error.
class RejectedWrite {
  declare ok: false;
  declare error: unknown;
  constructor(error: unknown) {
    this.ok = false;
    this.error = error;
  }
}
nullPrototypeRecord(RejectedWrite);
type SnapshotEntry = AcceptedWrite | RejectedWrite;
// The fields of the BYOB read a pull serves on a tee branch
// (readableInternals.pullingByobRead).
interface PullingRead {
  byteLength: number;
  bytesFilled: number;
  minimumFill: number;
}

// The write whose sink step is in flight, with its promise.
class InFlightWrite {
  declare entry: AcceptedWrite;
  declare pending: PromiseWithResolversType<void>;
  constructor(entry: AcceptedWrite, pending: PromiseWithResolversType<void>) {
    this.entry = entry;
    this.pending = pending;
  }
}
nullPrototypeRecord(InFlightWrite);

// cpp-compat (ID-21): what a cancelled sink write leaves in C++: a
// DISCONNECTED exception, which reaches JavaScript as this retryable Error.
function disconnectionError(): Error {
  const error = new Error('Network connection lost.');
  ObjectDefineProperty(error, 'retryable', {
    __proto__: null,
    value: true,
    writable: true,
    enumerable: true,
    configurable: true,
  } as PropertyDescriptor);
  return error;
}

class IdentityTransformStream {
  #readable: ReadableStreamType<Uint8Array>;
  #writable: WritableStreamType<unknown>;
  #readableController: object | undefined;
  #writableController: object | undefined;
  // Every accepted write whose sink step has not begun, in order (see
  // sizeAndSnapshot). Their bytes are already written, so a read may take
  // them before the writable hands the write to the sink.
  #snapshots: RingBufferType<SnapshotEntry> = new RingBuffer();
  // The write whose sink step is in flight, with its promise: resolved once
  // the slowest consumer has read past its last byte, rejected when the
  // stream errors.
  #current: InFlightWrite | undefined;
  // Whether a pull found nothing written; it is settled once data arrives
  // or the stream ends.
  #parkedPull: boolean = false;
  // Bytes handed to the readable side so far.
  #deliveredTotal: number = 0;
  #settlementCheckScheduled: boolean = false;
  #deliveryScheduled: boolean = false;
  // True while #deliver answers a read; it checks settlement itself once
  // the read is answered.
  #delivering: boolean = false;
  // Byte budget for FixedLengthStream enforcement. undefined for plain
  // IdentityTransformStream; set to expectedLength for FixedLengthStream.
  // Decremented as each write is delivered (or reaches the sink), or,
  // without spec_compliant_streams, as each read takes bytes (ID-11);
  // overwrite/underwrite errors match C++
  // (identity-transform-stream.c++ tryReadInternal). A bigint, as the
  // length converts to one (normalizeExpectedLength).
  #remaining: bigint | undefined;
  // cpp-compat (ID-10, ID-21): the error state of C++'s
  // IdentityTransformStreamImpl, used without spec_compliant_streams. The
  // first error is kept: a later abort or cancel does not replace it, the
  // next sink write or close throws it, and the next read rejects with it
  // (#failPullAsCpp).
  #cppErrored: boolean = false;
  #cppError: unknown;
  // cpp-compat (ID-30): whether a pull that found #cppError is to error the
  // readable with it (#failPullAsCpp).
  #pullFailureScheduled: boolean = false;
  // cpp-compat (ID-11): a FixedLengthStream closed short of its length, for
  // the next pull to error the readable with.
  #shortCloseError: unknown;
  // cpp-compat: an abort without internal_writable_stream_abort_clears_queue,
  // which leaves the write in flight to complete once read, as C++'s does.
  #abortAwaitsWrite: boolean = false;
  // cpp-compat (ID-8): the reason of the writable's abort, through a KJ
  // exception.
  #abortReasonAsCpp: unknown;

  static {
    isIdentityTransformStream = (value) =>
      isActualObject(value) && #readable in value;
    assertIsIdentityTransformStream = function (self) {
      if (!isIdentityTransformStream(self))
        throw new TypeError('Illegal invocation');
    };
    identityReadableOf = (stream) => stream.#readable;
    identityWritableOf = (stream) => stream.#writable;
  }

  // Bytes every consumer has read: those delivered, less the slowest
  // consumer's backlog (the readable's high-water mark is 0, so its
  // desiredSize is minus the largest backlog among the cursors).
  #consumedBySlowest(): number {
    const rc = this.#readableController;
    if (rc === undefined) return 0;
    const desiredSize = byteControllerDesiredSizeGet(rc);
    const backlog = desiredSize === null || desiredSize >= 0 ? 0 : -desiredSize;
    return this.#deliveredTotal - backlog;
  }

  // A consumer is starved: it has a pending read and has taken everything
  // delivered (the pull found nothing more). As the queue's pull rule lets
  // a pending read on any cursor override backpressure, a starved consumer
  // releases the in-flight write once all its bytes are delivered, so an
  // idle tee branch buffers instead of stalling the writer.
  #releaseForStarvedConsumer(): void {
    const current = this.#current;
    if (current === undefined || current.entry.end < 0) return;
    if (this.#writableErroring()) return;
    this.#current = undefined;
    current.pending.resolve();
  }

  // Resolves the in-flight write once the slowest consumer has read past
  // its last byte.
  #checkSettlement(): void {
    const current = this.#current;
    if (current === undefined) return;
    const end = current.entry.end;
    if (end < 0) return;
    // cpp-compat (ID-23): in C++ a write completes once its last byte has
    // been read from the source, by whichever tee branch pulled it.
    if (!cppCompat && end > this.#consumedBySlowest()) return;
    if (this.#writableErroring()) return;
    this.#current = undefined;
    current.pending.resolve();
  }

  // Checks settlement a microtask later.
  #scheduleSettlementCheck(): void {
    if (this.#current === undefined || this.#settlementCheckScheduled) return;
    this.#settlementCheckScheduled = true;
    PromisePrototypeThen(PromiseResolve(), () => {
      this.#settlementCheckScheduled = false;
      this.#checkSettlement();
    });
  }

  // Once the writable is erroring (aborted, or the readable cancelled or
  // errored), the in-flight write is left to #unblockWrite, which rejects
  // it. A consumer's progress can still be observed in between - a
  // settlement check deferred from before, or a read answered while user
  // code aborts from inside its resolution - and by then the readable's
  // backlog no longer measures what the consumers have read. After an abort
  // that awaits the write, the write completes as ever.
  #writableErroring(): boolean {
    if (this.#abortAwaitsWrite) return false;
    const state = writableInternals.getState(this.#writable);
    return state === 'erroring' || state === 'errored';
  }

  // The readable queue's consumption notification. It runs inside the
  // queue's walk, so the check itself waits a microtask - unless #deliver
  // is answering a read, as it checks right after.
  #onConsumption(): void {
    if (!this.#delivering) this.#scheduleSettlementCheck();
  }

  // Rejects the in-flight write with the writable's stored error. Checked a
  // microtask later: abort() calls its hook before the writable starts
  // erroring.
  #unblockWrite(): void {
    if (this.#current === undefined) return;
    PromisePrototypeThen(PromiseResolve(), () => {
      const current = this.#current;
      if (current === undefined) return;
      const state = writableInternals.getState(this.#writable);
      if (state !== 'erroring' && state !== 'errored') return;
      this.#current = undefined;
      current.pending.reject(writableInternals.getStoredError(this.#writable));
    });
  }

  // cpp-compat (ID-21): whether C++'s sink holds a write: the one parked
  // here, or the first write not yet wholly read. Once a read has taken the
  // write before it, C++ moves that one into the sink before JavaScript
  // runs again, where this writable may still have it queued.
  #writeInSinkAsCpp(): boolean {
    const current = this.#current;
    // One a read has taken all of has left the sink, though its promise may
    // still have to settle.
    if (current !== undefined && current.entry.end < 0) return true;
    const snapshots = this.#snapshots;
    for (let i = 0; i < snapshots.length; i++) {
      const entry = snapshots.get(i) as SnapshotEntry;
      if (entry.ok && entry.copied !== undefined && entry.end < 0) return true;
    }
    return false;
  }

  // Settles a parked pull: data has arrived, or the stream has ended.
  #releaseParkedPull(): void {
    if (this.#parkedPull) {
      this.#parkedPull = false;
      readableInternals.pullSettled(this.#readableController as object);
    }
  }

  // Counts a write against a FixedLengthStream's budget. False if it does
  // not fit: it is then not delivered, and its sink step errors the stream.
  // cpp-compat (ID-11): without spec_compliant_streams, #deliver counts
  // each read against it instead, as C++ does.
  #budget(entry: AcceptedWrite): boolean {
    if (entry.budgeted) return true;
    const remaining = this.#remaining;
    if (remaining !== undefined && !cppCompat) {
      const len = BigInt(
        TypedArrayPrototypeGetByteLength(entry.copied as Uint8Array) as number
      );
      if (len > remaining) return false;
      this.#remaining = remaining - len;
    }
    entry.budgeted = true;
    return true;
  }

  // The undelivered writes, in order - the rest of the in-flight write,
  // then the writes queued behind it - up to `limit` bytes, counted against
  // a FixedLengthStream's budget as they are taken.
  //
  // cpp-compat (ID-22, ID-23): up to `need` bytes instead, the read's
  // minimum: C++ reads one write at a time, until the read has it.
  #collectUndelivered(limit: number, need: number): AcceptedWrite[] {
    const stop = cppCompat ? need : limit;
    const segments: AcceptedWrite[] = [];
    let total = 0;
    const current = this.#current;
    if (current !== undefined && current.entry.end < 0) {
      ArrayPrototypePush(segments, current.entry);
      total += this.#undeliveredBytes(current.entry);
    }
    // cpp-compat (ID-21): C++ drops the writes queued behind the one such an
    // abort waits for.
    if (this.#abortAwaitsWrite) return segments;
    const snapshots = this.#snapshots;
    for (let i = 0; i < snapshots.length && total < stop; i++) {
      const entry = snapshots.get(i) as SnapshotEntry;
      if (!entry.ok || entry.copied === undefined || entry.end >= 0) continue;
      if (!this.#budget(entry)) break;
      ArrayPrototypePush(segments, entry);
      total += this.#undeliveredBytes(entry);
    }
    return segments;
  }

  #undeliveredBytes(entry: AcceptedWrite): number {
    return (
      (TypedArrayPrototypeGetByteLength(entry.copied as Uint8Array) as number) -
      entry.delivered
    );
  }

  // cpp-compat (ID-11): C++ reads the writes one at a time, each up to the
  // room left in the read, and counts what it takes from each against a
  // FixedLengthStream's length. The first write that takes more than is
  // left errors the stream with TypeError instead, and the read gets
  // nothing. The writes before it fulfill, as C++ completes a write once a
  // read has its bytes, and so does that write if the read took all of it;
  // one it took part of rejects, as do the writes after it, which the read
  // never reached, and close. Otherwise, counts the read. False when the
  // pull may hand over `segments`, up to `room` bytes.
  #overflowsAsCpp(segments: AcceptedWrite[], room: number): boolean {
    const remaining = this.#remaining;
    if (!cppCompat || remaining === undefined) return false;
    let left = remaining;
    let space = room;
    let overflowAt = -1;
    for (let i = 0; i < segments.length && space > 0; i++) {
      const bytes = this.#undeliveredBytes(segments[i] as AcceptedWrite);
      const n = bytes < space ? bytes : space;
      if (BigInt(n) > left) {
        overflowAt = i;
        break;
      }
      left -= BigInt(n);
      space -= n;
    }
    if (overflowAt < 0) {
      this.#remaining = left;
      return false;
    }
    const error = new TypeError(
      'Attempt to write too many bytes through a FixedLengthStream.'
    );
    if (!this.#cppErrored) {
      this.#cppErrored = true;
      this.#cppError = error;
    }
    byteControllerError(this.#readableController as object, error);
    for (let i = 0; i <= overflowAt; i++) {
      const entry = segments[i] as AcceptedWrite;
      const bytes = this.#undeliveredBytes(entry);
      if (i === overflowAt && bytes > space) break;
      entry.delivered += bytes;
      this.#deliveredTotal += bytes;
      entry.end = this.#deliveredTotal;
    }
    const current = this.#current;
    if (current !== undefined && segments[0] === current.entry) {
      this.#current = undefined;
      if (current.entry.end >= 0) {
        current.pending.resolve();
      } else {
        current.pending.reject(error);
      }
    }
    return true;
  }

  // Hands the read that pulled everything already written, in write order
  // (see the rendezvous model above). A BYOB read with a byobRequest (a
  // direct reader) takes as much as fits in its view, across writes,
  // answered with one respond(); otherwise (a default read, or any read on
  // a tee branch) each write's remaining bytes are enqueued as one chunk,
  // in a batch that notifies the consumers once, so a branch's BYOB read
  // fills across them and a default read still takes one write. False if
  // nothing is written.
  //
  // Runs only while a pull is outstanding (from sourcePull, or for a parked
  // pull), so the controller cannot call pull again until that pull
  // settles.
  //
  // Bytes a read has taken count as read even while it waits for its
  // minimum (readAtLeast, { min }): the write they came from may settle,
  // so a writer that awaits each write can supply the rest.
  #deliver(): boolean {
    // cpp-compat (ID-21): once C++'s stream has taken an error, no read
    // gets the bytes of a write: neither the one an abort cancelled nor one
    // made since, which the sink then refuses.
    if (cppCompat && this.#cppErrored) return false;
    const rc = this.#readableController as object;
    const request = byteControllerByobRequestGet(rc);
    const view = request === null ? null : byobRequestViewGet(request);
    if (request !== null && view !== null) {
      const viewLength = TypedArrayPrototypeGetByteLength(view) as number;
      const segments = this.#collectUndelivered(
        viewLength,
        byobRequestAtLeastGet(request) ?? 1
      );
      if (segments.length === 0) return false;
      if (this.#overflowsAsCpp(segments, viewLength)) return true;
      const viewBuffer = TypedArrayPrototypeGetBuffer(view) as ArrayBuffer;
      const viewOffset = TypedArrayPrototypeGetByteOffset(view) as number;
      let filled = 0;
      for (let i = 0; i < segments.length && filled < viewLength; i++) {
        const entry = segments[i] as AcceptedWrite;
        const bytes = entry.copied as Uint8Array;
        const left = this.#undeliveredBytes(entry);
        const room = viewLength - filled;
        const n = left < room ? left : room;
        TypedArrayPrototypeSet(
          new Uint8Array(viewBuffer, viewOffset + filled, n),
          new Uint8Array(
            TypedArrayPrototypeGetBuffer(bytes) as ArrayBuffer,
            (TypedArrayPrototypeGetByteOffset(bytes) as number) +
              entry.delivered,
            n
          )
        );
        entry.delivered += n;
        filled += n;
        this.#deliveredTotal += n;
        if (n === left) entry.end = this.#deliveredTotal;
      }
      this.#delivering = true;
      try {
        byobRequestRespond(request, filled);
      } finally {
        this.#delivering = false;
      }
    } else {
      // cpp-compat (ID-23): kj's tee reads the source with the size of the
      // branch read that pulls, and a default read takes one write.
      const read = cppCompat
        ? (readableInternals.pullingByobRead(rc) as PullingRead | undefined)
        : undefined;
      let room = Infinity;
      let need = 1;
      if (read !== undefined) {
        room = read.byteLength - read.bytesFilled;
        const unmet = read.minimumFill - read.bytesFilled;
        if (unmet > need) need = unmet;
      }
      const segments = this.#collectUndelivered(Infinity, need);
      if (segments.length === 0) return false;
      if (this.#overflowsAsCpp(segments, room)) return true;
      const chunks: Uint8Array[] = [];
      for (let i = 0; i < segments.length && room > 0; i++) {
        const entry = segments[i] as AcceptedWrite;
        const bytes = entry.copied as Uint8Array;
        const left = this.#undeliveredBytes(entry);
        const n = left < room ? left : room;
        // A part of a write is a copy: the queue can hand a chunk to a
        // reader without copying it, and the rest of the write is still to
        // be delivered from its buffer.
        ArrayPrototypePush(
          chunks,
          entry.delivered === 0 && n === left
            ? bytes
            : copyExtent(
                TypedArrayPrototypeGetBuffer(bytes) as ArrayBuffer,
                (TypedArrayPrototypeGetByteOffset(bytes) as number) +
                  entry.delivered,
                n
              )
        );
        this.#deliveredTotal += n;
        entry.delivered += n;
        room -= n;
        if (n === left) entry.end = this.#deliveredTotal;
      }
      this.#delivering = true;
      try {
        readableInternals.enqueueBytesBatch(rc, chunks);
      } finally {
        this.#delivering = false;
      }
    }
    // cpp-compat (ID-U8): C++ settles the write's promise once the read's
    // result has reached JavaScript, which takes the read promise a
    // microtask (readable-byte ledger #34), so user code that its
    // resolution runs, such as a `then` getter, can still abort the write.
    if (cppCompat) this.#scheduleSettlementCheck();
    else this.#checkSettlement();
    return true;
  }

  // A parked pull takes a write as soon as it is written. The write's
  // size() callback is where it arrives, inside writer.write() and before
  // the write is queued, so the delivery waits a microtask; unless the
  // sink takes the write before writer.write() returns, as its sink step
  // delivers it to the parked pull itself.
  #scheduleDelivery(): void {
    if (!this.#parkedPull || this.#deliveryScheduled) return;
    if (writableInternals.sinkTakesWriteNow(this.#writable)) return;
    this.#deliveryScheduled = true;
    PromisePrototypeThen(PromiseResolve(), () => {
      this.#deliveryScheduled = false;
      if (this.#parkedPull && this.#deliver()) {
        this.#releaseParkedPull();
      }
    });
  }

  // The stream has ended: drop the undelivered writes and settle a parked
  // pull.
  #discardPending(): void {
    this.#snapshots.clear();
    this.#releaseParkedPull();
  }

  // cpp-compat (ID-10): C++ rejects a write parked in the sink with the
  // cancel reason, which errors the writable. With none parked, the
  // writable stays writable, and the next write or close throws the reason.
  #cancelAsCpp(reason: unknown): void {
    if (this.#cppErrored) return;
    this.#cppErrored = true;
    this.#cppError = reason;
    const current = this.#current;
    if (current === undefined) {
      this.#releaseParkedPull();
      return;
    }
    this.#current = undefined;
    this.#discardPending();
    // A read has taken all of it, though its promise had yet to settle.
    if (current.entry.end >= 0) current.pending.resolve();
    else current.pending.reject(reason);
  }

  // cpp-compat (ID-U4): a pipe from a native or internal source, aborted by
  // its signal, cancels its write parked in the sink, and C++'s stream
  // takes the disconnection error, which the next read rejects with. The
  // pipe leaves the writable writable: the write rejects non-fatally, and
  // the next write or close throws the error.
  #cancelPipeWriteAsCpp(): void {
    const current = this.#current;
    if (current === undefined || this.#cppErrored) return;
    const error = disconnectionError();
    this.#cppErrored = true;
    this.#cppError = error;
    this.#current = undefined;
    current.pending.reject(writableInternals.nonFatalWriteRejection(error));
  }

  // cpp-compat (ID-30): C++'s readable takes the stream's error only when
  // a read reaches it, which then rejects a turn later: until then its
  // closed promise stays pending, a second read rejects as concurrent
  // (ID-16), and a cancel fulfills. Parks the pull that reached the error,
  // and errors the readable with it a microtask later.
  #failPullAsCpp(): void {
    this.#parkedPull = true;
    if (this.#pullFailureScheduled) return;
    this.#pullFailureScheduled = true;
    PromisePrototypeThen(PromiseResolve(), () => {
      this.#pullFailureScheduled = false;
      if (!this.#parkedPull) return;
      byteControllerError(this.#readableController as object, this.#cppError);
      this.#releaseParkedPull();
    });
  }

  // cpp-compat (ID-11): errors the readable of a FixedLengthStream closed
  // short of its length, at the read that finds the end.
  #failShortClose(): void {
    byteControllerError(
      this.#readableController as object,
      this.#shortCloseError
    );
    this.#releaseParkedPull();
  }

  #errorWritableAndUnblockWrite(reason: unknown): void {
    this.#discardPending();
    const wc = this.#writableController;
    if (wc !== undefined) {
      writableControllerError(wc, reason);
    }
    this.#unblockWrite();
  }

  constructor(writableStrategy?: QueuingStrategy<unknown>);
  // Internal: called by FixedLengthStream.
  constructor(
    internal: symbol,
    expectedLength: bigint,
    writableStrategy?: QueuingStrategy<unknown>
  );
  constructor(
    writableStrategyOrInternal?: QueuingStrategy<unknown> | symbol,
    internalExpectedLength?: bigint,
    internalWritableStrategy?: QueuingStrategy<unknown>
  ) {
    markUncloneable(this);
    // External: new IdentityTransformStream() or
    // new IdentityTransformStream(writableStrategy).
    // Internal (from FixedLengthStream): new ITS(kPrivateSymbol, len, strategy?).
    let writableStrategy: QueuingStrategy<unknown> | undefined;
    let expectedLength: bigint | undefined;
    if (writableStrategyOrInternal === kPrivateSymbol) {
      expectedLength = internalExpectedLength;
      writableStrategy = internalWritableStrategy;
    } else {
      writableStrategy = toStrategyDictionary(writableStrategyOrInternal);
    }
    writableStrategy ??= kNullProtoObject;

    // Initialize byte budget for FixedLengthStream enforcement.
    this.#remaining = expectedLength;

    // The strategy size callback is the one hook the writable machinery
    // runs SYNCHRONOUSLY inside writer.write(), so the chunk snapshot is
    // taken here - before control returns to the caller, and therefore
    // before the caller can resize or detach the buffer. sinkWrite
    // consumes the snapshots in FIFO order: the machinery calls size()
    // exactly once per write and runs the sink write algorithm for the
    // accepted ones in the same order. Until then a snapshot is already
    // written as far as reads are concerned (#deliver). The machinery runs
    // size() BEFORE its own state checks, so a write against a
    // closing/errored stream is detected and skipped without copying (see
    // willAcceptWrite in writable.ts), keeping doomed writes from growing
    // the FIFO; terminal transitions clear entries whose queued writes the
    // machinery discards.
    //
    // An INVALID chunk must not throw out of size(): the spec's
    // GetChunkSize error path errors the stream immediately, which would
    // reject earlier valid writes still sitting in the queue instead of
    // letting them deliver. The validation error is recorded in the FIFO
    // instead and thrown when its entry's turn reaches sinkWrite - so
    // errors surface in write order, exactly as when validation lived in
    // sinkWrite itself, and everything written before the bad chunk still
    // flows. (The error entry transiently counts one unit of queue size.)
    //
    // When highWaterMark is explicitly provided, the returned size is the
    // byte length so that desiredSize tracks bytes rather than chunk
    // count, matching the C++ WritableStreamInternalController which uses
    // adjustWriteBufferSize with actual byte lengths. Without an explicit
    // highWaterMark the returned size stays 1 per chunk; without
    // spec_compliant_streams it is 0, as C++ then installs no accounting
    // at all (ID-17): desiredSize stays 1, and ready is never replaced.
    //
    // A user-supplied highWaterMark of -0 is normalized to +0 so it cannot
    // surface as a negative-zero desiredSize; the C++ implementation's
    // uint64 coercion normalizes it the same way. For a number, adding 0
    // changes nothing else; non-number values pass through untouched to
    // the writable machinery's own conversion. This also covers
    // FixedLengthStream, whose capped strategy flows through super() into
    // this read.
    //
    // Without spec_compliant_streams, the highWaterMark converts as C++'s
    // uint64_t does, and a FixedLengthStream's capped number converts to
    // itself.
    let explicitHighWaterMark: unknown = writableStrategy.highWaterMark;
    if (cppCompat && explicitHighWaterMark !== undefined) {
      // cpp-compat (ID-24)
      explicitHighWaterMark = Number(convertJsgUint64(explicitHighWaterMark));
    } else if (typeof explicitHighWaterMark === 'number') {
      explicitHighWaterMark += 0;
    }
    // cpp-compat (ID-17)
    const kUnitSize = cppCompat && explicitHighWaterMark === undefined ? 0 : 1;
    const sizeAndSnapshot = (chunk: unknown): number => {
      // Doomed writes are skipped without copying (see willAcceptWrite in
      // writable.ts for the size()-before-state-checks coupling).
      if (!writableInternals.willAcceptWrite(this.#writable)) {
        return kUnitSize;
      }
      try {
        const copied = validateAndCopyChunk(chunk);
        // With byte accounting, a write counts the bytes it copied: a
        // string's UTF-8 encoding, a buffer's or view's extent at write
        // time. This only signals backpressure (desiredSize, ready); the
        // FixedLengthStream budget counts delivered bytes on its own.
        // In-flight bytes stay counted until the write completes, since
        // the writable dequeues after the sink settles, as the C++
        // controller counts every byte until it is consumed.
        const size =
          explicitHighWaterMark === undefined
            ? kUnitSize
            : copied === undefined
              ? 0
              : (TypedArrayPrototypeGetByteLength(copied) as number);
        this.#snapshots.push(new AcceptedWrite(copied));
        if (copied !== undefined) this.#scheduleDelivery();
        return size;
      } catch (error) {
        this.#snapshots.push(new RejectedWrite(error));
        return kUnitSize;
      }
    };
    const sinkStrategy = new QueuingStrategyRecord(
      explicitHighWaterMark as number | undefined,
      sizeAndSnapshot
    );

    // --- Writable side (byte-only ingress) ---
    const sinkWrite = (_chunk: unknown): Promise<void> | undefined => {
      // The snapshot was taken in sizeAndSnapshot when this write was
      // accepted; the raw chunk argument is deliberately unused (its
      // buffer may have been resized or detached since).
      const snapshots = this.#snapshots;
      if (snapshots.length === 0) {
        throw new TypeError(
          'IdentityTransformStream internal error: snapshot queue desync'
        );
      }
      const entry = snapshots.shift() as SnapshotEntry;
      // A recorded validation error surfaces here, at its FIFO turn, as a
      // NON-FATAL write rejection: this write's promise rejects while the
      // stream stays usable and queued writes behind it still deliver -
      // the per-write invalid-chunk contract shared with the C++ internal
      // controllers.
      if (!entry.ok) {
        throw writableInternals.nonFatalWriteRejection(entry.error);
      }
      if (entry.copied === undefined) return; // zero-length no-op
      // cpp-compat (ID-11): a write a read has taken all of has completed
      // in C++, even if the read then errored the stream.
      if (cppCompat && entry.end >= 0) return;
      if (this.#cppErrored) {
        // cpp-compat (ID-10, ID-21)
        this.#discardPending();
        throw this.#cppError;
      }

      // FixedLengthStream overwrite enforcement (matches C++
      // identity-transform-stream.c++ tryReadInternal overwrite check). A
      // write already delivered fitted the budget.
      if (!this.#budget(entry)) {
        const err = new RangeError(
          'Attempt to write too many bytes through a FixedLengthStream.'
        );
        const rc = this.#readableController;
        if (rc !== undefined) byteControllerError(rc, err);
        this.#discardPending();
        throw err;
      }

      // RENDEZVOUS: the write settles once the slowest consumer has read
      // its last byte (#checkSettlement) or a consumer is starved, or
      // rejects when the writable is aborted or the readable cancelled
      // (#unblockWrite). See file-level comment. A read may already have
      // taken it: then it settles now if the slowest consumer has read it,
      // or if a consumer is starved (a pull is parked), or, without
      // spec_compliant_streams, once it has all been handed over.
      if (
        entry.end >= 0 &&
        (cppCompat ||
          this.#parkedPull ||
          entry.end <= this.#consumedBySlowest())
      ) {
        return;
      }
      const pending = PromiseWithResolvers() as PromiseWithResolversType<void>;
      this.#current = new InFlightWrite(entry, pending);
      if (this.#parkedPull && this.#deliver()) {
        this.#releaseParkedPull();
      }
      return pending.promise;
    };
    // FixedLengthStream underwrite enforcement (matches C++
    // identity-transform-stream.c++ tryReadInternal underwrite check).
    // Not called on abort - sinkAbort fires instead, naturally
    // skipping the underwrite check (matching C++ behavior).
    const sinkClose = (): void => {
      if (this.#cppErrored) throw this.#cppError; // cpp-compat (ID-10, ID-21)
      if (this.#remaining !== undefined && this.#remaining > 0n && cppCompat) {
        // cpp-compat (ID-11): C++ checks on the read path, so close()
        // fulfills, and the read that finds the end early errors the
        // stream with TypeError.
        this.#shortCloseError = new TypeError(
          'FixedLengthStream did not see all expected bytes before close().'
        );
        if (this.#parkedPull) this.#failShortClose();
        return;
      }
      if (this.#remaining !== undefined && this.#remaining > 0n) {
        const err = new RangeError(
          'FixedLengthStream did not see all expected bytes before close().'
        );
        const rc = this.#readableController;
        if (rc !== undefined) byteControllerError(rc, err);
        this.#discardPending();
        throw err;
      }
      const rc = this.#readableController;
      if (rc !== undefined) byteControllerClose(rc);
      this.#releaseParkedPull();
    };
    const sinkAbort = (reason: unknown): void => {
      // cpp-compat (ID-8, ID-10, ID-21): in C++ the reason reaches the readable
      // through a KJ exception, unless the stream has errored already. The
      // writable keeps the original.
      // cpp-compat (ID-30): C++'s readable takes the error at its next read.
      if (cppCompat) {
        if (!this.#cppErrored) {
          this.#cppErrored = true;
          this.#cppError = this.#abortReasonAsCpp;
        }
        this.#snapshots.clear();
        if (this.#parkedPull) this.#failPullAsCpp();
        return;
      }
      const rc = this.#readableController;
      if (rc !== undefined) byteControllerError(rc, reason);
      this.#discardPending();
    };

    this.#writable = new WritableStream(
      new UnderlyingSinkRecord<unknown>(
        sinkAbort, // abort
        sinkClose, // close
        // cpp-compat: C++'s internal writable has no start step, so its
        // first write reaches the sink inside write().
        cppCompat
          ? undefined
          : (c: object) => {
              this.#writableController = c;
            }, // start
        undefined, // type
        sinkWrite // write
      ),
      sinkStrategy
    );
    if (cppCompat) {
      this.#writableController = writableInternals.controllerOf(this.#writable);
    }
    // abort() runs the abort steps only after the in-flight write settles,
    // but a write waiting in the rendezvous waits for reads that may never
    // come. The hook runs at the start of abort() and wakes the write; by
    // the time it resumes, the stream is erroring, so the write rejects
    // with the abort reason and the abort steps run.
    if (cppCompat) {
      writableInternals.setPipeAbortHook(this.#writable, () => {
        this.#cancelPipeWriteAsCpp();
      });
    }
    writableInternals.setAbortHook(this.#writable, (converted: unknown) => {
      if (cppCompat) this.#abortReasonAsCpp = converted;
      // cpp-compat: without internal_writable_stream_abort_clears_queue,
      // C++'s abort waits for the write in flight, which completes once
      // read, and only then errors the stream.
      if (cppCompat && !abortClearsQueue) {
        this.#abortAwaitsWrite = true;
        return;
      }
      // cpp-compat (ID-21): in C++ the abort cancels the write in the sink,
      // whose disconnection error becomes the stream's.
      if (cppCompat && !this.#cppErrored && this.#writeInSinkAsCpp()) {
        this.#cppErrored = true;
        this.#cppError = disconnectionError();
      }
      this.#unblockWrite();
    });

    // --- Readable side (byte stream, BYOB capable) ---
    // RENDEZVOUS: pull is called when a reader.read() needs data. It hands
    // over everything already written, or parks until a write arrives.
    const sourcePull = (): symbol => {
      if (this.#deliver()) return readableInternals.kPullDone;
      if (cppCompat && this.#cppErrored) {
        this.#failPullAsCpp();
        return readableInternals.kPullParked;
      }
      if (this.#shortCloseError !== undefined) {
        this.#failShortClose();
        return readableInternals.kPullDone;
      }
      this.#releaseForStarvedConsumer();
      this.#parkedPull = true;
      return readableInternals.kPullParked;
    };
    const sourceCancel = (reason: unknown): void => {
      // cpp-compat (ID-8, ID-19): in C++ the reason reaches the writable
      // through a KJ exception, as this one has (see readableStreamCancel).
      if (cppCompat) this.#cancelAsCpp(reason);
      else this.#errorWritableAndUnblockWrite(reason);
    };

    const byteSource = new UnderlyingSourceRecord<Uint8Array>(
      undefined, // autoAllocateChunkSize
      sourceCancel, // cancel
      expectedLength, // expectedLength
      // An internal pull result (see internalsForTransform in readable.ts).
      sourcePull as unknown as () => undefined, // pull
      // cpp-compat: C++'s internal readable has no start step, so a read()
      // reaches the source inside the call, and a write already made or made
      // next is the read's, whatever aborts the stream after it.
      cppCompat
        ? undefined
        : (c: object) => {
            this.#readableController = c;
          }, // start
      'bytes' // type
    );

    // highWaterMark: 0 ensures pull is not called eagerly - it fires
    // only when a reader.read() is pending, enforcing the rendezvous.
    this.#readable = new ReadableStream(
      byteSource,
      new QueuingStrategyRecord(0, undefined)
    );
    if (cppCompat) {
      this.#readableController = readableInternals.controllerOf(this.#readable);
    }
    // A tee branch's (or the sole reader's) progress may settle the
    // in-flight write: its bytes count as read once the slowest consumer
    // has read them.
    readableInternals.setConsumptionHook(
      this.#readableController as object,
      () => {
        this.#onConsumption();
      }
    );
    // C++ implements this readable as an internal stream, whose BYOB reads,
    // for one, a worker without streams_byob_reader_detaches_buffer makes
    // in place.
    readableInternals.markCppInternal(this.#readableController as object);
    readableInternals.markIdentitySource(this.#readableController as object);

    // The Node.js interop hook errors one half without running sinkAbort
    // or sourceCancel; error the other half too, and wake a parked write.
    const errorPair = (reason: unknown): void => {
      const rc = this.#readableController;
      if (rc !== undefined) byteControllerError(rc, reason);
      this.#errorWritableAndUnblockWrite(reason);
    };
    writableInternals.setInteropErrorHook(this.#writable, errorPair);
    readableInternals.setInteropErrorHook(this.#readable, errorPair);
    // What is written comes out of the readable, which a pipe's cycle check
    // follows.
    writableInternals.setPairedReadable(this.#writable, this.#readable);
    writableInternals.setQueueDropHook(this.#writable, () => {
      this.#snapshots.clear();
    });
    writableInternals.markInternal(this.#writable);
    writableInternals.markIdentitySink(this.#writable);
    if (cppCompat) {
      writableInternals.setChunkCheck(this.#writable, (chunk: unknown) =>
        checkByteChunk(chunk, identityChunkNotBytes)
      );
    }
    if (legacyInstanceProperties) {
      defineTransformSides(this, this.#readable, this.#writable);
    }
  }

  get readable(): ReadableStreamType<Uint8Array> {
    assertIsIdentityTransformStream(this);
    return this.#readable;
  }

  get writable(): WritableStreamType<unknown> {
    assertIsIdentityTransformStream(this);
    return this.#writable;
  }
}

// The largest length the C++ implementation accepts: 2^53 - 1.
const kMaxFixedLength = 2n ** 53n - 1n;

class FixedLengthStream extends IdentityTransformStream {
  constructor(
    expectedLength: bigint | number,
    writableStrategy?: QueuingStrategy<unknown>
  ) {
    // The steps run in the C++ implementation's order: the length
    // converts as its required uint64_t argument, the strategy and its
    // highWaterMark convert, and only then is the length checked against
    // kMaxFixedLength.
    const length = normalizeExpectedLength(expectedLength);
    if (length === undefined) {
      throw new TypeError('FixedLengthStream requires an expected length.');
    }
    writableStrategy = toStrategyDictionary(writableStrategy);
    // Cap highWaterMark at expectedLength, matching C++ behavior
    // (identity-transform-stream.c++ FixedLengthStream::constructor): buffering more than the
    // total expected output is pointless. The member is read and converted
    // once, as IdentityTransformStream's is, and the cap applies to the
    // converted number.
    const hwm: unknown = writableStrategy.highWaterMark;
    let capped: number | undefined;
    if (hwm !== undefined && cppCompat) {
      // cpp-compat (ID-24): C++ converts the highWaterMark as a uint64_t
      // and caps it in that type.
      const converted = BigInt(convertJsgUint64(hwm));
      capped = Number(converted < length ? converted : length);
    } else if (hwm !== undefined) {
      // Derive the cap from the converted length, not the raw input: a -0
      // input converts to 0n, so Number(length) is always +0-or-positive
      // and a negative zero cannot leak through the min() below into the
      // highWaterMark (and from there into the writer's desiredSize).
      const converted = convertHighWaterMark(hwm);
      const numExpected = Number(length);
      capped = converted < numExpected ? converted : numExpected;
    }
    if (length > kMaxFixedLength) {
      throw new TypeError(
        'FixedLengthStream requires an integer expected length less than 2^53.'
      );
    }
    if (capped !== undefined) {
      writableStrategy = new QueuingStrategyRecord(
        capped,
        undefined
      ) as QueuingStrategy<unknown>;
    }
    super(kPrivateSymbol, length, writableStrategy);
  }
}

ObjectDefineProperties(IdentityTransformStream.prototype, {
  __proto__: kNullProtoObject,
  readable: kEnumerable,
  writable: kEnumerable,
  [SymbolToStringTag]: toStringTagProperty('IdentityTransformStream'),
});

ObjectDefineProperties(FixedLengthStream.prototype, {
  __proto__: kNullProtoObject,
  [SymbolToStringTag]: toStringTagProperty('FixedLengthStream'),
});

module.exports = {
  IdentityTransformStream,
  FixedLengthStream,
  copyByteChunk,
  identityReadableOf,
  identityWritableOf,
  isIdentityTransformStream,
};
