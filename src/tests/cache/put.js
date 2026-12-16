// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// What put() sends: the PUT request and its payload, the response serialized
// as HTTP/1.1 with its raw headers: one line per value, the headers kj
// indexes first, then the others in the order they were added, each name in
// the case it was first added with; which responses it refuses, and with
// which errors; and how it reads the cache's answer.
//
// That order is kj's: Content-Length or Transfer-Encoding first, then the
// headers that kj's HttpHeaderTable, as workerd builds it, gives IDs to
// (Content-Type, Content-Encoding, Cache-Control, CF-Cache-Status...), in ID
// order, then the rest. It is an artefact of the C++ serializer, but it is
// what goes on the wire to the cache, so it is pinned exactly.
//
// Run with the date-gated flags on, and off (cache-cpp-legacy.wd-test); see
// cache-modules.capnp.

import { deepStrictEqual, strictEqual } from 'node:assert';
import {
  BODY_USED,
  early,
  gzip,
  invalidKey,
  late,
  matchRequest,
  putRequest,
  relativeKey,
  resolved,
  runCases,
  standardUrl,
  STREAM_LOCKED,
} from 'harness';
import { decode, putBodyRead, reset, takeRequests } from 'backend';

const URL_A = 'https://example.com/a';
const URL_B = 'https://example.com/b';

function head(statusLine, ...headers) {
  return [statusLine, ...headers, '', ''].join('\r\n');
}

const TEXT = 'Content-Type: text/plain;charset=UTF-8';

export const putRequests = {
  async test() {
    const cache = caches.default;
    await runCases([
      {
        name: 'string body',
        call: () => cache.put(URL_A, new Response('hello')),
        outcome: resolved(undefined),
        requests: [
          putRequest(
            URL_A,
            head('HTTP/1.1 200 OK', 'Content-Length: 5', TEXT) + 'hello'
          ),
        ],
      },
      {
        name: 'null body',
        call: () => cache.put(URL_A, new Response(null)),
        outcome: resolved(undefined),
        requests: [
          putRequest(URL_A, head('HTTP/1.1 200 OK', 'Content-Length: 0')),
        ],
      },
      {
        name: 'header case, order and duplicates',
        call: () =>
          cache.put(
            URL_A,
            new Response('x', {
              status: 201,
              statusText: 'Made',
              headers: [
                ['X-B', '1'],
                ['x-a', '2'],
                ['x-b', '3'],
                ['Set-Cookie', 'a=1'],
                ['Set-Cookie', 'b=2'],
                ['Cache-Control', 'max-age=60'],
              ],
            })
          ),
        outcome: resolved(undefined),
        requests: [
          putRequest(
            URL_A,
            head(
              'HTTP/1.1 201 Made',
              'Content-Length: 1',
              TEXT,
              'Cache-Control: max-age=60',
              'Set-Cookie: a=1',
              'Set-Cookie: b=2',
              'X-B: 1',
              'X-B: 3',
              'x-a: 2'
            ) + 'x'
          ),
        ],
      },
      {
        name: 'stream body of unknown length',
        call: () =>
          cache.put(
            URL_A,
            new Response(
              new ReadableStream({
                start(c) {
                  c.enqueue(new TextEncoder().encode('ab'));
                  c.enqueue(new TextEncoder().encode('cd'));
                  c.close();
                },
              })
            )
          ),
        outcome: resolved(undefined),
        requests: [
          putRequest(
            URL_A,
            head('HTTP/1.1 200 OK', 'Transfer-Encoding: chunked') + 'abcd',
            { chunked: true }
          ),
        ],
      },
      {
        name: 'Request with headers and cf',
        call: () =>
          cache.put(
            new Request(URL_A, {
              headers: [
                ['Cache-Control', 'no-cache'],
                ['X-Dup', 'one'],
                ['x-dup', 'two'],
              ],
              cf: { cacheKey: 'k' },
            }),
            new Response(null)
          ),
        outcome: resolved(undefined),
        requests: [
          putRequest(URL_A, head('HTTP/1.1 200 OK', 'Content-Length: 0'), {
            headers: [
              ['cache-control', 'no-cache'],
              ['x-dup', 'one, two'],
            ],
            cf: { cacheKey: 'k' },
          }),
        ],
      },
      {
        name: 'opened cache',
        call: async () =>
          (await caches.open('named')).put(URL_A, new Response(null)),
        outcome: resolved(undefined),
        requests: [
          putRequest(URL_A, head('HTTP/1.1 200 OK', 'Content-Length: 0'), {
            namespace: 'named',
          }),
        ],
      },
    ]);
  },
};

