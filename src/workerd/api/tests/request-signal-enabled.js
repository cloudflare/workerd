// Copyright (c) 2025 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0
import { DurableObject, WorkerEntrypoint } from 'cloudflare:workers';
import assert from 'node:assert';

export class AbortTracker extends DurableObject {
  async getAborted(key) {
    return this.ctx.storage.get(key);
  }
  async setAborted(key, value) {
    await this.ctx.storage.put(key, value);
  }
}

let reqSignalReason = null;
let rpcSignalReason = null;
let rpcSignalSaved = false;
let otherServerStarted = false;
let subrequestCompleted = false;
const readyHandlers = new Set();
const abortedHandlers = new Set();

async function waitFor(predicate) {
  while (!predicate()) {
    await scheduler.wait(0);
  }
}

export class OtherServer extends WorkerEntrypoint {
  async fetch(req) {
    otherServerStarted = true;
    await waitFor(
      () => abortedHandlers.has('triggerSubrequest') || req.signal.aborted
    );
    if (req.signal.aborted) {
      throw req.signal.reason;
    }
    return new Response('completed');
  }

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
    const key = new URL(req.url).pathname.slice(1);
    if (key === 'passIncomingRequestOverRpc') {
      return this.passIncomingRequestOverRpc(req);
    }

    let abortTracker = this.env.AbortTracker.get(
      this.env.AbortTracker.idFromName('AbortTracker')
    );
    await abortTracker.setAborted(key, false);

    req.signal.onabort = () => {
      this.ctx.waitUntil(
        abortTracker.setAborted(key, true).finally(() => {
          abortedHandlers.add(key);
        })
      );
    };

    const result = this[key](req);
    readyHandlers.add(key);
    return result;
  }

  async valid() {
    return new Response('hello world');
  }

  async error() {
    throw new Error('boom');
  }

  async hang() {
    for (;;) {
      await scheduler.wait(86400);
    }
  }

  async hangAfterSendingSomeData() {
    const { readable, writable } = new IdentityTransformStream();
    this.ctx.waitUntil(this.sendSomeData(writable));

    return new Response(readable);
  }

  async sendSomeData(writable) {
    const writer = writable.getWriter();
    const enc = new TextEncoder();
    await writer.write(enc.encode('hello world'));
    await this.hang();
  }

  async triggerSubrequest(req) {
    this.ctx.waitUntil(this.callOtherServer(req));
    await this.hang();
  }

  async callOtherServer(req) {
    const key = 'subrequest';

    let abortTracker = this.env.AbortTracker.get(
      this.env.AbortTracker.idFromName('AbortTracker')
    );

    const passedThroughReq = new Request(req);
    passedThroughReq.onabort = () => {
      this.ctx.waitUntil(abortTracker.setAborted(key, true));
    };

    try {
      const res = await this.env.OtherServer.fetch(passedThroughReq);
      const text = await res.text();

      if (text == 'completed') {
        await abortTracker.setAborted(key, false);
      }
    } finally {
      subrequestCompleted = true;
    }
  }

  async passIncomingRequestOverRpc(req) {
    // req.signal is in the "this signal" slot. It's an incoming request signal so it has the
    // IGNORE_FOR_SUBREQUESTS flag set.
    req.signal.onabort = () => {
      // If we're here we know that the reason is filled in on req.signal
      reqSignalReason = req.signal.reason.message;

      // Ensure that the incoming request signal is in the "signal" slot, which is the one we
      // actually serialize currently.
      const newReq = req.clone();

      // Since the signal is not included in serialization, OtherServer won't be able to read the
      // reason.
      this.ctx.waitUntil(this.env.OtherServer.saveReqReason(newReq));
    };
    readyHandlers.add('passIncomingRequestOverRpc');

    // Just hang and wait for the client to give up
    await scheduler.wait(86400);
  }
}

export const noAbortOnSimpleResponse = {
  async test(ctrl, env, ctx) {
    let abortTracker = env.AbortTracker.get(
      env.AbortTracker.idFromName('AbortTracker')
    );

    const req = env.Server.fetch('http://example.com/valid');

    const res = await req;
    assert.strictEqual(await res.text(), 'hello world');
    assert.strictEqual(await abortTracker.getAborted('valid'), false);
  },
};

export const noAbortIfServerThrows = {
  async test(ctrl, env, ctx) {
    let abortTracker = env.AbortTracker.get(
      env.AbortTracker.idFromName('AbortTracker')
    );

    const req = env.Server.fetch('http://example.com/error');

    await assert.rejects(() => req, { name: 'Error', message: 'boom' });
    assert.strictEqual(await abortTracker.getAborted('error'), false);
  },
};

