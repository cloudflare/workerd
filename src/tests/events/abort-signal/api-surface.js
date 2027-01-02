// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// AbortSignal is an EventTarget on both implementations, and its listener
// methods are EventTarget.prototype's. Only the TypeScript EventTarget makes
// the interface object inherit from EventTarget (event-target ledger row 2).

import { strictEqual } from 'node:assert';
import { usingTsImpl } from 'which-impl';

export const inheritance = {
  test() {
    const { signal } = new AbortController();
    strictEqual(signal instanceof EventTarget, true);
    strictEqual(
      Object.getPrototypeOf(AbortSignal.prototype),
      EventTarget.prototype
    );
    strictEqual(
      Object.getPrototypeOf(AbortSignal),
      usingTsImpl ? EventTarget : Function.prototype
    );
    strictEqual(
      signal.addEventListener,
      EventTarget.prototype.addEventListener
    );
    strictEqual(signal.dispatchEvent, EventTarget.prototype.dispatchEvent);
    strictEqual(Object.prototype.toString.call(signal), '[object AbortSignal]');
  },
};
