// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

import assert from 'node:assert/strict';

// With a manual reply, the client replies to the peer's Close from its close listener.
async function observeClose(env, connection, scenario, reply = 'auto') {
  const origin = `${env.SIDECAR_HOSTNAME}:${env.CLEAN_CLOSE_SERVER_PORT}`;
  const id = crypto.randomUUID();
  const path = `/${scenario}?id=${id}`;
  let ws;
  if (connection === 'fetch') {
    const response = await fetch(`http://${origin}${path}`, {
      headers: { Upgrade: 'websocket' },
    });
    assert.equal(response.status, 101);
    ws = response.webSocket;
    ws.accept(reply === 'manual' ? { allowHalfOpen: true } : undefined);
  } else {
    ws = new WebSocket(`ws://${origin}${path}`);
  }

  const events = [];
  const closed = new Promise((resolve) => {
    ws.addEventListener('close', (event) => {
      events.push({
        type: 'close',
        code: event.code,
        reason: event.reason,
        wasClean: event.wasClean,
        readyState: ws.readyState,
      });
      if (reply === 'manual') {
        ws.close(event.code, event.reason);
      }
      resolve();
    });
    ws.addEventListener('error', () => {
      events.push({
        type: 'error',
        readyState: ws.readyState,
      });
    });
  });

  const start = () => {
    if (scenario === 'peer') {
      ws.send('ready');
    } else {
      ws.close(1000, 'normal shutdown');
    }
  };
  if (connection === 'constructor') {
    ws.addEventListener('open', start, { once: true });
  } else {
    start();
  }

  await closed;
  // Keep the context alive until the peer has received our Close and TCP has
  // shut down. A close event alone precedes the outgoing pump's completion.
  const response = await fetch(`http://${origin}/closed?id=${id}`);
  assert.equal(response.status, 200);
  assert.deepEqual(await response.json(), {
    code: 1000,
    reason: 'normal shutdown',
  });
  return events;
}

async function expectCleanClose(env, connection, initiator, reply = 'auto') {
  const events = await observeClose(env, connection, initiator, reply);
  assert.deepEqual(events, [
    {
      type: 'close',
      code: 1000,
      reason: 'normal shutdown',
      wasClean: true,
      readyState: reply === 'manual' ? WebSocket.CLOSING : WebSocket.CLOSED,
    },
  ]);
}

export const fetchPeerClose = {
  async test(controller, env) {
    await expectCleanClose(env, 'fetch', 'peer');
  },
};

export const constructorPeerClose = {
  async test(controller, env) {
    await expectCleanClose(env, 'constructor', 'peer');
  },
};

export const fetchPeerCloseManualReply = {
  async test(controller, env) {
    await expectCleanClose(env, 'fetch', 'peer', 'manual');
  },
};

export const fetchClientClose = {
  async test(controller, env) {
    await expectCleanClose(env, 'fetch', 'client');
  },
};

export const constructorClientClose = {
  async test(controller, env) {
    await expectCleanClose(env, 'constructor', 'client');
  },
};
