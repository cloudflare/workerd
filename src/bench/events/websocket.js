// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Messages between the two ends of a WebSocketPair in one isolate: the
// runtime makes a MessageEvent for each and dispatches it from C++. Each
// batch gets a new pair, closed after it, since an open socket keeps the
// request alive.

const MESSAGES = 64;

export const websocket = {
  bench(b) {
    b.run(
      `${MESSAGES} messages, sent and received`,
      async (pair) => {
        const { promise, resolve } = Promise.withResolvers();
        pair.target = pair.received + MESSAGES;
        pair.resolve = resolve;
        for (let i = 0; i < MESSAGES; i++) pair.sender.send('message');
        await promise;
      },
      {
        setup() {
          const [receiver, sender] = Object.values(new WebSocketPair());
          receiver.accept();
          sender.accept();
          const pair = {
            receiver,
            sender,
            received: 0,
            target: 0,
            resolve: null,
          };
          receiver.addEventListener('message', () => {
            if (++pair.received === pair.target) pair.resolve();
          });
          return pair;
        },
        teardown(pair) {
          pair.receiver.close();
          pair.sender.close();
        },
      }
    );
  },
};
