// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// A store follows the work started in run(): promise reactions, awaits,
// microtasks, timers, I/O and the node: modules that use the classes.
import { AsyncLocalStorage, AsyncResource } from 'node:async_hooks';
import { channel, tracingChannel } from 'node:diagnostics_channel';
import { EventEmitterAsyncResource } from 'node:events';
import { deepStrictEqual, strictEqual } from 'node:assert';
import { env } from 'cloudflare:workers';

const als = new AsyncLocalStorage();

export const awaits = {
  async test() {
    const result = await als.run(1, async () => {
      await null;
      const a = als.getStore();
      await new Promise((resolve) => setTimeout(resolve, 1));
      const b = als.getStore();
      await scheduler.wait(1);
      return [a, b, als.getStore()];
    });
    deepStrictEqual(result, [1, 1, 1]);
    strictEqual(als.getStore(), undefined);
  },
};

export const promiseReactions = {
  async test() {
    const { promise, resolve } = Promise.withResolvers();
    const seen = als.run(2, () => promise.then(() => als.getStore()));
    als.run(3, () => resolve());
    strictEqual(await seen, 2);
    strictEqual(
      await als.run(4, () => Promise.resolve().then(() => als.getStore())),
      4
    );
  },
};

// A custom thenable's then() runs from a job queued where it was resolved.
export const thenables = {
  async test() {
    const seen = await als.run(6, () => ({
      then(resolve) {
        resolve(als.getStore());
      },
    }));
    // Pinned as both implementations behave today.
    strictEqual(seen, undefined);
  },
};

export const microtasksAndTimers = {
  async test() {
    deepStrictEqual(
      await als.run(7, () =>
        Promise.all([
          new Promise((resolve) =>
            queueMicrotask(() => resolve(als.getStore()))
          ),
          new Promise((resolve) =>
            setTimeout(() => resolve(als.getStore()), 0)
          ),
          new Promise((resolve) => {
            const id = setInterval(() => {
              clearInterval(id);
              resolve(als.getStore());
            }, 0);
          }),
        ])
      ),
      [7, 7, 7]
    );
  },
};

export const io = {
  async test() {
    const seen = await als.run(8, async () => {
      const response = await env.SELF.fetch('http://als/echo');
      await response.text();
      return als.getStore();
    });
    strictEqual(seen, 8);
  },
};

export const eventTargets = {
  test() {
    const target = new EventTarget();
    const seen = [];
    const resource = als.run(9, () => new AsyncResource('listener'));
    target.addEventListener(
      'e',
      resource.bind(() => seen.push(als.getStore()))
    );
    target.addEventListener('e', () => seen.push(als.getStore()));
    als.run(10, () => target.dispatchEvent(new Event('e')));
    deepStrictEqual(seen, [9, 10]);
  },
};

export const diagnosticsChannel = {
  async test() {
    const store = new AsyncLocalStorage();
    const ch = channel('als-suite');
    ch.bindStore(store, (message) => message + 1);
    strictEqual(
      ch.runStores(1, () => store.getStore()),
      2
    );
    strictEqual(store.getStore(), undefined);
    ch.unbindStore(store);
    strictEqual(
      ch.runStores(1, () => store.getStore()),
      undefined
    );

    const traced = tracingChannel('als-suite-tracing');
    const start = new AsyncLocalStorage();
    traced.start.bindStore(start, () => 'started');
    strictEqual(
      await traced.tracePromise(async () => start.getStore()),
      'started'
    );
  },
};

export const eventEmitterAsyncResource = {
  test() {
    const emitter = als.run(
      11,
      () => new EventEmitterAsyncResource({ name: 'e' })
    );
    let seen;
    emitter.on('x', () => (seen = als.getStore()));
    als.run(12, () => emitter.emit('x'));
    strictEqual(seen, 11);
    strictEqual(emitter.asyncResource.eventEmitter, emitter);
    strictEqual(emitter.asyncResource instanceof AsyncResource, true);
  },
};
