// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// What delete() sends, and how it reads the cache's answer to the PURGE.
//
// Run with the date-gated flags on, and off (cache-cpp-legacy.wd-test); see
// cache-modules.capnp.

import {
  early,
  invalidKey,
  late,
  purgeRequest,
  relativeKey,
  resolved,
  runCases,
} from 'harness';

const URL_A = 'https://example.com/a';

export const deleteRequests = {
  async test() {
    const cache = caches.default;
    const post = () => new Request(URL_A, { method: 'POST', body: 'x' });
    // The body's Content-Type goes along with the request's other headers.
    const postPurge = purgeRequest(URL_A, {
      headers: [
        ['content-type', 'text/plain;charset=UTF-8'],
        ['x-real-ip', '127.0.0.1'],
      ],
    });
    await runCases([
      {
        name: 'string',
        call: () => cache.delete(URL_A),
        outcome: resolved(false),
        requests: [purgeRequest(URL_A)],
      },
      {
        // delete() adds its X-Real-IP after the caller's, keeping both. The
        // recorder can't tell two lines from one (backend.js).
        name: 'Request with headers and cf',
        call: () =>
          cache.delete(
            new Request(URL_A, {
              headers: [
                ['X-Real-IP', '1.2.3.4'],
                ['Cache-Control', 'no-cache'],
              ],
              cf: { cacheKey: 'k' },
            })
          ),
        outcome: resolved(false),
        requests: [
          purgeRequest(URL_A, {
            headers: [
              ['cache-control', 'no-cache'],
              ['x-real-ip', '1.2.3.4, 127.0.0.1'],
            ],
            cf: { cacheKey: 'k' },
          }),
        ],
      },
      {
        name: 'opened cache',
        call: async () => (await caches.open('named')).delete(URL_A),
        outcome: resolved(false),
        requests: [purgeRequest(URL_A, { namespace: 'named' })],
      },
      {
        name: 'POST',
        call: () => cache.delete(post()),
        outcome: resolved(false),
        requests: [],
      },
      {
        name: 'HEAD',
        call: () => cache.delete(new Request(URL_A, { method: 'HEAD' })),
        outcome: resolved(false),
        requests: [],
      },
      {
        name: 'POST, ignoreMethod',
        call: () => cache.delete(post(), { ignoreMethod: true }),
        outcome: resolved(false),
        requests: [postPurge],
      },
      // ignoreMethod is converted to a boolean, as JS converts any value.
      ...[false, 0, '', null].map((ignoreMethod) => ({
        name: `POST, ignoreMethod ${JSON.stringify(ignoreMethod)}`,
        call: () => cache.delete(post(), { ignoreMethod }),
        outcome: resolved(false),
        requests: [],
      })),
      ...[1, 'no', {}].map((ignoreMethod) => ({
        name: `POST, ignoreMethod ${JSON.stringify(ignoreMethod)}`,
        call: () => cache.delete(post(), { ignoreMethod }),
        outcome: resolved(false),
        requests: [postPurge],
      })),
      {
        name: 'HEAD, ignoreMethod',
        call: () =>
          cache.delete(new Request(URL_A, { method: 'HEAD' }), {
            ignoreMethod: true,
          }),
        outcome: resolved(false),
        requests: [purgeRequest(URL_A)],
      },
    ]);
  },
};

// The members of CacheQueryOptions that the Cache API doesn't implement fail
// the conversion of the options when set, even to false, their default in
// the spec (current behaviour), and are ignored when undefined.
export const deleteOptions = {
  async test() {
    const cache = caches.default;
    const unimplemented = (field) =>
      early(
        'Error',
        `The '${field}' field on 'CacheQueryOptions' is not implemented.`
      );
    await runCases([
      ...['ignoreSearch', 'ignoreVary', 'cacheName'].flatMap((field) => [
        {
          name: field,
          call: () => cache.delete(URL_A, { [field]: true }),
          outcome: unimplemented(field),
          requests: [],
        },
        {
          name: `${field} false`,
          call: () => cache.delete(URL_A, { [field]: false }),
          outcome: unimplemented(field),
          requests: [],
        },
        {
          name: `${field} undefined`,
          call: () => cache.delete(URL_A, { [field]: undefined }),
          outcome: resolved(false),
          requests: [purgeRequest(URL_A)],
        },
      ]),
    ]);
  },
};

export const deleteAnswers = {
  async test() {
    const cache = caches.default;
    const call = () => cache.delete(URL_A);
    const requests = [purgeRequest(URL_A)];
    const failed = late('Error', 'Unable to delete cached response.');
    await runCases([
      {
        name: '200',
        call,
        responses: [{ status: 200 }],
        outcome: resolved(true),
        requests,
      },
      {
        name: '404',
        call,
        responses: [{ status: 404 }],
        outcome: resolved(false),
        requests,
      },
      {
        name: '429',
        call,
        responses: [{ status: 429 }],
        outcome: late(
          'Error',
          'Unable to delete cached response. Subrequests are being rate-limited.'
        ),
        requests,
      },
      {
        name: '204',
        call,
        responses: [{ status: 204 }],
        outcome: failed,
        requests,
      },
      {
        name: '500',
        call,
        responses: [{ status: 500 }],
        outcome: failed,
        requests,
      },
    ]);
  },
};

export const deleteErrors = {
  async test() {
    const cache = caches.default;
    await runCases([
      {
        name: 'no arguments',
        call: () => cache.delete(),
        outcome: early(
          'TypeError',
          "Failed to execute 'delete' on 'Cache': parameter 1 is not of type 'Request or string'."
        ),
        requests: [],
      },
      {
        name: 'Symbol',
        call: () => cache.delete(Symbol('s')),
        outcome: early(
          'TypeError',
          'Cannot convert a Symbol value to a string'
        ),
        requests: [],
      },
      {
        // The cache's backend throws instead of answering. The message is
        // the backend worker's, as workerd passes an exception from one
        // worker to another; what this pins of the Cache API is that the
        // call rejects, rather than resolving to a boolean.
        name: 'backend failure',
        call: () => cache.delete(URL_A),
        responses: [{ throws: 'the cache is down' }],
        outcome: late('Error', 'the cache is down'),
        requests: [purgeRequest(URL_A)],
      },
      {
        name: 'relative URL',
        call: () => cache.delete('/a'),
        outcome: relativeKey('/a'),
        requests: [],
      },
      {
        name: 'mailto URL',
        call: () => cache.delete('mailto:a@example.com'),
        outcome: invalidKey,
        requests: [],
      },
      {
        // The standard URL parser accepts userinfo; kj doesn't.
        name: 'userinfo',
        call: () => cache.delete('https://user:pass@example.com/a'),
        outcome: invalidKey,
        requests: [],
      },
      {
        name: 'options not an object',
        call: () => cache.delete(URL_A, 'x'),
        outcome: early(
          'TypeError',
          "Failed to execute 'delete' on 'Cache': parameter 2 is not of type 'CacheQueryOptions'."
        ),
        requests: [],
      },
    ]);
  },
};
