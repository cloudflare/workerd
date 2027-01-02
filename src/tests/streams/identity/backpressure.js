// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Writer-side backpressure signaling: desiredSize and ready. Identity
// streams count backpressure in BYTES (not chunks), including bytes still in
// flight, and recover as reads consume them. A string counts its UTF-8
// bytes.

import { strictEqual, notStrictEqual, deepStrictEqual } from 'node:assert';
import { tsSpec } from 'which-impl';

export const queuedWritesAndCloseBufferUntilRead = {
  async test() {
    // Multiple writes and a close may all be queued before any read: the
    // chunks buffer inside the stream, in order. Only the promise
    // settlement waits for consumption. The highWaterMark budget is
    // advisory, not enforced: writes beyond it are still accepted, with
    // desiredSize going negative to report the deficit.
    const { readable, writable } = new IdentityTransformStream({
      highWaterMark: 2,
    });
    const writer = writable.getWriter();
    const enc = new TextEncoder();
    const pending = [
      writer.write(enc.encode('a')),
      writer.write(enc.encode('b')),
      writer.write(enc.encode('c')),
      writer.close(),
    ];
    // 3 bytes buffered against a budget of 2.
    strictEqual(writer.desiredSize, -1);
    // Nothing settles before reads: yield through the event loop and check.
    let settled = 0;
    for (const p of pending) {
      p.then(() => settled++);
    }
    await scheduler.wait(0);
    strictEqual(settled, 0);
    // Reads drain the buffered chunks in order, then see EOF; only then do
    // the writes and the close settle.
    const reader = readable.getReader();
    const dec = new TextDecoder();
    for (const expected of ['a', 'b', 'c']) {
      const { value, done } = await reader.read();
      strictEqual(done, false);
      strictEqual(dec.decode(value), expected);
    }
    strictEqual((await reader.read()).done, true);
    await Promise.all(pending);
    strictEqual(settled, 4);
  },
};

export const defaultHighWaterMarkIsOne = {
  test() {
    const its = new IdentityTransformStream();
    strictEqual(its.writable.getWriter().desiredSize, 1);
    const fls = new FixedLengthStream(10);
    strictEqual(fls.writable.getWriter().desiredSize, 1);
  },
};

export const defaultHighWaterMarkAccounting = {
  async test() {
    // Without an explicit highWaterMark the implementations account
    // differently (ledger #17):
    // - C++, and TypeScript without spec_compliant_streams, install no
    //   accounting at all: desiredSize stays 1 no matter how many writes
    //   are buffered, and ready is never replaced.
    // - TypeScript with the flag counts one unit per buffered chunk
    //   against the default highWaterMark of 1, so desiredSize dips
    //   negative and ready is replaced until reads drain the queue.
    // Both converge again once everything is consumed.
    const its = new IdentityTransformStream();
    const writer = its.writable.getWriter();
    const reader = its.readable.getReader();
    strictEqual(writer.desiredSize, 1);
    const firstReady = writer.ready;
    await writer.ready;
    const w1 = writer.write(new Uint8Array(1));
    strictEqual(writer.desiredSize, tsSpec ? 0 : 1);
    const w2 = writer.write(new Uint8Array(9));
    strictEqual(writer.desiredSize, tsSpec ? -1 : 1);
    if (tsSpec) {
      notStrictEqual(firstReady, writer.ready);
    } else {
      strictEqual(firstReady, writer.ready);
    }
    await reader.read();
    await w1;
    strictEqual(writer.desiredSize, tsSpec ? 0 : 1);
    await reader.read();
    await w2;
    strictEqual(writer.desiredSize, 1);
    await writer.ready;
    await writer.close();
  },
};

export const explicitHighWaterMarkIsInitialDesiredSize = {
  test() {
    const { writable } = new IdentityTransformStream({ highWaterMark: 10 });
    strictEqual(writable.getWriter().desiredSize, 10);

    // A negative-zero highWaterMark is normalized to +0 in both
    // implementations (C++ via uint64 coercion, TypeScript explicitly), so
    // it cannot surface as a negative-zero desiredSize. strictEqual is
    // SameValue and would catch a leaked -0.
    strictEqual(
      new IdentityTransformStream({ highWaterMark: -0 }).writable.getWriter()
        .desiredSize,
      0
    );
    strictEqual(
      new FixedLengthStream(5, { highWaterMark: -0 }).writable.getWriter()
        .desiredSize,
      0
    );
  },
};

