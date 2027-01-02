// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// BYOB read fundamentals on the readable side of an IdentityTransformStream.
// Unlike a standard TransformStream, the identity readable supports BYOB.
//
// These tests assume the modern BYOB semantics pinned by the
// streams_byob_reader_detaches_buffer and internal_stream_byob_return_view
// compatibility flags, which both test configs set explicitly.

import { ok, strictEqual, deepStrictEqual, rejects } from 'node:assert';
import { tsSpec } from 'which-impl';

export const supportsByobReader = {
  async test() {
    const { readable, writable } = new IdentityTransformStream();
    const writer = writable.getWriter();
    const reader = readable.getReader({ mode: 'byob' });
    const writePromise = writer.write(new Uint8Array([10, 20, 30]));
    const { value, done } = await reader.read(new Uint8Array(10));
    strictEqual(done, false);
    ok(value instanceof Uint8Array);
    strictEqual(value.byteLength, 3);
    deepStrictEqual([...value], [10, 20, 30]);
    await writePromise;
    await writer.close();
  },
};

export const partialFillAcrossReads = {
  async test() {
    // A write larger than the destination view is delivered across multiple
    // reads, and the write only resolves once fully consumed.
    const { readable, writable } = new IdentityTransformStream();
    const writer = writable.getWriter();
    const reader = readable.getReader({ mode: 'byob' });

    let writeResolved = false;
    const writePromise = writer
      .write(new Uint8Array([1, 2, 3, 4, 5]))
      .then(() => (writeResolved = true));

    const first = await reader.read(new Uint8Array(3));
    strictEqual(first.done, false);
    deepStrictEqual([...first.value], [1, 2, 3]);
    // Only 3 of 5 bytes consumed: the write must still be pending, however
    // long we wait.
    await scheduler.wait(5);
    strictEqual(writeResolved, false);

    const second = await reader.read(new Uint8Array(3));
    strictEqual(second.done, false);
    deepStrictEqual([...second.value], [4, 5]);

    await writePromise;
    strictEqual(writeResolved, true);
    await writer.close();
  },
};

// Drains `count` BYOB reads of `viewLength` directly, then checks one more
// read: awaits EOF when `expectDone` is true, or verifies it stays pending
// across a macrotask yield otherwise.
async function readAllByob(
  reader,
  viewLength,
  count,
  { expectDone = false } = {}
) {
  const reads = [];
  for (let i = 0; i < count; i++) {
    const result = await reader.read(new Uint8Array(viewLength));
    if (result.done) {
      reads.push('done');
      return reads;
    }
    reads.push([...result.value].join(''));
  }
  const tail = reader.read(new Uint8Array(viewLength));
  const result = expectDone
    ? await tail
    : await Promise.race([tail, scheduler.wait(0).then(() => 'pending')]);
  if (result === 'pending') {
    reads.push('pending');
  } else if (result.done) {
    reads.push('done');
  } else {
    reads.push([...result.value].join(''));
  }
  return reads;
}

// DIVERGENCE (ledger #22): under TypeScript with spec_compliant_streams a
// BYOB read fills its view with everything already written, across write
// boundaries. Each write settles once a read has taken its last byte. C++,
// and TypeScript without the flag, answer a read with at most one write's
// bytes.
export const byobReadSpansQueuedWrites = {
  async test() {
    const { readable, writable } = new IdentityTransformStream();
    const writer = writable.getWriter();
    const reader = readable.getReader({ mode: 'byob' });
    const settled = [false, false];
    const p1 = writer.write(new Uint8Array(10).fill(1)).then(() => {
      settled[0] = true;
    });

    const first = await reader.read(new Uint8Array(5));
    strictEqual(first.value.byteLength, 5);
    await scheduler.wait(5);
    deepStrictEqual(settled, [false, false]);

    const p2 = writer.write(new Uint8Array(10).fill(2)).then(() => {
      settled[1] = true;
    });
    await scheduler.wait(5);
    deepStrictEqual(settled, [false, false]);

    const second = await reader.read(new Uint8Array(15));
    await scheduler.wait(5);
    if (tsSpec) {
      strictEqual([...second.value].join(''), '11111' + '2'.repeat(10));
      deepStrictEqual(settled, [true, true]);
    } else {
      strictEqual([...second.value].join(''), '11111');
      deepStrictEqual(settled, [true, false]);
      const third = await reader.read(new Uint8Array(15));
      strictEqual([...third.value].join(''), '2'.repeat(10));
    }
    await Promise.all([p1, p2]);

    // A view that ends inside a queued write leaves the rest pending.
    {
      const its = new IdentityTransformStream();
      const w = its.writable.getWriter();
      w.write(new Uint8Array(10).fill(1));
      w.write(new Uint8Array(10).fill(2));
      deepStrictEqual(
        await readAllByob(its.readable.getReader({ mode: 'byob' }), 12, 2),
        tsSpec
          ? ['1'.repeat(10) + '22', '2'.repeat(8), 'pending']
          : ['1'.repeat(10), '2'.repeat(10), 'pending']
      );
    }
    await writer.close();
  },
};

