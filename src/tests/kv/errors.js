// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Key validation and error statuses, per method: the exact error, and
// whether the method throws it synchronously or returns a rejected promise.
// Every invalid key goes to get(); the other methods get one of each kind of
// error, since they share the check and differ only in how they report it
// and in the 414 message's label.
//
// Current behaviour, pinned on purpose:
// - getWithMetadata(key) throws key validation errors synchronously, where
//   get(key) and every other method reject.
// - Bulk get keys are not validated at all (see bulk.js).
// - An unknown `type` is only rejected after a successful response, so a
//   missing key with an unknown type resolves to null.
// - 404 and 410 mean "no value" for single-key get() and getWithMetadata()
//   only; list(), bulk get, put() and delete() fail on them like on any other
//   status outside 2xx. Redirects are not followed.

import { KV, rejected, resolved, runVectors, threw } from 'harness';

const invalidKeys = {
  empty: '',
  dot: '.',
  'dot dot': '..',
  '513 ASCII bytes': 'a'.repeat(513),
  '514 UTF-8 bytes from 257 two-byte characters': 'é'.repeat(257),
  '513 UTF-8 bytes from 171 lone surrogates': '\ud800'.repeat(171),
};

const someInvalidKeys = [
  'empty',
  'dot dot',
  '513 UTF-8 bytes from 171 lone surrogates',
];

const validKeys = {
  '512 ASCII bytes': 'a'.repeat(512),
  '512 UTF-8 bytes from 128 four-byte characters': '\u{1f600}'.repeat(128),
  'three dots': '...',
  'dot slash': './',
  space: ' ',
};

const keyMethods = {
  get: (key) => KV.get(key),
  getWithMetadata: (key) => KV.getWithMetadata(key),
  put: (key) => KV.put(key, 'v'),
  delete: (key) => KV.delete(key),
};

export const keyValidation = {
  async test() {
    const vectors = [];
    for (const [method, run] of Object.entries(keyMethods)) {
      const labels =
        method === 'get' ? Object.keys(invalidKeys) : someInvalidKeys;
      for (const label of labels) {
        vectors.push({
          name: `${method} invalid key ${label}`,
          run: () => run(invalidKeys[label]),
        });
      }
    }
    await runVectors(EXPECTED, 'keyValidation', vectors);
  },
};

// The longest key is accepted by every method; the other valid keys only go
// to get(), whose encoding of them get.js checks for the other methods.
export const validKeysAccepted = {
  async test() {
    const vectors = [];
    for (const [label, key] of Object.entries(validKeys)) {
      vectors.push({
        name: `get valid key ${label}`,
        run: () => keyMethods.get(key),
        responses: [{ body: 'x' }],
      });
    }
    for (const method of ['put', 'delete']) {
      const label = '512 UTF-8 bytes from 128 four-byte characters';
      vectors.push({
        name: `${method} valid key ${label}`,
        run: () => keyMethods[method](validKeys[label]),
      });
    }
    await runVectors(EXPECTED, 'validKeysAccepted', vectors);
  },
};

// Every response but 418's has its status's standard text.
const statuses = {
  404: {},
  410: {},
  418: { statusText: 'Short And Stout' },
  500: {},
  299: {},
  302: { headers: { location: 'https://elsewhere/' } },
  304: {},
};

const ALL = Object.keys(statuses);

// Each method and the statuses it gets: get() with a type, only those where
// the type makes a difference.
const statusMethods = {
  get: [() => KV.get('k'), ALL],
  'get json': [() => KV.get('k', 'json'), ['299', '404']],
  'get banana': [() => KV.get('k', 'banana'), ['299', '404']],
  getWithMetadata: [() => KV.getWithMetadata('k'), ALL],
  list: [() => KV.list(), ALL],
  put: [() => KV.put('k', 'v'), ALL],
  delete: [() => KV.delete('k'), ALL],
  'bulk get': [() => KV.get(['k']), ALL],
  'bulk getWithMetadata': [() => KV.getWithMetadata(['k']), ALL],
};

// The request each method in statusMethods sends.
const REQUESTS = {
  get: 'GET https://fake-host/k?urlencoded=true body=""',
  'get json': 'GET https://fake-host/k?urlencoded=true body=""',
  'get banana': 'GET https://fake-host/k?urlencoded=true body=""',
  getWithMetadata: 'GET https://fake-host/k?urlencoded=true body=""',
  list: 'GET https://fake-host body=""',
  put: 'PUT https://fake-host/k?urlencoded=true body="v"',
  delete: 'DELETE https://fake-host/k?urlencoded=true body=""',
  'bulk get': 'POST https://fake-host/bulk/get body="{\\"keys\\":[\\"k\\"]}"',
  'bulk getWithMetadata':
    'POST https://fake-host/bulk/get body="{\\"keys\\":[\\"k\\"],\\"withMetadata\\":true}"',
};

// Every response carries `CF-Cache-Status: MISS`.
export const errorStatuses = {
  async test() {
    const vectors = [];
    for (const [method, [run, methodStatuses]] of Object.entries(
      statusMethods
    )) {
      for (const status of methodStatuses) {
        const response = statuses[status];
        vectors.push({
          name: `${method} status ${status}`,
          run,
          responses: [
            {
              status: Number(status),
              ...response,
              headers: { 'cf-cache-status': 'MISS', ...response.headers },
            },
          ],
        });
      }
    }
    await runVectors(EXPECTED, 'errorStatuses', vectors);
  },
};

const STATUS_TEXT = {
  302: 'Found',
  304: 'Not Modified',
  404: 'Not Found',
  410: 'Gone',
  418: 'Short And Stout',
  500: 'Internal Server Error',
};

