// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// The cache calls whose user trace spans spans-tail.js checks. This worker
// streams its trail to that tail worker, whose test fetches /<case> here
// through a service binding, once per case; each fetch is one invocation,
// which the tail tells apart by its URL. The cache behind it is
// spans-backend.js, which answers by URL path.

const URL_BASE = 'https://example.com';

const CASES = {
  spanMatchHit: () =>
    caches.default.match(
      new Request(`${URL_BASE}/hit`, {
        headers: {
          Range: 'bytes=0-1',
          'If-None-Match': '"e"',
          'If-Modified-Since': 'Wed, 21 Oct 2020 07:28:00 GMT',
        },
      }),
      { ignoreMethod: false }
    ),

  spanMatchMiss: () => caches.default.match(`${URL_BASE}/miss`),

  spanMatchNoStatus: () => caches.default.match(`${URL_BASE}/no-status`),

  spanMatchBypass: () => caches.default.match(`${URL_BASE}/bypass`),

  spanMatchExpired: () => caches.default.match(`${URL_BASE}/expired`),

  spanMatchFailure: () =>
    caches.default.match(`${URL_BASE}/fail`).catch(() => {}),

  // A HIT whose body has no known length: a stream the backend sends chunked.
  async spanMatchHitUnknownLength() {
    const response = await caches.default.match(`${URL_BASE}/hit-stream`);
    await response.text();
  },

  spanMatchPost: () =>
    caches.default.match(new Request(`${URL_BASE}/post`, { method: 'POST' }), {
      ignoreMethod: true,
    }),

  spanMatchSkipped: () =>
    caches.default.match(new Request(`${URL_BASE}/post`, { method: 'POST' })),

  spanPut: () =>
    caches.default.put(
      `${URL_BASE}/put`,
      new Response('hello', {
        headers: {
          'Cache-Control': 'max-age=60',
          'Cache-Tag': 'a,b',
          ETag: '"e"',
          Expires: 'Wed, 21 Oct 2037 07:28:00 GMT',
          'Last-Modified': 'Wed, 21 Oct 2020 07:28:00 GMT',
        },
      })
    ),

  // A body of unknown length, so the payload has none either.
  spanPutStream: () =>
    caches.default.put(
      `${URL_BASE}/put-stream`,
      new Response(
        new ReadableStream({
          start(c) {
            c.enqueue(new TextEncoder().encode('hello'));
            c.close();
          },
        })
      )
    ),

  spanPut200: () =>
    caches.default.put(`${URL_BASE}/put-200`, new Response(null)),

  spanPut500: () =>
    caches.default.put(`${URL_BASE}/put-500`, new Response(null)),

  spanPutFailure: () =>
    caches.default.put(`${URL_BASE}/fail`, new Response(null)).catch(() => {}),

  spanPutTooLarge: () =>
    caches.default.put(`${URL_BASE}/too-large`, new Response(null)),

  spanPutRefused: () =>
    caches.default
      .put(`${URL_BASE}/refused`, new Response('x', { status: 206 }))
      .catch(() => {}),

  // Refused for its Vary: *, which put() checks before it tags the span with
  // the payload's headers.
  spanPutVary: () =>
    caches.default
      .put(
        `${URL_BASE}/vary`,
        new Response('x', {
          headers: { Vary: '*', 'Cache-Control': 'max-age=60', ETag: '"e"' },
        })
      )
      .catch(() => {}),

  spanPut304: () =>
    caches.default.put(
      `${URL_BASE}/not-modified`,
      new Response(null, { status: 304 })
    ),

  spanDelete: () => caches.default.delete(`${URL_BASE}/delete`),

  spanDelete204: () =>
    caches.default.delete(`${URL_BASE}/delete-204`).catch(() => {}),

  spanDelete500: () =>
    caches.default.delete(`${URL_BASE}/delete-500`).catch(() => {}),

  spanDeleteFailure: () =>
    caches.default.delete(`${URL_BASE}/fail`).catch(() => {}),

  spanDeleteMissing: () =>
    caches.default.delete(`${URL_BASE}/missing`, { ignoreMethod: true }),

  spanDeleteLimited: () =>
    caches.default.delete(`${URL_BASE}/limited`).catch(() => {}),
};

export default {
  async fetch(request) {
    const name = new URL(request.url).pathname.slice(1);
    const run = CASES[name];
    if (run === undefined) throw new Error(`no case ${name}`);
    await run();
    return new Response('ok');
  },
};
