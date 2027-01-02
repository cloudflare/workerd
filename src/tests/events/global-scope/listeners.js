// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Listeners of the global scope, through the global methods: a function
// listener's `this` and the event's target are the global, and removal
// works through any reference to the methods. Every test removes what it
// adds, since the global outlives it.

import { deepStrictEqual, strictEqual } from 'node:assert';

export const listenersOfTheGlobal = {
  test() {
    const log = [];
    const listener = function (event) {
      log.push([this === globalThis, event.target === globalThis]);
    };
    addEventListener('global-listeners', listener);
    try {
      strictEqual(dispatchEvent(new Event('global-listeners')), true);
      self.removeEventListener('global-listeners', listener);
      globalThis.dispatchEvent(new Event('global-listeners'));
    } finally {
      removeEventListener('global-listeners', listener);
    }
    deepStrictEqual(log, [[true, true]]);
  },
};

export const onceAndSignalOnTheGlobal = {
  test() {
    const log = [];
    const controller = new AbortController();
    addEventListener('global-once', () => log.push('once'), { once: true });
    addEventListener('global-once', () => log.push('signal'), {
      signal: controller.signal,
    });
    dispatchEvent(new Event('global-once'));
    controller.abort();
    dispatchEvent(new Event('global-once'));
    deepStrictEqual(log, ['once', 'signal']);
  },
};
