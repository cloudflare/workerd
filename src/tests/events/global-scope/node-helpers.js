// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// The node:events helpers that take an EventTarget accept the global only
// where it is one, under the TypeScript EventTarget (D-11). They see none
// of its listeners.

import { deepStrictEqual, strictEqual, throws } from 'node:assert';
import { getEventListeners, listenerCount } from 'node:events';
import { usingTsImpl } from 'which-impl';

export const globalAsAnEmitter = {
  test() {
    const listener = () => {};
    addEventListener('global-helpers', listener);
    try {
      if (usingTsImpl) {
        strictEqual(listenerCount(globalThis, 'global-helpers'), 0);
        deepStrictEqual(getEventListeners(globalThis, 'global-helpers'), []);
      } else {
        throws(() => listenerCount(globalThis, 'global-helpers'), {
          code: 'ERR_INVALID_ARG_TYPE',
        });
        throws(() => getEventListeners(globalThis, 'global-helpers'), {
          code: 'ERR_INVALID_ARG_TYPE',
        });
      }
    } finally {
      removeEventListener('global-helpers', listener);
    }
  },
};