// put() resolves whatever the cache answers, and drops a 304 without sending
// it.
export const putAnswers = {
  async test() {
    const cache = caches.default;
    const call = () => cache.put(URL_A, new Response(null));
    const requests = [
      putRequest(URL_A, head('HTTP/1.1 200 OK', 'Content-Length: 0')),
    ];
    await runCases([
      {
        name: '204',
        call,
        responses: [{ status: 204 }],
        outcome: resolved(undefined),
        requests,
      },
      {
        name: '413',
        call,
        responses: [{ status: 413 }],
        outcome: resolved(undefined),
        requests,
      },
      {
        name: '500',
        call,
        responses: [{ status: 500 }],
        outcome: resolved(undefined),
        requests,
      },
      {
        name: '200',
        call,
        responses: [{ status: 200 }],
        outcome: resolved(undefined),
        requests,
      },
      {
        name: '304 response',
        call: () => cache.put(URL_A, new Response(null, { status: 304 })),
        outcome: resolved(undefined),
        requests: [],
      },
    ]);
  },
};

// The responses put() refuses, and the calls that fail, each with whether it
// used the response's body: put() hands the body to the serializer before it
// validates the key or serializes the cf blob, which happens once the PUT is
// about to be made, so those failures use the body, while the refusals of a
// non-GET request, a 206 and a Vary: * come first and leave it unused.
export const putErrors = {
  async test() {
    const cache = caches.default;
    const used = new Response('x');
    await used.text();
    const [, server] = Object.values(new WebSocketPair());
    const vary = late(
      'TypeError',
      "Cannot cache response with 'Vary: *' header."
    );
    // A case whose call puts `response()` under `key()`, and records whether
    // that used the response's body.
    const putCase = ({ key = () => URL_A, response, bodyUsed, ...rest }) => {
      let r;
      return {
        call: () => {
          r = response();
          return cache.put(key(), r);
        },
        requests: [],
        after: () => ({ bodyUsed: r.bodyUsed }),
        afterwards: { bodyUsed },
        ...rest,
      };
    };
    await runCases([
      {
        name: 'no arguments',
        call: () => cache.put(),
        outcome: early(
          'TypeError',
          "Failed to execute 'put' on 'Cache': parameter 1 is not of type 'Request or string'."
        ),
        requests: [],
      },
      putCase({
        name: 'Symbol',
        key: () => Symbol('s'),
        response: () => new Response('x'),
        outcome: early(
          'TypeError',
          'Cannot convert a Symbol value to a string'
        ),
        bodyUsed: false,
      }),
      // Under fetch_standard_url, coercing the key fails, before the body is
      // used; without it, validateUrl() does, after.
      putCase({
        name: 'relative URL',
        key: () => '/a',
        response: () => new Response('x'),
        outcome: relativeKey('/a'),
        bodyUsed: !standardUrl,
      }),
      {
        // The cache's backend throws instead of answering. The message is
        // the backend worker's, as workerd passes an exception from one
        // worker to another; what this pins of the Cache API is that the
        // call rejects.
        name: 'backend failure',
        call: () => cache.put(URL_A, new Response(null)),
        responses: [{ throws: 'the cache is down' }],
        outcome: late('Error', 'the cache is down'),
        requests: [
          putRequest(URL_A, head('HTTP/1.1 200 OK', 'Content-Length: 0')),
        ],
      },
      {
        name: 'error response',
        call: () => cache.put(URL_A, Response.error()),
        outcome: early(
          'TypeError',
          'Cache is unable to store an error response'
        ),
        requests: [],
      },
      {
        name: 'no response',
        call: () => cache.put(URL_A),
        outcome: early(
          'TypeError',
          "Failed to execute 'put' on 'Cache': parameter 2 is not of type 'Response'."
        ),
        requests: [],
      },
      {
        name: 'plain object',
        call: () => cache.put(URL_A, { status: 200 }),
        outcome: early(
          'TypeError',
          "Failed to execute 'put' on 'Cache': parameter 2 is not of type 'Response'."
        ),
        requests: [],
      },
      putCase({
        name: 'POST',
        key: () => new Request(URL_A, { method: 'POST', body: 'x' }),
        response: () => new Response('x'),
        outcome: late('TypeError', 'Cannot cache response to non-GET request.'),
        bodyUsed: false,
      }),
      putCase({
        name: '206',
        response: () => new Response('x', { status: 206 }),
        outcome: late(
          'TypeError',
          'Cannot cache response to a range request (206 Partial Content).'
        ),
        bodyUsed: false,
      }),
      putCase({
        name: 'Vary: *',
        response: () => new Response('x', { headers: { Vary: '*' } }),
        outcome: vary,
        bodyUsed: false,
      }),
      putCase({
        name: 'Vary: Accept, *',
        response: () =>
          new Response('x', {
            headers: [
              ['Vary', 'Accept'],
              ['Vary', '*'],
            ],
          }),
        outcome: vary,
        bodyUsed: false,
      }),
      // Current behaviour: any '*' in Vary refuses the response, not only a
      // '*' member, as cache.c++ looks for the character.
      putCase({
        name: 'Vary: X-*-Y',
        response: () => new Response('x', { headers: { Vary: 'X-*-Y' } }),
        outcome: vary,
        bodyUsed: false,
      }),
      putCase({
        name: 'used body',
        response: () => used,
        outcome: late('TypeError', BODY_USED),
        bodyUsed: true,
      }),
      {
        // The error is Response::send()'s, as put() doesn't set
        // allowWebSocket in its send options: send() throws before it reaches
        // the serializer's acceptWebSocket(), so Cache's own error ("Cannot
        // cache WebSocket upgrade response.") is unreachable.
        name: 'WebSocket',
        call: () =>
          cache.put(
            URL_A,
            new Response(null, { status: 101, webSocket: server })
          ),
        outcome: late(
          'TypeError',
          'Worker tried to return a WebSocket in a response to a request ' +
            'which did not contain the header "Upgrade: websocket".'
        ),
        requests: [],
      },
      putCase({
        name: 'invalid URL',
        key: () => 'mailto:a@example.com',
        response: () => new Response('x'),
        outcome: invalidKey,
        bodyUsed: true,
      }),
      putCase({
        // The standard URL parser accepts userinfo; kj doesn't.
        name: 'userinfo',
        key: () => 'https://user:pass@example.com/a',
        response: () => new Response('x'),
        outcome: invalidKey,
        bodyUsed: true,
      }),
      putCase({
        // A cf that stopped being JSON after the Request was made fails
        // where put() serializes it. JSON.stringify's message is V8's, so
        // only its first line is pinned.
        name: 'cf made circular',
        key: () => {
          const r = new Request(URL_A, { cf: {} });
          r.cf.self = r.cf;
          return r;
        },
        response: () => new Response('x'),
        firstLine: true,
        outcome: late('TypeError', 'Converting circular structure to JSON'),
        bodyUsed: true,
      }),
      putCase({
        name: 'locked body',
        response: () => {
          const response = new Response('x');
          response.body.getReader();
          return response;
        },
        outcome: late('TypeError', STREAM_LOCKED),
        bodyUsed: false,
      }),
    ]);
  },
};

