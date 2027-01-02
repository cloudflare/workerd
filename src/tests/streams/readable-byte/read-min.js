// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// The read-minimum machinery: the standard read(view, {min}) option and
// the workerd readAtLeast(min, view) extension (implemented by BOTH
// sides). Close-below-min follows the C++ tail contract (diverging
// from the spec, which leaves the read pending until respond(0)): the
// below-min bytes are delivered done=false and a subsequent read
// resolves done with an empty view. The WPT read-min.any suite stays disabled on the C++
// side for its own hangs; the TypeScript side runs it.

import { strictEqual, deepStrictEqual, ok, throws, rejects } from 'node:assert';
import { tsSpec } from 'which-impl';

const enc = new TextEncoder();

function byteStream(source = {}) {
  let controller;
  const rs = new ReadableStream({
    type: 'bytes',
    start(c) {
      controller = c;
    },
    ...source,
  });
  return { rs, controller: () => controller };
}

// read(view, {min}) stays pending until min bytes accumulate across
// enqueues, then fulfills with everything available (parity; migrated
// byobMin shape from streams-test.js).
export const byobMin = {
  async test() {
    const { rs, controller } = byteStream();
    async function handleRead() {
      const reader = rs.getReader({ mode: 'byob' });
      const result = await reader.read(new Uint8Array(10), { min: 10 });
      strictEqual(result.done, false);
      strictEqual(result.value.byteLength, 10);
    }
    async function handlePush() {
      for (let n = 0; n < 10; n++) {
        controller().enqueue(new Uint8Array(1));
        await scheduler.wait(10);
      }
    }
    const results = await Promise.allSettled([handleRead(), handlePush()]);
    strictEqual(results[0].status, 'fulfilled');
    strictEqual(results[1].status, 'fulfilled');
  },
};

// Below-min bytes leave the read pending; it fulfills as soon as the
// enqueue that crosses min lands, delivering ALL buffered bytes
// (parity).
export const readMinStagedFulfillment = {
  async test() {
    const { rs, controller } = byteStream();
    const reader = rs.getReader({ mode: 'byob' });
    const read = reader.read(new Uint8Array(10), { min: 3 });
    await scheduler.wait(5);
    controller().enqueue(new Uint8Array([1, 2]));
    await scheduler.wait(5);
    const early = await Promise.race([
      read.then(() => 'settled'),
      scheduler.wait(50).then(() => 'pending'),
    ]);
    strictEqual(early, 'pending');
    controller().enqueue(new Uint8Array([3, 4]));
    const { value, done } = await read;
    strictEqual(done, false);
    strictEqual(value.byteLength, 4);
    strictEqual(value[3], 4);
  },
};

// min validation: zero rejects TypeError on both sides; min larger than
// the view rejects TypeError under C++ but RangeError under TypeScript
// (messages pinned).
export const readMinValidation = {
  async test() {
    const { rs } = byteStream();
    const reader = rs.getReader({ mode: 'byob' });
    await rejects(reader.read(new Uint8Array(4), { min: 0 }), {
      name: 'TypeError',
      message: tsSpec
        ? 'options.min must be greater than 0'
        : 'Requested invalid minimum number of bytes to read (0).',
    });
    reader.releaseLock();
    const reader2 = rs.getReader({ mode: 'byob' });
    await rejects(reader2.read(new Uint8Array(4), { min: 5 }), {
      name: tsSpec ? 'RangeError' : 'TypeError',
      message: tsSpec
        ? 'options.min must not exceed the length of the view'
        : 'Minimum bytes to read (5) exceeds size of buffer (4).',
    });
    reader2.releaseLock();
    const reader3 = rs.getReader({ mode: 'byob' });
    await rejects(reader3.readAtLeast(0, new Uint8Array(4)), {
      name: 'TypeError',
    });
    reader3.releaseLock();
  },
};

