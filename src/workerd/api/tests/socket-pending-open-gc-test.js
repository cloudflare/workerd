// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// A socket whose request ended before `opened` settled can never be used again, so it should be
// collected. With the socket-opened-state-weak autogate off, the continuations that record the
// `opened` outcome keep it alive instead; `env.openedStateWeak` says which to expect.

import { WorkerEntrypoint } from 'cloudflare:workers';
import { rejects, strictEqual } from 'node:assert';

const ROUNDS = 20;
const kept = [];

// Closes without accepting, so a peer asking for secureTransport 'on' sees `opened` reject
// immediately in-process.
export class Rejects extends WorkerEntrypoint {
  async connect(socket) {
    await socket.close();
  }
}

// Never accepts the connection, so the peer's `opened` can't settle while the peer's request is
// alive. A connection whose peer asked for secureTransport 'on' opens only once the handler calls
// accept(), and nothing the peer writes reaches the handler before then. So the read below waits
// until the peer's request ends and its connection goes away.
export class NeverAccepts extends WorkerEntrypoint {
  async connect(socket) {
    await socket.readable
      .getReader()
      .read()
      .catch(() => {});
  }
}

export default {
  async fetch(req, env) {
    const url = new URL(req.url);
    let socket;
    if (url.pathname === '/settled') {
      // Control: wait for `opened` to settle before the request ends.
      socket = env.REJECTS.connect('db.example:5432', {
        secureTransport: 'on',
      });
      await rejects(socket.opened);
    } else {
      socket = env.NEVER_ACCEPTS.connect('db.example:5432', {
        secureTransport: 'on',
      });
    }
    kept.push(new WeakRef(socket));
    return new Response('ok');
  },
};

async function collectGarbage() {
  for (let i = 0; i < 3; i++) {
    gc();
    await scheduler.wait(1);
  }
}

async function liveAfter(env, path) {
  kept.length = 0;
  for (let i = 0; i < ROUNDS; i++) {
    const r = await env.SELF.fetch(`http://x${path}`);
    await r.text();
  }
  await collectGarbage();
  return kept.filter((w) => w.deref() !== undefined).length;
}

export const settledSocketIsCollected = {
  async test(ctrl, env) {
    strictEqual(await liveAfter(env, '/settled'), 0);
  },
};

export const socketAbandonedBeforeOpenedIsCollected = {
  async test(ctrl, env) {
    strictEqual(
      await liveAfter(env, '/pending'),
      env.openedStateWeak ? 0 : ROUNDS
    );
  },
};
