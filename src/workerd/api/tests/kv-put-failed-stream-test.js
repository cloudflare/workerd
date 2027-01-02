// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0
import { ok, rejects, strictEqual } from 'node:assert';

// Stands in for the KV store: records how reading each put() body went.
const uploads = new Map();

export default {
  async fetch(request, env) {
    const url = new URL(request.url);
    const key = url.searchParams.get('key');
    if (url.pathname === '/result') {
      return new Response(uploads.get(key) ?? 'nothing');
    }
    if (url.pathname === '/stream') {
      return new Response(source(env, key, url.searchParams.has('fail')));
    }
    const name = url.pathname.slice(1);
    const decoder = new TextDecoder();
    let text = '';
    // A cancelled request may never fail the read below, only abort the signal.
    request.signal.addEventListener('abort', () => {
      if (uploads.get(name) === 'receiving') uploads.set(name, 'aborted');
    });
    try {
      for await (const chunk of request.body) {
        text += decoder.decode(chunk, { stream: true });
        uploads.set(name, 'receiving');
      }
      uploads.set(name, `stored:${text}`);
    } catch {
      uploads.set(name, 'failed');
    }
    return new Response();
  },
};

// What the store has made of the upload of `key` so far.
async function result(env, key) {
  const res = await env.MOCK.fetch(`http://mock/result?key=${key}`);
  return await res.text();
}

// Waits for part of the upload of `key` to reach the store.
async function received(env, key) {
  while ((await result(env, key)) === 'nothing');
}

// A stream of unknown length for the upload of `key`: one chunk, then, once the
// store has that chunk, either the end or an error.
function source(env, key, fail) {
  let pulls = 0;
  return new ReadableStream({
    async pull(controller) {
      if (pulls++ === 0) {
        controller.enqueue(new TextEncoder().encode('partial'));
        return;
      }
      await received(env, key);
      if (fail) controller.error(new Error('source failed'));
      else controller.close();
    },
  });
}

async function assertNotStored(env, key) {
  let outcome;
  do {
    outcome = await result(env, key);
  } while (outcome === 'receiving');
  ok(['failed', 'aborted'].includes(outcome), outcome);
}

export const failedStreamIsNotStored = {
  async test(_, env) {
    await rejects(env.KV.put('js', source(env, 'js', true)), {
      message: 'source failed',
    });
    await assertNotStored(env, 'js');

    const identity = new IdentityTransformStream();
    const put = env.KV.put('identity', identity.readable);
    const writer = identity.writable.getWriter();
    await writer.write(new TextEncoder().encode('partial'));
    await received(env, 'identity');
    const aborted = writer.abort(new Error('writer aborted'));
    await rejects(put);
    await aborted;
    await assertNotStored(env, 'identity');

    // A native stream takes a different pump.
    const res = await env.MOCK.fetch('http://mock/stream?key=native&fail');
    await rejects(env.KV.put('native', res.body));
    await assertNotStored(env, 'native');
  },
};

export const completeStreamIsStored = {
  async test(_, env) {
    await env.KV.put('js-ok', source(env, 'js-ok', false));
    strictEqual(await result(env, 'js-ok'), 'stored:partial');

    const res = await env.MOCK.fetch('http://mock/stream?key=native-ok');
    await env.KV.put('native-ok', res.body);
    strictEqual(await result(env, 'native-ok'), 'stored:partial');
  },
};