// read(view, options) converts its options as a WebIDL dictionary
// (parity): null means no options (min 1), a function's members are read
// (here a min of 0, rejected as in readMinValidation), and every other
// primitive rejects with TypeError, with jsg's text except under
// TypeScript with spec_compliant_streams.
export const byobReadOptionsShapes = {
  async test() {
    const { rs, controller } = byteStream();
    const reader = rs.getReader({ mode: 'byob' });
    const read = reader.read(new Uint8Array(4), null);
    controller().enqueue(new Uint8Array([1, 2]));
    const { value, done } = await read;
    strictEqual(done, false);
    deepStrictEqual([...value], [1, 2]);
    await rejects(
      reader.read(
        new Uint8Array(4),
        Object.assign(function options() {}, { min: 0 })
      ),
      {
        name: 'TypeError',
        message: tsSpec
          ? 'options.min must be greater than 0'
          : 'Requested invalid minimum number of bytes to read (0).',
      }
    );
    for (const options of [5, 'x', true, 1n, Symbol('s')]) {
      await rejects(reader.read(new Uint8Array(4), options), {
        name: 'TypeError',
        message: tsSpec
          ? 'options must be an object'
          : "Failed to execute 'read' on 'ReadableStreamBYOBReader': " +
            "parameter 2 is not of type 'ReadableStreamBYOBReaderReadOptions'.",
      });
    }
  },
};

// close() while a min-read holds SOME bytes (2 of 3): the read fulfills
// with the partial bytes, done=false, and a subsequent read resolves
// done with an empty view — the readAtLeast tail contract, parity on
// both implementations. The spec differs: 2 of 3 in a Uint8Array is
// element-aligned, so close() succeeds and the read stays PENDING until
// the source's respond(0) commits { done: true, value: the 2 bytes }
// (RespondInClosedState). Only a fractional fill makes close() throw
// (ledger #7). TypeScript settles the parked read one microtask after
// close(), leaving the descriptor available for that later response.
//
// The shape is shared with closedOrderAtEndOfData: a min-3 read parks, 2
// bytes arrive, then close(). `observe` runs before close() so callers can
// attach reactions to the reader and the read before either settles.
async function closeBelowMinShape(observe = () => {}) {
  const { rs, controller } = byteStream();
  const reader = rs.getReader({ mode: 'byob' });
  const read = reader.read(new Uint8Array(10), { min: 3 });
  observe(reader, read);
  await scheduler.wait(5);
  controller().enqueue(new Uint8Array([1, 2]));
  await scheduler.wait(5);
  controller().close();
  return { reader, read };
}

export const closeBelowMin = {
  async test() {
    const { reader, read } = await closeBelowMinShape();
    strictEqual(await reader.closed, undefined);
    const { value, done } = await read;
    strictEqual(done, false);
    strictEqual(value.byteLength, 2);
    strictEqual(value[0], 1);
    strictEqual(value[1], 2);
    const tail = await reader.read(new Uint8Array(4));
    strictEqual(tail.done, true);
    ok(tail.value instanceof Uint8Array);
    strictEqual(tail.value.byteLength, 0);
  },
};

// DIVERGENCE (ledger #27): where closed settles relative to the
// closeBelowMin tail read. C++ fulfills the read first, as TypeScript does
// without spec_compliant_streams; with the flag, TypeScript resolves
// closed first, matching the order the spec gives a read that drains the
// last queued bytes after close() (HandleQueueDrain closes the stream
// before the read commits). That drain case is parity and is asserted
// first.
export const closedOrderAtEndOfData = {
  async test() {
    const drained = [];
    {
      const { rs, controller } = byteStream();
      controller().enqueue(new Uint8Array([1, 2]));
      controller().close();
      const reader = rs.getReader({ mode: 'byob' });
      const closed = reader.closed.then(() => drained.push('closed'));
      const read = reader
        .read(new Uint8Array(10))
        .then((r) => drained.push(`read:${r.value.byteLength}`));
      await Promise.all([closed, read]);
    }
    strictEqual(drained.join(), 'closed,read:2');

    const tail = [];
    let observed;
    await closeBelowMinShape((reader, read) => {
      observed = [
        reader.closed.then(() => tail.push('closed')),
        read.then((r) => tail.push(`read:${r.value.byteLength}`)),
      ];
    });
    await Promise.all(observed);
    strictEqual(tail.join(), tsSpec ? 'closed,read:2' : 'read:2,closed');
  },
};

