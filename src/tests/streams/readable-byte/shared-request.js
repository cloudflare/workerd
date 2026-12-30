// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// The byobRequest that belongs to no single read (ledgers #5 and #47): a
// source that sets autoAllocateChunkSize finds one whenever a read pulls it,
// under tee() too, and need not check for null. What each delivery and each
// end of the stream does to such a request while the source holds it.

import { deepStrictEqual, strictEqual, throws } from 'node:assert';
import { env } from 'cloudflare:workers';
import { tsSpec, usingTsImpl } from 'which-impl';
import { drainBytes } from 'helpers';

const TOTAL = 24;
const EXPECTED = Array.from({ length: TOTAL }, (_, i) => i + 1);

// A source of the bytes 1 to TOTAL, at most three to a pull, that answers
// every pull through its byobRequest without checking for null.
export function unguardedSource({ async = false, newView = false } = {}) {
  let sent = 0;
  return new ReadableStream({
    type: 'bytes',
    autoAllocateChunkSize: 8,
    async pull(c) {
      if (async) await Promise.resolve();
      const request = c.byobRequest;
      const { view } = request;
      if (sent === TOTAL) {
        c.close();
        request.respond(0);
        return;
      }
      const n = Math.min(3, view.byteLength, TOTAL - sent);
      for (let i = 0; i < n; i++) view[i] = ++sent;
      if (newView) request.respondWithNewView(view.subarray(0, n));
      else request.respond(n);
    },
  });
}

// Reads a stream to its end, `size` bytes at a time through a BYOB reader, or
// through a default reader without a size.
async function readAll(stream, size, min) {
  if (size === undefined) return [...(await drainBytes(stream))];
  const reader = stream.getReader({ mode: 'byob' });
  const bytes = [];
  for (;;) {
    const { value, done } =
      min === undefined
        ? await reader.read(new Uint8Array(size))
        : await reader.readAtLeast(min, new Uint8Array(size));
    bytes.push(...(value ?? []));
    if (done) return bytes;
  }
}

// Whatever reads the branches, each gets every byte once and in order.
export const unguardedSourceServesEveryReader = {
  async test() {
    const readers = [[undefined], [2], [16], [5, 4], [16, 10]];
    for (const options of [{}, { async: true }, { newView: true }]) {
      for (const a of readers) {
        deepStrictEqual(
          await readAll(unguardedSource(options), ...a),
          EXPECTED
        );
        for (const b of readers) {
          const [one, two] = unguardedSource(options).tee();
          const results = await Promise.all([
            readAll(one, ...a),
            readAll(two, ...b),
          ]);
          deepStrictEqual(results, [EXPECTED, EXPECTED], `${a} and ${b}`);
        }
      }
    }
  },
};

export const unguardedSourceServesNestedTees = {
  async test() {
    const [a, rest] = unguardedSource().tee();
    const [b, c] = rest.tee();
    deepStrictEqual(
      await Promise.all([readAll(a, 5, 4), readAll(b), readAll(c, 2)]),
      [EXPECTED, EXPECTED, EXPECTED]
    );
    // One branch after the other: the second drains what the first left.
    const [d, e] = unguardedSource().tee();
    deepStrictEqual(await readAll(d), EXPECTED);
    deepStrictEqual(await readAll(e, 5), EXPECTED);
  },
};

// As a body, consumed directly and through clone().
export const unguardedSourceServesBodies = {
  async test() {
    const bytesOf = async (response) => [
      ...new Uint8Array(await response.arrayBuffer()),
    ];
    deepStrictEqual(await bytesOf(new Response(unguardedSource())), EXPECTED);
    const response = new Response(unguardedSource());
    const clone = response.clone();
    deepStrictEqual(await Promise.all([bytesOf(response), bytesOf(clone)]), [
      EXPECTED,
      EXPECTED,
    ]);
    // Sent over a connection. C++'s pump first pulls with no read waiting,
    // when there is no byobRequest (ledger #6), as TypeScript's does
    // without spec_compliant_streams, so this source fails there. The
    // /pump-request body says whether its pull() found one.
    const probe = await env.SELF.fetch('http://test/pump-request');
    strictEqual(await probe.text(), tsSpec ? 'request' : 'null');
    if (tsSpec) {
      deepStrictEqual(
        await bytesOf(await env.SELF.fetch('http://test/unguarded')),
        EXPECTED
      );
    }
  },
};

