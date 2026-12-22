// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

import { WorkerEntrypoint } from 'cloudflare:workers';

// Test worker for the UDP `connect()` handler. Each datagram flow (grouped by peer address) gets
// its own `connect()` invocation. The first datagram received on a flow gets a reply prefixed with
// `first:<protocol>:`, so the test can assert `socket.protocol` from the wire. Every datagram after
// that just gets echoed back verbatim (prefixed with `echo:`), so the test can assert that chunk
// boundaries are preserved regardless of datagram size.

const encoder = new TextEncoder();
const decoder = new TextDecoder();

export default {
  async connect(socket) {
    const reader = socket.readable.getReader();
    const writer = socket.writable.getWriter();
    let first = true;
    for (;;) {
      const { value, done } = await reader.read();
      if (done) break;
      const bytes = value;
      const text = decoder.decode(bytes);
      if (text === 'remoteAddress') {
        const { remoteAddress } = await socket.opened;
        await writer.write(encoder.encode(remoteAddress));
        continue;
      }
      if (text === 'wait-for-eof') {
        // The listener unregisters the peer before delivering idle-timeout EOF.
        const { done } = await reader.read();
        if (!done) throw new Error('Expected idle-timeout EOF');
        await writer.write(encoder.encode('timed-out'));
        return;
      }
      if (first) {
        first = false;
        const prefix = encoder.encode(`first:${socket.protocol}:`);
        const combined = new Uint8Array(prefix.length + bytes.length);
        combined.set(prefix, 0);
        combined.set(bytes, prefix.length);
        await writer.write(combined);
      } else {
        const prefix = encoder.encode('echo:');
        const combined = new Uint8Array(prefix.length + bytes.length);
        combined.set(prefix, 0);
        combined.set(bytes, prefix.length);
        await writer.write(combined);
      }
    }
  },
};

// Test worker for the UDP flow's bounded pending-bytes queue. The first datagram is a priming
// ping: it's read and echoed immediately, so the driver knows this handler is already running
// (past any isolate/module startup cost) before it fires the burst of datagrams meant to
// overflow the queue during the delay that follows.

export class BoundedQueue extends WorkerEntrypoint {
  async connect(socket) {
    const reader = socket.readable.getReader();
    const writer = socket.writable.getWriter();

    const { value: ping } = await reader.read();
    await writer.write(ping);

    await scheduler.wait(300);

    for (;;) {
      const { value, done } = await reader.read();
      if (done) break;
      await writer.write(value);
    }
  }
}