// DIVERGENCE (ledger #38): where closed settles relative to a readAtLeast()
// that gets fewer bytes than its minimum at a native body's end. C++
// fulfills the read and leaves closed pending until the next read, which
// closes the stream, as TypeScript does without spec_compliant_streams;
// with the flag, TypeScript closes the stream, then fulfills the read, as
// at a JS byte source's close() below min (#27). At a zero-byte end
// both resolve closed first, for read() and read(view) alike, and the
// read(view) gets its buffer back in an empty view; that parity is
// asserted first.
export const closedOrderAtNativeEndOfData = {
  async test() {
    for (const mode of [undefined, 'byob']) {
      const reader = new Response('abc').body.getReader(
        mode ? { mode } : undefined
      );
      const read = () =>
        mode ? reader.read(new Uint8Array(8)) : reader.read();
      strictEqual((await read()).value.byteLength, 3);
      const log = [];
      await Promise.all([
        reader.closed.then(() => log.push('closed')),
        read().then((r) => {
          ok(r.done);
          if (mode) {
            ok(r.value instanceof Uint8Array);
            strictEqual(r.value.byteLength, 0);
            strictEqual(r.value.buffer.byteLength, 8);
          } else {
            strictEqual(r.value, undefined);
          }
          log.push('end');
        }),
      ]);
      strictEqual(log.join(), 'closed,end', `mode ${mode}`);
    }

    const reader = new Response('abc').body.getReader({ mode: 'byob' });
    const log = [];
    reader.closed.then(() => log.push('closed'));
    const partial = await reader.readAtLeast(4, new Uint8Array(8)).then((r) => {
      log.push('partial');
      return r;
    });
    strictEqual(partial.done, false);
    strictEqual(partial.value.byteLength, 3);
    await scheduler.wait(5);
    strictEqual(log.join(), tsSpec ? 'closed,partial' : 'partial');
    const next = await reader.read(new Uint8Array(8)).then((r) => {
      log.push('next');
      return r;
    });
    strictEqual(next.done, true);
    strictEqual(
      log.join(),
      tsSpec ? 'closed,partial,next' : 'partial,closed,next'
    );
  },
};

// A native body teed once a readAtLeast() short of its minimum has ended
// it and its reader is released: both branches read the end (parity).
// Without spec_compliant_streams the tee closes the stream that the short
// read left open (ledger #38).
export const teeAfterShortNativeReadAtLeast = {
  async test() {
    const body = new Response('abc').body;
    const reader = body.getReader({ mode: 'byob' });
    const partial = await reader.readAtLeast(4, new Uint8Array(8));
    strictEqual(partial.done, false);
    strictEqual(partial.value.byteLength, 3);
    reader.releaseLock();
    for (const branch of body.tee()) {
      strictEqual((await branch.getReader().read()).done, true);
    }
  },
};

// A read whose min is met fulfills immediately without waiting for the
// view to fill; close() afterwards succeeds (parity).
export const minMetThenClose = {
  async test() {
    const { rs, controller } = byteStream();
    const reader = rs.getReader({ mode: 'byob' });
    const read = reader.read(new Uint8Array(10), { min: 2 });
    await scheduler.wait(5);
    controller().enqueue(new Uint8Array([1, 2]));
    const { value, done } = await read;
    strictEqual(done, false);
    strictEqual(value.byteLength, 2);
    controller().close();
  },
};

// A default reader ignores a {min}-shaped argument (parity), and its
// readAtLeast() throws TypeError (migrated from streams-test.js).
export const readAtLeastDefaultReaderThrows = {
  async test() {
    const rs = new ReadableStream({
      type: 'bytes',
      pull(c) {
        c.enqueue(enc.encode('hello'));
        c.close();
      },
    });
    const reader = rs.getReader();
    throws(() => reader.readAtLeast(1), TypeError);
    const first = await reader.read({ min: 3 });
    strictEqual(first.done, false);
    strictEqual(first.value.byteLength, 5);
    reader.releaseLock();
    // Consume the rest to clean up.
    for await (const _ of rs) {
      // intentionally empty
    }
  },
};

