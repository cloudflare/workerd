// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// The node:events helpers that take an EventTarget treat a WebSocket as one
// on both implementations. workerd's EventTarget does not expose its
// listeners to them.

import { deepStrictEqual, strictEqual } from 'node:assert';
import {
  getEventListeners,
  getMaxListeners,
  listenerCount,
  setMaxListeners,
} from 'node:events';

export const listenersAreNotExposed = {
  test() {
    const [ws] = Object.values(new WebSocketPair());
    ws.addEventListener('message', () => {});
    strictEqual(listenerCount(ws, 'message'), 0);
    deepStrictEqual(getEventListeners(ws, 'message'), []);
    setMaxListeners(3, ws);
    strictEqual(getMaxListeners(ws), 3);
  },
};
