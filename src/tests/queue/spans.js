// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// The queue calls whose user trace spans spans-tail.js checks. This worker
// streams its trail to that tail worker, whose test calls each entrypoint
// here through a service binding. Each call is one invocation, which the
// tail tells apart by its entrypoint. The worker has no tests of its own, so
// only the tail's calls produce invocations.

import { env } from 'cloudflare:workers';

export const spanSend = {
  async fetch() {
    await env.QUEUE.send('a', { contentType: 'text' });
    return new Response('ok');
  },
};

export const spanSendBatch = {
  async fetch() {
    await env.QUEUE.sendBatch([{ body: 'a', contentType: 'text' }]);
    return new Response('ok');
  },
};

export const spanMetrics = {
  async fetch() {
    await env.QUEUE.metrics();
    return new Response('ok');
  },
};

// Answers 'ok' when `call` throws or rejects, as a failed call does.
async function failing(call) {
  try {
    await call();
  } catch {
    return new Response('ok');
  }
  return new Response('no error');
}

// spans-backend.js answers a message whose text is "fail" with a 503.
export const spanSendFailed = {
  fetch() {
    return failing(() => env.QUEUE.send('fail', { contentType: 'text' }));
  },
};

export const spanSendBatchFailed = {
  fetch() {
    return failing(() =>
      env.QUEUE.sendBatch([{ body: 'fail', contentType: 'text' }])
    );
  },
};

// Fails before it makes a request.
export const spanSendInvalid = {
  fetch() {
    return failing(() => env.QUEUE.send(undefined));
  },
};
