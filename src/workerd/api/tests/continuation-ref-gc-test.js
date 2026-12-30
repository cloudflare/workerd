// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Response.blob(), ReadableStream.pipeThrough() and an async iterator's next() and return()
// continue a promise with a lambda that holds a jsg::Ref to the object. When the promise waits on
// a JavaScript stream that never produces data, the promise is reachable from the object itself.
// The Ref is visited, so the object is collected once nothing else reaches it. An object whose
// continuation is still reachable stays alive and works.

import { strictEqual } from 'node:assert';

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
  for (let i = 0; i < 3; i++) {
    gc();
    await scheduler.wait(1);
  }
}

const stalled = () => new ReadableStream({ pull() {} }, { highWaterMark: 0 });

export const responseArrayBufferControl = {
  async test() {
    const ok = await collected(() => {
      const r = new Response(stalled());
      r.arrayBuffer().catch(() => {});
      return r;
    });
    strictEqual(ok, true);
  },
};

export const responseBlobOnStalledBody = {
  async test() {
    const ok = await collected(() => {
      const r = new Response(stalled());
      r.blob().catch(() => {});
      return r;
    });
    strictEqual(ok, true);
  },
};

export const readerReadControl = {
  async test() {
    const ok = await collected(() => {
      const rs = stalled();
      rs.getReader()
        .read()
        .catch(() => {});
      return rs;
    });
    strictEqual(ok, true);
  },
};

export const asyncIteratorNextOnStalledStream = {
  async test() {
    const ok = await collected(() => {
      const rs = stalled();
      rs[Symbol.asyncIterator]()
        .next()
        .catch(() => {});
      return rs;
    });
    strictEqual(ok, true);
  },
};

export const asyncIteratorReturnAfterNextOnStalledStream = {
  async test() {
    const ok = await collected(() => {
      const rs = stalled();
      const it = rs[Symbol.asyncIterator]();
      it.next().catch(() => {});
      it.return().catch(() => {});
      return rs;
    });
    strictEqual(ok, true);
  },
};

export const pipeThroughFromStalledStream = {
  async test() {
    const ok = await collected(() => {
      const rs = stalled();
      rs.pipeThrough(new TransformStream());
      return rs;
    });
    strictEqual(ok, true);
  },
};

// The objects stay alive while their continuation is reachable, here through the stream's
// controller, which the test keeps.

export const responseBlobCompletesAfterGc = {
  async test() {
    let controller;
    let r = new Response(
      new ReadableStream({
        start(c) {
          controller = c;
        },
      }),
      { headers: { 'content-type': 'text/plain' } }
    );
    const blob = r.blob();
    r = null;
    await collectGarbage();
    controller.enqueue(new TextEncoder().encode('abc'));
    controller.close();
    const result = await blob;
    strictEqual(await result.text(), 'abc');
    strictEqual(result.type, 'text/plain');
  },
};

export const asyncIteratorNextCompletesAfterGc = {
  async test() {
    let controller;
    let rs = new ReadableStream({
      start(c) {
        controller = c;
      },
    });
    let it = rs[Symbol.asyncIterator]();
    const next = it.next();
    rs = null;
    it = null;
    await collectGarbage();
    controller.enqueue('abc');
    const result = await next;
    strictEqual(result.done, false);
    strictEqual(result.value, 'abc');
  },
};

export const pipeThroughCompletesAfterGc = {
  async test() {
    let controller;
    let rs = new ReadableStream({
      start(c) {
        controller = c;
      },
    });
    const out = rs.pipeThrough(new TransformStream());
    rs = null;
    await collectGarbage();
    controller.enqueue('abc');
    controller.close();
    const chunks = [];
    for await (const chunk of out) chunks.push(chunk);
    strictEqual(chunks.join(''), 'abc');
  },
};
