// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0
//
// A Durable Object request connect()s through a service binding to another Worker's connect
// handler, exchanges data and closes the socket. The request must then finish without waiting for
// the next event on the object.
//
// After the handler returns its response, an actor request stays open until its wait-until tasks
// finish, the actor shuts down, or a newer request takes them over. A newer request doesn't cancel
// the tasks: it ends the older request and waits on them itself. Every socket's disconnect watcher
// is such a task. If the watcher outlives the closed socket, the request stays open until a newer
// request takes the task over, or until the object is evicted.
//
// A request's trace reaches the tail handler only once the request has finished, so the test
// observes the end of each request through a self-tail. When a request hasn't finished, the test
// sends one more request to the same object to check that it ends the first one, which shows that
// a pending task, not the request itself, was holding it open.
import * as assert from 'node:assert';
import { DurableObject, WorkerEntrypoint } from 'cloudflare:workers';

// How long a request's trace, or Sink's EOF, may take before the test reports a hang. A finished
// request's trace arrives within milliseconds, so this only has to absorb a slow runner.
const TRACE_WAIT_MS = 10000;

const enc = new TextEncoder();

// URLs whose traces the tail handler has received.
const traced = new Set();

async function readAll(socket) {
  const dec = new TextDecoder();
  let result = '';
  for await (const chunk of socket.readable) {
    result += dec.decode(chunk, { stream: true });
  }
  return result + dec.decode();
}

// Reads `length` bytes and releases the reader, leaving the socket open.
async function readBytes(socket, length) {
  const reader = socket.readable.getReader();
  const dec = new TextDecoder();
  let result = '';
  let received = 0;
  while (received < length) {
    const { value, done } = await reader.read();
    assert.ok(!done, `EOF after ${received} of ${length} bytes`);
    received += value.byteLength;
    result += dec.decode(value, { stream: true });
  }
  reader.releaseLock();
  return result + dec.decode();
}

// Writes a greeting and closes its side, like a server that ends the session.
export class Greeter extends WorkerEntrypoint {
  async connect(socket) {
    const writer = socket.writable.getWriter();
    await writer.write(enc.encode('hello'));
    await writer.close();
  }
}

// Writes a greeting and keeps its side open until the client closes the connection.
export class Listener extends WorkerEntrypoint {
  async connect(socket) {
    const writer = socket.writable.getWriter();
    await writer.write(enc.encode('hello'));
    // The client's close() ends this read, with EOF or an error.
    await readAll(socket).catch(() => {});
  }
}

// Reads the client's query to EOF, then replies and closes its side, like a server that answers
// a client's terminate message.
export class Responder extends WorkerEntrypoint {
  async connect(socket) {
    const query = await readAll(socket);
    const writer = socket.writable.getWriter();
    await writer.write(enc.encode(`reply:${query}`));
    await writer.close();
  }
}

// Fails the connection.
export class Thrower extends WorkerEntrypoint {
  async connect(socket) {
    throw new Error('connection refused');
  }
}

// Large enough that the write can't complete until the server reads it.
const PAYLOAD_SIZE = 1024 * 1024;

// The number of bytes Sink received before EOF, or null until it has seen EOF. A plain value
// rather than a promise, since Sink runs in a different request from the client.
let sinkReceived = null;

// Closes its side first, then reads the client's data to EOF and reports how much arrived.
export class Sink extends WorkerEntrypoint {
  async connect(socket) {
    await socket.writable.getWriter().close();
    let received = 0;
    for await (const chunk of socket.readable) {
      received += chunk.byteLength;
    }
    sinkReceived = received;
  }
}

// Number of times HalfClose observed clean client EOF and finished its post-EOF cleanup.
let halfCloseDone = 0;

// Writes data, closes its write side, then reads the client's side to EOF and performs async
// cleanup before returning.
export class HalfClose extends WorkerEntrypoint {
  async connect(socket) {
    await socket.opened;
    const writer = socket.writable.getWriter();
    await writer.write(enc.encode('SERVER-DATA\n'));
    await writer.close();
    for await (const _ of socket.readable) {
      // discard
    }
    await scheduler.wait(1);
    halfCloseDone++;
  }
}

// Polls `predicate` every 50ms up to TRACE_WAIT_MS. Returns whether it became true, or fails with
// `message` on timeout when provided.
async function waitFor(predicate, message) {
  for (let waited = 0; !predicate() && waited < TRACE_WAIT_MS; waited += 50) {
    await scheduler.wait(50);
  }
  if (predicate()) return true;
  if (message !== undefined) assert.fail(message);
  return false;
}

