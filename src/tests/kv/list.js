// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// list(): the query it sends and how the JSON answer becomes the result.
// Each key's string `metadata` is replaced by its parsed JSON value, and
// `cacheStatus` is set from CF-Cache-Status (null without one), with an
// ordinary [[Set]], overwriting any `cacheStatus` the answer had.
//
// Current behaviour, pinned on purpose: the request URL has no path, so the
// query follows the host directly (`https://fake-host?prefix=p`), and a
// string `metadata` that is not JSON rejects the whole list() with its
// SyntaxError.

import { deepStrictEqual, strictEqual } from 'node:assert';
import {
  KV,
  matching,
  MOCK,
  pinner,
  rejected,
  resolved,
  runVectors,
} from 'harness';

function listAnswer(prefix, limit) {
  if (prefix === 'not-found') {
    return { body: '{"keys":[],"list_complete":true}' };
  }
  const keys = Array.from({ length: limit }, (_, i) => ({
    name: `test${i}`,
    metadata: { someMetadataKey: 'someMetadataValue' },
  }));
  return {
    headers: { 'CF-Cache-Status': 'HIT' },
    body: JSON.stringify({
      keys,
      list_complete: limit === 100,
      cursor: limit === 100 ? undefined : '6Ck1la0VxJ0djhidm1MdX2FyD',
      expiration: 1234,
    }),
  };
}

// The cases of src/workerd/api/tests/kv-test.js's listTest.
export const listBasics = {
  async test() {
    await MOCK.reset([
      listAnswer('te', 3),
      listAnswer('te', 100),
      { ...listAnswer('not-found'), headers: { 'CF-Cache-Status': 'HIT' } },
    ]);
    let result = await KV.list({ prefix: 'te' });
    strictEqual(result.keys.length, 3);
    strictEqual(result.list_complete, false);
    strictEqual(result.cursor, '6Ck1la0VxJ0djhidm1MdX2FyD');
    result = await KV.list({ prefix: 'te', limit: 100, cursor: '123' });
    strictEqual(result.keys.length, 100);
    strictEqual(result.list_complete, true);
    result = await KV.list({ prefix: 'not-found' });
    deepStrictEqual(result, {
      keys: [],
      list_complete: true,
      cacheStatus: 'HIT',
    });
    const { requests } = await MOCK.takeLog();
    deepStrictEqual(
      requests.map((r) => r.url),
      [
        'https://fake-host?prefix=te',
        'https://fake-host?key_count_limit=100&prefix=te&cursor=123',
        'https://fake-host?prefix=not-found',
      ]
    );
  },
};

export const listResponses = {
  async test() {
    const bodies = {
      'string metadata parsed': {
        body: '{"keys":[{"name":"a","metadata":"{\\"m\\":1}"},{"name":"b","metadata":"\\"s\\""}],"list_complete":true}',
      },
      'non-string metadata kept': {
        body: '{"keys":[{"name":"a","metadata":{"m":1}},{"name":"b","metadata":5},{"name":"c","metadata":null},{"name":"d"}]}',
      },
      'invalid metadata JSON': {
        body: '{"keys":[{"name":"a","metadata":"{bad"}]}',
      },
      'empty metadata string': {
        body: '{"keys":[{"name":"a","metadata":""}]}',
      },
      'expiration and extra fields kept': {
        body: '{"keys":[{"name":"a","expiration":1700000000,"extra":true}],"list_complete":false,"cursor":"c","other":1}',
      },
      'cacheStatus in answer overwritten': {
        body: '{"keys":[],"cacheStatus":"from body"}',
        headers: { 'CF-Cache-Status': 'EXPIRED' },
      },
      'cacheStatus in answer replaced by null': {
        body: '{"keys":[],"cacheStatus":"from body"}',
      },
      'keys not an array': { body: '{"keys":{"0":{"metadata":"1"}}}' },
      'key entries not objects': {
        body: '{"keys":["a",1,null,[{"metadata":"1"}]]}',
      },
      'no keys': { body: '{"list_complete":true}' },
      'array answer': { body: '[1,2]' },
      'invalid JSON': { body: '{bad' },
      'gzip body': {
        gzip: '{"keys":[{"name":"z","metadata":"[1]"}]}',
        headers: { 'CF-Cache-Status': 'HIT' },
      },
      'cursor and expiration types': {
        body: '{"keys":[],"cursor":5,"expiration":"10","list_complete":"yes"}',
      },
    };
    await runVectors(
      EXPECTED,
      'listResponses',
      Object.entries(bodies).map(([label, response]) => ({
        name: `list response ${label}`,
        run: () => KV.list(),
        responses: [response],
      }))
    );
  },
};