// A pull that only fills the queue, with no read waiting, has no request
// (parity, spec), teed or not.
export const requestWithNoReadWaiting = {
  async test() {
    for (const teed of [false, true]) {
      const seen = [];
      const pulled = Promise.withResolvers();
      const rs = new ReadableStream(
        {
          type: 'bytes',
          autoAllocateChunkSize: 8,
          start(c) {
            seen.push(c.byobRequest);
          },
          pull(c) {
            seen.push(c.byobRequest);
            c.enqueue(new Uint8Array([1, 2]));
            seen.push(c.byobRequest);
            pulled.resolve();
          },
        },
        { highWaterMark: 2 }
      );
      const branches = teed ? rs.tee() : [rs];
      await pulled.promise;
      deepStrictEqual(seen, [null, null, null]);
      for (const branch of branches) {
        deepStrictEqual([...(await branch.getReader().read()).value], [1, 2]);
      }
    }
  },
};

// DIVERGENCE (ledger #47): a source that first looks after the read that
// pulled it has gone still finds a request with spec_compliant_streams, as in
// the spec, where the tee's own read of the source is still pending. C++ has
// none.
export const requestFirstTakenAfterReadLeft = {
  async test() {
    for (const leave of ['cancel', 'release']) {
      let controller;
      const pulled = Promise.withResolvers();
      const [a, b] = new ReadableStream({
        type: 'bytes',
        autoAllocateChunkSize: 8,
        start(c) {
          controller = c;
        },
        pull() {
          pulled.resolve();
        },
      }).tee();
      const reader = a.getReader();
      const read = reader.read().catch(() => 'released');
      await pulled.promise;
      let cancelled;
      if (leave === 'cancel') cancelled = reader.cancel();
      else reader.releaseLock();
      await read;
      const request = controller.byobRequest;
      if (tsSpec) {
        strictEqual(request.view.byteLength, 8);
        request.view[0] = 7;
        request.respond(1);
      } else {
        strictEqual(request, null);
        controller.enqueue(new Uint8Array([7]));
      }
      strictEqual(controller.byobRequest, null);
      controller.close();
      deepStrictEqual([...(await drainBytes(b))], [7]);
      await cancelled;
    }
  },
};

// The request for a branch's read(view) is over that read's bytes, not
// autoAllocateChunkSize of them (parity, spec).
export const requestSizedToBranchRead = {
  async test() {
    const held = heldRequest();
    const view = new Uint8Array([5, 6, 7]).subarray(1);
    const read = held.a.getReader({ mode: 'byob' }).read(view);
    const request = await held.request;
    deepStrictEqual([...request.view], [6, 7]);
    request.view[0] = 1;
    request.respond(1);
    deepStrictEqual([...(await read).value], [1]);
  },
};

// A teed source with autoAllocateChunkSize 8, whose pull() takes the
// byobRequest and leaves it unanswered, and its branches. `request` is a
// promise for that byobRequest.
function heldRequest() {
  let controller;
  const pulled = Promise.withResolvers();
  const rs = new ReadableStream({
    type: 'bytes',
    autoAllocateChunkSize: 8,
    start(c) {
      controller = c;
    },
    pull(c) {
      pulled.resolve(c.byobRequest);
    },
  });
  const [a, b] = rs.tee();
  return { a, b, controller, request: pulled.promise };
}

// The request outlives the read that pulled: the bytes reach the branch
// that is left.
export const heldRequestOutlivesItsRead = {
  async test() {
    for (const leave of ['cancel', 'release', 'tee']) {
      const held = heldRequest();
      const reader = held.a.getReader();
      const read = reader.read().catch(() => 'released');
      const request = await held.request;
      strictEqual(request.view.byteLength, 8);
      let rest = [held.b];
      let cancelled;
      if (leave === 'cancel') {
        // Under TypeScript, as in the spec, this settles once b has ended.
        cancelled = reader.cancel();
      } else {
        reader.releaseLock();
        strictEqual(await read, 'released');
        rest.push(held.a);
        if (leave === 'tee') rest = [held.b, ...held.a.tee()];
      }
      request.view.set([7, 8]);
      request.respond(2);
      held.controller.close();
      for (const branch of rest) {
        deepStrictEqual([...(await drainBytes(branch))], [7, 8], leave);
      }
      await cancelled;
    }
  },
};

