// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

import assert from 'node:assert/strict';
import { DurableObject } from 'cloudflare:workers';

export class RegistrationTest extends DurableObject {
  fetch(request) {
    if (request.url.endsWith('/couple')) {
      // Retain both ends and leave the server end unaccepted.
      this.pair = new WebSocketPair();
      return new Response(null, { status: 101, webSocket: this.pair[1] });
    }

    // The response has coupled the client end, but its peer is still unaccepted.
    const [server, client] = Object.values(this.pair);
    assert.throws(() => this.ctx.acceptWebSocket(client), TypeError);
    server.accept();
    server.close();
    return Response.json(this.ctx.getWebSockets().length);
  }
}

export const acceptReleased = {
  async test(ctrl, env) {
    const obj = env.ns.get(env.ns.idFromName('accept-released'));
    const upgrade = { headers: { Upgrade: 'websocket' } };
    const { webSocket } = await obj.fetch('http://example.com/couple', upgrade);
    webSocket.accept({ allowHalfOpen: true });
    const response = await obj.fetch(
      'http://example.com/accept-released',
      upgrade
    );
    webSocket.close();
    assert.strictEqual(await response.json(), 0);
  },
};
