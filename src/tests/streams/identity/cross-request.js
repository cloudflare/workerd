// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// An identity stream made in one request and used from another. Each test
// makes the stream in one SELF request (/cross-request/origin) and uses it
// in another (/cross-request/settle), which reports what it observed.
//
// DIVERGENCE (ledger #28): C++ binds the stream's two sides to the request
// that made them, so another request's use of either rejects. A TypeScript
// identity stream holds only JavaScript state, which any request can use.

import { deepStrictEqual, ok, strictEqual } from 'node:assert';
import { usingTsImpl } from 'which-impl';

const sessions = new Map();
let nextSession = 0;

// What a promise, or a function that may throw, settles to.
async function observe(fn) {
  try {
    const value = await fn();
    return { value };
  } catch (error) {
    return { error: error.name, message: error.message };
  }
}

function origin() {
  const { readable, writable } = new IdentityTransformStream();
  return { readable, writer: writable.getWriter() };
}

async function settle({ readable, writer }) {
  const read = observe(() => readable.getReader().read());
  const close = observe(() => writer.close());
  return { close: await close, read: await read };
}

// Serves /cross-request/origin and /cross-request/settle for the SELF
// binding (main.js).
export async function crossRequestResponse(url) {
  const id = url.searchParams.get('id');
  if (url.pathname === '/cross-request/origin') {
    sessions.set(id, origin());
    return new Response('origin complete');
  }
  const session = sessions.get(id);
  sessions.delete(id);
  return Response.json(await settle(session));
}

async function run(env) {
  const query = new URLSearchParams({ id: String(nextSession++) });
  const made = await env.SELF.fetch(
    `http://example.org/cross-request/origin?${query}`
  );
  strictEqual(await made.text(), 'origin complete');
  const settled = await env.SELF.fetch(
    `http://example.org/cross-request/settle?${query}`
  );
  return settled.json();
}

const DIFFERENT_REQUEST =
  'Cannot perform I/O on behalf of a different request. ';

// The writer's close() and a read of the readable, from a request other than
// the one that made the stream and its writer.
export const crossRequestClose = {
  async test(_controller, env) {
    const { close, read } = await run(env);
    if (usingTsImpl) {
      // The close resolves with undefined, which JSON drops.
      deepStrictEqual(close, {});
      deepStrictEqual(read, { value: { done: true } });
    } else {
      for (const { error, message } of [close, read]) {
        strictEqual(error, 'Error');
        ok(message.startsWith(DIFFERENT_REQUEST), message);
      }
    }
  },
};
