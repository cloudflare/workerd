// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// setImmediate() and clearImmediate(), which are globals under
// nodejs_compat_v2. Without it, each test only checks that they are absent.

import { ok, strictEqual } from 'node:assert';
import timers from 'node:timers';
import { afterTimer, noop, recorder } from 'helpers';
import { nodeJsCompatV2 } from 'which-impl';

export const returnsAnImmediate = {
  test() {
    if (!nodeJsCompatV2) {
      ok(!('setImmediate' in globalThis));
      return;
    }
    // The C++ Immediate, as node:timers' setImmediate() returns.
    const immediate = setImmediate(noop);
    try {
      const proto = Object.getPrototypeOf(immediate);
      strictEqual(proto.constructor.name, 'Immediate');
      strictEqual(proto, Object.getPrototypeOf(timers.setImmediate(noop)));
      strictEqual(immediate.hasRef(), false);
      strictEqual(immediate.ref(), undefined);
      strictEqual(immediate.unref(), undefined);
      strictEqual(typeof immediate[Symbol.dispose], 'function');
      ok(setImmediate(noop) !== setImmediate(noop));
    } finally {
      clearImmediate(immediate);
    }
  },
};

export const immediatesCallTheirCallback = {
  async test() {
    if (!nodeJsCompatV2) return;
    // With the global as `this` and the arguments after the callback, once,
    // before a timer of 1 ms set after it.
    const argument = {};
    const order = [];
    const { calls, called, callback } = recorder();
    setImmediate(
      function (...args) {
        order.push('immediate');
        callback.apply(this, args);
      },
      argument,
      2
    );
    setTimeout(() => order.push('timeout'), 1);
    const { self, args } = await called;
    strictEqual(self, globalThis);
    strictEqual(args.length, 2);
    strictEqual(args[0], argument);
    strictEqual(args[1], 2);
    await afterTimer(2);
    strictEqual(calls.length, 1);
    strictEqual(order.join(), 'immediate,timeout');
  },
};

export const clearingCancels = {
  async test() {
    if (!nodeJsCompatV2) return;
    const { calls, callback } = recorder();
    clearImmediate(setImmediate(callback));
    setImmediate(callback)[Symbol.dispose]();
    // Either global accepts the other's Immediate.
    clearImmediate(timers.setImmediate(callback));
    timers.clearImmediate(setImmediate(callback));
    // Clearing twice, or after it ran, is harmless.
    const immediate = setImmediate(noop);
    clearImmediate(immediate);
    clearImmediate(immediate);
    const ran = setImmediate(noop);
    await afterTimer(1);
    clearImmediate(ran);
    strictEqual(calls.length, 0);
  },
};

export const clearImmediateTakesAnImmediate = {
  test() {
    if (!nodeJsCompatV2) {
      ok(!('clearImmediate' in globalThis));
      return;
    }
    clearImmediate(undefined);
    clearImmediate(null);
    // Like Node.js, anything else is ignored.
    for (const value of [0, 1, 'x', {}, [], noop, Symbol(), 1n, true]) {
      strictEqual(clearImmediate(value), undefined);
    }
  },
};