// Spanning (ledger #22, TypeScript with spec_compliant_streams) continues
// past zero-length writes and invalid chunks between two writes, and
// through a FixedLengthStream; it stops at a queued close, which then ends
// the stream (parity).
export const byobReadSpanningBoundaries = {
  async test() {
    const cases = [
      {
        make: () => new IdentityTransformStream(),
        writes: (w) => [
          w.write(new Uint8Array([1, 1, 1])),
          w.write(new Uint8Array(0)),
          w.write(new Uint8Array([2, 2, 2, 2])),
        ],
        ts: ['1112222', 'pending'],
        cpp: ['111', '2222', 'pending'],
        outcomes: ['ok', 'ok', 'ok'],
      },
      {
        make: () => new IdentityTransformStream(),
        writes: (w) => [
          w.write(new Uint8Array([1, 1, 1])),
          w.write(42),
          w.write(new Uint8Array([2, 2, 2, 2])),
        ],
        ts: ['1112222', 'pending'],
        cpp: ['111', '2222', 'pending'],
        outcomes: ['ok', 'TypeError', 'ok'],
      },
      {
        make: () => new FixedLengthStream(7),
        writes: (w) => [
          w.write(new Uint8Array([1, 1, 1])),
          w.write(new Uint8Array([2, 2, 2, 2])),
          w.close(),
        ],
        ts: ['1112222', 'done'],
        cpp: ['111', '2222', 'done'],
        outcomes: ['ok', 'ok', 'ok'],
      },
      {
        make: () => new IdentityTransformStream(),
        writes: (w) => [w.write(new Uint8Array([1, 1, 1])), w.close()],
        ts: ['111', 'done'],
        cpp: ['111', 'done'],
        outcomes: ['ok', 'ok'],
      },
    ];
    for (const { make, writes, ts, cpp, outcomes } of cases) {
      const stream = make();
      const settled = writes(stream.writable.getWriter()).map((p) =>
        p.then(
          () => 'ok',
          (e) => e.name
        )
      );
      const expected = tsSpec ? ts : cpp;
      const reads = await readAllByob(
        stream.readable.getReader({ mode: 'byob' }),
        10,
        expected.length - 1,
        { expectDone: expected.at(-1) === 'done' }
      );
      deepStrictEqual(reads, expected);
      deepStrictEqual(await Promise.all(settled), outcomes);
    }
  },
};

export const byobViewLyingAboutLength = {
  async test() {
    // The destination view's own properties must not be trusted: the fill
    // must be bounded by the view's REAL extent (from the internal slots),
    // so a shadowing byteLength getter can neither under-fill the view nor
    // — the dangerous direction — cause a write past its end. Sentinel
    // bytes around the view's real region make an out-of-bounds write
    // visible.
    for (const lie of [1, 10_000]) {
      const { readable, writable } = new IdentityTransformStream();
      const writer = writable.getWriter();
      const reader = readable.getReader({ mode: 'byob' });
      const writePromise = writer.write(new Uint8Array([1, 2, 3, 4, 5]));

      const backing = new ArrayBuffer(8);
      new Uint8Array(backing).fill(0xee);
      const view = new Uint8Array(backing, 4, 3);
      Object.defineProperty(view, 'byteLength', {
        get() {
          return lie;
        },
      });

      const { value, done } = await reader.read(view);
      strictEqual(done, false, `byteLength lie ${lie}: read was done`);
      strictEqual(value.byteOffset, 4, `byteLength lie ${lie}: wrong offset`);
      strictEqual(value.byteLength, 3, `byteLength lie ${lie}: wrong fill`);
      deepStrictEqual([...value], [1, 2, 3]);
      // The rest of the (transferred) backing buffer must be untouched;
      // the sentinel beyond the view's real end is the overwrite guard.
      const full = new Uint8Array(value.buffer);
      deepStrictEqual(
        [...full],
        [0xee, 0xee, 0xee, 0xee, 1, 2, 3, 0xee],
        `byteLength lie ${lie}: bytes outside the view were touched`
      );

      // The unread remainder is delivered to the next (honest) read, and
      // only then does the write complete.
      const rest = await reader.read(new Uint8Array(4));
      deepStrictEqual([...rest.value], [4, 5]);
      await writePromise;
      await writer.close();
    }
  },
};