// Each branch gets its own copy of just the bytes written.
export const respondCopiesForEachBranch = {
  async test() {
    const held = heldRequest();
    const reads = [held.a, held.b].map((s) => s.getReader().read());
    const request = await held.request;
    const { view } = request;
    view.fill(9);
    request.respond(3);
    strictEqual(view.byteLength, 0); // detached
    const [one, two] = (await Promise.all(reads)).map((r) => r.value);
    // Each read allocated a buffer of autoAllocateChunkSize for its result.
    strictEqual(one.buffer.byteLength, 8);
    strictEqual(two.buffer.byteLength, 8);
    one.fill(1);
    deepStrictEqual([...two], [9, 9, 9]);
  },
};

// enqueue() instead of an answer retires the request and detaches its view.
export const enqueueRetiresHeldRequest = {
  async test() {
    const held = heldRequest();
    const reads = [held.a, held.b].map((s) => s.getReader().read());
    const { controller } = held;
    const request = await held.request;
    const { view } = request;
    controller.enqueue(new Uint8Array([5]));
    strictEqual(view.byteLength, 0);
    strictEqual(request.view, null);
    throws(() => request.respond(1), TypeError);
    strictEqual(controller.byobRequest, null);
    for (const { value } of await Promise.all(reads)) {
      deepStrictEqual([...value], [5]);
    }
  },
};

export const errorAndCancelRetireHeldRequest = {
  async test() {
    {
      const held = heldRequest();
      const reads = [held.a, held.b].map((s) =>
        s
          .getReader()
          .read()
          .catch((e) => e)
      );
      const { controller } = held;
      const request = await held.request;
      const error = new Error('boom');
      controller.error(error);
      deepStrictEqual(await Promise.all(reads), [error, error]);
      throws(() => request.respond(1), TypeError);
      if (tsSpec) {
        strictEqual(request.view, null);
        strictEqual(controller.byobRequest, null);
      }
    }
    {
      const held = heldRequest();
      const reader = held.a.getReader();
      const read = reader.read();
      const { controller } = held;
      const request = await held.request;
      await Promise.all([reader.cancel(), held.b.cancel()]);
      strictEqual((await read).done, true);
      throws(() => request.respond(1), TypeError);
      if (tsSpec) {
        strictEqual(request.view, null);
        strictEqual(controller.byobRequest, null);
      }
    }
  },
};

// After close(), the held request takes only respond(0), and with
// spec_compliant_streams a source that looks for the first time finds one.
export const closeLeavesHeldRequestForEmptyResponse = {
  async test() {
    const held = heldRequest();
    const reads = [held.a, held.b].map((s) =>
      s.getReader({ mode: 'byob' }).read(new Uint8Array(4))
    );
    const { controller } = held;
    const request = await held.request;
    controller.close();
    throws(() => request.respond(1), TypeError);
    request.respond(0);
    for (const { value, done } of await Promise.all(reads)) {
      strictEqual(done, true);
      strictEqual(value.byteLength, 0);
    }
    throws(() => request.respond(0), TypeError);

    if (!tsSpec) return;
    let after;
    const [a, b] = new ReadableStream({
      type: 'bytes',
      autoAllocateChunkSize: 8,
      pull(c) {
        c.close();
        c.byobRequest.respond(0);
        after = c.byobRequest;
      },
    }).tee();
    strictEqual((await a.getReader().read()).done, true);
    strictEqual((await b.getReader().read()).done, true);
    strictEqual(after, null);
  },
};

// The responses a request over a read's own buffer refuses, this one does.
export const heldRequestValidatesResponses = {
  async test() {
    const held = heldRequest();
    const reads = [held.a, held.b].map((s) => s.getReader().read());
    const request = await held.request;
    throws(() => request.respond(0), TypeError);
    throws(() => request.respond(9), RangeError);
    throws(() => request.respondWithNewView(new Uint8Array(4)), RangeError);
    throws(
      () => request.respondWithNewView(request.view.subarray(1, 2)),
      RangeError
    );
    // A buffer of the same length may take the place of the request's.
    const replacement = new Uint8Array(8);
    replacement.set([3, 4]);
    request.respondWithNewView(replacement.subarray(0, 2));
    strictEqual(replacement.byteLength, 0);
    for (const { value } of await Promise.all(reads)) {
      deepStrictEqual([...value], [3, 4]);
    }

    // With its buffer detached, neither respond() nor enqueue() works.
    const other = heldRequest();
    const read = other.a.getReader().read();
    const detached = await other.request;
    structuredClone(null, { transfer: [detached.view.buffer] });
    throws(() => detached.respond(1), TypeError);
    throws(() => other.controller.enqueue(new Uint8Array(1)), TypeError);
    const error = new Error('done');
    other.controller.error(error);
    strictEqual(await read.catch((e) => e), error);
  },
};

