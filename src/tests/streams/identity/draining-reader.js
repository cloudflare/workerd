// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// ReadableStreamDrainingReader over identity streams. The draining reader
// is the internal bulk reader the C++ bridge drives to drain
// TypeScript-implemented streams — including reading a FixedLengthStream's
// expectedLength for Content-Length derivation. It exists only under the
// TypeScript implementation: identity-ts.wd-test sets the internal-testing
// expose_draining_reader flag, which the TS bootstrap consults to install
// the global. Under the C++ implementation the analogous DrainingReader is
// C++-internal and no global exists — every test here asserts that absence
// in the C++ cell, so a leak of the internal class would be caught.

/* global ReadableStreamDrainingReader */

import { ok, strictEqual, deepStrictEqual, throws, rejects } from 'node:assert';
import { tsSpec, usingTsImpl } from 'which-impl';

// Drains the reader to EOF, returning the concatenated bytes.
async function drainToBytes(reader) {
  const parts = [];
  let total = 0;
  for (;;) {
    const { chunks, done } = await reader.read();
    for (const chunk of chunks) {
      parts.push(chunk);
      total += chunk.byteLength;
    }
    if (done) break;
  }
  const out = new Uint8Array(total);
  let offset = 0;
  for (const part of parts) {
    out.set(part, offset);
    offset += part.byteLength;
  }
  return out;
}

export const drainingReaderExposure = {
  test() {
    if (usingTsImpl) {
      strictEqual(typeof ReadableStreamDrainingReader, 'function');
    } else {
      strictEqual(typeof ReadableStreamDrainingReader, 'undefined');
    }
  },
};

export const drainingReaderExpectedLengthPassThrough = {
  async test() {
    if (!usingTsImpl) {
      strictEqual(typeof ReadableStreamDrainingReader, 'undefined');
      return;
    }
    // FixedLengthStream passes its declared total through as a bigint —
    // the Content-Length path.
    {
      const fls = new FixedLengthStream(42);
      const reader = new ReadableStreamDrainingReader(fls.readable);
      strictEqual(reader.expectedLength, 42n);
      await reader.cancel();
    }
    // Zero and the largest length, 2^53 - 1, pass through as-is.
    {
      const fls = new FixedLengthStream(0);
      const reader = new ReadableStreamDrainingReader(fls.readable);
      strictEqual(reader.expectedLength, 0n);
      await reader.cancel();
    }
    {
      const fls = new FixedLengthStream(9007199254740991n);
      const reader = new ReadableStreamDrainingReader(fls.readable);
      strictEqual(reader.expectedLength, 9007199254740991n);
      await reader.cancel();
    }
    // A plain IdentityTransformStream has no declared total (undefined →
    // chunked encoding).
    {
      const its = new IdentityTransformStream();
      const reader = new ReadableStreamDrainingReader(its.readable);
      strictEqual(reader.expectedLength, undefined);
      await reader.cancel();
    }
    // After releaseLock the pass-through reports undefined.
    {
      const fls = new FixedLengthStream(7);
      const reader = new ReadableStreamDrainingReader(fls.readable);
      strictEqual(reader.expectedLength, 7n);
      reader.releaseLock();
      strictEqual(reader.expectedLength, undefined);
      strictEqual(fls.readable.locked, false);
    }
  },
};

export const drainingReaderDrainsIdentityStream = {
  async test() {
    if (!usingTsImpl) {
      strictEqual(typeof ReadableStreamDrainingReader, 'undefined');
      return;
    }
    // Queued writes and a close settle through draining-reader consumption
    // exactly as through a default reader: the rendezvous holds across the
    // conduit. With spec_compliant_streams the first read's pull hands over
    // everything already written, one chunk per write, so a read sweeps
    // every write made before it; the close follows once the last write is
    // consumed, with the last chunks or in its own read. Without the flag a
    // pull hands over one write, as C++ reads take one write each, so each
    // read takes one.
    const its = new IdentityTransformStream();
    const writer = its.writable.getWriter();
    const enc = new TextEncoder();
    const dec = new TextDecoder();
    const pending = [
      writer.write(enc.encode('hello ')),
      writer.write(enc.encode('draining ')),
      writer.write(enc.encode('world')),
      writer.close(),
    ];
    const reader = new ReadableStreamDrainingReader(its.readable);
    strictEqual(its.readable.locked, true);
    const first = await reader.read();
    if (tsSpec) {
      deepStrictEqual(
        first.chunks.map((chunk) => dec.decode(chunk)),
        ['hello ', 'draining ', 'world']
      );
      if (!first.done) {
        const tail = await reader.read();
        strictEqual(tail.done, true);
        strictEqual(tail.chunks.length, 0);
      }
    } else {
      const reads = [first.chunks.map((chunk) => dec.decode(chunk))];
      let done = first.done;
      while (!done) {
        const next = await reader.read();
        reads.push(next.chunks.map((chunk) => dec.decode(chunk)));
        done = next.done;
      }
      deepStrictEqual(reads.slice(0, 3), [
        ['hello '],
        ['draining '],
        ['world'],
      ]);
      for (const tail of reads.slice(3)) deepStrictEqual(tail, []);
    }
    await Promise.all(pending);
  },
};