// The operation each method names in its error messages.
const LABELS = {
  get: 'GET',
  getWithMetadata: 'GET',
  list: 'GET',
  put: 'PUT',
  delete: 'DELETE',
  'bulk get': 'GET_BULK',
  'bulk getWithMetadata': 'GET_BULK',
};

// Every method in LABELS failing on `status`.
function failures(status) {
  return Object.fromEntries(
    Object.entries(LABELS).map(([method, label]) => [
      method,
      {
        rejected: `Error: KV ${label} failed: ${status} ${STATUS_TEXT[status]}`,
      },
    ])
  );
}

const UNKNOWN_TYPE =
  'TypeError: Unknown response type. Possible types are "text", "arrayBuffer", "json", and "stream".';
const EMPTY_JSON = 'SyntaxError: Unexpected end of JSON input';
const NO_VALUE = { resolved: null };
const NO_VALUE_WITH_METADATA = {
  resolved: { value: null, metadata: null, cacheStatus: 'MISS' },
};

// The outcome of each method on each status, as a {status: {method:
// outcome}} matrix: a 299 is a success with an empty body, 404 and 410 mean
// "no value" for single-key gets only, and every other status fails.
const STATUS_OUTCOMES = {
  299: {
    get: { resolved: '' },
    'get json': { rejected: EMPTY_JSON },
    'get banana': { rejected: UNKNOWN_TYPE },
    getWithMetadata: {
      resolved: { value: '', metadata: null, cacheStatus: 'MISS' },
    },
    list: { rejected: EMPTY_JSON },
    put: { resolved: '<undefined>' },
    delete: { resolved: '<undefined>' },
    'bulk get': { rejected: EMPTY_JSON },
    'bulk getWithMetadata': { rejected: EMPTY_JSON },
  },
  302: failures(302),
  304: failures(304),
  404: {
    ...failures(404),
    get: NO_VALUE,
    'get json': NO_VALUE,
    'get banana': NO_VALUE,
    getWithMetadata: NO_VALUE_WITH_METADATA,
  },
  410: {
    ...failures(410),
    get: NO_VALUE,
    getWithMetadata: NO_VALUE_WITH_METADATA,
  },
  418: failures(418),
  500: failures(500),
};

const EMPTY_KEY = 'TypeError: Key name cannot be empty.';

const EXPECTED = {
  errorStatuses: Object.fromEntries(
    Object.entries(STATUS_OUTCOMES).flatMap(([status, outcomes]) =>
      Object.entries(outcomes).map(([method, outcome]) => [
        `${method} status ${status}`,
        { ...outcome, requests: [REQUESTS[method]] },
      ])
    )
  ),
  keyValidation: {
    'get invalid key empty': rejected(EMPTY_KEY),
    'get invalid key dot': rejected(
      'TypeError: "." is not allowed as a key name.'
    ),
    'get invalid key dot dot': rejected(
      'TypeError: ".." is not allowed as a key name.'
    ),
    'get invalid key 513 ASCII bytes': rejected(
      'Error: KV GET failed: 414 UTF-8 encoded length of 513 exceeds key length limit of 512.'
    ),
    'get invalid key 514 UTF-8 bytes from 257 two-byte characters': rejected(
      'Error: KV GET failed: 414 UTF-8 encoded length of 514 exceeds key length limit of 512.'
    ),
    'get invalid key 513 UTF-8 bytes from 171 lone surrogates': rejected(
      'Error: KV GET failed: 414 UTF-8 encoded length of 513 exceeds key length limit of 512.'
    ),
    'getWithMetadata invalid key empty': threw(EMPTY_KEY),
    'getWithMetadata invalid key dot dot': threw(
      'TypeError: ".." is not allowed as a key name.'
    ),
    'getWithMetadata invalid key 513 UTF-8 bytes from 171 lone surrogates':
      threw(
        'Error: KV GET failed: 414 UTF-8 encoded length of 513 exceeds key length limit of 512.'
      ),
    'put invalid key empty': rejected(EMPTY_KEY),
    'put invalid key dot dot': rejected(
      'TypeError: ".." is not allowed as a key name.'
    ),
    'put invalid key 513 UTF-8 bytes from 171 lone surrogates': rejected(
      'Error: KV PUT failed: 414 UTF-8 encoded length of 513 exceeds key length limit of 512.'
    ),
    'delete invalid key empty': rejected(EMPTY_KEY),
    'delete invalid key dot dot': rejected(
      'TypeError: ".." is not allowed as a key name.'
    ),
    'delete invalid key 513 UTF-8 bytes from 171 lone surrogates': rejected(
      'Error: KV DELETE failed: 414 UTF-8 encoded length of 513 exceeds key length limit of 512.'
    ),
  },
  validKeysAccepted: {
    'get valid key 512 ASCII bytes': resolved(
      'x',
      'GET https://fake-host/aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa?urlencoded=true body=""'
    ),
    'get valid key 512 UTF-8 bytes from 128 four-byte characters': resolved(
      'x',
      'GET https://fake-host/%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80?urlencoded=true body=""'
    ),
    'get valid key three dots': resolved(
      'x',
      'GET https://fake-host/...?urlencoded=true body=""'
    ),
    'get valid key dot slash': resolved(
      'x',
      'GET https://fake-host/.%2F?urlencoded=true body=""'
    ),
    'get valid key space': resolved(
      'x',
      'GET https://fake-host/%20?urlencoded=true body=""'
    ),
    'put valid key 512 UTF-8 bytes from 128 four-byte characters': resolved(
      '<undefined>',
      'PUT https://fake-host/%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80?urlencoded=true body="v"'
    ),
    'delete valid key 512 UTF-8 bytes from 128 four-byte characters': resolved(
      '<undefined>',
      'DELETE https://fake-host/%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80%F0%9F%98%80?urlencoded=true body=""'
    ),
  },
};
