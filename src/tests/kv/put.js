// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// put(): the request each kind of stream sends (with every header, since
// the framing differs) under both streams implementations, and what happens
// to the value.
//
// Current behaviour, pinned on purpose: a stream is sent with a
// Content-Length when its length is known and chunked otherwise; a stream
// whose chunks are strings is sent as their UTF-8 bytes; a stream that was
// partly read sends the rest.
//
// A stream that errors or is locked rejects put(), but only once the
// request has been started, which the binding then abandons. Whether the
// abandoned request reaches the mock first, and with how much of its body,
// is a race, not behaviour to pin, so only put()'s outcome is pinned (the
// `unlogged` key makes the mock leave the request out of its log).

import { strictEqual, deepStrictEqual } from 'node:assert';
import { KV, MOCK, rejected, resolved, runVectors } from 'harness';

// The cases of src/workerd/api/tests/kv-test.js's putTest.
export const putBasics = {
  async test() {
    await MOCK.reset([]);
    strictEqual(
      await KV.put('foo_with_exp', 'bar1', { expiration: 10 }),
      undefined
    );
    await KV.put('foo_with_expTtl', 'bar2 a bit longer value', {
      expirationTtl: 15,
    });
    await KV.put('foo_with_expTtl', new ArrayBuffer(256), {
      expirationTtl: 15,
    });
    const { requests } = await MOCK.takeLog();
    deepStrictEqual(
      requests.map((r) => [r.method, r.url, r.body ?? r.bodyHex.length / 2]),
      [
        [
          'PUT',
          'https://fake-host/foo_with_exp?urlencoded=true&expiration=10',
          'bar1',
        ],
        [
          'PUT',
          'https://fake-host/foo_with_expTtl?urlencoded=true&expiration_ttl=15',
          'bar2 a bit longer value',
        ],
        [
          'PUT',
          'https://fake-host/foo_with_expTtl?urlencoded=true&expiration_ttl=15',
          '\0'.repeat(256),
        ],
      ]
    );
  },
};

function streamOf(chunks) {
  return new ReadableStream({
    start(controller) {
      for (const chunk of chunks) controller.enqueue(chunk);
      controller.close();
    },
  });
}

export const putStreams = {
  async test() {
    const enc = new TextEncoder();
    await runVectors(
      EXPECTED,
      'putStreams',
      [
        {
          name: 'put stream of chunks',
          run: () =>
            KV.put('k', streamOf([enc.encode('ab'), enc.encode('cd')])),
        },
        {
          name: 'put empty stream',
          run: () => KV.put('k', streamOf([])),
        },
        {
          name: 'put Response body stream',
          run: () => KV.put('k', new Response('from response').body),
        },
        {
          name: 'put Blob stream',
          run: () => KV.put('k', new Blob(['blob stream']).stream()),
        },
        {
          name: 'put FixedLengthStream',
          run: () => {
            const { readable, writable } = new FixedLengthStream(5);
            const writer = writable.getWriter();
            writer.write(enc.encode('fixed'));
            writer.close();
            return KV.put('k', readable);
          },
        },
        {
          name: 'put stream that errors',
          options: { requestsUnpinned: true },
          run: () =>
            KV.put(
              'unlogged',
              new ReadableStream({
                pull(controller) {
                  controller.error(new RangeError('source failed'));
                },
              })
            ),
        },
        {
          name: 'put stream of non-bytes',
          run: () => KV.put('k', streamOf(['a string chunk'])),
        },
        {
          name: 'put locked stream',
          options: { requestsUnpinned: true },
          run: () => {
            const stream = streamOf([enc.encode('x')]);
            stream.getReader();
            return KV.put('unlogged', stream);
          },
        },
        {
          name: 'put disturbed stream',
          run: async () => {
            const stream = streamOf([enc.encode('x'), enc.encode('y')]);
            const reader = stream.getReader();
            await reader.read();
            reader.releaseLock();
            return KV.put('k', stream);
          },
        },
        {
          name: 'put stream error status',
          run: () => KV.put('k', streamOf([enc.encode('x')])),
          responses: [{ status: 500 }],
        },
      ],
      { headers: true }
    );
  },
};

export const putStreamIsConsumed = {
  async test() {
    const stream = new Response('consumed').body;
    await MOCK.reset([]);
    await KV.put('k', stream);
    strictEqual(stream.locked, true);
    await MOCK.takeLog();
  },
};

// The bytes are copied when put() is called, so changing the buffer
// afterwards does not change what is sent.
export const putCopiesBytes = {
  async test() {
    await MOCK.reset([]);
    const bytes = new TextEncoder().encode('before');
    const promise = KV.put('k', bytes);
    bytes.set(new TextEncoder().encode('after!'));
    await promise;
    const { requests } = await MOCK.takeLog();
    strictEqual(requests[0].body, 'before');
  },
};

export const putErrorResponseBody = {
  async test() {
    await runVectors(EXPECTED, 'putErrorResponseBody', [
      {
        name: 'put success with response body',
        run: () => KV.put('k', 'v'),
        responses: [{ body: 'ignored response body' }],
      },
      {
        name: 'put 400 with body',
        run: () => KV.put('k', 'v'),
        responses: [
          { status: 400, statusText: 'Value Too Large', body: 'details' },
        ],
      },
    ]);
  },
};

const EXPECTED = {
  putErrorResponseBody: {
    'put success with response body': resolved(
      '<undefined>',
      'PUT https://fake-host/k?urlencoded=true body="v"'
    ),
    'put 400 with body': rejected(
      'Error: KV PUT failed: 400 Value Too Large',
      'PUT https://fake-host/k?urlencoded=true body="v"'
    ),
  },
  putStreams: {
    'put stream of chunks': resolved(
      '<undefined>',
      'PUT https://fake-host/k?urlencoded=true [cf-kv-flprod-405: =url] [transfer-encoding: chunked] body="abcd"'
    ),
    'put empty stream': resolved(
      '<undefined>',
      'PUT https://fake-host/k?urlencoded=true [cf-kv-flprod-405: =url] [transfer-encoding: chunked] body=""'
    ),
    'put Response body stream': resolved(
      '<undefined>',
      'PUT https://fake-host/k?urlencoded=true [cf-kv-flprod-405: =url] [content-length: 13] body="from response"'
    ),
    'put Blob stream': resolved(
      '<undefined>',
      'PUT https://fake-host/k?urlencoded=true [cf-kv-flprod-405: =url] [content-length: 11] body="blob stream"'
    ),
    'put FixedLengthStream': resolved(
      '<undefined>',
      'PUT https://fake-host/k?urlencoded=true [cf-kv-flprod-405: =url] [content-length: 5] body="fixed"'
    ),
    'put stream that errors': { rejected: 'RangeError: source failed' },
    'put stream of non-bytes': resolved(
      '<undefined>',
      'PUT https://fake-host/k?urlencoded=true [cf-kv-flprod-405: =url] [transfer-encoding: chunked] body="a string chunk"'
    ),
    'put locked stream': {
      rejected: 'TypeError: The ReadableStream has been locked to a reader.',
    },
    'put disturbed stream': resolved(
      '<undefined>',
      'PUT https://fake-host/k?urlencoded=true [cf-kv-flprod-405: =url] [transfer-encoding: chunked] body="y"'
    ),
    'put stream error status': rejected(
      'Error: KV PUT failed: 500 Internal Server Error',
      'PUT https://fake-host/k?urlencoded=true [cf-kv-flprod-405: =url] [transfer-encoding: chunked] body="x"'
    ),
  },
};