export const abortIfClientAbandonsRequest = {
  async test(ctrl, env, ctx) {
    let abortTracker = env.AbortTracker.get(
      env.AbortTracker.idFromName('AbortTracker')
    );

    readyHandlers.delete('hang');
    abortedHandlers.delete('hang');
    // This endpoint never generates a response, so abort once it has registered req.signal.onabort.
    const ac = new AbortController();
    const req = env.Server.fetch('http://example.com/hang', {
      signal: ac.signal,
    });
    const rejection = assert.rejects(() => req, {
      name: 'AbortError',
      message: 'The operation was aborted',
    });

    await waitFor(() => readyHandlers.has('hang'));
    ac.abort();
    await rejection;

    await waitFor(() => abortedHandlers.has('hang'));
    assert.strictEqual(await abortTracker.getAborted('hang'), true);
  },
};

export const abortIfClientCancelsReadingResponse = {
  async test(ctrl, env, ctx) {
    let abortTracker = env.AbortTracker.get(
      env.AbortTracker.idFromName('AbortTracker')
    );

    abortedHandlers.delete('hangAfterSendingSomeData');
    // This endpoint begins generating a response but then hangs
    const req = env.Server.fetch('http://example.com/hangAfterSendingSomeData');
    const res = await req;
    const reader = res.body.getReader();

    const { value, done } = await reader.read();
    assert.strictEqual(new TextDecoder().decode(value), 'hello world');
    assert.ok(!done);

    // Give up reading
    await reader.cancel();

    // Wait for the server's disconnect waitUntil() to update AbortTracker.
    await waitFor(() => abortedHandlers.has('hangAfterSendingSomeData'));

    assert.strictEqual(
      await abortTracker.getAborted('hangAfterSendingSomeData'),
      true
    );
  },
};

export const abortedRequestDoesNotAbortSubrequest = {
  async test(ctrl, env, ctx) {
    let abortTracker = env.AbortTracker.get(
      env.AbortTracker.idFromName('AbortTracker')
    );

    readyHandlers.delete('triggerSubrequest');
    abortedHandlers.delete('triggerSubrequest');
    otherServerStarted = false;
    subrequestCompleted = false;
    // This endpoint starts a subrequest to OtherServer that waits until the
    // parent abort is observed. Abort once onabort is registered and the
    // subrequest is in flight.
    const ac = new AbortController();
    const req = env.Server.fetch('http://example.com/triggerSubrequest', {
      signal: ac.signal,
    });
    const rejection = assert.rejects(() => req, {
      name: 'AbortError',
      message: 'The operation was aborted',
    });

    await waitFor(
      () => readyHandlers.has('triggerSubrequest') && otherServerStarted
    );
    ac.abort();
    await rejection;

    await waitFor(() => abortedHandlers.has('triggerSubrequest'));
    assert.strictEqual(
      await abortTracker.getAborted('triggerSubrequest'),
      true
    );

    // Then make sure that the subrequest wasn't also aborted
    await waitFor(() => subrequestCompleted);
    assert.strictEqual(await abortTracker.getAborted('subrequest'), false);
  },
};

export const requestPassedOverRpcDoesNotIncludeSignal = {
  async test(ctrl, env, ctx) {
    // This test covers the case when the `request_signal_passthrough` compat flag is not set.
    // The incoming request's signal is not serialized.
    // See request-signal-passthrough.js for the corresponding test when the flag is set.

    readyHandlers.delete('passIncomingRequestOverRpc');
    rpcSignalSaved = false;
    const ac = new AbortController();
    const req = env.Server.fetch(
      'http://example.com/passIncomingRequestOverRpc',
      { signal: ac.signal }
    );
    const rejection = assert.rejects(() => req, {
      name: 'AbortError',
      message: 'The operation was aborted',
    });

    // Wait until Server has installed req.signal.onabort before aborting, so
    // slow sanitizer runs cannot disconnect before the listener exists.
    await waitFor(() => readyHandlers.has('passIncomingRequestOverRpc'));
    ac.abort();
    await rejection;

    // Wait for OtherServer.saveReqReason() (launched from Server's waitUntil()
    // on disconnect) to run; a single scheduler.wait(0) can resolve before the
    // RPC completes if a busy poll advances timers mid-burst.
    await waitFor(() => rpcSignalSaved);

    assert.strictEqual(reqSignalReason, 'The client has disconnected');
    assert.strictEqual(rpcSignalReason, undefined);
  },
};
