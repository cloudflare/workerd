'use strict';

// Single-queue / multi-cursor model backing the TypeScript Streams
// implementation: the QUEUED consumer backend. See the queue/cursor design
// doc for the full rationale, and webstreams/AGENTS.md for the fence
// conventions separating this backend from the native one.
//
// One StreamQueue per controller holds each chunk exactly once. Every
// consumer (the stream itself, and each tee branch) owns a QueueCursor - a
// logical position into the shared queue. Entries are reclaimed once every
// live cursor has advanced past them; the slowest cursor drives
// backpressure (desiredSize = highWaterMark - max(cursor remaining size)).
//
// QUEUED-BACKEND INVARIANTS (binding on changes to this file; the native
// backend in native.ts has a DIFFERENT set - do not port logic across the
// fence without checking both):
//  - The CLOSE_SENTINEL is always the LAST slot; it is the ONLY close-
//     propagation mechanism (drain-then-close per cursor). BYOB
//     descriptors facing the sentinel settle via a DEFERRED end-of-data
//     settlement (one microtask): a same-turn respond(0) first claims the
//     spec's RespondInClosedState fold (done: true with the partial bytes);
//     otherwise the read settles with the C++-parity tail shape -
//     element-aligned partial fills resolve { done: false, value: partial }
//     and unfilled descriptors resolve { done: true, value: empty view }.
//     The result owns the descriptor's buffer (transferred once, no copy);
//     the descriptor remains listed, flagged settledAtEndOfData, so a later
//     respond(0) is still legal and knows not to transfer again. (The spec
//     leaves the read itself pending until that response - a footgun we
//     deliberately do not reproduce.)
//  - read() takes the fast path ONLY when no reads are pending (per-reader
//     FIFO; entries and pending reads coexist under batched notification).
//  - Byte entries are {buffer, byteOffset, byteLength} triples; queue
//     internals never read view metadata through patchable getters.
//  - Copy-on-read for shared byte entries: copy iff any OTHER live cursor
//     still needs the entry (exact last-consumer test) - REQUIRED for
//     soundness, not just spec parity.
//  - Cursors hold weak owner refs; orphan pruning happens on cursor walks
//     (the controller's own cursor excepted: it holds its owner strongly,
//     as the controller does; a per-read walk checks only the cursors that
//     decide it), with the FinalizationRegistry as the idle-queue backstop
//     (the native backend needs NEITHER - JSG owns its source lifetime).
//  - A queue whose last cursor has left or been collected has no consumer
//     for good: it drops what it holds and what is enqueued later, and
//     desiredSize reads as the high-water mark. The controller releases the
//     source (no more pulls; cancel never runs - GC timing runs no user
//     callback) but keeps its own state machine.
//  - desiredSize reflects the SLOWEST live cursor; a pending read on any
//     cursor overrides backpressure at the controller.
//  - A released reader's filled bytes precede later data. respond() on the
//     released head re-queues them; enqueue() keeps them in the byte
//     cursor's own prefix, ahead of the chunk, before any read is served,
//     so a pending read(view) takes both (spec steps 8.5 and 10), or, for
//     C++'s reads (ByteStreamCursor.reproduceCppReads), the bytes alone.
//     Forks (tee, detach) copy them.
//
// Nothing in this module is ever exposed to user code: queues and cursors
// are held in #private fields of the stream classes. Method calls on these
// classes still follow the bootstrap primordials discipline (no bare
// prototype lookups on builtins, no for...of over Sets/arrays).

import type {
  PromiseWithResolvers as PromiseWithResolversType,
  ReadableStreamReadResult,
} from './types';
import type {
  RingBuffer as RingBufferType,
  RingBufferConstructor,
} from './ring-buffer';
import type { CompatFlags } from './compat';

const {
  ArrayBuffer,
  ArrayBufferPrototypeByteLengthGet,
  ArrayBufferPrototypeDetachedGet,
  ArrayBufferPrototypeResizableGet,
  ArrayBufferPrototypeResize,
  ArrayBufferPrototypeTransfer,
  ArrayBufferPrototypeTransferToFixedLength,
  ArrayPrototypePush,
  FinalizationRegistry,
  FinalizationRegistryPrototypeRegister,
  FinalizationRegistryPrototypeUnregister,
  MathMin,
  ObjectCreate,
  ObjectFreeze,
  ObjectSetPrototypeOf,
  PromisePrototypeThen,
  PromiseResolve,
  PromiseWithResolvers,
  Symbol,
  TypeError,
  TypedArrayPrototypeSet,
  Uint8Array,
  WeakRef,
  WeakRefPrototypeDeref,
} = primordials;

const { RingBuffer } = require('webstreams/ring-buffer') as {
  RingBuffer: RingBufferConstructor;
};
const { cppCompat, pedanticWpt } = require('webstreams/compat') as CompatFlags;

// The read results the backends settle their read promises with. Their
// prototype chain is ReadResult.prototype, then null, so resolving a promise
// with one finds no `then` for a patched Object.prototype to supply:
// settling an internal read runs no user code. Instances of a class keep
// fast-mode properties (a { __proto__: null } literal would get
// dictionary-mode ones), and the prototype is detached once, here, rather
// than per result. It is frozen and has no `constructor`, so a result that
// did reach user code could not be used to give every result a `then`. A
// user's read promise settles with a plain copy instead (the reader layer's
// userReadResult), the one `then` lookup the spec makes per read.
class ReadResult<T> {
  value: T;
  done: boolean;
  constructor(value: T, done: boolean) {
    this.value = value;
    this.done = done;
  }
}
ObjectSetPrototypeOf(ReadResult.prototype, null);
delete (ReadResult.prototype as { constructor?: unknown }).constructor;
ObjectFreeze(ReadResult.prototype);

function createReadResult<T>(value: T, done: false): { value: T; done: false };
function createReadResult<T>(
  value: T | undefined,
  done: true
): { value: T | undefined; done: true };
function createReadResult<T>(
  value: T | undefined,
  done: boolean
): { value: T | undefined; done: boolean } {
  return new ReadResult(value, done);
}

// Spec CloneArrayBuffer: a fresh %ArrayBuffer% holding the given bytes.
// ArrayBuffer.prototype.slice would consult the (user-patchable) species
// constructor instead.
function cloneArrayBuffer(
  buffer: ArrayBuffer,
  byteOffset: number,
  byteLength: number
): ArrayBuffer {
  const copy = new ArrayBuffer(byteLength);
  TypedArrayPrototypeSet(
    new Uint8Array(copy),
    new Uint8Array(buffer, byteOffset, byteLength)
  );
  return copy;
}

// ---------------------------------------------------------------------------
// Entries and the close sentinel

export interface QueueEntry<T> {
  value: T;
  // As computed by the queuing strategy's size() (byteLength for byte
  // streams). Drives remainingSize/desiredSize accounting.
  size: number;
}

// End-of-stream marker stored in the entries array after close(). Always the
// LAST slot; nothing may be enqueued after it. The sentinel is the ONLY
// close-propagation mechanism: a cursor observes the close exactly when its
// position reaches the sentinel, guaranteeing it drains all buffered data
// first. Every consuming path must handle it explicitly (it has no value and
// no size).
const CLOSE_SENTINEL: symbol = Symbol('closeSentinel');

export type QueueSlot<T> = QueueEntry<T> | symbol;

function isQueueEntry<T>(
  slot: QueueSlot<T> | undefined
): slot is QueueEntry<T> {
  return slot !== undefined && slot !== CLOSE_SENTINEL;
}

// Byte queue entries are spec-shaped {buffer, byteOffset, byteLength}
// triples, NOT live ArrayBufferViews. The byte controller normalizes chunks
// into triples at the enqueue() trust boundary (after validation and buffer
// transfer), so queue internals never read view metadata through patchable
// %TypedArray%.prototype getters.
export interface ByteQueueEntry {
  buffer: ArrayBuffer;
  byteOffset: number;
  byteLength: number;
}

// ---------------------------------------------------------------------------
// Pending reads

export interface PendingRead<V> {
  resolve: (result: ReadableStreamReadResult<V>) => void;
  reject: (reason: unknown) => void;
  // The reader that submitted this read. Used for selective rejection when
  // a reader's lock is released (the cursor itself outlives readers).
  // Also keeps the reader (and through it, the owning stream) strongly
  // reachable, which is what guarantees a cursor with pending reads is
  // never orphaned.
  reader: object;
  // cpp-compat (RB-5): the wait of C++'s draining read, for which C++ makes
  // no byobRequest where it makes one for other default reads (see the byte
  // controller's #sharedRequest).
  forPump: boolean;
}

// A read that a lock release took from its consumer and has yet to reject
// (StreamConsumer.takeReadsForReader): a PendingRead or a
// PullIntoDescriptor.
export interface TakenRead {
  reject: (reason: unknown) => void;
}

// Errors the stream owning a byte cursor (see ByteStreamCursor's
// errorStreamCallback); `owner` is undefined once it has been collected.
export type ErrorStreamCallback = (
  e: unknown,
  owner: object | undefined
) => void;

type ArrayBufferViewCtor = new (
  buffer: ArrayBuffer,
  byteOffset: number,
  length: number
) => ArrayBufferView;

// Spec-shaped pull-into descriptor ([[pendingPullIntos]] item). We never
// hold the caller's live view: its backing buffer is transferred at
// read(view) time (and re-transferred on every respond()), so the result
// view is reconstructed from these primitives only at fulfillment. This
// part is the buffer a source fills through a byobRequest: a read's, or the
// byte controller's own (see its #sharedPullInto).
export interface PullIntoBuffer {
  // CURRENT backing buffer - re-pointed by the controller after each
  // transfer (read(view), respond(), respondWithNewView()).
  buffer: ArrayBuffer;
  // Spec "buffer byte length": the buffer's byteLength at creation time.
  // Persists even when `buffer` has been transferred (detached -> byteLength 0).
  // Used by respondWithNewView() to validate the replacement buffer matches.
  bufferByteLength: number;
  byteOffset: number; // start of the caller's view within buffer
  byteLength: number; // caller's view length in bytes
  bytesFilled: number; // accumulates across enqueues/responds
  minimumFill: number; // min x elementSize, in BYTES
  elementSize: number; // BYTES_PER_ELEMENT (1 for DataView)
  // Captured via safe view-type detection - NEVER view.constructor, which
  // is user-controllable via an own property.
  viewCtor: ArrayBufferViewCtor;
  // Set when the deferred end-of-data settlement resolved this read: the
  // result view was built over `buffer` (transferred once, at settlement),
  // so the reader owns those bytes. The descriptor stays listed so a later
  // closed-state respond(0)/respondWithNewView(empty) remains legal, but
  // those paths MUST NOT re-transfer `buffer` - it would detach the
  // delivered result. Independent of a read's readerType: a releaseLock after
  // settlement rewrites readerType to 'none' and must not lose this.
  settledAtEndOfData: boolean;
  // cpp-compat (RB-21): set when an enqueue() fills part of this read.
  // C++ offers one byobRequest per read, which that spends, so the
  // controller offers none for it again.
  byobRequestSpent: boolean;
}