// A JSON answer that is not an object fails an internal assertion, so the
// rejection is an opaque internal error.
export const listNonObjectAnswer = {
  async test() {
    const pin = pinner(EXPECTED, 'listNonObjectAnswer');
    for (const body of ['null', '"str"', '5']) {
      await MOCK.reset([{ body }]);
      let error;
      await KV.list().then(
        () => {
          error = 'resolved';
        },
        (e) => {
          error = e;
        }
      );
      pin(`list answering ${body}`, {
        constructorIsError: error?.constructor === Error,
        message: error?.message,
      });
      await MOCK.takeLog();
    }
    pin.done();
  },
};

export const listResultKeyOrder = {
  async test() {
    await MOCK.reset([
      { body: '{"keys":[],"list_complete":true,"cursor":"c"}' },
    ]);
    deepStrictEqual(Object.keys(await KV.list()), [
      'keys',
      'list_complete',
      'cursor',
      'cacheStatus',
    ]);
    await MOCK.takeLog();
  },
};

const INTERNAL_ERROR = {
  constructorIsError: true,
  message: matching(
    'an internal error',
    (m) => typeof m === 'string' && m.startsWith('internal error')
  ),
};

// The C++ class fails a KJ_ASSERT, which a TypeScript class cannot
// reasonably reproduce: there, any Error rejection is accepted.
const ANY_ERROR = {
  constructorIsError: true,
  message: matching('a string', (m) => typeof m === 'string'),
};

const EXPECTED = {
  listNonObjectAnswer: {
    'list answering null': INTERNAL_ERROR,
    'list answering "str"': INTERNAL_ERROR,
    'list answering 5': INTERNAL_ERROR,
  },
  'listNonObjectAnswer:ts': {
    'list answering null': ANY_ERROR,
    'list answering "str"': ANY_ERROR,
    'list answering 5': ANY_ERROR,
  },
  listResponses: {
    'list response string metadata parsed': resolved(
      {
        keys: [
          { name: 'a', metadata: { m: 1 } },
          { name: 'b', metadata: 's' },
        ],
        list_complete: true,
        cacheStatus: null,
      },
      'GET https://fake-host body=""'
    ),
    'list response non-string metadata kept': resolved(
      {
        keys: [
          { name: 'a', metadata: { m: 1 } },
          { name: 'b', metadata: 5 },
          { name: 'c', metadata: null },
          { name: 'd' },
        ],
        cacheStatus: null,
      },
      'GET https://fake-host body=""'
    ),
    'list response invalid metadata JSON': rejected(
      "SyntaxError: Expected property name or '}' in JSON at position 1 (line 1 column 2)",
      'GET https://fake-host body=""'
    ),
    'list response empty metadata string': rejected(
      'SyntaxError: Unexpected end of JSON input',
      'GET https://fake-host body=""'
    ),
    'list response expiration and extra fields kept': resolved(
      {
        keys: [{ name: 'a', expiration: 1700000000, extra: true }],
        list_complete: false,
        cursor: 'c',
        other: 1,
        cacheStatus: null,
      },
      'GET https://fake-host body=""'
    ),
    'list response cacheStatus in answer overwritten': resolved(
      { keys: [], cacheStatus: 'EXPIRED' },
      'GET https://fake-host body=""'
    ),
    'list response cacheStatus in answer replaced by null': resolved(
      { keys: [], cacheStatus: null },
      'GET https://fake-host body=""'
    ),
    'list response keys not an array': resolved(
      { keys: { 0: { metadata: '1' } }, cacheStatus: null },
      'GET https://fake-host body=""'
    ),
    'list response key entries not objects': resolved(
      { keys: ['a', 1, null, [{ metadata: '1' }]], cacheStatus: null },
      'GET https://fake-host body=""'
    ),
    'list response no keys': resolved(
      { list_complete: true, cacheStatus: null },
      'GET https://fake-host body=""'
    ),
    'list response array answer': resolved(
      [1, 2],
      'GET https://fake-host body=""'
    ),
    'list response invalid JSON': rejected(
      "SyntaxError: Expected property name or '}' in JSON at position 1 (line 1 column 2)",
      'GET https://fake-host body=""'
    ),
    'list response gzip body': resolved(
      { keys: [{ name: 'z', metadata: [1] }], cacheStatus: 'HIT' },
      'GET https://fake-host body=""'
    ),
    'list response cursor and expiration types': resolved(
      {
        keys: [],
        cursor: 5,
        expiration: '10',
        list_complete: 'yes',
        cacheStatus: null,
      },
      'GET https://fake-host body=""'
    ),
  },
};
