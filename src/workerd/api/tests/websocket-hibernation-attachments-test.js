// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

import assert from 'node:assert/strict';
import { DurableObject } from 'cloudflare:workers';

export class AttachmentTest extends DurableObject {
  fetch(request) {
    const [client, server] = Object.values(new WebSocketPair());
    const state = this.ctx;
    if (request.url.endsWith('/async-close')) {
      server.serializeAttachment({ delayed: true });
      state.acceptWebSocket(server, ['delayed']);
      assert.ok(state.getWebSockets().includes(server));
      assert.strictEqual(state.getWebSockets('delayed')[0], server);
    } else {
      server.serializeAttachment({
        get value() {
          state.acceptWebSocket(server, ['getter']);
          return 42;
        },
      });
      const [accepted] = state.getWebSockets('getter');
      assert.deepStrictEqual(accepted.deserializeAttachment(), { value: 42 });
    }
    return new Response(null, { status: 101, webSocket: client });
  }

  async webSocketClose(ws, code, reason) {
    if (ws.deserializeAttachment().delayed) {
      // Give sync() a write to flush before the handler sends its Close.
      await this.ctx.storage.put('reason', reason);
      await this.ctx.storage.sync();
      ws.close(4001, 'after storage');
      return;
    }
    ws.close(1000, 'Hibernatable close from DO');
  }
}

async function closeWebSocket(env, path) {
  const obj = env.ns.get(env.ns.idFromName(path));
  const { webSocket } = await obj.fetch(`http://example.com/${path}`, {
    headers: { Upgrade: 'websocket' },
  });
  assert.ok(webSocket);
  webSocket.accept();
  const closed = new Promise((resolve) => {
    webSocket.addEventListener('close', resolve, { once: true });
  });
  webSocket.close(1000, 'bye from Worker!');
  return closed;
}

export const asyncClose = {
  async test(ctrl, env) {
    const close = await closeWebSocket(env, 'async-close');
    assert.strictEqual(close.code, 4001);
    assert.strictEqual(close.reason, 'after storage');
  },
};

export const acceptDuringSerialization = {
  async test(ctrl, env) {
    const close = await closeWebSocket(env, 'accept-during-serialization');
    assert.strictEqual(close.code, 1000);
    assert.strictEqual(close.reason, 'Hibernatable close from DO');
  },
};