// Which of put()'s refusals wins when a call deserves several: the error
// response before anything else (and outside evalNow(), so it throws without
// capture_async_api_throws), then a non-GET request, a 206, a Vary: *, and
// last the 304 that put() drops without sending.
export const putCheckOrder = {
  async test() {
    const cache = caches.default;
    const post = () => new Request(URL_A, { method: 'POST', body: 'x' });
    const nonGet = late(
      'TypeError',
      'Cannot cache response to non-GET request.'
    );
    const vary = late(
      'TypeError',
      "Cannot cache response with 'Vary: *' header."
    );
    await runCases([
      {
        name: 'error response vs POST',
        call: () => cache.put(post(), Response.error()),
        outcome: early(
          'TypeError',
          'Cache is unable to store an error response'
        ),
        requests: [],
      },
      {
        name: 'POST vs 206',
        call: () => cache.put(post(), new Response('x', { status: 206 })),
        outcome: nonGet,
        requests: [],
      },
      {
        name: '206 vs Vary: *',
        call: () =>
          cache.put(
            URL_A,
            new Response('x', { status: 206, headers: { Vary: '*' } })
          ),
        outcome: late(
          'TypeError',
          'Cannot cache response to a range request (206 Partial Content).'
        ),
        requests: [],
      },
      {
        name: '304 vs Vary: *',
        call: () =>
          cache.put(
            URL_A,
            new Response(null, { status: 304, headers: { Vary: '*' } })
          ),
        outcome: vary,
        requests: [],
      },
      {
        name: 'POST vs 304',
        call: () => cache.put(post(), new Response(null, { status: 304 })),
        outcome: nonGet,
        requests: [],
      },
    ]);
  },
};

