// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Pipe cycles: chains of pipes through transform streams that lead back to
// a transform stream earlier in the chain, T1 -> T2 -> ... -> T1. The pipes
// in a cycle run as any others do, until they are aborted here.
//
// DIVERGENCE (ledger #19): the pipe that closes a cycle logs a warning
// under TypeScript, naming the cycle's length up to 10, once per isolate
// for each length; C++ logs none. The cycles are built in one SELF
// request served at /cycles, whose warnings the cell's tail worker
// (cycle-tail.js) collects.

import { deepStrictEqual, strictEqual } from 'node:assert';
import { usingTsImpl } from 'which-impl';

const PREFIX = 'ReadableStream.pipeTo() or pipeThrough() has made a cycle of ';

// Pipes `source` into `destination`, ignoring the pipe's outcome.
function pipe(source, destination, signal) {
  source.pipeTo(destination, { signal }).catch(() => {});
}

function transforms(count) {
  return Array.from({ length: count }, () => new TransformStream());
}

// Builds each shape, then aborts every pipe. The cycles have lengths 1 to 5
// in that order, each made of different transform streams; a second cycle
// of length 2 logs no second warning, one of length 6 closed by an aborted
// pipe logs none, cycles of lengths 11 and 12 log one between them, and
// the chains that are not cycles log none. The warnings are logged as the pipes start, so the pipes are
// not awaited: under C++, a pipe aborted while it waits on a read can stay
// pending (see ledger #15).
function buildCycles() {
  const controller = new AbortController();
  const { signal } = controller;

  // Not cycles: a chain whose end is not read, a chain into a plain
  // WritableStream, and a tee() branch piped back into its own transform
  // (a tee is not followed).
  {
    const [t1, t2, t3] = transforms(3);
    pipe(t1.readable, t2.writable, signal);
    pipe(t2.readable, t3.writable, signal);
  }
  {
    const [t1, t2] = transforms(2);
    pipe(t1.readable, t2.writable, signal);
    pipe(t2.readable, new WritableStream(), signal);
  }
  {
    const [t] = transforms(1);
    const [branch] = t.readable.tee();
    pipe(branch, t.writable, signal);
  }

  // Length 1: a transform piped through itself.
  {
    const [t] = transforms(1);
    t.readable.pipeThrough(t, { signal });
  }

  // Length 2: an identity stream and a TransformStream.
  {
    const its = new IdentityTransformStream();
    const [t] = transforms(1);
    pipe(its.readable, t.writable, signal);
    pipe(t.readable, its.writable, signal);
  }

  // Length 3: a TransformStream through compression and decompression.
  {
    const [t] = transforms(1);
    const compress = new CompressionStream('gzip');
    const decompress = new DecompressionStream('gzip');
    pipe(t.readable, compress.writable, signal);
    pipe(compress.readable, decompress.writable, signal);
    pipe(decompress.readable, t.writable, signal);
  }

  // Length 4: pipeThrough() calls through a TextEncoderStream and two
  // TransformStreams, piped back into the first.
  {
    const [t1, t2, t3] = transforms(3);
    const last = t1.readable
      .pipeThrough(new TextEncoderStream(), { signal })
      .pipeThrough(t2, { signal })
      .pipeThrough(t3, { signal });
    pipe(last, t1.writable, signal);
  }

  // Length 5, closed in the middle: the pipe from t[1] to t[2] comes last.
  {
    const t = transforms(5);
    for (const [from, to] of [
      [0, 1],
      [2, 3],
      [3, 4],
      [4, 0],
      [1, 2],
    ]) {
      pipe(t[from].readable, t[to].writable, signal);
    }
  }

  // Length 2 again.
  {
    const [t1, t2] = transforms(2);
    pipe(t1.readable, t2.writable, signal);
    pipe(t2.readable, t1.writable, signal);
  }

  // Length 6, closed by a pipe whose signal is already aborted: that pipe
  // shuts down as it starts, so it logs no warning.
  {
    const t = transforms(6);
    for (let i = 0; i < 5; i++) {
      pipe(t[i].readable, t[i + 1].writable, signal);
    }
    pipe(t[5].readable, t[0].writable, AbortSignal.abort());
  }

  // Lengths 11 and 12, past the longest length a warning names, share one
  // warning.
  for (const length of [11, 12]) {
    const t = transforms(length);
    for (let i = 0; i < length; i++) {
      pipe(t[i].readable, t[(i + 1) % length].writable, signal);
    }
  }

  controller.abort();
}

// Serves /cycles for the SELF binding (main.js).
export function cyclesResponse() {
  buildCycles();
  return new Response('cycles complete');
}

// What the tail worker collected for the invocation of the request to
// `url`, once the invocation has completed. Each request to the tail is
// I/O, which lets the tail events arrive.
async function completedInvocation(env, url) {
  const query = new URLSearchParams({ url });
  for (;;) {
    const response = await env.TAIL.fetch(`http://tail/?${query}`);
    const invocation = await response.json();
    if (invocation.done) return invocation;
  }
}

export const pipeCycleWarnings = {
  async test(_controller, env) {
    const url = 'http://example.org/cycles';
    const response = await env.SELF.fetch(url);
    strictEqual(await response.text(), 'cycles complete');
    const { warnings } = await completedInvocation(env, url);
    const cycles = warnings.filter((warning) => warning.startsWith(PREFIX));
    if (!usingTsImpl) {
      deepStrictEqual(cycles, []);
      return;
    }
    deepStrictEqual(
      cycles.map((warning) => warning.slice(PREFIX.length).split(':')[0]),
      [
        '1 transform stream',
        '2 transform streams',
        '3 transform streams',
        '4 transform streams',
        '5 transform streams',
        'more than 10 transform streams',
      ]
    );
    strictEqual(
      cycles[1],
      `${PREFIX}2 transform streams: what it writes to its destination is ` +
        'piped back to its source. A chunk written into the cycle ' +
        'circulates forever, and the pipes in it end only when one of them ' +
        'errors or is aborted. To fix this issue, make sure that no chain ' +
        'of pipes leads back to a transform stream earlier in the chain.'
    );
  },
};
