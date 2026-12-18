// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

import { deepStrictEqual, strictEqual } from 'node:assert';

async function runCase(env, testCase) {
  const hostPromise = env.REENTRY.fetch(
    `https://reentry/host?case=${testCase}`
  );
  const enqueued = await env.REENTRY.fetch(
    `https://reentry/enqueue?case=${testCase}`
  );
  strictEqual(await enqueued.text(), 'enqueued');
  const triggered = await env.REENTRY.fetch(
    `https://reentry/trigger?case=${testCase}`
  );
  strictEqual(await triggered.text(), 'triggered');
  const host = await hostPromise;
  deepStrictEqual(await host.json(), {
    entries: 1,
    nestedErrors: [],
    reentrantWriteRejected: testCase === 'close-abort',
  });
}

export const asyncWriteAbortReentry = {
  test(_controller, env) {
    return runCase(env, 'write-abort');
  },
};

export const asyncWriteGrowReentry = {
  test(_controller, env) {
    return runCase(env, 'write-grow');
  },
};

export const asyncWriteErrorGrowReentry = {
  test(_controller, env) {
    return runCase(env, 'error-grow');
  },
};

export const asyncWriteErrorAbortReentry = {
  test(_controller, env) {
    return runCase(env, 'error-abort');
  },
};

export const closeAbortReentry = {
  test(_controller, env) {
    return runCase(env, 'close-abort');
  },
};

export const pipeAbortReentry = {
  test(_controller, env) {
    return runCase(env, 'pipe-abort');
  },
};

export const drainReentry = {
  test(_controller, env) {
    return runCase(env, 'drain-reentry');
  },
};

// Hold the first write open so the empty writes queue up across multiple recursion budgets.
export const queuedEmptyWrites = {
  async test() {
    const { readable, writable } = new IdentityTransformStream();
    const writer = writable.getWriter();
    const reader = readable.getReader();
    const writes = [writer.write(new Uint8Array([1]))];
    // Empty strings reach the queue. Empty typed arrays are skipped in write().
    for (let i = 0; i < 256; ++i) {
      writes.push(writer.write(''));
    }
    writes.push(writer.write(new Uint8Array([2])));
    const closed = writer.close();

    deepStrictEqual((await reader.read()).value, new Uint8Array([1]));
    deepStrictEqual((await reader.read()).value, new Uint8Array([2]));
    strictEqual((await reader.read()).done, true);
    await Promise.all(writes);
    await closed;
  },
};

// Keep a second write queued when the first finishes so a nested abort would also defer.
export const deferredAbortReentry = {
  async test() {
    const { readable, writable } = new IdentityTransformStream();
    const writer = writable.getWriter();
    const reader = readable.getReader();
    const first = writer.write(new Uint8Array([1]));
    const queued = writer.write(new Uint8Array([2]));
    let armed = false;
    let nested;
    const reason = {
      get overloaded() {
        if (armed) {
          armed = false;
          nested = writer.abort('nested');
        }
        return false;
      },
    };
    const abort = writer.abort(reason);
    armed = true;
    const rejected = Promise.allSettled([queued, writer.closed]);
    deepStrictEqual((await reader.read()).value, new Uint8Array([1]));
    await first;
    await abort;
    strictEqual(armed, false);
    await nested;
    for (const result of await rejected) {
      strictEqual(result.status, 'rejected');
      strictEqual(result.reason, reason);
    }
  },
};

// The main worker uses deferred aborts, so abort() waits for the in-flight close.
async function checkCloseOrder(expected) {
  // With a zero high water mark, an empty write leaves ready pending until close.
  const { readable, writable } = new IdentityTransformStream({
    highWaterMark: 0,
  });
  const writer = writable.getWriter();
  await writer.write('');
  if (expected === 'rejected') await readable.cancel('sink error');

  const order = [];
  function observe(name, promise) {
    return promise.then(
      () => order.push([name, 'fulfilled']),
      () => order.push([name, 'rejected'])
    );
  }

  await Promise.all([
    observe('ready', writer.ready),
    observe('closed', writer.closed),
    observe('close', writer.close()),
    observe('abort', writer.abort('pending abort')),
  ]);
  deepStrictEqual(order, [
    ['close', expected],
    ['abort', expected],
    ['closed', expected],
    ['ready', 'fulfilled'],
  ]);
}

export const successfulCloseOrder = {
  test() {
    return checkCloseOrder('fulfilled');
  },
};

export const failedCloseOrder = {
  test() {
    return checkCloseOrder('rejected');
  },
};
