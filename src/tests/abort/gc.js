// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Garbage collection: whatever can abort a signal keeps it alive, so a
// signal that JavaScript dropped still aborts, and still cancels the native
// work tied to it. A timeout() signal's timer holds it, and a dependent
// signal's sources hold it. Each cell runs with --expose-gc.

import { strictEqual } from 'node:assert';
import { env, WorkerEntrypoint } from 'cloudflare:workers';

// Runs a major collection, outside any frame that holds a signal.
async function collect() {
  // Queue stackless GC before yielding so its task runs before this
  // request resumes.
  const collected = gc({ type: 'major', execution: 'async' });
  await scheduler.wait(0);
  await collected;
}

// The cells' HANG binding: a fetch that answers only after a day, so that
// only an abort settles it. A pending timer keeps its request from counting
// as hung.
export class Hang extends WorkerEntrypoint {
  async fetch() {
    await scheduler.wait(86400000);
    return new Response('late');
  }
}

export const droppedTimeoutSignalFires = {
  async test() {
    let fired;
    const done = new Promise((resolve) => {
      fired = resolve;
    });
    (() => {
      AbortSignal.timeout(10).addEventListener('abort', (event) =>
        fired(event.target.reason.name)
      );
    })();
    await collect();
    strictEqual(await done, 'TimeoutError');
  },
};

export const droppedDependentSignalAborts = {
  async test() {
    const controller = new AbortController();
    let reason;
    (() => {
      AbortSignal.any([controller.signal]).addEventListener(
        'abort',
        (event) => {
          reason = event.target.reason;
        }
      );
    })();
    await collect();
    controller.abort('why');
    strictEqual(reason, 'why');
  },
};

// What `promise` rejects with. A fetch rejects with the exception native
// code derived from its signal's reason: a string reason becomes an Error
// with the string as its message.
async function rejection(promise) {
  try {
    await promise;
  } catch (error) {
    return error;
  }
  return 'fulfilled';
}

export const droppedSignalCancelsItsFetch = {
  async test() {
    const controller = new AbortController();
    let pending;
    (() => {
      pending = env.HANG.fetch('http://hang/', {
        signal: AbortSignal.any([controller.signal]),
      });
    })();
    await collect();
    controller.abort('why');
    const error = await rejection(pending);
    strictEqual(error instanceof Error, true);
    strictEqual(error.message, 'why');
  },
};

export const droppedTimeoutSignalCancelsItsFetch = {
  async test() {
    let pending;
    (() => {
      pending = env.HANG.fetch('http://hang/', {
        signal: AbortSignal.timeout(10),
      });
    })();
    await collect();
    strictEqual((await rejection(pending)).name, 'TimeoutError');
  },
};