// An answer below a branch's minimum leaves its read waiting, and the next
// request's atLeast is what is missing. DIVERGENCE (ledger #21): after an
// enqueue() that fills it in part, C++ makes no other request for the read.
export const minimumOnBranchKeepsRequesting = {
  async test() {
    const held = heldRequest();
    const { a, controller } = held;
    const read = a
      .getReader({ mode: 'byob' })
      .readAtLeast(4, new Uint8Array(6));
    await held.request;
    strictEqual(controller.byobRequest.atLeast, 4);
    controller.byobRequest.view[0] = 1;
    controller.byobRequest.respond(1);
    strictEqual(controller.byobRequest.atLeast, 3);
    controller.enqueue(new Uint8Array([2]));
    strictEqual(controller.byobRequest?.atLeast ?? null, tsSpec ? 2 : null);
    controller.enqueue(new Uint8Array([3, 4]));
    deepStrictEqual([...(await read).value], [1, 2, 3, 4]);
    controller.close();
    deepStrictEqual([...(await drainBytes(held.b))], [1, 2, 3, 4]);
  },
};

// DIVERGENCE (ledger #5): a source without autoAllocateChunkSize finds a
// request for a default read, over 4096 bytes, under C++ and TypeScript
// without spec_compliant_streams, teed or not.
export const implicitRequestForDefaultReads = {
  async test() {
    for (const teed of [false, true]) {
      const seen = [];
      const rs = new ReadableStream({
        type: 'bytes',
        pull(c) {
          const request = c.byobRequest;
          seen.push(request?.view.byteLength ?? null);
          if (request === null) {
            c.enqueue(new Uint8Array([1, 2]));
            return;
          }
          request.view.set([1, 2]);
          request.respond(2);
        },
      });
      const branches = teed ? rs.tee() : [rs];
      const results = await Promise.all(
        branches.map((s) => s.getReader().read())
      );
      for (const { value } of results) {
        deepStrictEqual([...value], [1, 2]);
        if (!tsSpec) strictEqual(value.buffer.byteLength, 4096);
      }
      deepStrictEqual(seen, [tsSpec ? null : 4096]);
    }
    // Consumed as a body, too.
    let size;
    const body = new ReadableStream({
      type: 'bytes',
      pull(c) {
        size = c.byobRequest?.view.byteLength ?? null;
        c.enqueue(new Uint8Array([97]));
        c.close();
      },
    });
    strictEqual(await new Response(body).text(), 'a');
    strictEqual(size, tsSpec ? null : 4096);
  },
};

// DIVERGENCE (ledger #47): the request is for the branch whose read has
// waited the longest, and over that read's bytes. With
// spec_compliant_streams there is none without autoAllocateChunkSize.
export const branchRequestFollowsReadOrder = {
  async test() {
    let controller;
    const [a, b] = new ReadableStream({
      type: 'bytes',
      start(c) {
        controller = c;
      },
    }).tee();
    const readerA = a.getReader({ mode: 'byob' });
    const second = b
      .getReader({ mode: 'byob' })
      .read(new Uint8Array([5, 6, 7]).subarray(1));
    const first = readerA.read(new Uint8Array(4));
    if (tsSpec) {
      strictEqual(controller.byobRequest, null);
      controller.enqueue(new Uint8Array([1, 2]));
    } else {
      deepStrictEqual([...controller.byobRequest.view], [6, 7]);
      controller.byobRequest.view.set([1, 2]);
      controller.byobRequest.respond(2);
    }
    deepStrictEqual([...(await first).value], [1, 2]);
    deepStrictEqual([...(await second).value], [1, 2]);
    strictEqual(controller.byobRequest, null);
  },
};

