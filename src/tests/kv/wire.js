// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Every header of one request of each kind, as the mock receives them. Other
// tests leave out the headers pinned here (see WIRE_HEADERS in harness.js).
//
// Current behaviour, pinned on purpose:
// - Every request carries CF-KV-FLPROD-405 with the request URL.
// - The mock sees `Transfer-Encoding: chunked` on every GET.
// - A put() of a string sends text/plain;charset=UTF-8, of bytes no
//   Content-Type. An empty string or ArrayBuffer is sent without a
//   Content-Length.
// - A stream is sent with a Content-Length when its length is known and
//   chunked otherwise.
//
// Header order on the wire is not observable here: the mock's Headers object
// lists headers sorted by name.

import { KV, resolved, runVectors } from 'harness';

function streamOf(chunks) {
  return new ReadableStream({
    start(controller) {
      for (const chunk of chunks) controller.enqueue(chunk);
      controller.close();
    },
  });
}

export const wireFormat = {
  async test() {
    const bytes = new TextEncoder().encode('abcde');
    await runVectors(
      EXPECTED,
      'wireFormat',
      [
        {
          name: 'get',
          run: () => KV.get('k', { type: 'json', cacheTtl: 60 }),
          responses: [{ body: '{}' }],
        },
        {
          name: 'getWithMetadata',
          run: () => KV.getWithMetadata('k'),
          responses: [{ body: 'v' }],
        },
        {
          name: 'bulk get',
          run: () => KV.get(['a', 'b']),
          responses: [{ body: '{}' }],
        },
        {
          name: 'bulk getWithMetadata with options',
          run: () => KV.getWithMetadata(['a'], { type: 'json', cacheTtl: 60 }),
          responses: [{ body: '{}' }],
        },
        {
          name: 'list',
          run: () => KV.list(),
          responses: [{ body: '{"keys":[]}' }],
        },
        {
          name: 'list with options',
          run: () => KV.list({ limit: 10, prefix: 'p', cursor: 'c' }),
          responses: [{ body: '{"keys":[]}' }],
        },
        {
          name: 'put string',
          run: () => KV.put('k', 'v'),
        },
        {
          name: 'put string with options',
          run: () =>
            KV.put('k', 'v', {
              expiration: 1,
              expirationTtl: 2,
              metadata: { m: 1 },
            }),
        },
        {
          name: 'put empty string',
          run: () => KV.put('k', ''),
        },
        {
          name: 'put number',
          run: () => KV.put('k', 123),
        },
        {
          name: 'put ArrayBuffer',
          run: () => KV.put('k', bytes.buffer.slice(0)),
        },
        {
          name: 'put empty ArrayBuffer',
          run: () => KV.put('k', new ArrayBuffer(0)),
        },
        {
          name: 'put Uint8Array subarray',
          run: () => KV.put('k', bytes.subarray(1, 4)),
        },
        {
          name: 'put stream of unknown length',
          run: () => KV.put('k', streamOf([bytes])),
        },
        {
          name: 'put stream of known length',
          run: () => KV.put('k', new Response('known').body),
        },
        {
          name: 'delete',
          run: () => KV.delete('k'),
        },
      ],
      { headers: true }
    );
  },
};

const EXPECTED = {
  wireFormat: {
    get: resolved(
      {},
      'GET https://fake-host/k?urlencoded=true&cache_ttl=60 [cf-kv-flprod-405: =url] [transfer-encoding: chunked] body=""'
    ),
    getWithMetadata: resolved(
      { value: 'v', metadata: null, cacheStatus: null },
      'GET https://fake-host/k?urlencoded=true [cf-kv-flprod-405: =url] [transfer-encoding: chunked] body=""'
    ),
    'bulk get': resolved(
      { Map: [] },
      'POST https://fake-host/bulk/get [cf-kv-flprod-405: =url] [content-length: 18] [content-type: application/json] body="{\\"keys\\":[\\"a\\",\\"b\\"]}"'
    ),
    'bulk getWithMetadata with options': resolved(
      { Map: [] },
      'POST https://fake-host/bulk/get [cf-kv-flprod-405: =url] [content-length: 64] [content-type: application/json] body="{\\"keys\\":[\\"a\\"],\\"type\\":\\"json\\",\\"withMetadata\\":true,\\"cacheTtl\\":\\"60\\"}"'
    ),
    list: resolved(
      { keys: [], cacheStatus: null },
      'GET https://fake-host [cf-kv-flprod-405: =url] [transfer-encoding: chunked] body=""'
    ),
    'list with options': resolved(
      { keys: [], cacheStatus: null },
      'GET https://fake-host?key_count_limit=10&prefix=p&cursor=c [cf-kv-flprod-405: =url] [transfer-encoding: chunked] body=""'
    ),
    'put string': resolved(
      '<undefined>',
      'PUT https://fake-host/k?urlencoded=true [cf-kv-flprod-405: =url] [content-length: 1] [content-type: text/plain;charset=UTF-8] body="v"'
    ),
    'put string with options': resolved(
      '<undefined>',
      'PUT https://fake-host/k?urlencoded=true&expiration=1&expiration_ttl=2 [cf-kv-flprod-405: =url] [cf-kv-metadata: {"m":1}] [content-length: 1] [content-type: text/plain;charset=UTF-8] body="v"'
    ),
    'put empty string': resolved(
      '<undefined>',
      'PUT https://fake-host/k?urlencoded=true [cf-kv-flprod-405: =url] [content-type: text/plain;charset=UTF-8] body=""'
    ),
    'put number': resolved(
      '<undefined>',
      'PUT https://fake-host/k?urlencoded=true [cf-kv-flprod-405: =url] [content-length: 3] [content-type: text/plain;charset=UTF-8] body="123"'
    ),
    'put ArrayBuffer': resolved(
      '<undefined>',
      'PUT https://fake-host/k?urlencoded=true [cf-kv-flprod-405: =url] [content-length: 5] body="abcde"'
    ),
    'put empty ArrayBuffer': resolved(
      '<undefined>',
      'PUT https://fake-host/k?urlencoded=true [cf-kv-flprod-405: =url] body=""'
    ),
    'put Uint8Array subarray': resolved(
      '<undefined>',
      'PUT https://fake-host/k?urlencoded=true [cf-kv-flprod-405: =url] [content-length: 3] body="bcd"'
    ),
    'put stream of unknown length': resolved(
      '<undefined>',
      'PUT https://fake-host/k?urlencoded=true [cf-kv-flprod-405: =url] [transfer-encoding: chunked] body="abcde"'
    ),
    'put stream of known length': resolved(
      '<undefined>',
      'PUT https://fake-host/k?urlencoded=true [cf-kv-flprod-405: =url] [content-length: 5] body="known"'
    ),
    delete: resolved(
      '<undefined>',
      'DELETE https://fake-host/k?urlencoded=true [cf-kv-flprod-405: =url] body=""'
    ),
  },
};
