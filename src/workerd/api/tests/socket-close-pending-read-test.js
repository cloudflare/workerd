// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0
//
// Socket.close() must settle a pending read() without waiting for the writable to flush. The peer
// never reads, so a write to it stays blocked, and with it close()'s flush, until the test
// releases the peer.

import { strictEqual } from 'assert';

const { promise: peerReleased, resolve: releasePeer } = Promise.withResolvers();

// Ends the connection by returning, once the test releases it.
export default {
  async connect(socket) {
    await peerReleased;
  },
};

export const closeSettlesPendingReadBeforeFlush = {
  async test(ctrl, env) {
    const socket = env.SELF.connect('localhost:1');
    await socket.opened;

    const writer = socket.writable.getWriter();
    let writeSettled = false;
    writer
      .write(new Uint8Array(1 << 20))
      .finally(() => {
        writeSettled = true;
      })
      .catch(() => {});
    writer.releaseLock();

    const read = socket.readable
      .getReader()
      .read()
      .catch(() => {});
    const closed = socket.close();

    await read;
    strictEqual(writeSettled, false);

    releasePeer();
    await closed;
  },
};
