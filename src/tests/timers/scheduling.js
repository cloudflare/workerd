// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// When the timer globals call their callbacks, and with what.

import { AsyncLocalStorage } from 'node:async_hooks';
import { deepStrictEqual, ok, strictEqual } from 'node:assert';
import { afterTimer, noop, recorder } from 'helpers';

export const timeoutsCallTheirCallback = {
  async test() {
    // With the global as `this` and the arguments after the delay, as they
    // are, once.
    const argument = {};
    const { calls, called, callback } = recorder();
    setTimeout(callback, 0, 1, 'two', argument, undefined);
    const { self, args } = await called;
    strictEqual(self, globalThis);
    deepStrictEqual(args, [1, 'two', argument, undefined]);
    strictEqual(args[2], argument);
    await afterTimer(1);
    strictEqual(calls.length, 1);
  },
};

export const intervalsRepeat = {
  async test() {
    // Until cleared, with the same arguments each time.
    const argument = {};
    const { promise, resolve } = Promise.withResolvers();
    const calls = [];
    const id = setInterval(
      function (...args) {
        calls.push({ self: this, args });
        if (calls.length === 3) {
          clearInterval(id);
          resolve();
        }
      },
      0,
      argument
    );
    await promise;
    await afterTimer(1);
    strictEqual(calls.length, 3);
    for (const { self, args } of calls) {
      strictEqual(self, globalThis);
      strictEqual(args.length, 1);
      strictEqual(args[0], argument);
    }
  },
};

export const microtasksRunBeforeTimers = {
  async test() {
    // queueMicrotask() calls its callback with the global as `this` and no
    // arguments, after the current job, in order with promise reactions.
    const order = [];
    const calls = [];
    setTimeout(() => order.push('timeout'), 0);
    queueMicrotask(function (...args) {
      calls.push({ self: this, args });
      order.push('microtask');
    });
    Promise.resolve().then(() => order.push('reaction'));
    queueMicrotask(() => order.push('second microtask'));
    order.push('job');
    await afterTimer(0);
    deepStrictEqual(order, [
      'job',
      'microtask',
      'reaction',
      'second microtask',
      'timeout',
    ]);
    strictEqual(calls.length, 1);
    strictEqual(calls[0].self, globalThis);
    strictEqual(calls[0].args.length, 0);
  },
};

export const timersFireInDeadlineOrder = {
  async test() {
    // Shorter delays first; equal ones in the order they were set.
    // Space distinct delays well apart because workerd's test TimerChannel
    // uses the live calendar clock rather than clamping time across a turn,
    // so a multi-millisecond pause between setTimeout() calls could invert
    // tight 1 ms deadlines.
    const step = 100;
    const order = [];
    setTimeout(() => order.push('3'), 3 * step);
    setTimeout(() => order.push('1a'), 1 * step);
    setTimeout(() => order.push('0'), 0);
    setTimeout(() => order.push('1b'), 1 * step);
    setTimeout(() => order.push('2'), 2 * step);
    await afterTimer(3 * step);
    deepStrictEqual(order, ['0', '1a', '1b', '2', '3']);
  },
};

export const unusableDelaysAreZero = {
  async test() {
    const order = [];
    for (const delay of [-1, NaN, -Infinity, 'x', undefined]) {
      setTimeout(() => order.push(String(delay)), delay);
    }
    setTimeout(() => order.push('1'), 1);
    await afterTimer(1);
    deepStrictEqual(order, ['-1', 'NaN', '-Infinity', 'x', 'undefined', '1']);
  },
};

export const clearingCancels = {
  async test() {
    // clearTimeout() and clearInterval() clear either kind of timer.
    const { calls, callback } = recorder();
    clearTimeout(setTimeout(callback, 0));
    clearInterval(setTimeout(callback, 0));
    clearTimeout(setInterval(callback, 0));
    clearInterval(setInterval(callback, 0));
    // A timer can clear another that is due.
    let later;
    setTimeout(() => clearTimeout(later), 0);
    later = setTimeout(callback, 0);
    await afterTimer(1);
    strictEqual(calls.length, 0);
  },
};

export const idsAreShared = {
  test() {
    // setTimeout() and setInterval() draw ids from one sequence of positive
    // integers.
    const ids = [
      setTimeout(noop, 1000),
      setInterval(noop, 1000),
      setTimeout(noop, 1000),
    ];
    for (const id of ids) {
      ok(Number.isSafeInteger(id) && id > 0, `${id}`);
      clearTimeout(id);
    }
    deepStrictEqual(ids, [ids[0], ids[0] + 1, ids[0] + 2]);
  },
};

export const asyncContextIsPropagated = {
  async test() {
    // Each callback runs in the async context it was scheduled in.
    const storage = new AsyncLocalStorage();
    const seen = {};
    await storage.run('store', async () => {
      const { promise, resolve } = Promise.withResolvers();
      setTimeout(() => {
        seen.timeout = storage.getStore();
      }, 0);
      const id = setInterval(() => {
        seen.interval = storage.getStore();
        clearInterval(id);
      }, 0);
      queueMicrotask(() => {
        seen.microtask = storage.getStore();
      });
      setTimeout(resolve, 1);
      await promise;
    });
    deepStrictEqual(seen, {
      timeout: 'store',
      interval: 'store',
      microtask: 'store',
    });
  },
};

export const errorsInCallbacksAreReported = {
  async test() {
    // What a microtask throws is reported as reportError() does: an `error`
    // event on the global.
    const thrown = new Error('microtask');
    const { promise, resolve } = Promise.withResolvers();
    const listener = (event) => {
      event.preventDefault();
      resolve(event.error);
    };
    addEventListener('error', listener);
    try {
      queueMicrotask(() => {
        throw thrown;
      });
      strictEqual(await promise, thrown);
    } finally {
      removeEventListener('error', listener);
    }
  },
};

// Each call sets a timer of its own, whatever its callback.
export const schedulingTwiceIsIndependent = {
  async test() {
    const { calls, callback } = recorder();
    setTimeout(callback, 0, 'a');
    setTimeout(callback, 0, 'b');
    await afterTimer(1);
    deepStrictEqual(
      calls.map(({ args }) => args[0]),
      ['a', 'b']
    );
  },
};
