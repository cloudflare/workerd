// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0
//
// A socket's `closed` settles when the peer disconnects, even if GC runs while the application is
// waiting for it. Nothing reads these sockets, so only the disconnect can settle `closed`, and
// while the application waits, the socket is reachable only from what awaits `closed`. The peer
// collects garbage before it disconnects, so if nothing rooted `closed`, GC would collect the
// socket together with its awaiter, and the test would fail with "Promise will never complete".

import { strictEqual } from 'assert';

// Collects garbage, then ends the connection by returning. The test that connected is waiting on
// its socket's `closed` by then: nothing is delivered here until it has given up the event loop.
export default {
  connect(socket) {
    gc();
  },
};

export const closedSettlesWhileTheSocketIsAwaited = {
  async test(ctrl, env) {
    const socket = env.SELF.connect('localhost:1');
    await socket.closed;
    strictEqual(socket.readable.locked, false);
  },
};

export const closedSettlesWhenOnlyItsStreamsAreKept = {
  async test(ctrl, env) {
    const { readable, writable, closed } = env.SELF.connect('localhost:1');
    await closed;
    strictEqual(readable.locked, false);
    strictEqual(writable.locked, false);
  },
};

export const closedSettlesWhenOnlyItIsKept = {
  async test(ctrl, env) {
    await env.SELF.connect('localhost:1').closed;
  },
};
