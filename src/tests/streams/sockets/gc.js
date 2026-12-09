// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// A pending socket read with its reader dropped, collected over by gc()
// and then ended by socket.close(), by canceling the reader, or by the
// peer's EOF. Each ends as it does without the gc(): close and cancel
// diverge as in closeSettlesPendingRead and cancelReadableSettlesSocket.
// Requires --expose-gc (set in both cell configs).

import { connect } from 'cloudflare:sockets';
import { deepStrictEqual } from 'node:assert';
import { usingTsImpl } from 'which-impl';
import { echoAddress } from 'socket-streams';

async function collectGarbage() {
  for (let i = 0; i < 3; i++) {
    gc();
    await scheduler.wait(5);
  }
}

// A read result as { value, done } (C++ leaves value out at EOF), or the
// rejection's name and message.
async function outcome(read) {
  try {
    const { value, done } = await read;
    return { value, done };
  } catch (e) {
    return { name: e.name, message: e.message };
  }
}

const DONE = { value: undefined, done: true };

// Starts a read on a fresh echo socket and returns it with only what
// `keep` picks, plus a WeakRef for closing the socket afterwards. A frame
// of its own, so the socket and reader don't stay in the caller's.
async function pendingRead(env, keep) {
  const socket = connect(echoAddress(env));
  await socket.opened;
  const reader = socket.readable.getReader();
  return {
    read: reader.read(),
    kept: keep(socket, reader),
    socketRef: new WeakRef(socket),
  };
}

// Collects over the pending read, ends it with `end`, and closes the
// socket if it is still around.
async function readEndedAfterGc(env, keep, end) {
  const { read, kept, socketRef } = await pendingRead(env, keep);
  await collectGarbage();
  await end(kept);
  const result = await outcome(read);
  await socketRef.deref()?.close();
  return result;
}

// Only the socket is held; the reader is unreachable while the read waits.
export const pendingSocketReadSettlesOnCloseAfterGc = {
  async test(ctrl, env) {
    deepStrictEqual(
      await readEndedAfterGc(
        env,
        (socket) => socket,
        (socket) => socket.close()
      ),
      usingTsImpl
        ? DONE
        : { name: 'TypeError', message: 'This socket has been closed.' }
    );
  },
};

// Only the reader is held, so the socket is unreachable while the read
// waits.
export const pendingSocketReadSettlesOnCancelAfterGc = {
  async test(ctrl, env) {
    deepStrictEqual(
      await readEndedAfterGc(
        env,
        (socket, reader) => reader,
        (reader) => reader.cancel('done')
      ),
      usingTsImpl ? DONE : { name: 'Error', message: 'done' }
    );
  },
};

// Only the writer is held: closing it half-closes the socket, and the echo
// server ends its side.
export const pendingSocketReadSettlesOnPeerEofAfterGc = {
  async test(ctrl, env) {
    deepStrictEqual(
      await readEndedAfterGc(
        env,
        (socket) => socket.writable.getWriter(),
        (writer) => writer.close()
      ),
      DONE
    );
  },
};