// A read's pull-into.
export interface PullIntoDescriptor extends PullIntoBuffer {
  // 'default' = synthetic descriptor for a default read on a byte stream
  // with autoAllocateChunkSize set.
  // 'none' = descriptor whose read has been answered: its reader was
  // released (releaseLock), or the end of the data settled it (or is
  // settling it; see AnsweredRead). The paths that reject reads skip it.
  // In readable state, respond() enqueues the data rather than resolving a
  // read promise.
  readerType: 'byob' | 'default' | 'none';
  promise: Promise<ReadableStreamReadResult<ArrayBufferView>>;
  resolve: (result: ReadableStreamReadResult<ArrayBufferView>) => void;
  reject: (reason: unknown) => void;
  reader: object;
}

// Whether a pull-into's fill ends partway through an element. Once the
// source closes, no bytes can complete the element, and the close errors
// the stream with fractionalFillError() instead (spec
// ReadableByteStreamControllerClose step 4).
function hasFractionalFill(desc: PullIntoDescriptor): boolean {
  return desc.bytesFilled % desc.elementSize !== 0;
}

// The text matches ReadableStreamNativeSource's, for a partial element
// left at the end of a native body.
function fractionalFillError(): TypeError {
  return new TypeError('Insufficient bytes to fill elements in the given view');
}

// Transfers a pull-into's buffer to a new fixed-length buffer, as the
// spec's TransferArrayBuffer does. cpp-compat (RB-30): C++ reads into the
// buffer it was given as it is, so a resizable one stays resizable.
function transferPullIntoBuffer(buffer: ArrayBuffer): ArrayBuffer {
  return cppCompat
    ? ArrayBufferPrototypeTransfer(buffer)
    : ArrayBufferPrototypeTransferToFixedLength(buffer);
}

// cpp-compat (RB-30): a pull-into's resizable buffer lets the source
// resize it through byobRequest.view.buffer. C++ keeps its own record of
// the buffer's length: respond() and enqueue() refuse a buffer shrunk
// below the read (see pullIntoBufferCovers), and the buffer a read
// resolves with has the length the read gave it. So wherever the stream
// uses the buffer, this first gives it that length back, and no fill,
// copy or view reaches past its end. A descriptor settled at end-of-data
// has handed its buffer to the reader, so that buffer is left alone.
function restorePullIntoBuffer(desc: PullIntoBuffer): void {
  if (!cppCompat || desc.settledAtEndOfData) return;
  const buffer = desc.buffer;
  if (
    ArrayBufferPrototypeResizableGet(buffer) &&
    !ArrayBufferPrototypeDetachedGet(buffer) &&
    ArrayBufferPrototypeByteLengthGet(buffer) !== desc.bufferByteLength
  ) {
    ArrayBufferPrototypeResize(buffer, desc.bufferByteLength);
  }
}

// Whether a pull-into's buffer still holds all of the pull-into's bytes:
// false once the buffer is detached, or, for a resizable one (RB-30),
// shrunk below them.
function pullIntoBufferCovers(desc: PullIntoBuffer): boolean {
  return (
    ArrayBufferPrototypeByteLengthGet(desc.buffer) >=
    desc.byteOffset + desc.byteLength
  );
}

// A pull-into's filled bytes as a view of the read's own type, which its
// read resolves with. The length is in ELEMENTS (bytesFilled /
// elementSize): passing bytes happens to work for Uint8Array and is wrong
// for every other view type. For DataView, elementSize is 1 and its length
// parameter is in bytes, so the same expression holds.
function filledView(desc: PullIntoDescriptor): ArrayBufferView {
  // assert: desc.bytesFilled % desc.elementSize === 0
  // assert: desc.bytesFilled <= desc.byteLength
  restorePullIntoBuffer(desc); // cpp-compat (RB-30)
  return new desc.viewCtor(
    desc.buffer,
    desc.byteOffset,
    desc.bytesFilled / desc.elementSize
  );
}

// filledView without a fractional element at its end.
function wholeElementsView(desc: PullIntoDescriptor): ArrayBufferView {
  restorePullIntoBuffer(desc); // cpp-compat (RB-30)
  const bytes = desc.bytesFilled - (desc.bytesFilled % desc.elementSize);
  return new desc.viewCtor(
    desc.buffer,
    desc.byteOffset,
    bytes / desc.elementSize
  );
}

// The rest of a pull-into's buffer, still to be filled: the view a
// byobRequest exposes to the source.
function unfilledView(desc: PullIntoBuffer): Uint8Array {
  restorePullIntoBuffer(desc); // cpp-compat (RB-30)
  return new Uint8Array(
    desc.buffer,
    desc.byteOffset + desc.bytesFilled,
    desc.byteLength - desc.bytesFilled
  );
}

// ---------------------------------------------------------------------------
// The consumer interface (the FENCE between backends)
//
// The reader layer in readable.ts programs against this contract and MUST
// remain backend-blind: it never knows whether it is talking to the queued
// cursor machinery in this file or the native pull conduit (native.ts).
// All backend divergence lives behind this interface or at the five
// enumerated BACKEND-DISPATCH points (see webstreams/AGENTS.md).

export interface StreamConsumer<V> {
  // Submit a default read. Per-reader FIFO; reader identity enables
  // selective rejection on lock release.
  // `forPump` marks the read of C++'s pump: see PendingRead.
  read(reader: object, forPump?: boolean): Promise<ReadableStreamReadResult<V>>;
  // Submit a default read as a read request (spec) that tryReadSync, called
  // just before, could not answer: the consumer does not look for buffered
  // data again. It settles the request by calling its resolve or reject
  // from the call that answers it (an enqueue, a close, a delivery), or at
  // once if it has already ended (the native conduit, closed or errored).
  submitRead(request: PendingRead<V>): void;
  // Attempt a synchronous read. Returns the result directly when data (or
  // the close sentinel) is immediately available at the cursor, or
  // undefined when no data is buffered / reads are already queued (caller
  // must fall back to the async read() path). This avoids the microtask
  // gap that async/await introduces on an already-resolved promise,
  // preserving spec PullSteps timing for the drain-then-close check.
  tryReadSync(reader: object): ReadableStreamReadResult<V> | undefined;
  // Bulk read for the draining reader / pipeTo. Synchronous: collects what
  // is buffered (the draining reader handles the empty-then-wait case),
  // and is done once the consumer has reached the end of the stream.
  drain(maxSize?: number): { chunks: V[]; done: boolean };
  // Lock release: removes the pending reads a specific reader submitted
  // and returns them unsettled, for the release to reject once it is
  // complete (a rejection can run user code that reaches the stream). Runs
  // no user code itself. A native pull left without demand is aborted with
  // `abortReason`.
  takeReadsForReader(reader: object, abortReason: unknown): TakenRead[];
  // Whether a read that `reader` submitted is still pending here.
  hasReadsForReader(reader: object): boolean;
  // Stream-cancel teardown. The STREAM layer owns the source-cancel policy
  // (tee composite hooks vs direct controller cancel) and passes it as
  // `decideSourceCancel`, invoked with whether this consumer is the last
  // one; the consumer owns the mechanics and the ordering guarantee (the
  // decision runs BEFORE consumer removal, so a reason-carrying cancel
  // wins any idempotency cache over GC-path hooks). With
  // `pendingReadRejection`, the queued consumer rejects its pending reads
  // with what it returns, called only if any are pending, instead of
  // answering them done (cpp-compat ID-20, CP-12). The native conduit
  // decides that itself (cpp-compat SK-1, RB-22).
  cancelStream(
    reason: unknown,
    decideSourceCancel: (isLastConsumer: boolean) => Promise<void>,
    pendingReadRejection?: () => unknown
  ): Promise<void>;
}

// Byte-capable consumers additionally support the BYOB machinery. Both the
// ByteStreamCursor (queued) and the NativePullConduit (native) satisfy
// this.
export interface ByteStreamConsumer extends StreamConsumer<Uint8Array> {
  readBYOB(
    desc: PullIntoDescriptor
  ): Promise<ReadableStreamReadResult<ArrayBufferView>>;
}

// ---------------------------------------------------------------------------
// Orphan-detection backstop
//
// Lazy WeakRef pruning (see StreamQueue#prune) only runs inside queue
// operations. An idle queue whose consumers were all GC'd - but which is
// pinned from the C++ side via the controller - would otherwise never
// observe "all cursors gone" and never cancel the underlying source. The
// registry provides the active signal; cleanup scheduling is controlled by
// workerd and deliberately coarse.

interface CursorLike {
  queue: { removeCursor(cursor: unknown): void };
}

const cursorCleanupRegistry = new FinalizationRegistry((cursorRef: unknown) => {
  const cursor = WeakRefPrototypeDeref(cursorRef) as CursorLike | undefined;
  if (cursor !== undefined) {
    cursor.queue.removeCursor(cursor);
  }
});

// ---------------------------------------------------------------------------
// StreamQueue

// T is the entry value type (ByteQueueEntry for byte streams); V is the type
// delivered to read results (Uint8Array remainder views for byte streams).
class StreamQueue<T, V = T> {
  #entries: RingBufferType<QueueSlot<T>> = new RingBuffer();
  #headOffset: number = 0; // logical index of the entries' head
  // Live cursors in join order, walked by index; almost always exactly one.
  #cursors: QueueCursor<T, V>[] = [];
  // The controller's own cursor. Its owner is the controller's stream,
  // which the controller holds, so the cursor holds it strongly too and is
  // never orphaned (see QueueCursor.#anchorOwner). Tee and detach remove it,
  // and every cursor they create can be orphaned: a detached shell adopts
  // the controller, but the controller's stream stays the husk, so nothing
  // strong holds the shell. Its cursor therefore keeps the per-walk deref
  // (the C++ bridge's extraction path, e.g. a JS stream given to Response).
  #anchor: QueueCursor<T, V> | undefined;
  #highWaterMark: number;
  #state: 'readable' | 'closed' | 'errored' = 'readable';
  // Idempotent hook, wired to the controller: releases the underlying source
  // when the last consumer goes away. "cursorCount === 0" is a state, not an
  // event - every path that can remove the last cursor funnels here.
  #onAllCursorsGone: () => void;
  #hadCursors: boolean = false;
  #lastWaitNumber: number = 0;
  // An internal source's notification that consumption progressed: called
  // at the end of every reclaim walk (a cursor advanced or left), so the
  // slowest cursor's backlog may have shrunk. It must run no user code
  // (it is called inside the walk); see setConsumptionHook.
  #onConsumption: (() => void) | undefined;
  // Set once every cursor has left or been collected. No cursor can join
  // afterwards (one is only ever forked from a live one), so nothing will
  // read the queue again: it drops what it holds and what is enqueued later.
  #noConsumers: boolean = false;

  constructor(highWaterMark: number, onAllCursorsGone: () => void) {
    this.#highWaterMark = highWaterMark;
    this.#onAllCursorsGone = onAllCursorsGone;
  }