export const byobViewLyingAfterEnqueue = {
  async test() {
    // Once a view has been enqueued as the pending BYOB request (its buffer
    // transferred per streams_byob_reader_detaches_buffer), the
    // implementation must never consult the view object again: the extent
    // was captured at enqueue. Throwing getters installed after the read()
    // call catch any later user-visible metadata access on the fill or
    // fulfillment path.
    const { readable, writable } = new IdentityTransformStream();
    const writer = writable.getWriter();
    const reader = readable.getReader({ mode: 'byob' });

    const backing = new ArrayBuffer(8);
    new Uint8Array(backing).fill(0xee);
    const view = new Uint8Array(backing, 4, 3);

    // Park the read first: the view is now the pending BYOB request.
    const readPromise = reader.read(view);

    const boom = () => {
      throw new Error('should not be called');
    };
    Object.defineProperty(view, 'byteLength', { get: boom });
    Object.defineProperty(view, 'byteOffset', { get: boom });
    Object.defineProperty(view, 'buffer', { get: boom });
    Object.defineProperty(view, 'constructor', { get: boom });
    Object.defineProperty(backing, 'byteLength', { get: boom });

    // Only now deliver the data that fulfills the parked request.
    const writePromise = writer.write(new Uint8Array([1, 2, 3, 4, 5]));

    const { value, done } = await readPromise;
    strictEqual(done, false);
    strictEqual(value.byteOffset, 4);
    strictEqual(value.byteLength, 3);
    deepStrictEqual([...value], [1, 2, 3]);
    // Sentinels around the view's real region are untouched.
    const full = new Uint8Array(value.buffer);
    deepStrictEqual([...full], [0xee, 0xee, 0xee, 0xee, 1, 2, 3, 0xee]);

    // The unread remainder and write completion are unaffected.
    const rest = await reader.read(new Uint8Array(4));
    deepStrictEqual([...rest.value], [4, 5]);
    await writePromise;
    await writer.close();
  },
};

export const eofReturnsZeroLengthView = {
  async test() {
    // After close, a BYOB read resolves done with a zero-length view whose
    // buffer is the (transferred) buffer that was passed in, preserving its
    // byteLength so callers can reuse it — and it does so on every
    // subsequent EOF read, not just the first.
    const { readable, writable } = new IdentityTransformStream();
    const writer = writable.getWriter();
    await writer.close();
    const reader = readable.getReader({ mode: 'byob' });
    for (let i = 0; i < 2; i++) {
      const result = await reader.read(new Uint8Array(10));
      strictEqual(result.done, true);
      ok(result.value instanceof Uint8Array);
      strictEqual(result.value.byteLength, 0);
      strictEqual(result.value.buffer.byteLength, 10);
    }
  },
};

export const byobReadCallValidation = {
  async test() {
    // read() on a BYOB reader validates its argument: a zero-length view,
    // a bare ArrayBuffer, and a missing argument all reject with TypeError
    // in both implementations (message wording differs).
    const its = new IdentityTransformStream();
    const reader = its.readable.getReader({ mode: 'byob' });
    await rejects(async () => reader.read(new Uint8Array(0)), TypeError);
    await rejects(async () => reader.read(new ArrayBuffer(32)), TypeError);
    await rejects(async () => reader.read(), TypeError);
  },
};

export const byobInputBufferDetachedOnRead = {
  async test() {
    // Under streams_byob_reader_detaches_buffer, read(view) detaches the
    // caller's buffer: after the read completes, the input view and its
    // buffer report zero length and the result is a view over a different
    // (transferred) buffer. Reusing the detached view rejects, as do
    // destinations whose buffers cannot be detached at all (WebAssembly
    // shared memory, SharedArrayBuffer) — both reject TypeError, though the
    // TypeScript message is the incidental primordial-getter brand error.
    const its = new IdentityTransformStream();
    const writer = its.writable.getWriter();
    const reader = its.readable.getReader({ mode: 'byob' });
    const view = new Uint8Array(10);
    const originalBuffer = view.buffer;
    const [, result] = await Promise.all([
      writer.write(new Uint8Array(10)),
      reader.read(view),
    ]);
    strictEqual(view.byteLength, 0);
    strictEqual(view.buffer.byteLength, 0);
    ok(result.value.buffer instanceof ArrayBuffer);
    ok(result.value.buffer !== originalBuffer);

    await rejects(async () => reader.read(view), TypeError);

    const memory = new WebAssembly.Memory({
      initial: 1,
      maximum: 1,
      shared: true,
    });
    await rejects(
      async () => reader.read(new Uint8Array(memory.buffer)),
      TypeError
    );
    await rejects(
      async () => reader.read(new Uint8Array(new SharedArrayBuffer(10))),
      TypeError
    );
  },
};
