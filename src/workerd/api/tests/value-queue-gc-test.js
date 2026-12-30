// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// A ReadableStream's unread chunks are buffered in its queue. With the
// value-queue-visits-buffered-values autogate, the queue visits them, so an unread chunk that
// reaches its own stream no longer keeps the stream alive. Buffered chunks must still survive
// GC while a reader can get them: in teed branches, which share the buffer, and after close().

import { deepStrictEqual, strictEqual } from 'node:assert';

async function collected(make) {
  let done = false;
  const registry = new FinalizationRegistry(() => {
    done = true;
  });
  (() => {
    registry.register(make(), 'x');
  })();
  for (let i = 0; i < 20 && !done; i++) {
    gc();
    await scheduler.wait(1);
  }
  return done;
}

async function collectGarbage() {
  for (let i = 0; i < 5; i++) {
    gc();
    await scheduler.wait(1);
  }
}

function chunk(i) {
  return { i, data: new Array(64).fill(i) };
}

async function readAll(stream) {
  const reader = stream.getReader();
  const out = [];
  for (;;) {
    const { value, done } = await reader.read();
    if (done) return out;
    out.push(value);
  }
}

export const unreadChunkCycle = {
  async test() {
    const ok = await collected(() => {
      let stream;
      stream = new ReadableStream({
        start(c) {
          c.enqueue({
            get stream() {
              return stream;
            },
          });
        },
      });
      return stream;
    });
    strictEqual(ok, true);
  },
};

export const teedBranchesKeepBufferedChunksAfterClose = {
  async test() {
    let controller;
    const [a, b] = (() => {
      const source = new ReadableStream({
        start(c) {
          controller = c;
          for (let i = 0; i < 4; i++) c.enqueue(chunk(i));
        },
      });
      return source.tee();
    })();
    // The queue visits the buffered chunks. close() drops the queue, so the chunks must be made
    // strong, as only the branches' buffers hold them now.
    await collectGarbage();
    controller.close();
    await collectGarbage();
    const fromA = await readAll(a);
    await collectGarbage();
    const fromB = await readAll(b);
    const expected = [0, 1, 2, 3].map(chunk);
    deepStrictEqual(fromA, expected);
    deepStrictEqual(fromB, expected);
  },
};

export const openTeedBranchesKeepBufferedChunks = {
  async test() {
    let controller;
    const [a, b] = (() => {
      const source = new ReadableStream({
        start(c) {
          controller = c;
          for (let i = 0; i < 4; i++) c.enqueue(chunk(i));
        },
      });
      return source.tee();
    })();
    await collectGarbage();
    const readerA = a.getReader();
    const readerB = b.getReader();
    for (let i = 0; i < 4; i++) {
      deepStrictEqual((await readerA.read()).value, chunk(i));
      await collectGarbage();
    }
    for (let i = 0; i < 4; i++) {
      deepStrictEqual((await readerB.read()).value, chunk(i));
    }
    controller.close();
  },
};
