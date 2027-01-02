// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Without workers_api_getters_setters_on_prototype, srcElement reads the
// current target: the target during dispatch, and null outside it, where
// target and currentTarget stay the target.

import { deepStrictEqual, strictEqual } from 'node:assert';

export const legacySrcElement = {
  test() {
    const target = new EventTarget();
    const event = new Event('x');
    let during;
    target.addEventListener('x', (e) => {
      during = [e.srcElement, e.target, e.currentTarget];
    });
    target.dispatchEvent(event);
    deepStrictEqual(during, [target, target, target]);
    strictEqual(event.srcElement, null);
    strictEqual(event.target, target);
    strictEqual(event.currentTarget, target);
  },
};