// Each case opens a socket, exchanges data and ends with the socket closed.
const CASES = {
  // The server keeps its side open, so no EOF arrives before the client reads the greeting and
  // closes the socket itself.
  async 'explicit-close'(env) {
    const socket = env.LISTENER.connect('db.example:5432');
    assert.strictEqual(await readBytes(socket, 'hello'.length), 'hello');
    await socket.close();
    await socket.closed;
  },

  // The client reads to EOF and lets the server's EOF close the socket. With allowHalfOpen unset,
  // that EOF closes the client's write side, which resolves `closed`.
  async 'server-eof'(env) {
    const socket = env.GREETER.connect('db.example:5432');
    assert.strictEqual(await readAll(socket), 'hello');
    await socket.closed;
  },

  // The client half-closes after its query, then reads the reply to EOF, without calling close().
  // The EOF resolves `closed`, but on an in-process pipe the disconnect watcher would wait forever
  // unless the socket releases its connection.
  async 'client-half-close'(env) {
    const socket = env.RESPONDER.connect('db.example:5432');
    const writer = socket.writable.getWriter();
    await writer.write(enc.encode('terminate'));
    await writer.close();
    assert.strictEqual(await readAll(socket), 'reply:terminate');
    await socket.closed;
  },

  // The client's write and close are still queued when the server's EOF releases the socket's
  // connection. They must still complete: the server receives every byte.
  async 'pending-write'(env) {
    sinkReceived = null;
    const socket = env.SINK.connect('db.example:5432');
    const writer = socket.writable.getWriter();
    const written = Promise.all([
      writer.write(new Uint8Array(PAYLOAD_SIZE)),
      writer.close(),
    ]);
    assert.strictEqual(await readAll(socket), '');
    await socket.closed;
    await written;
    await waitFor(() => sinkReceived !== null, 'Sink did not observe EOF');
    assert.strictEqual(sinkReceived, PAYLOAD_SIZE);
  },

  // The client's write is still queued when the server's EOF arrives, and the client never closes
  // its writable. The socket closes its write side once the write has flushed, then releases its
  // connection: the server must still read every byte and the EOF.
  async 'pending-write-at-eof'(env) {
    sinkReceived = null;
    const socket = env.SINK.connect('db.example:5432');
    const written = socket.writable
      .getWriter()
      .write(new Uint8Array(PAYLOAD_SIZE));
    assert.strictEqual(await readAll(socket), '');
    await socket.closed;
    await written;
    await waitFor(() => sinkReceived !== null, 'Sink did not observe EOF');
    assert.strictEqual(sinkReceived, PAYLOAD_SIZE);
  },

  // The server writes data, closes its write side, and then reads the client's side to EOF, while
  // the client only reads to EOF without closing its writable. The socket's EOF teardown shuts its
  // write side down and must let the server's connect() handler observe that EOF and finish before
  // releasing the connection.
  async 'server-half-close-reads-eof'(env) {
    halfCloseDone = 0;
    const socket = env.HALF_CLOSE.connect('db.example:5432');
    assert.strictEqual(await readAll(socket), 'SERVER-DATA\n');
    await socket.closed;
    await waitFor(
      () => halfCloseDone >= 1,
      'HalfClose did not finish post-EOF cleanup'
    );
    assert.strictEqual(halfCloseDone, 1);
  },

  // The server's connect handler throws. The socket may open before the handler runs, so read
  // until the failure or EOF shows up.
  async 'handler-throws'(env) {
    const socket = env.THROWER.connect('db.example:5432');
    await socket.opened.catch(() => {});
    await readAll(socket).catch(() => {});
  },
};

export class Client extends DurableObject {
  async fetch(request) {
    const name = new URL(request.url).pathname.split('/').pop();
    await CASES[name]?.(this.env);
    return new Response('ok');
  }
}

// Sends `url` and reports whether its request finished on its own. If it didn't, sends one more
// request to the same target and reports whether that ended the first request. The newer request
// takes over any pending task rather than ending it.
async function check(fetcher, url, nextUrl) {
  const response = await fetcher.fetch(url);
  // A request's trace is only delivered once its response body has been fully read.
  assert.strictEqual(await response.text(), 'ok');
  if (await waitFor(() => traced.has(url))) {
    return { url, finished: true };
  }
  await (await fetcher.fetch(nextUrl)).text();
  return {
    url,
    finished: false,
    endedByNextEvent: await waitFor(() => traced.has(url)),
  };
}

export default {
  tail(events) {
    for (const event of events) {
      const url = event.event?.request?.url;
      // connect() events' traces carry a bare host:port, which is never a case's URL.
      if (url !== undefined) traced.add(url);
    }
  },
};

export const durableObject = {
  async test(ctrl, env) {
    const results = [];
    for (const name of Object.keys(CASES)) {
      // A separate object for each case, so that no case's request is ended by another's.
      const stub = env.CLIENT.get(env.CLIENT.idFromName(name));
      results.push(
        await check(
          stub,
          `http://do.example/${name}`,
          `http://do.example/next-event-after-${name}`
        )
      );
    }
    const hung = results.filter((result) => !result.finished);
    assert.deepStrictEqual(
      hung,
      [],
      `Durable Object requests stayed open after their socket closed: ${JSON.stringify(hung)}`
    );
  },
};
