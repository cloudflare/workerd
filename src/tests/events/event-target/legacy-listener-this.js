// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Without set_event_target_this, a function listener is called with the
// global as its receiver. An object listener's handleEvent is still called
// with the object.

import { deepStrictEqual } from 'node:assert';

export const legacyListenerReceiver = {
  test() {
    class Target extends EventTarget {}
    const seen = [];
    const listener = function () {
      seen.push(this);
    };
    const object = { handleEvent: listener };
    for (const target of [new EventTarget(), new Target()]) {
      target.addEventListener('x', listener);
      target.addEventListener('x', object);
      target.dispatchEvent(new Event('x'));
    }
    deepStrictEqual(seen, [globalThis, object, globalThis, object]);
  },
};
