// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// WebSocket is an EventTarget on both implementations, and its listener
// methods are EventTarget.prototype's. Only the TypeScript EventTarget makes
// the interface object inherit from EventTarget (event-target ledger row 2).
// Its event handler attributes are accessors of WebSocket.prototype.

import { strictEqual } from 'node:assert';
import { usingTsImpl } from 'which-impl';

export const inheritance = {
  test() {
    const [ws] = Object.values(new WebSocketPair());
    strictEqual(ws instanceof EventTarget, true);
    strictEqual(
      Object.getPrototypeOf(WebSocket.prototype),
      EventTarget.prototype
    );
    strictEqual(
      Object.getPrototypeOf(WebSocket),
      usingTsImpl ? EventTarget : Function.prototype
    );
    strictEqual(ws.addEventListener, EventTarget.prototype.addEventListener);
  },
};

export const handlerAttributesAreAccessors = {
  test() {
    for (const name of ['onopen', 'onmessage', 'onclose', 'onerror']) {
      const descriptor = Object.getOwnPropertyDescriptor(
        WebSocket.prototype,
        name
      );
      strictEqual(typeof descriptor.get, 'function', name);
      strictEqual(typeof descriptor.set, 'function', name);
    }
  },
};
