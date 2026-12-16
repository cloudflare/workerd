// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Traced by cache-async-trace.sh; async-trace-check.js checks the trace. The
// test makes a put() and, in the same turn, a fetch(), whose response the
// async trace reports under an operation the fetch's awaitIo() adopts.
// put()'s own operation must not be up for that adoption.

export default {
  // The cache, and the fetch's target.
  async fetch(request) {
    await request.arrayBuffer();
    return new Response(null, { status: request.method === 'PUT' ? 204 : 200 });
  },

  async test(ctrl, env) {
    const put = caches.default.put('https://example.com/a', new Response('x'));
    const fetched = env.SELF.fetch('http://scenario/other');
    await Promise.all([put, fetched]);
  },
};
