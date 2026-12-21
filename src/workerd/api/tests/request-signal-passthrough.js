// Copyright (c) 2025 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0
import { WorkerEntrypoint } from 'cloudflare:workers';
import assert from 'node:assert';

let reqSignalReason = null;
let rpcSignalReason = null;
let rpcHandlerReady = false;
let rpcSignalSaved = false;

async function waitFor(predicate) {
  while (!predicate()) {
    await scheduler.wait(0);
  }
}

export class OtherServer extends WorkerEntrypoint {
  async echo(val) {
    return val;
  }

  async saveReqReason(req) {
    rpcSignalReason = req.signal.reason?.message;
    rpcSignalSaved = true;
  }
}

export class Server extends WorkerEntrypoint {
  async fetch(req) {
    // req.signal is in the "this signal" slot. Because request_signal_passthrough is set, there is
    // no special handling.
    req.signal.onabort = () => {
      // If we're here we know that the reason is filled in on req.signal
      reqSignalReason = req.signal.reason.message;

      // Ensure that the incoming request signal is in the "signal" slot, which is the one we
      // actually serialize currently.
      const newReq = req.clone();

      // And if the signal really is included in serialization, OtherServer will be able to read
      // the reason.
      this.ctx.waitUntil(this.env.OtherServer.saveReqReason(newReq));
    };
    rpcHandlerReady = true;

    // Just hang and wait for the client to give up
    await scheduler.wait(86400);
  }
}

export const requestPassedOverRpcIncludesSignal = {
  async test(ctrl, env, ctx) {
    rpcHandlerReady = false;
    rpcSignalSaved = false;
    const ac = new AbortController();
    const req = env.Server.fetch('http://example.com', { signal: ac.signal });
    const rejection = assert.rejects(() => req, {
      name: 'AbortError',
      message: 'The operation was aborted',
    });

    // Wait until Server has installed req.signal.onabort before aborting, so
    // slow sanitizer runs cannot disconnect before the listener exists.
    await waitFor(() => rpcHandlerReady);
    ac.abort();
    await rejection;

    // Wait for OtherServer.saveReqReason() (launched from Server's waitUntil()
    // on disconnect) to run; a single scheduler.wait(0) can resolve before the
    // RPC completes if a busy poll advances timers mid-burst.
    await waitFor(() => rpcSignalSaved);

    assert.strictEqual(reqSignalReason, 'The client has disconnected');
    assert.strictEqual(rpcSignalReason, 'The client has disconnected');
  },
};