// BYOB reader constraint validation against a native (Response) body
// (migrated from streams-test.js).
export const byobReaderConstraints = {
  async test() {
    const response = new Response('foo bar');
    const reader = response.body.getReader({ mode: 'byob' });
    reader.read(new Uint8Array(32)).catch(() => {});
    // Cannot BYOB with a zero-length buffer.
    await rejects(async () => reader.read(new Uint8Array(0)), TypeError);
    // Cannot BYOB an ArrayBuffer, only an ArrayBufferView.
    await rejects(async () => reader.read(new ArrayBuffer(32)), TypeError);
    // Cannot use a BYOB reader as a non-BYOB reader.
    await rejects(async () => reader.read(), TypeError);
  },
};

// readAtLeast() across a real fetch response (the SELF /chunked-gated
// + /chunked-next endpoints; migrated from streams-test.js): waits
// across chunk boundaries, returns early at stream end, and resolves
// done with an empty view (the pinned internal_stream_byob_return_view
// behavior).
export const readAtLeastByobReader = {
  async test(ctrl, env) {
    const response = await env.SELF.fetch('http://test/chunked-gated');
    const reader = response.body.getReader({ mode: 'byob' });
    // Server chunks: foo, bar, b, a, z (+ close), one per /chunked-next.
    const firstRead = reader.readAtLeast(4, new Uint8Array(20));
    await env.SELF.fetch('http://test/chunked-next');
    await env.SELF.fetch('http://test/chunked-next');
    let result = await firstRead;
    let value = new TextDecoder().decode(result.value);
    strictEqual(result.done, false);
    strictEqual(value, 'foobar');
    const secondRead = reader.read(new Uint8Array(20));
    await env.SELF.fetch('http://test/chunked-next');
    result = await secondRead;
    value = new TextDecoder().decode(result.value);
    strictEqual(value, 'b');
    strictEqual(result.done, false);
    const thirdRead = reader.readAtLeast(4, new Uint8Array(20));
    await env.SELF.fetch('http://test/chunked-next');
    await env.SELF.fetch('http://test/chunked-next');
    result = await thirdRead;
    value = new TextDecoder().decode(result.value);
    strictEqual(value, 'az');
    // End-of-stream tail shape (the tail contract, parity): the
    // below-min tail is delivered done=false; one more read resolves
    // done with an empty view (the pinned internal_stream_byob_return_view
    // behavior).
    strictEqual(result.done, false);
    result = await reader.readAtLeast(4, new Uint8Array(20));
    strictEqual(result.done, true);
    ok(result.value instanceof Uint8Array);
    strictEqual(result.value.byteLength, 0);
  },
};

// (no divergence) A fractional byte count truncates, as [EnforceRange] does:
// read()'s min, readAtLeast()'s, and byobRequest.respond()'s. A non-finite
// one is a TypeError.
export const fractionalByteCounts = {
  async test() {
    const { rs, controller } = byteStream();
    const reader = rs.getReader({ mode: 'byob' });
    controller().enqueue(new Uint8Array(1));
    const first = await reader.read(new Uint8Array(4), { min: 1.5 });
    strictEqual(first.value.byteLength, 1);
    controller().enqueue(new Uint8Array(1));
    const second = await reader.readAtLeast(1.5, new Uint8Array(4));
    strictEqual(second.value.byteLength, 1);
    const third = reader.read(new Uint8Array(4));
    throws(() => controller().byobRequest.respond(Infinity), TypeError);
    controller().byobRequest.respond(2.9);
    strictEqual((await third).value.byteLength, 2);
    await rejects(reader.read(new Uint8Array(4), { min: NaN }), TypeError);
  },
};