  // Drop cursors whose owning stream has been collected. Every walk starts
  // here, so a stale position never blocks reclamation or holds
  // backpressure, except the per-read ones (#gc and
  // hasOtherLiveCursorAtOrBefore), which check only the cursors that
  // decide their answer. #cursors is stable for the rest of a walk whose
  // callbacks run no user code (all but notify(), see #notifyAll): they
  // never add or remove a cursor synchronously, and a re-entrant prune
  // (notify -> #gc) finds nothing new, since a deref'd owner stays alive to
  // the end of the job.
  #prune(): void {
    const cursors = this.#cursors;
    for (let i = cursors.length - 1; i >= 0; i--) {
      const cursor = cursors[i] as QueueCursor<T, V>;
      if (cursor.isOrphaned()) {
        this.#removeAt(i);
        unregisterCursorCleanup(cursor);
      }
    }
    this.#checkAllCursorsGone();
  }

  #removeAt(index: number): void {
    const cursors = this.#cursors;
    const last = cursors.length - 1;
    for (let j = index; j < last; j++) {
      cursors[j] = cursors[j + 1] as QueueCursor<T, V>;
    }
    cursors.length = last;
  }

  #checkAllCursorsGone(): void {
    if (this.#hadCursors && !this.#noConsumers && this.#cursors.length === 0) {
      this.#noConsumers = true;
      this.#headOffset += this.#entries.length;
      this.#entries.clear();
      this.#onAllCursorsGone();
    }
  }

  // The slowest cursor's backlog determines backpressure. Note that a
  // pending read on any cursor overrides backpressure at the controller
  // (shouldPull), so this is honest signaling, not a memory bound. With
  // every consumer gone it reads as the high-water mark, as for consumers
  // that keep up.
  get desiredSize(): number {
    this.#prune();
    const cursors = this.#cursors;
    let max = 0;
    for (let i = 0; i < cursors.length; i++) {
      const remaining = (cursors[i] as QueueCursor<T, V>).remainingSize;
      if (remaining > max) max = remaining;
    }
    return this.#desiredSizeWith(max);
  }

  // The controller's pull condition in one walk: a consumer remains, and
  // either the slowest cursor is below the high-water mark or a read is
  // waiting on some cursor (which overrides backpressure).
  wantsPull(): boolean {
    this.#prune();
    if (this.#noConsumers) return false;
    const cursors = this.#cursors;
    let max = 0;
    for (let i = 0; i < cursors.length; i++) {
      const cursor = cursors[i] as QueueCursor<T, V>;
      if (cursor.hasPendingRead) return true;
      const remaining = cursor.remainingSize;
      if (remaining > max) max = remaining;
    }
    return this.#desiredSizeWith(max) > 0;
  }

  // The desired size with `max` the slowest cursor's backlog. cpp-compat
  // (RS-44, RB-50): C++'s readable controllers return it as an int, which
  // narrows as ToInt32 does, and decide with that whether to pull.
  #desiredSizeWith(max: number): number {
    const desiredSize = this.#highWaterMark - max;
    return cppCompat ? desiredSize | 0 : desiredSize;
  }

  // A number for a read that starts to wait, higher than any before it (see
  // QueueCursor.waitingSince).
  nextWaitNumber(): number {
    return ++this.#lastWaitNumber;
  }

  get length(): number {
    // Logical end position (one past the last slot).
    return this.#headOffset + this.#entries.length;
  }

  get cursorCount(): number {
    this.#prune();
    return this.#cursors.length;
  }

  // The single live cursor, if there is exactly one. Used by the byte
  // controller's byobRequest getter (zero-copy is only unambiguous with a
  // single consumer).
  get singleCursor(): QueueCursor<T, V> | undefined {
    this.#prune();
    const cursors = this.#cursors;
    return cursors.length === 1 ? cursors[0] : undefined;
  }

  // The exact "last consumer" test for copy-on-read: true if any OTHER
  // live cursor has not yet advanced past the entry at logicalIndex. When
  // false, the asking cursor is the entry's final consumer and may take
  // the underlying buffer zero-copy.
  hasOtherLiveCursorAtOrBefore(
    cursor: QueueCursor<T, V>,
    logicalIndex: number
  ): boolean {
    // Liveness is checked only for the cursors that still need the entry;
    // an orphan is skipped here and pruned by the next walk.
    const cursors = this.#cursors;
    for (let i = 0; i < cursors.length; i++) {
      const other = cursors[i] as QueueCursor<T, V>;
      if (
        other !== cursor &&
        other.position <= logicalIndex &&
        !other.isOrphaned()
      ) {
        return true;
      }
    }
    return false;
  }

  forEachLiveCursor(fn: (cursor: QueueCursor<T, V>) => void): void {
    this.#prune();
    const cursors = this.#cursors;
    for (let i = 0; i < cursors.length; i++) {
      fn(cursors[i] as QueueCursor<T, V>);
    }
  }

  // True if any live cursor satisfies the predicate. Used by the byte
  // controller's close() validation across ALL consumers (tee branches
  // included), not just the single-cursor case.
  someLiveCursor(predicate: (cursor: QueueCursor<T, V>) => boolean): boolean {
    this.#prune();
    const cursors = this.#cursors;
    for (let i = 0; i < cursors.length; i++) {
      if (predicate(cursors[i] as QueueCursor<T, V>)) return true;
    }
    return false;
  }

  // Snapshot of the live owner streams (one per live cursor). Used for
  // error propagation across tee branches - the queue itself stays
  // policy-free; the controller decides what to do with the owners.
  getLiveOwners(): object[] {
    this.#prune();
    const cursors = this.#cursors;
    const owners: object[] = [];
    for (let i = 0; i < cursors.length; i++) {
      const owner = (cursors[i] as QueueCursor<T, V>).ownerDeref();
      if (owner !== undefined) ArrayPrototypePush(owners, owner);
    }
    return owners;
  }

  // Access a slot by logical position. May return the CLOSE_SENTINEL -
  // callers must check (isQueueEntry) before touching value/size.
  getEntry(logicalIndex: number): QueueSlot<T> | undefined {
    return this.#entries.get(logicalIndex - this.#headOffset);
  }

  enqueue(entry: QueueEntry<T>, notify: boolean = true): void {
    if (this.#noConsumers) return;
    // The controller pre-checks canCloseOrEnqueue before calling size().
    // A reentrant close()/error() from inside size() may change the state
    // between the pre-check and this push; the spec's EnqueueValueWithSize
    // has no state guard, so we accept the enqueue unconditionally.
    if (this.#state === 'closed') {
      // Reentrant close() from inside size() already pushed the sentinel.
      // The chunk is readable by every consumer or by none, so tee
      // branches always see the same chunks:
      //  - A cursor at the sentinel has drained, and its stream closed
      //     with the close() (spec: a close() on an empty queue closes the
      //     stream, and the chunk is never read; with a tee, a drained
      //     branch means the tee has read the source's queue empty). The
      //     chunk is dropped.
      //  - Otherwise every cursor is behind the sentinel. The spec's
      //     close() only requested the close and the chunk is still
      //     readable: insert it BEFORE the sentinel, so each cursor drains
      //     through it before reaching the close marker.
      // Inserting with a cursor at the sentinel would leave that cursor on
      // the chunk, for good: its closed stream never reads it, so the
      // cursor never reaches the sentinel and the source never ends.
      this.#prune();
      if (this.#noConsumers) return;
      const entries = this.#entries;
      const sentinelPos = this.#headOffset + entries.length - 1;
      const cursors = this.#cursors;
      for (let i = 0; i < cursors.length; i++) {
        if ((cursors[i] as QueueCursor<T, V>).position >= sentinelPos) return;
      }
      const sentinel = entries.pop() as QueueSlot<T>;
      entries.push(entry);
      entries.push(sentinel);
      for (let i = 0; i < cursors.length; i++) {
        (cursors[i] as QueueCursor<T, V>).addToTotalSize(entry.size);
      }
      if (notify) this.#notifyAll();
    } else {
      this.#entries.push(entry);
      if (this.#state === 'readable') {
        this.#prune();
        const cursors = this.#cursors;
        // Increment every cursor's running total BEFORE any notify(), which
        // may immediately consume the entry (decrementing it back). The
        // +=/-= order preserves spec-mandated IEEE 754 drift, and a branch
        // forked inside a notify() inherits a total that counts the entry.
        for (let i = 0; i < cursors.length; i++) {
          (cursors[i] as QueueCursor<T, V>).addToTotalSize(entry.size);
        }
        if (notify) this.#notifyAll();
      }
    }
  }

  // Push the close sentinel as the final slot and notify. Cursors that have
  // already drained to the sentinel position resolve their pending reads as
  // done; slower cursors discover the close independently when they reach
  // it.
  close(): void {
    if (this.#state !== 'readable') {
      throw new TypeError('Cannot close a closed or errored queue');
    }
    this.#state = 'closed';
    if (this.#noConsumers) return;
    this.#entries.push(CLOSE_SENTINEL);
    this.#prune();
    this.#notifyAll();
  }

  // notify() is the one walk callback that runs user code: it settles read
  // requests, and a user's read request resolves the user's promise with a
  // plain { value, done } object, whose `then` lookup invokes a patched
  // Object.prototype.then getter synchronously; that getter
  // can cancel or tee a branch, removing its cursor and shifting the tail of
  // #cursors down. A lone cursor leaves nothing to skip; with more, notify a
  // copy: a cursor that left meanwhile has no pending reads, so its notify()
  // is a no-op, and one that joined is a fresh branch with none.
  #notifyAll(): void {
    const cursors = this.#cursors;
    if (cursors.length === 1) {
      (cursors[0] as QueueCursor<T, V>).notify();
      return;
    }
    const snapshot: QueueCursor<T, V>[] = [];
    for (let i = 0; i < cursors.length; i++) {
      ArrayPrototypePush(snapshot, cursors[i] as QueueCursor<T, V>);
    }
    this.#notifyEach(snapshot);
  }

  // `cursors` must not alias #cursors (see #notifyAll).
  #notifyEach(cursors: QueueCursor<T, V>[]): void {
    for (let i = 0; i < cursors.length; i++) {
      (cursors[i] as QueueCursor<T, V>).notify();
    }
  }

  // Stream error: reject all pending reads on every cursor (byte cursors
  // also reject pending pull-intos - partial fills are lost) and drop all
  // buffered data. Cursors remain attached; reads submitted after the error
  // are rejected at the reader/stream layer via the stored error.
  error(reason: unknown): void {
    this.#state = 'errored';
    // Capture the logical end BEFORE dropping entries so cursor positions
    // remain meaningful (they all now point at/past the end).
    const end = this.length;
    this.#entries.clear();
    this.#headOffset = end;
    this.#prune();
    const cursors = this.#cursors;
    for (let i = 0; i < cursors.length; i++) {
      (cursors[i] as QueueCursor<T, V>).errorAllReads(reason);
    }
  }

  // Called by the QueueCursor constructor (cursors self-register): a
  // forked cursor (tee, detach) joins through addCursor, and the
  // controller's own cursor through addAnchorCursor. A forked cursor's
  // `owner` is the stream object - registered as the FinalizationRegistry's
  // weak target and also held weakly by the cursor - and the cursor resumes
  // at the source cursor's position AND byteOffset, exactly where the
  // original left off.
  //
  // A cursor joins a queue that already has one only through tee or detach,
  // which then remove the parent's. The controllers rely on that: while the
  // source's own cursor is present it is the queue's sole consumer
  // (QueuedControllerCore.maybeCloseStream in readable.ts skips the owners
  // walk). A new path that adds a cursor beside the source's own must
  // revisit those checks.
  addCursor(cursor: QueueCursor<T, V>, owner: object): void {
    this.#hadCursors = true;
    ArrayPrototypePush(this.#cursors, cursor);
    registerCursorCleanup(owner, cursor);
  }

  // Adds the controller's own cursor (see #anchor). It cannot be orphaned,
  // so it is not registered for cleanup.
  addAnchorCursor(cursor: QueueCursor<T, V>): void {
    this.#hadCursors = true;
    ArrayPrototypePush(this.#cursors, cursor);
    this.#anchor = cursor;
  }

  removeCursor(cursor: QueueCursor<T, V>): void {
    const cursors = this.#cursors;
    for (let i = 0; i < cursors.length; i++) {
      if (cursors[i] === cursor) {
        this.#removeAt(i);
        break;
      }
    }
    if (cursor === this.#anchor) {
      this.#anchor = undefined;
    } else {
      unregisterCursorCleanup(cursor);
    }
    this.#gc();
  }

  // Called whenever any cursor advances: reclaim entries every live cursor
  // has passed. Orphaned cursors are pruned first, so their stale positions
  // never block reclamation.
  onCursorAdvanced(): void {
    this.#gc();
  }

  // Installs (or clears) the consumption notification. The identity
  // streams settle a write once the slowest consumer has read past it.
  setConsumptionHook(hook: (() => void) | undefined): void {
    this.#onConsumption = hook;
  }

  // Only an orphan at the reclamation point holds entries back, so only
  // the slowest cursor's liveness is checked, until a live one is the
  // slowest; orphans ahead of it are pruned by a later walk. With every
  // cursor orphaned, every one is pruned.
  #gc(): void {
    const cursors = this.#cursors;
    let minPos = 0;
    while (true) {
      if (cursors.length === 0) {
        this.#checkAllCursorsGone();
        return;
      }
      let slowest = 0;
      minPos = (cursors[0] as QueueCursor<T, V>).position;
      for (let i = 1; i < cursors.length; i++) {
        const position = (cursors[i] as QueueCursor<T, V>).position;
        if (position < minPos) {
          minPos = position;
          slowest = i;
        }
      }
      const cursor = cursors[slowest] as QueueCursor<T, V>;
      if (!cursor.isOrphaned()) break;
      this.#removeAt(slowest);
      unregisterCursorCleanup(cursor);
    }
    const freedCount = minPos - this.#headOffset;
    if (freedCount > 0) {
      this.#entries.trimFront(freedCount);
      this.#headOffset = minPos;
    }
    const hook = this.#onConsumption;
    if (hook !== undefined) hook();
  }
}

function registerCursorCleanup(owner: object, cursor: object): void {
  FinalizationRegistryPrototypeRegister(
    cursorCleanupRegistry,
    owner,
    // Held values are strongly retained, so retain only a weak reference
    // to the cursor. A live queue keeps its registered cursors alive.
    new WeakRef(cursor),
    cursor
  );
}

function unregisterCursorCleanup(cursor: object): void {
  FinalizationRegistryPrototypeUnregister(cursorCleanupRegistry, cursor);
}

// ---------------------------------------------------------------------------
// QueueCursor

class QueueCursor<T, V = T> implements StreamConsumer<V> {
  #queue: StreamQueue<T, V>;
  // Weak back-reference to the owning ReadableStream of a forked cursor. A
  // cursor whose owner has been GC'd is an orphan and gets pruned by the
  // queue. Note pending reads pin the owner (pending.reader -> reader ->
  // stream), so orphaned implies no pending reads from any live reader.
  #owner: WeakRef<object> | undefined;
  // The owner of the controller's own cursor (the queue's anchor): the
  // controller's stream, which the controller holds anyway, so holding it
  // weakly would cost a WeakRef and a cleanup registration per stream for
  // nothing.
  #anchorOwner: object | undefined;
  #position: number;
  #byteOffset: number; // partial consumption of the entry at #position
  readonly #pendingReads: RingBufferType<PendingRead<V>> = new RingBuffer();
  // Running total mirroring the spec's [[queueTotalSize]]. Incremented on
  // enqueue, decremented on consume. Must use +=/-= (not recomputation):
  // the spec's double arithmetic leaves residues that WPTs verify. A
  // whole-entry consume clamps a negative total to 0 (advancePastEntry).
  #queueTotalSize: number = 0;
  // Orders the queue's cursors by when they last went from no read waiting
  // to one: the byte controller's byobRequest is for the longest-waiting.
  // Meaningless while no read waits.
  protected waitNumber: number = 0;

  // Without `from`, the controller's own cursor, starting at the end of
  // the queue; with it, a cursor forked from `from` (tee, detach), resuming
  // where it is.
  constructor(
    queue: StreamQueue<T, V>,
    owner: object,
    from?: QueueCursor<T, V>
  ) {
    this.#queue = queue;
    if (from === undefined) {
      this.#owner = undefined;
      this.#anchorOwner = owner;
      this.#position = queue.length;
      this.#byteOffset = 0;
      queue.addAnchorCursor(this);
    } else {
      this.#owner = new WeakRef(owner);
      this.#anchorOwner = undefined;
      this.#position = from.#position;
      this.#byteOffset = from.#byteOffset;
      this.#queueTotalSize = from.#queueTotalSize;
      queue.addCursor(this, owner);
    }
  }

  get queue(): StreamQueue<T, V> {
    return this.#queue;
  }

  get position(): number {
    return this.#position;
  }

  get byteOffset(): number {
    return this.#byteOffset;
  }

  get hasPendingRead(): boolean {
    return this.#pendingReads.length > 0;
  }

  // See waitNumber.
  get waitingSince(): number {
    return this.waitNumber;
  }

  // A pending read holds part of an element, which the close errors (see
  // ByteStreamCursor). A default read takes whole chunks.
  get hasFractionalFill(): boolean {
    return false;
  }

  // Whether the cursor's stream settles its close a microtask after it
  // closes (see ByteStreamCursor).
  get settlesCloseLate(): boolean {
    return false;
  }

  // The read this cursor's #pendingReads answer next, if any waits.
  get nextPendingRead(): PendingRead<V> | undefined {
    return this.#pendingReads.peek();
  }

  // Fulfill the first pending read directly with a value, skipping the queue.
  // Spec ReadableStreamFulfillReadRequest: shift + chunk steps.
  fulfillFirstPendingRead(value: V): void {
    const pending = this.#pendingReads.shift() as PendingRead<V>;
    pending.resolve(createReadResult(value, false));
  }

  isOrphaned(): boolean {
    return this.ownerDeref() === undefined;
  }

  // The owning stream, if it is still alive. Used by the controller to
  // propagate error transitions to every consumer stream (tee branches)
  // without holding strong references to them.
  ownerDeref(): object | undefined {
    const owner = this.#owner;
    if (owner === undefined) return this.#anchorOwner;
    return WeakRefPrototypeDeref(owner) as object | undefined;
  }

  // Spec [[queueTotalSize]]: running total of unconsumed entry sizes.
  get remainingSize(): number {
    return this.#queueTotalSize;
  }

  // Called by StreamQueue.enqueue() to increment the running total.
  addToTotalSize(size: number): void {
    this.#queueTotalSize += size;
  }

  // Produce the read-result value for `entry` (which is at the current
  // position). Base implementation: the whole entry value. ByteStreamCursor
  // overrides this to build a remainder view honoring #byteOffset.
  protected readEntryValue(entry: QueueEntry<T>): V {
    return entry.value as unknown as V;
  }

  // What a default read takes from `entry` (which is at the current
  // position), advancing past what it took. Base implementation: the
  // entry's value, whole. ByteStreamCursor overrides this for C++'s reads.
  protected takeEntryValue(entry: QueueEntry<T>): V {
    const value = this.readEntryValue(entry);
    this.advancePastEntry();
    return value;
  }

  // The value of a default read answered done, at the end of the data or
  // by a cancel. Base implementation: undefined (spec). ByteStreamCursor
  // overrides this for C++'s reads.
  protected readDoneValue(): V | undefined {
    return undefined;
  }

  // Advance past the entry at the current position (whole-entry consume).
  protected advancePastEntry(): void {
    const slot = this.#queue.getEntry(this.#position);
    if (isQueueEntry(slot)) {
      // Only the REMAINING portion of this entry contributes to the
      // running total - bytes before #byteOffset were already debited
      // (by setConsumed or via initialTotalSize at cursor construction).
      this.#queueTotalSize -= slot.size - this.#byteOffset;
      // Spec DequeueValue: a total that rounding has taken below 0 becomes
      // 0, so the residue does not carry into later enqueues. (Byte sizes
      // are integers and never leave one.)
      if (this.#queueTotalSize < 0) this.#queueTotalSize = 0;
    }
    this.#position++;
    this.#byteOffset = 0;
  }

  // Used by byte fills for sub-entry consumption tracking.
  protected setConsumed(position: number, byteOffset: number): void {
    if (position === this.#position && byteOffset === this.#byteOffset) {
      return;
    }
    // Adjust running total for consumed entries and byte offset changes.
    // The entry at the CURRENT position may be partially consumed
    // (#byteOffset > 0) - those bytes were already debited, so only
    // the remainder counts. Subsequent entries are fully outstanding.
    for (let i = this.#position; i < position; i++) {
      const slot = this.#queue.getEntry(i);
      if (isQueueEntry(slot)) {
        this.#queueTotalSize -=
          i === this.#position ? slot.size - this.#byteOffset : slot.size;
      }
    }
    // When staying on the same entry (position unchanged), only the
    // DELTA from old to new offset is freshly consumed. When advancing
    // past entries, the new entry's offset is all-new consumption.
    const alreadyDebited = position === this.#position ? this.#byteOffset : 0;
    this.#queueTotalSize -= byteOffset - alreadyDebited;
    this.#position = position;
    this.#byteOffset = byteOffset;
    this.#queue.onCursorAdvanced();
  }

  // Submit a read. If data is available AND no reads are already pending,
  // fulfill immediately; otherwise defer.
  //
  // INVARIANT (per-reader FIFO): the fast path is taken only when
  // #pendingReads is empty. Entries CAN coexist with pending reads (e.g.
  // while notification is deferred during a batched enqueue), and a fresh
  // read must never jump ahead of older ones.
  //
  // Ordering: spec PullSteps dequeues, then calls CallPullIfNeeded, then
  // fulfills the read request. We preserve that order (advance ->
  // onCursorAdvanced, which may trigger a pull -> resolve) so the relative
  // microtask ordering of pull side-effects vs. read fulfillment matches
  // ordering-sensitive WPT tests.
  // Attempt a synchronous read. Returns the result directly when data (or
  // the close sentinel) is immediately available at the cursor, or
  // undefined when no data is buffered / reads are already queued. This
  // lets the reader layer perform the drain-then-close check without an
  // intervening microtask (spec PullSteps timing).
  tryReadSync(_reader: object): ReadableStreamReadResult<V> | undefined {
    if (this.#pendingReads.length !== 0) return undefined;
    const slot = this.#queue.getEntry(this.#position);
    if (slot === CLOSE_SENTINEL) {
      return createReadResult(undefined, true);
    }
    if (isQueueEntry(slot)) {
      const value = this.takeEntryValue(slot);
      this.#queue.onCursorAdvanced();
      return createReadResult(value, false);
    }
    return undefined;
  }

  read(
    reader: object,
    forPump: boolean = false
  ): Promise<ReadableStreamReadResult<V>> {
    // Fast path: try the synchronous read first to avoid wrapping in a
    // promise when data is already buffered.
    const sync = this.tryReadSync(reader);
    if (sync !== undefined) return PromiseResolve(sync);
    // No data available (or reads already queued) - defer.
    const { promise, resolve, reject } =
      PromiseWithResolvers() as PromiseWithResolversType<
        ReadableStreamReadResult<V>
      >;
    this.submitRead({ resolve, reject, reader, forPump });
    return promise;
  }

  // The caller has just tried tryReadSync (see the StreamConsumer
  // contract), and nothing can have reached this cursor since: the request
  // waits for the enqueue or close that answers it (notify()).
  submitRead(request: PendingRead<V>): void {
    if (!this.hasPendingRead) this.waitNumber = this.#queue.nextWaitNumber();
    this.#pendingReads.push(request);
  }

  // Called by the queue when new data (or the close sentinel) is enqueued.
  notify(): void {
    while (this.#pendingReads.length > 0) {
      const slot = this.#queue.getEntry(this.#position);
      if (slot === undefined) break;
      if (slot === CLOSE_SENTINEL) {
        // End of stream: every remaining pending read resolves done. This
        // deliberately uses the non-virtual helper - the byte cursor's
        // pending pull-intos must NOT be auto-committed at the sentinel
        // (see "Close semantics for byte cursors" in the design doc).
        this.#resolvePendingReadsAsDone();
        break;
      }
      const value = this.takeEntryValue(slot as QueueEntry<T>);
      // assert: pendingReads is non-empty (the while condition guarantees it)
      const pending = this.#pendingReads.shift() as PendingRead<V>;
      pending.resolve(createReadResult(value, false));
    }
    this.#queue.onCursorAdvanced();
  }

  hasReadsForReader(reader: object): boolean {
    const pending = this.#pendingReads;
    for (let i = 0; i < pending.length; i++) {
      if ((pending.get(i) as PendingRead<V>).reader === reader) return true;
    }
    return false;
  }

  // Lock release; see StreamConsumer.takeReadsForReader.
  takeReadsForReader(reader: object, _abortReason: unknown): TakenRead[] {
    const taken: TakenRead[] = [];
    const pending = this.#pendingReads;
    pending.drain((read) => {
      if (read.reader === reader) {
        ArrayPrototypePush(taken, read);
      } else {
        pending.push(read);
      }
    });
    return taken;
  }

  // Reject all pending reads (stream ERROR path only).
  errorAllReads(reason: unknown): void {
    this.#queueTotalSize = 0;
    this.#pendingReads.drain((read) => read.reject(reason));
  }

  // Answers every pending read done, for a cursor that has drained to the
  // close sentinel when the stream errors: the close has closed this
  // cursor's stream, so the error must not reject its reads (see the
  // controller's error() in readable.ts). Runs user code; see
  // StreamQueue#notifyAll.
  settleReadsAtClose(): void {
    this.notify();
  }

  // Resolve all pending reads as done (stream CANCEL path). Per spec,
  // cancel() RESOLVES pending reads with { done: true, value: undefined } -
  // including BYOB reads, whose partial data is dropped. Rejection is
  // reserved for error() and releaseLock().
  resolveAllReadsAsDone(): void {
    this.#queueTotalSize = 0;
    this.#resolvePendingReadsAsDone();
  }

  // Stream-cancel teardown (StreamConsumer interface). QUEUED INVARIANT:
  // the source-cancel decision runs BEFORE removeCursor: removing the last
  // cursor first would fire the all-cursors-gone hook, which releases the
  // cancel algorithm before the decision could run it. The stream layer
  // owns the policy (tee composite hooks vs direct controller cancel) via
  // `decideSourceCancel` - including binding the reason - while the
  // last-consumer determination is queue knowledge, supplied to it here.
  cancelStream(
    _reason: unknown,
    decideSourceCancel: (isLastConsumer: boolean) => Promise<void>,
    pendingReadRejection?: () => unknown
  ): Promise<void> {
    if (pendingReadRejection !== undefined && this.hasPendingRead) {
      this.errorAllReads(pendingReadRejection());
    } else {
      this.resolveAllReadsAsDone();
    }
    const promise = decideSourceCancel(this.#queue.cursorCount === 1);
    this.#queue.removeCursor(this);
    return promise;
  }

  #resolvePendingReadsAsDone(): void {
    this.#pendingReads.drain((read) =>
      read.resolve(createReadResult(this.readDoneValue(), true))
    );
  }

  // Bulk read for the draining reader (and pipeTo): consume all buffered
  // entries from the current position, up to the soft limit `maxSize`
  // (in strategy size units - bytes for byte streams). Returns
  // synchronously; the draining reader wraps in a promise at its API
  // boundary. Always takes at least one available entry so callers make
  // progress even when maxSize is smaller than the next entry. Done
  // whenever the cursor ends at the close sentinel, the limit
  // notwithstanding: the sentinel has no size.
  drain(maxSize: number = Infinity): { chunks: V[]; done: boolean } {
    const chunks: V[] = [];
    let total = 0;
    let slot = this.#queue.getEntry(this.#position);
    while (isQueueEntry(slot) && total < maxSize) {
      ArrayPrototypePush(chunks, this.readEntryValue(slot));
      total += slot.size;
      this.advancePastEntry();
      slot = this.#queue.getEntry(this.#position);
    }
    if (chunks.length > 0) {
      this.#queue.onCursorAdvanced();
    }
    const result = ObjectCreate(null) as { chunks: V[]; done: boolean };
    result.chunks = chunks;
    result.done = slot === CLOSE_SENTINEL;
    return result;
  }
}

// ---------------------------------------------------------------------------
// ByteStreamCursor

// A read answered by a loop that answers several at once, with its
// result. Such a loop answers every read before it resolves any
// (resolveAnswered): resolving a user's read looks up `then` on its
// result, which a patched Object.prototype.then getter turns into user
// code, and that code can release the reader or error the stream. Neither
// reaches a read already answered: the loop has taken its descriptor out
// of the list, or marked it 'none', which the paths that reject reads
// skip.
interface AnsweredRead {
  desc: PullIntoDescriptor;
  result: ReadableStreamReadResult<ArrayBufferView>;
}

function resolveAnswered(answered: AnsweredRead[]): void {
  for (let i = 0; i < answered.length; i++) {
    const read = answered[i] as AnsweredRead;
    read.desc.resolve(read.result);
  }
}

// Byte cursors add sub-entry granularity (partial entry consumption) and
// BYOB support via spec-shaped pull-into descriptors. Entry values are
// {buffer, byteOffset, byteLength} triples; read results are Uint8Array
// remainder views.
class ByteStreamCursor
  extends QueueCursor<ByteQueueEntry, Uint8Array>
  implements ByteStreamConsumer
{
  // Spec [[pendingPullIntos]] - a LIST. Multiple reads can be queued, and
  // autoAllocateChunkSize creates synthetic descriptors for default reads.
  readonly #pendingPullIntos: RingBufferType<PullIntoDescriptor> =
    new RingBuffer();

  // A released head's filled bytes (see flushReleasedHead), cursor-local
  // since the queue may be shared. Read before the data at the cursor's
  // position, and counted in remainingSize. Empty whenever a pull-into is
  // pending (fills take it first).
  #prefix: ByteQueueEntry | undefined;

  // One-shot latch for the deferred end-of-data settlement (see
  // #scheduleEndOfDataSettlement).
  #endOfDataSettlementScheduled: boolean = false;

  // Callback invoked when the cursor detects a fractional-element fill at
  // the close sentinel - the cursor's stream must be errored with a
  // TypeError. Set by the stream layer (the cursor layer cannot error a
  // stream directly); it receives the cursor's owner, held weakly here.
  #errorStreamCallback: ErrorStreamCallback | undefined;

  // Zero for the spec's reads; otherwise the size of the buffer a default
  // read fills (see reproduceCppReads). A fork inherits it, as C++'s tee
  // branches inherit their source's autoAllocateChunkSize.
  #cppReadSize: number = 0;

  // Set while the reads that C++'s close settles wait to resolve (see
  // #answerPullIntosAtEndOfDataLater).
  #endOfDataAnswersPending: boolean = false;

  constructor(
    queue: StreamQueue<ByteQueueEntry, Uint8Array>,
    owner: object,
    from?: ByteStreamCursor
  ) {
    super(queue, owner, from);
    if (from !== undefined) this.#cppReadSize = from.#cppReadSize;
  }

  // Makes this cursor read as C++ reads a standard byte stream, for a
  // worker without spec_compliant_streams (`size` zero restores the
  // spec's reads):
  //  - A default read copies the bytes ahead of the cursor, merged, into
  //     a new buffer of `size` bytes, as many as fit, and never takes a
  //     chunk whole (C++ serves it as a read into that buffer).
  //  - A released reader's bytes settle the read waiting at the head
  //     alone, before the chunk that meets them.
  //  - A default read answered done at the end of the data or by a cancel
  //     resolves a zero-length Uint8Array, and a read(view) a cancel
  //     answers resolves a zero-length view over its buffer.
  //  - A part of an element never errors the stream. The close settles the
  //     read(view)s pending then, in the call, each with its whole
  //     elements (done when it holds no byte), and they fulfill before the
  //     stream closes; a read(view) made after the close drops less than
  //     an element at the end, and a released read's part element is
  //     dropped. The controller's close() checks no fill.
  reproduceCppReads(size: number): void {
    this.#cppReadSize = size;
  }

  override get hasPendingRead(): boolean {
    if (super.hasPendingRead) return true;
    // Descriptors with readerType 'none' are leftovers from releaseLock or
    // end-of-data settlement. They don't represent active reads and should
    // NOT trigger pull().
    const pending = this.#pendingPullIntos;
    for (let i = 0; i < pending.length; i++) {
      if ((pending.get(i) as PullIntoDescriptor).readerType !== 'none') {
        return true;
      }
    }
    return false;
  }

  override get settlesCloseLate(): boolean {
    return this.#endOfDataAnswersPending;
  }

  override get hasFractionalFill(): boolean {
    // cpp-compat (RB-7): for C++'s reads, a fill holds no close back.
    if (this.#cppReadSize !== 0) return false;
    const pending = this.#pendingPullIntos;
    for (let i = 0; i < pending.length; i++) {
      if (hasFractionalFill(pending.get(i) as PullIntoDescriptor)) return true;
    }
    return false;
  }

  // The head pull-into descriptor, for the controller's respond() /
  // respondWithNewView() paths (validation, buffer re-transfer and
  // re-pointing happen there, at the trust boundary).
  get headPullInto(): PullIntoDescriptor | undefined {
    return this.#pendingPullIntos.peek();
  }

  // The BYOB read this cursor answers next: its first pull-into whose read
  // waits. undefined when its next read is a default read, or none waits.
  get nextByobRead(): PullIntoDescriptor | undefined {
    if (super.hasPendingRead) return undefined;
    const pending = this.#pendingPullIntos;
    for (let i = 0; i < pending.length; i++) {
      const desc = pending.get(i) as PullIntoDescriptor;
      if (desc.readerType === 'byob') return desc;
    }
    return undefined;
  }

  // The first pull-into whose read still waits, if any.
  get nextPullInto(): PullIntoDescriptor | undefined {
    return this.#waitingPullIntoFrom(0);
  }

  // The first pull-into after the head whose read still waits, if any.
  get nextWaitingPullInto(): PullIntoDescriptor | undefined {
    return this.#waitingPullIntoFrom(1);
  }

  #waitingPullIntoFrom(first: number): PullIntoDescriptor | undefined {
    const pending = this.#pendingPullIntos;
    for (let i = first; i < pending.length; i++) {
      const desc = pending.get(i) as PullIntoDescriptor;
      if (desc.readerType !== 'none') return desc;
    }
    return undefined;
  }

  // View over the unfilled remainder of the head descriptor - what
  // byobRequest.view exposes to the underlying source.
  get pendingPullIntoView(): Uint8Array | undefined {
    const head = this.#pendingPullIntos.peek();
    if (head === undefined) return undefined;
    return unfilledView(head);
  }

  // The callback through which the stream layer receives fractional-
  // element-at-close errors. A cursor moved to a new owner (detach) keeps
  // its predecessor's.
  get errorStreamCallback(): ErrorStreamCallback | undefined {
    return this.#errorStreamCallback;
  }

  set errorStreamCallback(cb: ErrorStreamCallback | undefined) {
    this.#errorStreamCallback = cb;
  }

  // Default reads on a byte cursor return the REMAINDER of the entry at the
  // cursor's position: a view over the original (transferred) entry buffer
  // starting at the current byteOffset (whole entry when byteOffset is 0).
  //
  // COPY-ON-READ for shared entries: if any OTHER live cursor still needs
  // this entry, hand out a copy - aliased mutable views across tee branches
  // would let one consumer corrupt its sibling's data. The last consumer
  // (and the single-cursor common case) takes the view zero-copy. This is
  // the exact last-consumer test from the design doc; readEntryValue is
  // always invoked for the entry at the CURRENT position, before advancing.
  protected override readEntryValue(
    entry: QueueEntry<ByteQueueEntry>
  ): Uint8Array {
    const v = entry.value;
    const byteOffset = v.byteOffset + this.byteOffset;
    const byteLength = v.byteLength - this.byteOffset;
    if (this.queue.hasOtherLiveCursorAtOrBefore(this, this.position)) {
      // Copied into a new Uint8Array rather than a new ArrayBuffer: V8
      // keeps a small one's bytes on its heap, a far cheaper allocation.
      const copy = new Uint8Array(byteLength);
      TypedArrayPrototypeSet(
        copy,
        new Uint8Array(v.buffer, byteOffset, byteLength)
      );
      return copy;
    }
    return new Uint8Array(v.buffer, byteOffset, byteLength);
  }

  protected override takeEntryValue(
    entry: QueueEntry<ByteQueueEntry>
  ): Uint8Array {
    // cpp-compat (RB-17, RB-20, RB-U8): a default read copies the bytes
    // ahead into a buffer of C++'s read size (see reproduceCppReads).
    if (this.#cppReadSize !== 0) return this.#takeCppRead(this.remainingSize);
    return super.takeEntryValue(entry);
  }

  protected override readDoneValue(): Uint8Array | undefined {
    // cpp-compat (RB-22, RB-43)
    return this.#cppReadSize !== 0 ? new Uint8Array(0) : undefined;
  }

  // C++'s default read (see reproduceCppReads): the first `count` bytes
  // ahead of the cursor, as many as fit, copied into a new buffer of
  // #cppReadSize bytes. `count` is at least 1 and at most the bytes ahead.
  #takeCppRead(count: number): Uint8Array {
    const size = this.#cppReadSize;
    const buffer = new ArrayBuffer(size);
    const filled = this.#copyFromQueue(buffer, 0, MathMin(count, size));
    return new Uint8Array(buffer, 0, filled);
  }

  // The prefix is delivered whole, zero-copy (no other cursor holds it).
  #takePrefix(): Uint8Array {
    const prefix = this.#prefix as ByteQueueEntry;
    this.#prefix = undefined;
    this.addToTotalSize(-prefix.byteLength);
    return new Uint8Array(prefix.buffer, prefix.byteOffset, prefix.byteLength);
  }

  // Spec EnqueueDetachedPullIntoToQueue, into the prefix: see #prefix.
  #moveToPrefix(desc: PullIntoDescriptor): void {
    if (desc.bytesFilled === 0) return;
    // A pull-into still pending has taken every available byte, the prefix
    // first, so a released head holding bytes and a prefix never coexist.
    // Were both present, their order would be unknown: fail loudly instead
    // of losing or reordering bytes.
    if (this.#prefix !== undefined) {
      throw new TypeError(
        'ReadableStream internal error: released bytes would replace undelivered bytes'
      );
    }
    restorePullIntoBuffer(desc); // cpp-compat (RB-30)
    this.#prefix = {
      buffer: cloneArrayBuffer(desc.buffer, desc.byteOffset, desc.bytesFilled),
      byteOffset: 0,
      byteLength: desc.bytesFilled,
    };
    this.addToTotalSize(desc.bytesFilled);
  }

  override tryReadSync(
    reader: object
  ): ReadableStreamReadResult<Uint8Array> | undefined {
    if (this.#prefix !== undefined && !super.hasPendingRead) {
      // cpp-compat (RB-17): the prefix and the queued bytes, merged.
      const value =
        this.#cppReadSize !== 0
          ? this.#takeCppRead(this.remainingSize)
          : this.#takePrefix();
      return createReadResult(value, false);
    }
    return super.tryReadSync(reader);
  }

  override drain(maxSize: number = Infinity): {
    chunks: Uint8Array[];
    done: boolean;
  } {
    if (this.#prefix === undefined) return super.drain(maxSize);
    const first = this.#takePrefix();
    const result = super.drain(maxSize - first.byteLength);
    const chunks: Uint8Array[] = [first];
    for (let i = 0; i < result.chunks.length; i++) {
      ArrayPrototypePush(chunks, result.chunks[i] as Uint8Array);
    }
    result.chunks = chunks;
    return result;
  }

  // enqueue() step 8.5: a released head's filled bytes move to the
  // prefix, ahead of the chunk being enqueued. Pending read(view)s are
  // left for the enqueue's notify(), which fills them from both (step
  // 10); a pending auto-allocated default read takes the bytes alone now
  // (step 9.1), before the chunk can reach it.
  flushReleasedHead(): void {
    const head = this.#pendingPullIntos.peek();
    if (head !== undefined && head.readerType === 'none') {
      this.#pendingPullIntos.shift();
      this.#moveToPrefix(head);
    }
    // cpp-compat (RB-32)
    if (this.#cppReadSize !== 0) {
      const filled = this.#fillHeadFromPrefix();
      if (filled !== undefined) {
        filled.resolve(createReadResult(filledView(filled), false));
      }
      return;
    }
    const desc = this.#pendingPullIntos.peek();
    const view = this.#takePrefixForDefaultPullInto();
    if (view !== undefined) {
      (desc as PullIntoDescriptor).resolve(createReadResult(view, false));
    }
  }

  // A default read waiting on an auto-allocated descriptor takes the
  // prefix whole, as it would a queued entry (spec
  // FillReadRequestFromQueue), rather than a copy into its buffer. Shifts
  // the head descriptor and returns the prefix for the caller to resolve
  // it with.
  #takePrefixForDefaultPullInto(): Uint8Array | undefined {
    const head = this.#pendingPullIntos.peek();
    if (
      this.#prefix === undefined ||
      head === undefined ||
      head.readerType !== 'default'
    ) {
      return undefined;
    }
    this.#pendingPullIntos.shift();
    return this.#takePrefix();
  }

  // For C++'s reads: the read waiting at the head takes a released
  // reader's bytes alone, copied into its buffer, before the chunk that
  // meets them. Fills the head pull-into from the prefix, then shifts and
  // returns it if that met its minimum.
  #fillHeadFromPrefix(): PullIntoDescriptor | undefined {
    const prefix = this.#prefix;
    const head = this.#pendingPullIntos.peek();
    if (prefix === undefined || head === undefined) return undefined;
    if (head.readerType === 'none') return undefined;
    this.#fillFromQueue(head, prefix.byteLength);
    if (head.bytesFilled < head.minimumFill) return undefined;
    this.#pendingPullIntos.shift();
    return head;
  }

  // The controller's released head (see its #releasedHead) was responded
  // to: it enqueues those bytes itself, so this cursor's copy of them
  // (from adoptReleasedBytes) goes without being delivered.
  dropReleasedHead(): void {
    const head = this.#pendingPullIntos.peek();
    if (head !== undefined && head.readerType === 'none') {
      this.#pendingPullIntos.shift();
    }
  }

  // A cursor forked from `from` (tee, detach) copies its undelivered
  // released bytes: the prefix, and a released head holding bytes.
  adoptReleasedBytes(from: ByteStreamCursor): void {
    const prefix = from.#prefix;
    if (prefix !== undefined) {
      // Already counted in the remainingSize this cursor started with.
      this.#prefix = {
        buffer: cloneArrayBuffer(
          prefix.buffer,
          prefix.byteOffset,
          prefix.byteLength
        ),
        byteOffset: 0,
        byteLength: prefix.byteLength,
      };
    }
    const head = from.#pendingPullIntos.peek();
    if (
      head !== undefined &&
      head.readerType === 'none' &&
      head.bytesFilled > 0
    ) {
      restorePullIntoBuffer(head); // cpp-compat (RB-30)
      this.#pendingPullIntos.push({
        buffer: cloneArrayBuffer(
          head.buffer,
          0,
          ArrayBufferPrototypeByteLengthGet(head.buffer)
        ),
        bufferByteLength: head.bufferByteLength,
        byteOffset: head.byteOffset,
        byteLength: head.byteLength,
        bytesFilled: head.bytesFilled,
        minimumFill: head.minimumFill,
        elementSize: head.elementSize,
        viewCtor: head.viewCtor,
        readerType: 'none',
        settledAtEndOfData: head.settledAtEndOfData,
        byobRequestSpent: head.byobRequestSpent,
        promise: head.promise,
        resolve: head.resolve,
        reject: head.reject,
        reader: head.reader,
      });
    }
  }

  // Called by the BYOB reader after validation, buffer transfer, and
  // descriptor construction. Same FIFO invariant as read(): the fast path
  // is taken only when nothing is already pending.
  //
  // PRECONDITION: the owning stream is readable. A read submitted after
  // the STREAM state flips to closed is resolved by the READER layer with
  // { done: true, value: zero-length view over the transferred buffer }
  // before ever reaching here, and errored streams reject at the reader
  // layer. The stream can still be readable while the QUEUE is already
  // closed (buffered data not yet drained - e.g. a tee branch that has
  // not read); a below-minimum fill that lands at the sentinel then
  // settles via the deferred end-of-data settlement.
  readBYOB(
    desc: PullIntoDescriptor
  ): Promise<ReadableStreamReadResult<ArrayBufferView>> {
    if (this.#pendingPullIntos.length === 0) {
      this.#fillFromQueue(desc);
      if (desc.bytesFilled >= desc.minimumFill) {
        desc.resolve(createReadResult(filledView(desc), false));
        return desc.promise;
      }
      if (this.queue.getEntry(this.position) === CLOSE_SENTINEL) {
        // The cursor faces the sentinel: no more data can ever arrive
        // for this descriptor.
        if (hasFractionalFill(desc)) {
          if (this.#cppReadSize === 0) {
            // The read is not listed yet, so the stream's error does not
            // reach it.
            desc.reject(this.#errorStreamForFractionalFill());
            return desc.promise;
          }
          // cpp-compat (RB-7): C++ drops less than an element.
          if (desc.bytesFilled < desc.elementSize) desc.bytesFilled = 0;
        }
        // Element-aligned (possibly empty) fill: settle via the deferred
        // end-of-data settlement.
        this.#scheduleEndOfDataSettlement();
      }
    }
    if (!this.hasPendingRead) this.waitNumber = this.queue.nextWaitNumber();
    this.#pendingPullIntos.push(desc);
    return desc.promise;
  }

  // Keep filling head descriptors from newly queued data while they can be
  // completed; then let the base class service default pending reads
  // (including sentinel handling) and refresh backpressure.
  override notify(): void {
    this.#processPullIntos(undefined);
  }

  // `committed` is respond()'s head, already removed from the list; it
  // settles ahead of the descriptors filled here (spec
  // RespondInReadableState steps 11-13).
  #processPullIntos(committed: PullIntoDescriptor | undefined): void {
    // Two-phase processing per spec
    // ReadableByteStreamControllerProcessPullIntoDescriptorsUsingQueue:
    // fill ALL ready descriptors first, THEN resolve them. This ensures
    // byobRequest is null by the time any resolve fires (which may trigger
    // user-observable code via Object.prototype.then interception). The
    // reads answered done at the close sentinel join the same batch, so
    // every read resolves in list order.
    let answered: AnsweredRead[] | undefined;
    if (committed !== undefined) {
      answered = [
        {
          desc: committed,
          result: createReadResult(filledView(committed), false),
        },
      ];
    }
    let errored = false;
    while (this.#pendingPullIntos.length > 0) {
      const slot = this.queue.getEntry(this.position);
      // A prefix precedes queued data, never the close sentinel.
      if (slot === undefined && this.#prefix === undefined) break;
      if (slot === CLOSE_SENTINEL) {
        // End of DATA. Check for fractional-element fill: if any BYOB
        // descriptor has partially filled bytes that don't align to the
        // element size, the remaining bytes can never complete an element
        // - the stream must be errored with a TypeError (spec
        // ReadableByteStreamControllerClose step 4).
        if (this.hasFractionalFill) {
          this.#errorStreamForFractionalFill();
          errored = true;
          break;
        }
        // Synthetic descriptors for DEFAULT reads (autoAllocateChunkSize)
        // follow default-read close semantics: ReadableStreamClose drains
        // read requests with done, so they are answered { done: true } now.
        if (answered === undefined) answered = [];
        this.#answerDefaultPullIntosAsDone(answered);
        // TRUE BYOB reads settle via the deferred end-of-data settlement:
        // the source may still call respond(0) in this same turn
        // (RespondInClosedState reaches commitPullIntosOnClose() via the
        // controller and claims the spec's fold shape first); whatever is
        // left when the microtask runs settles with the C++-parity tail
        // shape while retaining its descriptor for a later closed-state
        // response. In multi-cursor mode (tee branches), no byobRequest
        // covers a branch's reads and respond(0) cannot reach them, so the
        // deferred settlement is what settles every branch read.
        if (this.#cppReadSize !== 0 && !pedanticWpt) {
          // cpp-compat (RB-7, RB-27). Under pedantic_wpt, C++'s close()
          // keeps the BYOB request for a closed-state response, which the
          // deferred settlement below allows.
          this.#answerPullIntosAtEndOfDataLater();
        } else {
          this.#scheduleEndOfDataSettlement();
        }
        break;
      }
      const head = this.#pendingPullIntos.peek() as PullIntoDescriptor;
      if (head.readerType === 'none') {
        // A released reader's head never takes new data. enqueue() and
        // respond() remove it before notifying; this is a backstop.
        this.#pendingPullIntos.shift();
        this.#moveToPrefix(head);
        continue;
      }
      if (this.#cppReadSize !== 0) {
        // cpp-compat (RB-32)
        const filled = this.#fillHeadFromPrefix();
        if (filled !== undefined) {
          if (answered === undefined) answered = [];
          ArrayPrototypePush(answered, {
            desc: filled,
            result: createReadResult(filledView(filled), false),
          });
          continue;
        }
      }
      const prefixView = this.#takePrefixForDefaultPullInto();
      if (prefixView !== undefined) {
        if (answered === undefined) answered = [];
        ArrayPrototypePush(answered, {
          desc: head,
          result: createReadResult(prefixView, false),
        });
        continue;
      }
      this.#fillFromQueue(head);
      if (head.bytesFilled < head.minimumFill) break; // need more data
      this.#pendingPullIntos.shift();
      if (answered === undefined) answered = [];
      ArrayPrototypePush(answered, {
        desc: head,
        result: createReadResult(filledView(head), false),
      });
    }
    // Phase 2: resolve every answered read, after the fill loop.
    if (answered !== undefined) resolveAnswered(answered);
    if (errored) return;
    const prefix = this.#prefix;
    if (prefix !== undefined && super.hasPendingRead) {
      // cpp-compat (RB-17, RB-32): the released bytes alone, copied.
      this.fulfillFirstPendingRead(
        this.#cppReadSize !== 0
          ? this.#takeCppRead(prefix.byteLength)
          : this.#takePrefix()
      );
    }
    super.notify();
  }

  // Errors the cursor's stream with fractionalFillError(), through the
  // stream layer's callback, and returns the error. The callback's error
  // path (the controller's error() or readableStreamErrorBranch) rejects
  // the listed reads.
  #errorStreamForFractionalFill(): TypeError {
    const e = fractionalFillError();
    if (this.#errorStreamCallback !== undefined) {
      this.#errorStreamCallback(e, this.ownerDeref());
    }
    return e;
  }

  // The deferred end-of-data settlement. Scheduled (once per turn) whenever
  // BYOB descriptors face the close sentinel - from notify() when close()
  // lands with reads parked, and from readBYOB() when a read submitted
  // against a closed-but-undrained queue fills below its minimum. The
  // one-microtask deferral lets a source that calls
  // respond(0)/respondWithNewView(empty) in the same turn as close()
  // commit first via commitPullIntosOnClose() and claim the spec's
  // RespondInClosedState fold shape ({ done: true, value: partial }, the
  // WPT read-min pinned behavior). Otherwise the read falls through to the
  // C++-parity tail shape, without invalidating the descriptor.
  //
  // CONSEQUENCE - the result shape depends on microtask timing. With a
  // partially filled read parked, `close(); respond(0)` in one turn yields
  // { done: true, value: partial }, while `close(); await x; respond(0)`
  // yields { done: false, value: partial } followed by { done: true,
  // value: empty } on the next read. Same source, one await apart,
  // different consumer-visible shape. Accepted: the spec alternative for a
  // source that never responds after close() is a read that pends forever.
  #scheduleEndOfDataSettlement(): void {
    if (this.#endOfDataSettlementScheduled) return;
    this.#endOfDataSettlementScheduled = true;
    PromisePrototypeThen(PromiseResolve(), () => {
      this.#endOfDataSettlementScheduled = false;
      this.#settlePullIntosAtEndOfData();
    });
  }

  // Settle every still-pending read with the tail shape: element-aligned
  // partial fills resolve { done: false, value: partial } (a subsequent
  // read observes the closed stream and resolves done with an empty view -
  // the C++ readAtLeast tail contract); unfilled descriptors resolve
  // { done: true, value: empty view }. Either way the reader gets its own
  // buffer back: it is transferred once (O(1), no copy - the point of
  // BYOB) so any view the source still holds over the old buffer
  // (byobRequest.view) detaches, as the spec's commit-time transfer would.
  // The descriptor stays listed, pointing at the transferred buffer, so a
  // later closed-state response remains legal; settledAtEndOfData tells
  // those paths not to transfer again. (A byobRequest minted after
  // settlement therefore aliases the delivered buffer's unfilled tail;
  // writing into it after close() is a source bug with no spec meaning.)
  // Every read is answered before any resolves (see AnsweredRead).
  // Bails when the cursor no longer faces the sentinel: error() dropped
  // the entries (getEntry returns undefined), and cancel()/respond(0)
  // paths emptied the descriptor list.
  #settlePullIntosAtEndOfData(): void {
    if (this.queue.getEntry(this.position) !== CLOSE_SENTINEL) return;
    const answered: AnsweredRead[] = [];
    this.#answerPullIntosAtEndOfData(answered);
    resolveAnswered(answered);
  }

  // cpp-compat (RB-7, RB-27): answers the read(view)s pending at the close
  // sentinel now, as C++'s close() settles them, and resolves them a
  // microtask later, as C++'s promises resolve: the `then` lookup on a
  // result runs no user code inside close(). The stream still closes in
  // the call, but settles its close after them (settlesCloseLate), so
  // every read fulfills before `closed`.
  #answerPullIntosAtEndOfDataLater(): void {
    const answered: AnsweredRead[] = [];
    this.#answerPullIntosAtEndOfData(answered);
    if (answered.length === 0) return;
    this.#endOfDataAnswersPending = true;
    PromisePrototypeThen(PromiseResolve(), () => {
      this.#endOfDataAnswersPending = false;
      resolveAnswered(answered);
    });
  }

  // The end-of-data settlement's answers, added to `answered` (see
  // AnsweredRead).
  #answerPullIntosAtEndOfData(answered: AnsweredRead[]): void {
    const pending = this.#pendingPullIntos;
    for (let i = 0; i < pending.length; i++) {
      const desc = pending.get(i) as PullIntoDescriptor;
      // 'none': released reader (or an auto-allocate read already
      // answered by #answerDefaultPullIntosAsDone, or a BYOB read settled
      // by an earlier invocation) - nothing to settle.
      if (desc.readerType === 'none') continue;
      let result: ReadableStreamReadResult<ArrayBufferView>;
      if (desc.readerType === 'default') {
        // Defensive: auto-allocate default reads are normally answered by
        // #answerDefaultPullIntosAsDone before this runs. Default-read
        // close semantics: done, never a filled view.
        result = createReadResult(this.readDoneValue(), true);
      } else {
        // The whole elements: a fractional fill errored the stream before
        // settlement could be scheduled, except for C++'s reads (see
        // reproduceCppReads).
        if (ArrayBufferPrototypeDetachedGet(desc.buffer)) {
          // The source detached it, through the byobRequest's view. The
          // bytes are gone, and the read ends with the stream, as in C++.
          result = createReadResult(emptyViewLike(desc), true);
        } else {
          desc.buffer = transferPullIntoBuffer(desc.buffer);
          const view = wholeElementsView(desc);
          result =
            desc.bytesFilled > 0
              ? createReadResult(view, false)
              : createReadResult(view, true);
        }
        // After the view, whose making restores a resized buffer's length.
        desc.settledAtEndOfData = true;
      }
      desc.readerType = 'none';
      ArrayPrototypePush(answered, { desc, result });
    }
  }

  // Answer synthetic default-read descriptors (autoAllocateChunkSize) done
  // at end-of-stream, adding them to `answered`, which #processPullIntos
  // resolves after the reads it filled ahead of them (see AnsweredRead);
  // true BYOB reads are left for the deferred end-of-data settlement (or a
  // same-turn respond(0)). In practice the list is homogeneous (single
  // reader type at a time), so the filtering is defensive.
  //
  // The descriptor is KEPT in the list (not shifted) so that a subsequent
  // respond(0) finds it and doesn't throw; it is marked 'none', which
  // commitPullIntosOnClose skips.
  #answerDefaultPullIntosAsDone(answered: AnsweredRead[]): void {
    const pending = this.#pendingPullIntos;
    for (let i = 0; i < pending.length; i++) {
      const desc = pending.get(i) as PullIntoDescriptor;
      if (desc.readerType === 'default') {
        desc.readerType = 'none';
        ArrayPrototypePush(answered, {
          desc,
          result: createReadResult(this.readDoneValue(), true),
        });
      }
    }
  }

  // byobRequest.respond(bytesWritten) - zero-copy path. The controller has
  // already validated bytesWritten, re-transferred the buffer, and
  // re-pointed head.buffer at the transferred copy.
  respondBYOB(bytesWritten: number): void {
    const head = this.#pendingPullIntos.peek();
    if (head === undefined) {
      throw new TypeError('No pending BYOB request to respond to');
    }
    head.bytesFilled += bytesWritten;

    // Spec ReadableByteStreamControllerRespondInReadableState step 3:
    // if the head descriptor's reader was released (readerType 'none'),
    // the filled data is cloned into the queue rather than resolving a read
    // promise. Subsequent descriptors are then filled from the queue.
    // Shift BEFORE enqueue to avoid re-entrant notify filling the same head.
    if (head.readerType === 'none') {
      this.#pendingPullIntos.shift();
      if (head.bytesFilled > 0) {
        // Clone (not transfer) the filled portion into a new queue entry.
        // enqueue triggers notify() which fills subsequent descriptors.
        this.queue.enqueue({
          value: {
            buffer: cloneArrayBuffer(
              head.buffer,
              head.byteOffset,
              head.bytesFilled
            ),
            byteOffset: 0,
            byteLength: head.bytesFilled,
          },
          size: head.bytesFilled,
        });
      }
      return;
    }

    if (head.bytesFilled < head.minimumFill) {
      // Not enough yet - stays pending. byobRequest now exposes a view
      // over the unfilled remainder of the (new) buffer; the source can
      // keep writing or fall back to enqueue().
      return;
    }
    // Spec ReadableByteStreamControllerRespondInReadableState steps 7-13.
    this.#pendingPullIntos.shift();
    const remainderSize = head.bytesFilled % head.elementSize;
    if (remainderSize > 0) {
      // The remainder bytes live at the END of the filled region.
      const end = head.byteOffset + head.bytesFilled;
      // Queued without notifying: the head must settle before any read
      // the remainder fills.
      this.queue.enqueue(
        {
          value: {
            buffer: cloneArrayBuffer(
              head.buffer,
              end - remainderSize,
              remainderSize
            ),
            byteOffset: 0,
            byteLength: remainderSize,
          },
          size: remainderSize,
        },
        false
      );
      // Truncate bytesFilled to an element-aligned boundary.
      head.bytesFilled -= remainderSize;
    }
    // Fills later descriptors from the queue, then settles the head ahead
    // of them. The default-read/backpressure follow-ups are no-ops here.
    this.#processPullIntos(head);
  }

  // Commit all pending pull-into descriptors at end-of-stream: resolve with
  // the filled-so-far view (possibly zero-length - the buffer is handed
  // back) and done: true in a SINGLE result - the spec's
  // RespondInClosedState fold shape. Called by the controller from the
  // respond(0)-while-closed path ONLY; descriptors the source never
  // responds to settle through #settlePullIntosAtEndOfData instead, with
  // the split tail shape; their descriptors stay here so a later response
  // remains legal. A fractional-element fill never reaches this point:
  // controller.close() throws for it.
  commitPullIntosOnClose(): void {
    this.#pendingPullIntos.drain((desc) => {
      // Skip already-resolved descriptors (auto-allocate close and deferred
      // end-of-data paths set readerType to 'none').
      if (desc.readerType === 'none') return;
      // assert: desc.bytesFilled % desc.elementSize === 0
      desc.resolve(createReadResult(filledView(desc), true));
    });
  }

  // Spec ReadableByteStreamControllerEnqueue step 9.3: if the head
  // descriptor is an auto-allocate (readerType 'default'), shift it out
  // so the controller can fulfill the read directly from the enqueued
  // chunk (bypassing the queue and the auto-allocate buffer).
  shiftAutoAllocateDescriptor(): PullIntoDescriptor | undefined {
    // cpp-compat (RB-17): C++ copies the chunk into the read's buffer, as
    // the enqueue's notify() fills it from the queue.
    if (this.#cppReadSize !== 0) return undefined;
    const head = this.#pendingPullIntos.peek();
    if (head === undefined || head.readerType !== 'default') return undefined;
    this.#pendingPullIntos.shift();
    return head;
  }

  // Stream error: partial fills are lost. A read already answered keeps
  // its answer ('none').
  override errorAllReads(reason: unknown): void {
    this.#prefix = undefined;
    this.#pendingPullIntos.drain((desc) => {
      if (desc.readerType !== 'none') desc.reject(reason);
    });
    super.errorAllReads(reason);
  }

  // BYOB reads settle now, rather than in the deferred end-of-data
  // settlement, which would find the queue errored. Only a tee branch gets
  // here (a lone consumer that drains ends its source, whose error() then
  // does nothing), and no byobRequest covers a branch's reads, so no
  // respond(0) could claim them in the meantime.
  override settleReadsAtClose(): void {
    super.settleReadsAtClose();
    this.#settlePullIntosAtEndOfData();
  }

  // Stream cancel: pending BYOB reads resolve { done: true, value:
  // undefined } - partial data and buffers are dropped (spec,
  // WPT-verified). C++'s reads resolve zero-length views instead (see
  // reproduceCppReads).
  override resolveAllReadsAsDone(): void {
    this.#prefix = undefined;
    // cpp-compat (RB-22)
    const cpp = this.#cppReadSize !== 0;
    this.#pendingPullIntos.drain((desc) => {
      const value =
        cpp && desc.readerType !== 'none' ? cppCancelledView(desc) : undefined;
      desc.resolve(createReadResult(value, true));
    });
    super.resolveAllReadsAsDone();
  }

  override hasReadsForReader(reader: object): boolean {
    const pending = this.#pendingPullIntos;
    for (let i = 0; i < pending.length; i++) {
      const desc = pending.get(i) as PullIntoDescriptor;
      if (desc.reader === reader && desc.readerType !== 'none') return true;
    }
    return super.hasReadsForReader(reader);
  }

  // Lock release; see StreamConsumer.takeReadsForReader. The reader's
  // pull-intos come first, then its default reads.
  override takeReadsForReader(
    reader: object,
    abortReason: unknown
  ): TakenRead[] {
    // Spec ReleaseSteps: the reader's reads reject and pendingPullIntos
    // shrinks to its head, marked 'none'; respond()/enqueue() then move the
    // head's filled bytes ahead of new data. The byobRequest (over the head)
    // is NOT invalidated. A read already answered keeps its answer ('none').
    const taken: TakenRead[] = [];
    const pending = this.#pendingPullIntos;
    for (let i = 0; i < pending.length; i++) {
      const desc = pending.get(i) as PullIntoDescriptor;
      if (desc.reader === reader && desc.readerType !== 'none') {
        ArrayPrototypePush(taken, desc);
      }
    }
    const head = pending.peek();
    if (head !== undefined) {
      head.readerType = 'none';
      pending.clear();
      pending.push(head);
    }
    const reads = super.takeReadsForReader(reader, abortReason);
    for (let i = 0; i < reads.length; i++) {
      ArrayPrototypePush(taken, reads[i] as TakenRead);
    }
    return taken;
  }

  // Fill `desc` from the queue starting at (position, byteOffset). Mirrors
  // ReadableByteStreamControllerFillPullIntoDescriptorFromQueue:
  //  - if queued data reaches an element-aligned boundary >= minimumFill,
  //     copy only up to that aligned boundary (remainder bytes stay queued
  //     for the next read) - descriptor is then ready;
  //  - otherwise copy everything available (the descriptor may temporarily
  //     end mid-element) and stay pending.
  // Takes the prefix first, and at most `available` bytes (the prefix
  // alone, for #fillHeadFromPrefix). Stops at the CLOSE_SENTINEL.
  #fillFromQueue(
    desc: PullIntoDescriptor,
    // Byte entries are sized by byteLength, so the running total is
    // exactly the bytes ahead of this cursor: the prefix, plus the queue
    // up to the sentinel, less the consumed part of the current entry.
    available: number = this.remainingSize
  ): void {
    if (available <= 0) return;
    restorePullIntoBuffer(desc); // cpp-compat (RB-30)

    const maxBytesToCopy = MathMin(
      available,
      desc.byteLength - desc.bytesFilled
    );
    const maxBytesFilled = desc.bytesFilled + maxBytesToCopy;
    const maxAlignedBytes =
      maxBytesFilled - (maxBytesFilled % desc.elementSize);
    const count =
      maxAlignedBytes >= desc.minimumFill
        ? maxAlignedBytes - desc.bytesFilled
        : maxBytesToCopy;
    desc.bytesFilled += this.#copyFromQueue(
      desc.buffer,
      desc.byteOffset + desc.bytesFilled,
      count
    );
  }

  // Copies `count` bytes ahead of this cursor, the prefix first, into
  // `dest` at `destOffset`, and consumes them. Advances position/byteOffset
  // past the bytes taken from the queue (which triggers GC + backpressure
  // refresh via setConsumed). Returns the number of bytes copied: `count`,
  // unless the running total overstated the bytes ahead.
  #copyFromQueue(dest: ArrayBuffer, destOffset: number, count: number): number {
    let copied = 0;
    const prefix = this.#prefix;
    if (prefix !== undefined) {
      const n = MathMin(prefix.byteLength, count);
      TypedArrayPrototypeSet(
        new Uint8Array(dest, destOffset, n),
        new Uint8Array(prefix.buffer, prefix.byteOffset, n)
      );
      copied += n;
      this.addToTotalSize(-n);
      if (n === prefix.byteLength) {
        this.#prefix = undefined;
      } else {
        prefix.byteOffset += n;
        prefix.byteLength -= n;
      }
    }

    let pos = this.position;
    let off = this.byteOffset;
    while (copied < count) {
      const slot = this.queue.getEntry(pos);
      // The running total guarantees a data entry here; running out means
      // the accounting is off, and stopping loses less than reading on.
      if (!isQueueEntry(slot)) break;
      const entry = slot.value;
      const n = MathMin(entry.byteLength - off, count - copied);
      TypedArrayPrototypeSet(
        new Uint8Array(dest, destOffset + copied, n),
        new Uint8Array(entry.buffer, entry.byteOffset + off, n)
      );
      copied += n;
      off += n;
      if (off === entry.byteLength) {
        pos++;
        off = 0;
      }
    }
    this.setConsumed(pos, off);
    return copied;
  }
}

