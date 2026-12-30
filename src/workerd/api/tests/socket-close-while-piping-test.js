// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0
//
// Socket.close() must abort the writable even while a pipe is writing to it, although flushing a
// writable that is being piped to fails. The aborted writable ends the pipe.

import { ok, rejects } from 'assert';

// Created by the test, so that the peer's connect() handler settles it in the test's request.
let firstChunkReceived;

export default {
  async connect(socket) {
    const { localAddress } = await socket.opened;
    const reader = socket.readable.getReader();
    if (localAddress.startsWith('upstream:')) {
      // Sends one chunk, then keeps the connection open, so the pipe never ends by itself.
      const writer = socket.writable.getWriter();
      await writer.write(new Uint8Array([1, 2, 3]));
      writer.releaseLock();
    } else {
      await reader.read();
      firstChunkReceived.resolve();
    }
    try {
      while (!(await reader.read()).done) {
        // Drain until the peer closes.
      }
    } catch {
      // The peer may reset the connection instead of closing it.
    }
  },
};

export const closeWhilePipingAbortsWritable = {
  async test(ctrl, env) {
    firstChunkReceived = Promise.withResolvers();

    const upstream = env.SELF.connect('upstream:1');
    const sink = env.SELF.connect('sink:1');
    await Promise.all([upstream.opened, sink.opened]);

    const pipe = upstream.readable.pipeTo(sink.writable);
    pipe.catch(() => {});
    await firstChunkReceived.promise;

    await sink.close();
    // Whether `closed` rejects depends on whether the stream implementation can flush while a
    // pipe writes to it.
    await sink.closed.catch(() => {});
    await rejects(pipe, (error) => {
      ok(error.message === 'This socket has been closed.', error.message);
      return true;
    });
    await upstream.close();
  },
};
