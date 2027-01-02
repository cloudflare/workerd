// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// The message events the runtime fires at an accepted WebSocket reach its
// listeners in registration order, with onmessage in its place: a
// MessageEvent whose target is the socket. (An accepted socket that is left
// open keeps the test's request from finishing, so each test closes both
// ends.)

import { deepStrictEqual } from 'node:assert';

export const messageReachesTheListeners = {
  async test() {
    const [a, b] = Object.values(new WebSocketPair());
    a.accept();
    b.accept();
    const log = [];
    const { promise, resolve } = Promise.withResolvers();
    a.addEventListener('message', function (event) {
      log.push([
        this === a,
        event.type,
        event.data,
        event instanceof MessageEvent,
        event.target === a,
      ]);
    });
    a.onmessage = (event) => log.push(['onmessage', event.data]);
    a.addEventListener('message', resolve);
    b.send('hello');
    await promise;
    a.close();
    b.close();
    deepStrictEqual(log, [
      [true, 'message', 'hello', true, true],
      ['onmessage', 'hello'],
    ]);
  },
};