// An empty view of the kind the read asked for, for a read whose buffer has
// been detached.
function emptyViewLike(desc: PullIntoDescriptor): ArrayBufferView {
  return new desc.viewCtor(new ArrayBuffer(0), 0, 0);
}

// What a read that C++ cancels resolves with (see reproduceCppReads): for
// a read(view), a zero-length view over its buffer, as C++ slices the
// read's view (a detached buffer, which the source could have caused
// through the byobRequest's view, leaves a view over an empty one); for a
// default read, a zero-length Uint8Array.
function cppCancelledView(desc: PullIntoDescriptor): ArrayBufferView {
  if (desc.readerType === 'default') return new Uint8Array(0);
  if (ArrayBufferPrototypeDetachedGet(desc.buffer)) return emptyViewLike(desc);
  restorePullIntoBuffer(desc); // cpp-compat (RB-30)
  return new desc.viewCtor(desc.buffer, desc.byteOffset, 0);
}

// Type-only exports (fully erased at runtime - the loader sees only the
// module.exports assignment below, matching the readable.ts pattern).
export type {
  StreamQueue,
  QueueCursor,
  ByteStreamCursor,
  createReadResult,
  filledView,
  pullIntoBufferCovers,
  transferPullIntoBuffer,
  unfilledView,
};

module.exports = {
  CLOSE_SENTINEL,
  cloneArrayBuffer,
  createReadResult,
  filledView,
  fractionalFillError,
  hasFractionalFill,
  pullIntoBufferCovers,
  transferPullIntoBuffer,
  unfilledView,
  StreamQueue,
  QueueCursor,
  ByteStreamCursor,
};
