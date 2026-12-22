// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Closing one end fires a CloseEvent at the other's close listeners and
// onclose.

import { deepStrictEqual } from 'node:assert';

export const closeReachesTheOtherEnd = {
  async test() {
    const [a, b] = Object.values(new WebSocketPair());
    a.accept();
    b.accept();
    const log = [];
    const { promise, resolve } = Promise.withResolvers();
    b.onclose = (event) => log.push(['onclose', event.code]);
    b.addEventListener('close', (event) => {
      log.push([
        event.type,
        event.code,
        event.reason,
        event instanceof CloseEvent,
        event.target === b,
      ]);
      resolve();
    });
    a.close(1000, 'bye');
    await promise;
    b.close(1000, 'bye');
    deepStrictEqual(log, [
      ['onclose', 1000],
      ['close', 1000, 'bye', true, true],
    ]);
  },
};
