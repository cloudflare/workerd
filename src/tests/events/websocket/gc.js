// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// A WebSocket that JavaScript no longer references still delivers its
// events to the listeners added to it: the runtime's reference to the
// socket keeps its wrapper alive, which holds them under the TypeScript
// EventTarget.

import { strictEqual } from 'node:assert';

export const droppedSocketKeepsItsListeners = {
  async test() {
    const { promise, resolve } = Promise.withResolvers();
    const b = (() => {
      const [a, b] = Object.values(new WebSocketPair());
      a.accept();
      b.accept();
      a.addEventListener('message', (event) => {
        // Closes the end that no variable holds.
        event.target.close();
        resolve(event.data);
      });
      return b;
    })();
    gc();
    b.send('after gc');
    strictEqual(await promise, 'after gc');
    b.close();
  },
};
