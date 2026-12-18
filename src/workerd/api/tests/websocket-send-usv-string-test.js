// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

import { strictEqual } from 'node:assert';

async function sendAndReceive(message) {
  const [client, server] = Object.values(new WebSocketPair());
  client.accept();
  server.accept();
  const received = new Promise((resolve) => {
    client.addEventListener('message', (event) => resolve(event.data));
  });
  server.send(message);
  const data = await received;
  client.close();
  server.close();
  return data;
}

export const sendsLoneSurrogates = {
  async test(ctrl, env) {
    const received = await sendAndReceive('a\ud800b\udc00');
    if (env.expectUsvString) {
      // Each lone surrogate is sent as U+FFFD.
      strictEqual(received, 'a�b�');
    } else {
      // Each lone surrogate is sent as its three WTF-8 bytes, which aren't valid UTF-8, so the
      // receiver decodes each byte as U+FFFD.
      strictEqual(received, 'a���b���');
    }
  },
};

export const sendsPairedSurrogatesUnchanged = {
  async test() {
    strictEqual(await sendAndReceive('😀'), '😀');
  },
};