export const drainingReaderBatchesBufferedChunks = {
  async test() {
    if (!usingTsImpl) {
      strictEqual(typeof ReadableStreamDrainingReader, 'undefined');
      return;
    }
    // The defining characteristic: every synchronously available chunk is
    // drained in a SINGLE read. A tee sibling provides the backlog — after
    // the other branch consumes everything, the sibling holds all the
    // buffered copies plus the close sentinel, and one read must return
    // them all, with done reported in the same result.
    const its = new IdentityTransformStream();
    const writer = its.writable.getWriter();
    const enc = new TextEncoder();
    const dec = new TextDecoder();
    const pending = [
      writer.write(enc.encode('a')),
      writer.write(enc.encode('b')),
      writer.write(enc.encode('c')),
      writer.close(),
    ];
    const [a, b] = its.readable.tee();
    const readerA = a.getReader();
    for (;;) {
      const { done } = await readerA.read();
      if (done) break;
    }
    await Promise.all(pending);
    // Branch b now has all three chunks and EOF synchronously buffered.
    const reader = new ReadableStreamDrainingReader(b);
    const { chunks, done } = await reader.read();
    strictEqual(done, true);
    deepStrictEqual(
      chunks.map((chunk) => dec.decode(chunk)),
      ['a', 'b', 'c']
    );
  },
};

export const drainingReaderTakesTeeBranchBacklogAlone = {
  async test() {
    if (!usingTsImpl) {
      strictEqual(typeof ReadableStreamDrainingReader, 'undefined');
      return;
    }
    // With spec_compliant_streams, the first write settles only once both
    // branches have read it, so the backlog below never forms.
    if (tsSpec) return;
    // Without the flag, a read of a branch that has chunks buffered returns
    // them without pulling the source, as a kj tee branch does in C++: a
    // write made since is left for the next read.
    const its = new IdentityTransformStream();
    const writer = its.writable.getWriter();
    const enc = new TextEncoder();
    const dec = new TextDecoder();
    const [a, b] = its.readable.tee();
    const first = writer.write(enc.encode('a'));
    await a.getReader().read();
    await first;
    const second = writer.write(enc.encode('b'));
    const reader = new ReadableStreamDrainingReader(b);
    const read1 = await reader.read();
    deepStrictEqual(
      read1.chunks.map((chunk) => dec.decode(chunk)),
      ['a']
    );
    const read2 = await reader.read();
    deepStrictEqual(
      read2.chunks.map((chunk) => dec.decode(chunk)),
      ['b']
    );
    await second;
  },
};

export const drainingReaderDrainsFixedLengthStream = {
  async test() {
    if (!usingTsImpl) {
      strictEqual(typeof ReadableStreamDrainingReader, 'undefined');
      return;
    }
    const fls = new FixedLengthStream(11);
    const writer = fls.writable.getWriter();
    const pending = [
      writer.write(new TextEncoder().encode('foo bar baz')),
      writer.close(),
    ];
    const reader = new ReadableStreamDrainingReader(fls.readable);
    // The declared total is visible before (and during) the drain.
    strictEqual(reader.expectedLength, 11n);
    const bytes = await drainToBytes(reader);
    strictEqual(new TextDecoder().decode(bytes), 'foo bar baz');
    strictEqual(bytes.byteLength, 11);
    await Promise.all(pending);
  },
};

export const drainingReaderFindsShortFixedLengthClose = {
  async test() {
    if (!usingTsImpl) {
      strictEqual(typeof ReadableStreamDrainingReader, 'undefined');
      return;
    }
    // The close comes after the first read and before the second, as when
    // the bridge's pump writes out the first read's bytes before reading
    // again. The second read is the one that finds the end: it errors
    // (ledger #11: TypeError, or RangeError under spec_compliant_streams,
    // which errors the stream at the close).
    const fls = new FixedLengthStream(12);
    const writer = fls.writable.getWriter();
    const reader = new ReadableStreamDrainingReader(fls.readable);
    const written = writer.write(new TextEncoder().encode('first '));
    const { chunks } = await reader.read();
    strictEqual(
      chunks.reduce((n, chunk) => n + chunk.byteLength, 0),
      6
    );
    await written;
    await writer.close().catch(() => {});
    await rejects(reader.read(), (err) => {
      ok(err instanceof (tsSpec ? RangeError : TypeError));
      return /did not see all expected bytes/.test(err.message);
    });
  },
};

export const drainingReaderLocking = {
  async test() {
    if (!usingTsImpl) {
      strictEqual(typeof ReadableStreamDrainingReader, 'undefined');
      return;
    }
    const its = new IdentityTransformStream();
    const reader = new ReadableStreamDrainingReader(its.readable);
    // Acquisition locks the stream against every other reader kind.
    strictEqual(its.readable.locked, true);
    throws(() => new ReadableStreamDrainingReader(its.readable), TypeError);
    throws(() => its.readable.getReader(), TypeError);
    // Release restores the stream to a usable, lockable state.
    reader.releaseLock();
    strictEqual(its.readable.locked, false);
    ok(its.readable.getReader());
  },
};