// Whether pull() finds a byobRequest, for each kind of read, teed or not
// (the last with one branch cancelled), with and without
// autoAllocateChunkSize. With spec_compliant_streams, only a read(view) of a
// stream that is not teed gets one without autoAllocateChunkSize (ledgers #5
// and #47). Either way the reader gets the bytes.
export const byobRequestPresence = {
  async test() {
    for (const autoAllocateChunkSize of [undefined, 8]) {
      for (const teed of ['no', 'yes', 'sibling cancelled']) {
        for (const mode of [undefined, 'byob']) {
          const seen = [];
          const rs = new ReadableStream({
            type: 'bytes',
            autoAllocateChunkSize,
            pull(c) {
              const request = c.byobRequest;
              seen.push(request !== null);
              if (request === null) {
                c.enqueue(new Uint8Array([1, 2]));
                return;
              }
              request.view.set([1, 2]);
              request.respond(2);
            },
          });
          const [stream, sibling] = teed === 'no' ? [rs] : rs.tee();
          if (teed === 'sibling cancelled') sibling.cancel();
          const reader = stream.getReader({ mode });
          const { value } = await (mode === undefined
            ? reader.read()
            : reader.read(new Uint8Array(4)));
          const cell = `${autoAllocateChunkSize} ${teed} ${mode}`;
          deepStrictEqual([...value], [1, 2], cell);
          const expected =
            !tsSpec ||
            autoAllocateChunkSize !== undefined ||
            (teed === 'no' && mode === 'byob');
          deepStrictEqual(seen, [expected], cell);
        }
      }
    }
  },
};

// DIVERGENCE (ledger #51): a source fills its byobRequest's view, then
// enqueue()s it instead of responding. When there is a request, enqueue()
// throws with spec_compliant_streams (spec). C++ accepts the chunk but loses
// its bytes, having detached the request's buffer first (a C++ defect), so
// here the reads end empty at close(). TypeScript without the flag delivers
// them.
export const enqueueOfRequestBuffer = {
  async test() {
    for (const autoAllocateChunkSize of [undefined, 8]) {
      for (const teed of [false, true]) {
        for (const mode of [undefined, 'byob']) {
          let found;
          const rs = new ReadableStream({
            type: 'bytes',
            autoAllocateChunkSize,
            pull(c) {
              const view = c.byobRequest?.view;
              found = view !== undefined;
              const chunk = found
                ? new Uint8Array(view.buffer, view.byteOffset, 4)
                : new Uint8Array(4);
              chunk.set([1, 2, 3, 4]);
              c.enqueue(chunk);
              c.close();
            },
          });
          const branches = teed ? rs.tee() : [rs];
          const reads = branches.map((s) => {
            const reader = s.getReader({ mode });
            return mode === undefined
              ? reader.read()
              : reader.read(new Uint8Array(6));
          });
          const cell = `${autoAllocateChunkSize} ${teed} ${mode}`;
          for (const result of await Promise.allSettled(reads)) {
            if (tsSpec && found) {
              strictEqual(result.reason?.name, 'TypeError', cell);
            } else if (!usingTsImpl && found) {
              strictEqual(result.value.done, true, cell);
              strictEqual(result.value.value?.byteLength ?? 0, 0, cell);
            } else {
              deepStrictEqual([...result.value.value], [1, 2, 3, 4], cell);
            }
          }
        }
      }
    }
  },
};

// The same for a read with a minimum that already holds bytes in that
// buffer: it keeps them. C++ loses the chunk, and the next one completes the
// read.
export const enqueueOfPartlyFilledRequestBuffer = {
  async test() {
    let controller;
    const rs = new ReadableStream({
      type: 'bytes',
      start(c) {
        controller = c;
      },
    });
    const read = rs
      .getReader({ mode: 'byob' })
      .readAtLeast(4, new Uint8Array(6));
    controller.byobRequest.view.set([1, 2]);
    controller.byobRequest.respond(2);
    const { view } = controller.byobRequest;
    view.set([3, 4]);
    const chunk = view.subarray(0, 2);
    if (tsSpec) {
      throws(() => controller.enqueue(chunk), TypeError);
      controller.error(new Error('cleanup'));
      await read.catch(() => {});
      return;
    }
    controller.enqueue(chunk);
    if (!usingTsImpl) controller.enqueue(new Uint8Array([8, 9]));
    deepStrictEqual(
      [...(await read).value],
      usingTsImpl ? [1, 2, 3, 4] : [1, 2, 8, 9]
    );
  },
};