// A body stream that errors midway through the PUT, once the backend has read
// the serialized head and the first chunk of the body: put() rejects with the
// stream's error, and the cache sees the PUT cut short after what it read.
export const putOfErroringBody = {
  async test() {
    const cache = caches.default;
    // The head says chunked, but the body's bytes follow it as they are.
    const firstChunk =
      head('HTTP/1.1 200 OK', 'Transfer-Encoding: chunked') + 'ab';
    await runCases([
      {
        name: 'stream errors mid-put',
        call: () =>
          cache.put(
            URL_A,
            new Response(
              new ReadableStream({
                start(c) {
                  c.enqueue(new TextEncoder().encode('ab'));
                },
                // Errors once the backend has read the first chunk, polling
                // with timers, which keep the request alive while it waits.
                // If it never does (say, a put() that reads the whole body
                // before it sends anything), it errors anyway, after 5000
                // polls (several seconds), with an error that makes the case
                // a mismatch rather than a hang until the test's timeout.
                async pull(c) {
                  for (
                    let polls = 0;
                    (putBodyRead() ?? '').length < firstChunk.length;
                    ++polls
                  ) {
                    if (polls === 5000) {
                      c.error(
                        new Error(
                          `the backend read only ${JSON.stringify(putBodyRead())}`
                        )
                      );
                      return;
                    }
                    await new Promise((resolve) => setTimeout(resolve, 1));
                  }
                  c.error(new Error('boom'));
                },
              })
            )
          ),
        outcome: late('Error', 'boom'),
        requests: [
          putRequest(URL_A, `<aborted after: ${firstChunk}>`, {
            chunked: true,
          }),
        ],
      },
    ]);
  },
};

// put() reads the response body before it returns, whatever happens to the
// PUT later.
export const putDisturbsBody = {
  async test() {
    reset();
    try {
      const response = new Response('hello');
      const promise = caches.default.put(URL_A, response);
      strictEqual(response.bodyUsed, true);
      await promise;
    } finally {
      reset();
    }
  },
};

