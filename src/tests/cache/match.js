// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// What match() sends and gives back: the request it makes of the cache (its
// URL, headers and cf blob), how it reads the cache's answer, and the errors
// it throws or rejects with.
//
// Run with the date-gated flags on, and off (cache-cpp-legacy.wd-test); see
// cache-modules.capnp.

import {
  caught,
  describeResponse,
  early,
  gzip,
  IMMUTABLE_HEADERS,
  invalidKey,
  late,
  matchRequest,
  relativeKey,
  resolved,
  runCases,
  standardUrl,
} from 'harness';

const URL_A = 'https://example.com/a';

// The request's headers reach the cache as the request has them, but for
// Cache-Control, which match() replaces with only-if-cached.
export const matchRequests = {
  async test() {
    const cache = caches.default;
    await runCases([
      {
        name: 'string',
        call: () => cache.match(URL_A),
        outcome: resolved(undefined),
        requests: [matchRequest(URL_A)],
      },
      {
        name: 'URL object',
        call: () => cache.match(new URL(URL_A)),
        outcome: resolved(undefined),
        requests: [matchRequest(URL_A)],
      },
      {
        name: 'object with toString',
        call: () => cache.match({ toString: () => URL_A }),
        outcome: resolved(undefined),
        requests: [matchRequest(URL_A)],
      },
      {
        name: 'Request with headers',
        call: () =>
          cache.match(
            new Request(URL_A, {
              headers: [
                ['Range', 'bytes=0-1'],
                ['If-None-Match', '"x"'],
                ['If-Modified-Since', 'Wed, 21 Oct 2020 07:28:00 GMT'],
                ['Cache-Control', 'no-cache'],
                ['X-Dup', 'one'],
                ['x-dup', 'two'],
              ],
            })
          ),
        outcome: resolved(undefined),
        requests: [
          matchRequest(URL_A, {
            headers: [
              ['cache-control', 'only-if-cached'],
              ['if-modified-since', 'Wed, 21 Oct 2020 07:28:00 GMT'],
              ['if-none-match', '"x"'],
              ['range', 'bytes=0-1'],
              ['x-dup', 'one, two'],
            ],
          }),
        ],
      },
      {
        // The cf blob is serialized as Request.serializeCfBlobJson() does it,
        // which the cacheControl it derives from cacheTtl shows. A port must
        // serialize it the same way. (put() and delete() use the same
        // serialization, and pin a cf without cacheTtl.)
        name: 'cf.cacheTtl',
        call: () => cache.match(new Request(URL_A, { cf: { cacheTtl: 300 } })),
        outcome: resolved(undefined),
        requests: [
          matchRequest(URL_A, {
            cf: { cacheTtl: 300, cacheControl: 'max-age=300' },
          }),
        ],
      },
      {
        name: 'cf.cacheKey',
        call: () =>
          cache.match(new Request(URL_A, { cf: { cacheKey: 'k', x: [1] } })),
        outcome: resolved(undefined),
        requests: [matchRequest(URL_A, { cf: { cacheKey: 'k', x: [1] } })],
      },
      {
        name: 'cf.botManagement',
        call: () =>
          cache.match(new Request(URL_A, { cf: { botManagement: { s: 1 } } })),
        outcome: resolved(undefined),
        requests: [matchRequest(URL_A, { cf: { botManagement: { s: 1 } } })],
      },
      // The cache name goes in CF-Cache-Namespace, percent-encoded as UTF-8.
      // Current behaviour: a lone surrogate goes as the WTF-8 bytes it
      // converts to, which are not valid UTF-8.
      ...[
        ['a b/\u00fc', 'a%20b%2F%C3%BC'],
        ['\u00e9', '%C3%A9'],
        ['\ud800', '%ED%A0%80'],
        [123, '123'],
        [null, 'null'],
        // Current behaviour: an empty name sends an empty header, which kj
        // drops, so caches.open('') is the default cache under another name.
        ['', null],
      ].map(([name, namespace]) => ({
        name: `opened cache ${JSON.stringify(name)}`,
        call: async () => (await caches.open(name)).match(URL_A),
        outcome: resolved(undefined),
        requests: [matchRequest(URL_A, { namespace })],
      })),
      // Current behaviour, per the TODO(bug) in validateUrl()
      // (api/cache.c++): the key keeps its fragment, where fetch() would drop
      // it, after a query or right after the path.
      ...['https://example.com/a?q=1#frag', 'https://example.com/a#frag'].map(
        (url) => ({
          name: `fragment is kept: ${url}`,
          call: () => cache.match(url),
          outcome: resolved(undefined),
          requests: [matchRequest(url)],
        })
      ),
      // The keys validateUrl() accepts, and how they are sent: kj parses the
      // key without percent-decoding it, so an invalid escape passes as it
      // is, and checks no scheme (TODO(conform) in put()), so ftp: passes.
      ...[
        'https://example.com/%zz',
        'https://example.com/%',
        'ftp://example.com/a',
      ].map((url) => ({
        name: `accepted as it is: ${url}`,
        call: () => cache.match(url),
        outcome: resolved(undefined),
        requests: [matchRequest(url)],
      })),
      // The standard URL parser normalises the key before validateUrl() sees
      // it; the legacy one passes it on as written, and then kj rejects a
      // host that is not ASCII.
      ...[
        ['HTTPS://EXAMPLE.com/A', 'https://example.com/A'],
        ['https://example.com', 'https://example.com/'],
        ['https://\u00fc.example/a', 'https://xn--tda.example/a'],
      ].map(([url, normalised]) => {
        const legacyRejects = !standardUrl && url.includes('\u00fc');
        return {
          name: `normalised or not: ${url}`,
          call: () => cache.match(url),
          outcome: legacyRejects ? invalidKey : resolved(undefined),
          requests: legacyRejects
            ? []
            : [matchRequest(standardUrl ? normalised : url)],
        };
      }),
      {
        // The legacy URL parser keeps the space as it is; the standard one
        // percent-encodes it.
        name: 'space in the path',
        call: () => cache.match('https://example.com/a b'),
        outcome: resolved(undefined),
        requests: [
          matchRequest(
            standardUrl
              ? 'https://example.com/a%20b'
              : 'https://example.com/a b'
          ),
        ],
      },
    ]);
  },
};