export const desiredSizeTracksBytes = {
  async test() {
    const { readable, writable } = new IdentityTransformStream({
      highWaterMark: 20,
    });
    const writer = writable.getWriter();
    const reader = readable.getReader();

    strictEqual(writer.desiredSize, 20);

    // Writes stay counted in desiredSize until fully consumed.
    const w1 = writer.write(new Uint8Array(5));
    strictEqual(writer.desiredSize, 15);
    const w2 = writer.write(new Uint8Array(5));
    strictEqual(writer.desiredSize, 10);
    const w3 = writer.write(new Uint8Array(7));
    strictEqual(writer.desiredSize, 3);

    // Drain: as reads consume writes, desiredSize recovers. A write read
    // before the writable reaches it settles when its turn comes.
    await reader.read();
    await reader.read();
    await reader.read();
    await Promise.all([w1, w2, w3]);
    strictEqual(writer.desiredSize, 20);

    await writer.close();
  },
};

// A write's bytes stay counted until reads consume all of them: a BYOB read
// that takes part of the write leaves the write pending and desiredSize
// where the write put it; the read that takes the rest settles the write
// and restores the budget (parity).
export const partialByobReadKeepsWriteCounted = {
  async test() {
    const { readable, writable } = new IdentityTransformStream({
      highWaterMark: 10,
    });
    const writer = writable.getWriter();
    const reader = readable.getReader({ mode: 'byob' });
    let settled = false;
    const write = writer.write(new Uint8Array(10)).then(() => {
      settled = true;
    });

    const first = await reader.read(new Uint8Array(3));
    strictEqual(first.value.byteLength, 3);
    await scheduler.wait(5);
    strictEqual(settled, false);
    strictEqual(writer.desiredSize, 0);

    const rest = await reader.read(new Uint8Array(20));
    strictEqual(rest.value.byteLength, 7);
    await write;
    strictEqual(writer.desiredSize, 10);
    await writer.close();
  },
};

// A string counts the UTF-8 bytes written for it: 2-, 3- and 4-byte
// sequences, and 3 for each lone surrogate (written as U+FFFD), on an
// IdentityTransformStream and a FixedLengthStream alike (parity). The
// accounting reverses fully once the chunk is read and the write has
// settled.
export const stringWriteDesiredSizeAccounting = {
  async test() {
    const strings = [
      'hello',
      'h\u00e9llo',
      '\u20acuro',
      'a\u{1f600}b',
      'a\ud800b',
      '\udc00',
    ];
    for (const str of strings) {
      const bytes = new TextEncoder().encode(str);
      const { readable, writable } = new IdentityTransformStream({
        highWaterMark: 100,
      });
      const writer = writable.getWriter();
      const reader = readable.getReader();
      const w = writer.write(str);
      strictEqual(writer.desiredSize, 100 - bytes.byteLength, str);
      deepStrictEqual((await reader.read()).value, bytes, str);
      await w;
      strictEqual(writer.desiredSize, 100, str);
      await writer.close();
    }

    // Backpressure only once the bytes reach the high-water mark: 6 of 16.
    const its = new IdentityTransformStream({ highWaterMark: 16 });
    const itsWriter = its.writable.getWriter();
    itsWriter.write('abcdef');
    strictEqual(itsWriter.desiredSize, 10);

    // A FixedLengthStream caps its high-water mark at its length: 5 bytes
    // of 5.
    const fls = new FixedLengthStream(5, { highWaterMark: 100 });
    const flsWriter = fls.writable.getWriter();
    flsWriter.write('h\u00e9ll');
    strictEqual(flsWriter.desiredSize, 0);
  },
};

export const readyReflectsBackpressure = {
  async test() {
    const its = new IdentityTransformStream({ highWaterMark: 10 });
    const writer = its.writable.getWriter();
    const reader = its.readable.getReader();

    strictEqual(writer.desiredSize, 10);

    // Wait for writer.ready so the stream is fully started.
    const firstReady = writer.ready;
    await writer.ready;

    const w1 = writer.write(new Uint8Array(1));
    strictEqual(writer.desiredSize, 9);

    // Fill the remaining budget completely.
    const w2 = writer.write(new Uint8Array(9));
    strictEqual(writer.desiredSize, 0);

    // Backpressure is on: the ready promise must have been replaced.
    notStrictEqual(firstReady, writer.ready);

    async function waitForReady() {
      strictEqual(writer.desiredSize, 0);
      await writer.ready;
      // Ready fired after the first (1-byte) chunk was consumed.
      strictEqual(writer.desiredSize, 1);
    }

    await Promise.all([waitForReady(), reader.read()]);

    // Drain the remaining 9 bytes.
    await reader.read();
    await Promise.all([w1, w2]);
    strictEqual(writer.desiredSize, 10);

    await writer.close();
  },
};