// put() encodes the body as the response's Content-Encoding says, and keeps
// the header.
export const putEncodesBody = {
  async test() {
    reset();
    try {
      await caches.default.put(
        URL_A,
        new Response('hello gzip', { headers: { 'Content-Encoding': 'gzip' } })
      );
      const requests = takeRequests();
      strictEqual(requests.length, 1);
      const [{ body: payloadText, ...request }] = requests;
      deepStrictEqual(request, {
        method: 'PUT',
        url: URL_A,
        headers: [['transfer-encoding', 'chunked']],
        namespace: null,
        cf: null,
      });
      strictEqual(payloadText.startsWith('hex:'), true);
      const hex = payloadText.slice('hex:'.length);
      const bytes = Uint8Array.from(hex.match(/../g), (h) => parseInt(h, 16));
      const text = new TextDecoder().decode(bytes);
      const split = text.indexOf('\r\n\r\n') + 4;
      deepStrictEqual(
        text.slice(0, split),
        head(
          'HTTP/1.1 200 OK',
          'Transfer-Encoding: chunked',
          TEXT,
          'Content-Encoding: gzip'
        )
      );
      const body = new Blob([bytes.subarray(split)])
        .stream()
        .pipeThrough(new DecompressionStream('gzip'));
      strictEqual(await new Response(body).text(), 'hello gzip');
    } finally {
      reset();
    }
  },
};

// A payload as the requests list it: the head as text, then the body's
// bytes.
function payload(headText, body) {
  const headBytes = new TextEncoder().encode(headText);
  const bytes = new Uint8Array(headBytes.length + body.length);
  bytes.set(headBytes);
  bytes.set(body, headBytes.length);
  return decode(bytes);
}

// A response that match() gave can be put again, its body pumped to the end
// of the length the cache advertised, whether put as it is or rewrapped. The
// cache's CF-Cache-Status goes along with the response's other headers. The
// backend answers by order, not by URL, so each case pins the match's GET
// before the PUT.
export const putOfMatchedBody = {
  async test() {
    const cache = caches.default;
    const hit = {
      status: 200,
      headers: { 'CF-Cache-Status': 'HIT' },
      body: 'hello',
    };
    const helloPut = putRequest(
      URL_B,
      head(
        'HTTP/1.1 200 OK',
        'Content-Length: 5',
        TEXT,
        'CF-Cache-Status: HIT'
      ) + 'hello'
    );
    const gzipped = await gzip('hello gzip');
    const gzipHead = head(
      'HTTP/1.1 200 OK',
      `Content-Length: ${gzipped.length}`,
      'Content-Encoding: gzip',
      'CF-Cache-Status: HIT'
    );
    const gzipPayload = payload(gzipHead, gzipped);
    await runCases([
      {
        name: 'as it is',
        call: async () => {
          const cached = await cache.match(URL_A);
          return cache.put(URL_B, cached);
        },
        responses: [hit],
        outcome: resolved(undefined),
        requests: [matchRequest(URL_A), helloPut],
      },
      {
        name: 'rewrapped',
        call: async () => {
          const cached = await cache.match(URL_A);
          return cache.put(URL_B, new Response(cached.body, cached));
        },
        responses: [hit],
        outcome: resolved(undefined),
        requests: [matchRequest(URL_A), helloPut],
      },
      {
        // The gzip body goes back as the cache sent it, not decoded and
        // encoded again.
        name: 'gzip',
        call: async () => {
          const cached = await cache.match(URL_A);
          return cache.put(URL_B, cached);
        },
        responses: [
          {
            status: 200,
            headers: { 'CF-Cache-Status': 'HIT', 'Content-Encoding': 'gzip' },
            body: gzipped,
            encodeBody: 'manual',
          },
        ],
        outcome: resolved(undefined),
        requests: [matchRequest(URL_A), putRequest(URL_B, gzipPayload)],
      },
    ]);
  },
};