// A non-GET request matches nothing, without asking the cache, unless
// ignoreMethod is set.
export const matchMethods = {
  async test() {
    const cache = caches.default;
    const post = () => new Request(URL_A, { method: 'POST', body: 'x' });
    // The body's Content-Type goes along with the request's other headers.
    const postMatch = matchRequest(URL_A, {
      headers: [
        ['cache-control', 'only-if-cached'],
        ['content-type', 'text/plain;charset=UTF-8'],
      ],
    });
    await runCases([
      {
        name: 'POST',
        call: () => cache.match(post()),
        outcome: resolved(undefined),
        requests: [],
      },
      {
        name: 'HEAD',
        call: () => cache.match(new Request(URL_A, { method: 'HEAD' })),
        outcome: resolved(undefined),
        requests: [],
      },
      {
        name: 'POST, ignoreMethod',
        call: () => cache.match(post(), { ignoreMethod: true }),
        outcome: resolved(undefined),
        requests: [postMatch],
      },
      {
        name: 'POST, ignoreMethod false',
        call: () => cache.match(post(), { ignoreMethod: false }),
        outcome: resolved(undefined),
        requests: [],
      },
      {
        name: 'POST, ignoreMethod truthy',
        call: () => cache.match(post(), { ignoreMethod: 1 }),
        outcome: resolved(undefined),
        requests: [postMatch],
      },
      {
        name: 'options with an unimplemented member',
        call: () => cache.match(URL_A, { ignoreSearch: true }),
        outcome: early(
          'Error',
          "The 'ignoreSearch' field on 'CacheQueryOptions' is not implemented."
        ),
        requests: [],
      },
      {
        name: 'options with an undefined unimplemented member',
        call: () => cache.match(URL_A, { ignoreVary: undefined }),
        outcome: resolved(undefined),
        requests: [matchRequest(URL_A)],
      },
    ]);
  },
};

