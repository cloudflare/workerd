// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// An object that inherits from a signal. Where a signal is an argument, it
// stands for the signal, as JSG finds the C++ object of an argument on its
// prototype chain; a Proxy of a signal does not. Reading an attribute
// through it reaches the signal only where the attribute is an own property
// of the signal.

import { deepStrictEqual, strictEqual, throws } from 'node:assert';
import { illegalInvocation } from 'helpers';
import { gettersOnPrototype } from 'which-impl';

export const inheritingObjectAsAListenerSignal = {
  test() {
    const controller = new AbortController();
    const target = new EventTarget();
    const log = [];
    target.addEventListener('x', () => log.push('x'), {
      signal: Object.create(controller.signal),
    });
    target.dispatchEvent(new Event('x'));
    controller.abort();
    target.dispatchEvent(new Event('x'));
    deepStrictEqual(log, ['x']);

    // One that inherits from a signal that has aborted adds nothing.
    target.addEventListener('y', () => log.push('y'), {
      signal: Object.create(AbortSignal.abort()),
    });
    target.dispatchEvent(new Event('y'));
    deepStrictEqual(log, ['x']);

    throws(
      () =>
        target.addEventListener('z', () => {}, {
          signal: new Proxy(controller.signal, {}),
        }),
      { name: 'TypeError' }
    );
  },
};

export const inheritingObjectAsASource = {
  test() {
    const controller = new AbortController();
    const signal = AbortSignal.any([Object.create(controller.signal)]);
    controller.abort('why');
    strictEqual(signal.aborted, true);
    strictEqual(signal.reason, 'why');
    strictEqual(
      AbortSignal.any([Object.create(AbortSignal.abort('now'))]).reason,
      'now'
    );
  },
};

export const inheritingObjectAsAWaitSignal = {
  async test() {
    const controller = new AbortController();
    const waiting = scheduler.wait(1e9, {
      signal: Object.create(controller.signal),
    });
    controller.abort('why');
    let reason;
    try {
      await waiting;
    } catch (error) {
      reason = error;
    }
    // The exception native code derived from the reason.
    strictEqual(reason instanceof Error, true);
    strictEqual(reason.message, 'why');
  },
};

// Without workers_api_getters_setters_on_prototype, `aborted` and `reason`
// are own properties of the signal, which an inheriting object reads.
// Otherwise they are accessors of AbortSignal.prototype, which brand-check
// their receiver. Methods always do.
export const readingThroughAnInheritingObject = {
  test() {
    const controller = new AbortController();
    const object = Object.create(controller.signal);
    if (gettersOnPrototype) {
      throws(() => object.aborted, illegalInvocation);
      throws(() => object.reason, illegalInvocation);
    } else {
      strictEqual(object.aborted, false);
      controller.abort('why');
      strictEqual(object.aborted, true);
      strictEqual(object.reason, 'why');
    }
    throws(() => object.throwIfAborted(), illegalInvocation);
    throws(() => object.onabort, illegalInvocation);
  },
};