// How match() reads the cache's answer: a HIT is a response, anything else
// matches nothing.
export const matchAnswers = {
  async test() {
    const cache = caches.default;
    const answer = (status, cacheStatus, extra = {}) => ({
      status,
      headers: cacheStatus === null ? {} : { 'CF-Cache-Status': cacheStatus },
      ...extra,
    });
    const call = () => cache.match(URL_A);
    const describe = describeResponse;
    const requests = [matchRequest(URL_A)];
    const immutable = {
      type: 'TypeError',
      name: 'TypeError',
      message: IMMUTABLE_HEADERS,
    };
    // The status text of an answer that sets none is the one the backend's
    // own Response constructor picks, which match() only passes through
    // (the 'HIT' case pins that), so these cases leave it out.
    const describeSansStatusText = (r) =>
      describeResponse(r, { statusText: false });
    await runCases([
      {
        name: 'HIT',
        call,
        describe,
        responses: [
          answer(200, 'HIT', {
            statusText: 'Fine',
            body: 'hello',
            headers: { 'CF-Cache-Status': 'HIT', 'X-Thing': 'a' },
          }),
        ],
        outcome: resolved({
          type: 'default',
          status: 200,
          statusText: 'Fine',
          headers: [
            ['cf-cache-status', 'HIT'],
            ['content-type', 'text/plain;charset=UTF-8'],
            ['x-thing', 'a'],
          ],
          hasBody: true,
          body: 'hello',
        }),
        requests,
      },
      {
        name: 'HIT 404',
        call,
        describe: describeSansStatusText,
        responses: [answer(404, 'HIT', { body: 'gone' })],
        outcome: resolved({
          type: 'default',
          status: 404,
          headers: [
            ['cf-cache-status', 'HIT'],
            ['content-type', 'text/plain;charset=UTF-8'],
          ],
          hasBody: true,
          body: 'gone',
        }),
        requests,
      },
      {
        name: 'HIT 204',
        call,
        describe: describeSansStatusText,
        responses: [answer(204, 'HIT')],
        outcome: resolved({
          type: 'default',
          status: 204,
          headers: [['cf-cache-status', 'HIT']],
          hasBody: false,
          body: '',
        }),
        requests,
      },
      {
        name: 'HIT 304',
        call,
        describe: describeSansStatusText,
        responses: [
          answer(304, 'HIT', {
            headers: { 'CF-Cache-Status': 'HIT', ETag: '"e"' },
          }),
        ],
        outcome: resolved({
          type: 'default',
          status: 304,
          headers: [
            ['cf-cache-status', 'HIT'],
            ['etag', '"e"'],
          ],
          hasBody: false,
          body: '',
        }),
        requests,
      },
      {
        name: 'HIT 599',
        call,
        describe: describeSansStatusText,
        responses: [answer(599, 'HIT', { body: 'x' })],
        outcome: resolved({
          type: 'default',
          status: 599,
          headers: [
            ['cf-cache-status', 'HIT'],
            ['content-type', 'text/plain;charset=UTF-8'],
          ],
          hasBody: true,
          body: 'x',
        }),
        requests,
      },
      {
        // A partial response passes through as it is.
        name: 'HIT 206',
        call,
        describe: describeSansStatusText,
        responses: [
          answer(206, 'HIT', {
            body: 'ab',
            headers: {
              'CF-Cache-Status': 'HIT',
              'Content-Range': 'bytes 0-1/4',
            },
          }),
        ],
        outcome: resolved({
          type: 'default',
          status: 206,
          headers: [
            ['cf-cache-status', 'HIT'],
            ['content-range', 'bytes 0-1/4'],
            ['content-type', 'text/plain;charset=UTF-8'],
          ],
          hasBody: true,
          body: 'ab',
        }),
        requests,
      },
      {
        // A matched response has no URL, and its headers are immutable.
        name: 'HIT url and headers',
        call: async () => {
          const r = await cache.match(URL_A);
          return {
            url: r.url,
            set: caught(() => r.headers.set('X-Thing', 'b')),
            append: caught(() => r.headers.append('X-Thing', 'b')),
            delete: caught(() => r.headers.delete('CF-Cache-Status')),
            headers: [...r.headers],
          };
        },
        responses: [answer(200, 'HIT')],
        outcome: resolved({
          url: '',
          set: immutable,
          append: immutable,
          delete: immutable,
          headers: [['cf-cache-status', 'HIT']],
        }),
        requests,
      },
      {
        name: 'HIT with Set-Cookie',
        call: async () => {
          const r = await cache.match(URL_A);
          return r.headers.get('set-cookie');
        },
        responses: [
          {
            status: 200,
            headers: [
              ['CF-Cache-Status', 'HIT'],
              ['Set-Cookie', 'a=1'],
              ['Set-Cookie', 'b=2'],
            ],
          },
        ],
        outcome: resolved('a=1, b=2'),
        requests,
      },
      {
        name: 'MISS',
        call,
        responses: [answer(504, 'MISS')],
        outcome: resolved(undefined),
        requests,
      },
      {
        name: 'MISS 200',
        call,
        responses: [answer(200, 'MISS', { body: 'x' })],
        outcome: resolved(undefined),
        requests,
      },
      {
        name: 'EXPIRED',
        call,
        responses: [answer(200, 'EXPIRED')],
        outcome: resolved(undefined),
        requests,
      },
      {
        name: 'UPDATING',
        call,
        responses: [answer(200, 'UPDATING')],
        outcome: resolved(undefined),
        requests,
      },
      {
        name: 'BYPASS',
        call,
        responses: [answer(200, 'BYPASS')],
        outcome: resolved(undefined),
        requests,
      },
      {
        name: 'lowercase hit',
        call,
        responses: [answer(200, 'hit')],
        outcome: resolved(undefined),
        requests,
      },
      {
        name: 'no CF-Cache-Status',
        call,
        responses: [answer(200, null, { body: 'x' })],
        outcome: resolved(undefined),
        requests,
      },
    ]);
  },
};

// A HIT's body is decoded as its Content-Encoding says.
export const matchDecodesBody = {
  async test() {
    const cache = caches.default;
    await runCases([
      {
        name: 'gzip',
        call: () => cache.match(URL_A),
        describe: async (r) => ({
          encoding: r.headers.get('content-encoding'),
          body: await r.text(),
        }),
        responses: [
          {
            status: 200,
            headers: { 'CF-Cache-Status': 'HIT', 'Content-Encoding': 'gzip' },
            body: await gzip('hello gzip'),
            encodeBody: 'manual',
          },
        ],
        outcome: resolved({ encoding: 'gzip', body: 'hello gzip' }),
        requests: [matchRequest(URL_A)],
      },
    ]);
  },
};

export const matchErrors = {
  async test() {
    const cache = caches.default;
    await runCases([
      {
        name: 'no arguments',
        call: () => cache.match(),
        outcome: early(
          'TypeError',
          "Failed to execute 'match' on 'Cache': parameter 1 is not of type 'Request or string'."
        ),
        requests: [],
      },
      {
        name: 'relative URL',
        call: () => cache.match('/a'),
        outcome: relativeKey('/a'),
        requests: [],
      },
      {
        name: 'mailto URL',
        call: () => cache.match('mailto:a@example.com'),
        outcome: invalidKey,
        requests: [],
      },
      {
        // The standard URL parser accepts userinfo; kj doesn't.
        name: 'userinfo',
        call: () => cache.match('https://user:pass@example.com/a'),
        outcome: invalidKey,
        requests: [],
      },
      {
        name: 'Symbol',
        call: () => cache.match(Symbol('s')),
        outcome: early(
          'TypeError',
          'Cannot convert a Symbol value to a string'
        ),
        requests: [],
      },
      {
        name: 'options not an object',
        call: () => cache.match(URL_A, 'x'),
        outcome: early(
          'TypeError',
          "Failed to execute 'match' on 'Cache': parameter 2 is not of type 'CacheQueryOptions'."
        ),
        requests: [],
      },
      {
        // The cache's backend throws instead of answering. The message is
        // the backend worker's, as workerd passes an exception from one
        // worker to another; what this pins of the Cache API is that the
        // call rejects, rather than resolving to undefined.
        name: 'backend failure',
        call: () => cache.match(URL_A),
        responses: [{ throws: 'the cache is down' }],
        outcome: late('Error', 'the cache is down'),
        requests: [matchRequest(URL_A)],
      },
      {
        // A cf that stopped being JSON after the Request was made fails
        // inside match(), where it is serialized. JSON.stringify's message
        // is V8's, so only its first line is pinned.
        name: 'cf made circular',
        call: () => {
          const r = new Request(URL_A, { cf: {} });
          r.cf.self = r.cf;
          return cache.match(r);
        },
        firstLine: true,
        outcome: late('TypeError', 'Converting circular structure to JSON'),
        requests: [],
      },
      {
        // The Request constructor throws, before match() is called, so this
        // pins Request, not Cache.
        name: 'cf not JSON',
        call: () => {
          const cf = {};
          cf.self = cf;
          return cache.match(new Request(URL_A, { cf }));
        },
        firstLine: true,
        outcome: {
          thrown: {
            type: 'TypeError',
            name: 'TypeError',
            message: 'Converting circular structure to JSON',
          },
        },
        requests: [],
      },
    ]);
  },
};
