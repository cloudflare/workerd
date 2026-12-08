// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Bulk get() and getWithMetadata() with an array of keys: the POST body sent
// to /bulk/get and how the JSON object answered becomes a Map.
//
// Current behaviour, pinned on purpose: the Map is built from the response
// object's own non-index string keys, so a key that is a canonical array
// index ("0", "42", "4294967294") is silently left out of the result. Values
// are taken as they are, with no per-key parsing, whatever the type.

import { deepStrictEqual, ok, strictEqual } from 'node:assert';
import { KV, MOCK, rejected, resolved, runVectors } from 'harness';

// Answers like the mock in src/workerd/api/tests/kv-test.js.
function bulkAnswer(keys, { type, withMetadata } = {}) {
  const result = {};
  for (const key of keys) {
    let value =
      type === 'json'
        ? { example: `values-${key}` }
        : JSON.stringify({ example: `values-${key}` });
    if (key === 'not-found') value = null;
    result[key] =
      withMetadata && value !== null
        ? { value, metadata: 'example-metadata' }
        : value;
  }
  return { body: JSON.stringify(result) };
}

// The cases of src/workerd/api/tests/kv-test.js's getBulkTest.
export const bulkBasics = {
  async test() {
    const keys100 = Array.from({ length: 100 }, (_, i) => `key${i}`);
    await MOCK.reset([
      bulkAnswer(['key1', 'key"2']),
      bulkAnswer(['key1', 'key2']),
      bulkAnswer(keys100),
      { status: 400 },
      bulkAnswer(['key1', 'not-found']),
      { status: 400 },
      bulkAnswer(['key1', 'key2'], { type: 'json' }),
      { status: 500 },
      bulkAnswer(['key1'], { withMetadata: true }),
      bulkAnswer(['key1', 'key2'], { type: 'json', withMetadata: true }),
    ]);
    deepStrictEqual(
      await KV.get(['key1', 'key"2']),
      new Map([
        ['key1', '{"example":"values-key1"}'],
        ['key"2', '{"example":"values-key\\"2"}'],
      ])
    );
    deepStrictEqual(
      await KV.get(['key1', 'key2'], {}),
      new Map([
        ['key1', '{"example":"values-key1"}'],
        ['key2', '{"example":"values-key2"}'],
      ])
    );
    deepStrictEqual(
      await KV.get(keys100, {}),
      new Map(keys100.map((k) => [k, `{"example":"values-${k}"}`]))
    );
    await KV.get([...keys100, 'key100']).then(
      () => {
        throw new Error('resolved');
      },
      (e) => strictEqual(e.message, 'KV GET_BULK failed: 400 Bad Request')
    );
    deepStrictEqual(
      await KV.get(['key1', 'not-found'], { cacheTtl: 100 }),
      new Map([
        ['key1', '{"example":"values-key1"}'],
        ['not-found', null],
      ])
    );
    await KV.get([]).then(
      () => {
        throw new Error('resolved');
      },
      (e) => strictEqual(e.message, 'KV GET_BULK failed: 400 Bad Request')
    );
    deepStrictEqual(
      await KV.get(['key1', 'key2'], 'json'),
      new Map([
        ['key1', { example: 'values-key1' }],
        ['key2', { example: 'values-key2' }],
      ])
    );
    await KV.get(['key-not-json', 'key2'], 'json').then(
      () => {
        throw new Error('resolved');
      },
      (e) =>
        strictEqual(e.message, 'KV GET_BULK failed: 500 Internal Server Error')
    );
    deepStrictEqual(
      await KV.getWithMetadata(['key1']),
      new Map([
        [
          'key1',
          { metadata: 'example-metadata', value: '{"example":"values-key1"}' },
        ],
      ])
    );
    deepStrictEqual(
      await KV.getWithMetadata(['key1', 'key2'], 'json'),
      new Map([
        [
          'key1',
          { metadata: 'example-metadata', value: { example: 'values-key1' } },
        ],
        [
          'key2',
          { metadata: 'example-metadata', value: { example: 'values-key2' } },
        ],
      ])
    );
    const { requests, unusedResponses } = await MOCK.takeLog();
    strictEqual(unusedResponses, 0);
    deepStrictEqual(
      requests.map((r) => r.body),
      [
        '{"keys":["key1","key\\"2"]}',
        '{"keys":["key1","key2"]}',
        JSON.stringify({ keys: keys100 }),
        JSON.stringify({ keys: [...keys100, 'key100'] }),
        '{"keys":["key1","not-found"],"cacheTtl":"100"}',
        '{"keys":[]}',
        '{"keys":["key1","key2"],"type":"json"}',
        '{"keys":["key-not-json","key2"],"type":"json"}',
        '{"keys":["key1"],"withMetadata":true}',
        '{"keys":["key1","key2"],"type":"json","withMetadata":true}',
      ]
    );
  },
};

// Current behaviour, pinned on purpose: the bulk response body is read
// without decoding its Content-Encoding (single-key get() and list() decode
// it), and the Map takes non-enumerable own properties too, such as an array
// answer's `length`. A JSON answer that is not an object gives an empty Map.
// Keys are not validated, unlike single-key ones: empty, ".", ".." and
// over-long keys are sent, and a lone surrogate in one is sent as U+FFFD.
export const bulkResponses = {
  async test() {
    const bodies = {
      'index-like keys':
        '{"0":"zero","42":"x","4294967294":"max index","4294967295":"not an index","-1":"neg","01":"leading zero","1.5":"frac","a":"A"}',
      'key order': '{"b":1,"a":2,"c":3}',
      'duplicate keys': '{"a":1,"a":2}',
      '__proto__ key': '{"__proto__":"p","constructor":"c"}',
      'empty object': '{}',
      'non-string values': '{"a":1,"b":true,"c":{"d":[1]},"e":[]}',
      'array body': '["x","y"]',
      'null body': 'null',
      'number body': '5',
      'invalid JSON': '{bad',
      'empty body': '',
      'unicode keys':
        '{"\\u00e9":"e","\\ud83d\\ude00":"emoji","\\ud800":"lone"}',
    };
    const vectors = Object.entries(bodies).map(([label, body]) => ({
      name: `bulk response ${label}`,
      run: () => KV.get(['a']),
      responses: [{ body }],
    }));
    vectors.push({
      name: 'bulk response gzip',
      run: () => KV.get(['a']),
      responses: [{ gzip: '{"a":"zipped"}' }],
    });
    vectors.push({
      name: 'bulk getWithMetadata values are not reshaped',
      run: () => KV.getWithMetadata(['a', 'b']),
      responses: [
        { body: '{"a":"bare","b":{"value":"v","metadata":"{\\"m\\":1}"}}' },
      ],
    });
    vectors.push({
      name: 'bulk request keys',
      run: () => KV.get(['', '.', 'a'.repeat(600), 'a\ud800', 'é', 'a"b\\c']),
      responses: [{ body: '{}' }],
    });
    vectors.push({
      name: 'bulk getWithMetadata request keys',
      run: () => KV.getWithMetadata(['', '..', '\ud800'.repeat(171)]),
      responses: [{ body: '{}' }],
    });
    vectors.push({
      name: 'bulk duplicate request keys',
      run: () => KV.get(['a', 'a']),
      responses: [{ body: '{"a":1}' }],
    });
    vectors.push({
      name: 'bulk 404',
      run: () => KV.get(['a']),
      responses: [{ status: 404 }],
    });
    await runVectors(EXPECTED, 'bulkResponses', vectors);
  },
};

export const bulkMapIsARealmMap = {
  async test() {
    await MOCK.reset([{ body: '{"a":1}' }]);
    const map = await KV.get(['a']);
    ok(map instanceof Map);
    strictEqual(Object.getPrototypeOf(map), Map.prototype);
    deepStrictEqual(Reflect.ownKeys(map), []);
    await MOCK.takeLog();
  },
};

const EXPECTED = {
  bulkResponses: {
    'bulk response index-like keys': resolved(
      {
        Map: [
          ['4294967295', 'not an index'],
          ['-1', 'neg'],
          ['01', 'leading zero'],
          ['1.5', 'frac'],
          ['a', 'A'],
        ],
      },
      'POST https://fake-host/bulk/get body="{\\"keys\\":[\\"a\\"]}"'
    ),
    'bulk response key order': resolved(
      {
        Map: [
          ['b', 1],
          ['a', 2],
          ['c', 3],
        ],
      },
      'POST https://fake-host/bulk/get body="{\\"keys\\":[\\"a\\"]}"'
    ),
    'bulk response duplicate keys': resolved(
      { Map: [['a', 2]] },
      'POST https://fake-host/bulk/get body="{\\"keys\\":[\\"a\\"]}"'
    ),
    'bulk response __proto__ key': resolved(
      {
        Map: [
          ['__proto__', 'p'],
          ['constructor', 'c'],
        ],
      },
      'POST https://fake-host/bulk/get body="{\\"keys\\":[\\"a\\"]}"'
    ),
    'bulk response empty object': resolved(
      { Map: [] },
      'POST https://fake-host/bulk/get body="{\\"keys\\":[\\"a\\"]}"'
    ),
    'bulk response non-string values': resolved(
      {
        Map: [
          ['a', 1],
          ['b', true],
          ['c', { d: [1] }],
          ['e', []],
        ],
      },
      'POST https://fake-host/bulk/get body="{\\"keys\\":[\\"a\\"]}"'
    ),
    'bulk response array body': resolved(
      { Map: [['length', 2]] },
      'POST https://fake-host/bulk/get body="{\\"keys\\":[\\"a\\"]}"'
    ),
    'bulk response null body': resolved(
      { Map: [] },
      'POST https://fake-host/bulk/get body="{\\"keys\\":[\\"a\\"]}"'
    ),
    'bulk response number body': resolved(
      { Map: [] },
      'POST https://fake-host/bulk/get body="{\\"keys\\":[\\"a\\"]}"'
    ),
    'bulk response invalid JSON': rejected(
      "SyntaxError: Expected property name or '}' in JSON at position 1 (line 1 column 2)",
      'POST https://fake-host/bulk/get body="{\\"keys\\":[\\"a\\"]}"'
    ),
    'bulk response empty body': rejected(
      'SyntaxError: Unexpected end of JSON input',
      'POST https://fake-host/bulk/get body="{\\"keys\\":[\\"a\\"]}"'
    ),
    'bulk response unicode keys': resolved(
      {
        Map: [
          ['é', 'e'],
          ['😀', 'emoji'],
          ['\ud800', 'lone'],
        ],
      },
      'POST https://fake-host/bulk/get body="{\\"keys\\":[\\"a\\"]}"'
    ),
    'bulk response gzip': rejected(
      'SyntaxError: Unexpected token \'\u001f\', "\u001f�\b\u0000\u0000\u0000\u0000\u0000\u0000\u0003"... is not valid JSON',
      'POST https://fake-host/bulk/get body="{\\"keys\\":[\\"a\\"]}"'
    ),
    'bulk getWithMetadata values are not reshaped': resolved(
      {
        Map: [
          ['a', 'bare'],
          ['b', { value: 'v', metadata: '{"m":1}' }],
        ],
      },
      'POST https://fake-host/bulk/get body="{\\"keys\\":[\\"a\\",\\"b\\"],\\"withMetadata\\":true}"'
    ),
    'bulk request keys': resolved(
      { Map: [] },
      'POST https://fake-host/bulk/get body="{\\"keys\\":[\\"\\",\\".\\",\\"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa\\",\\"a���\\",\\"é\\",\\"a\\\\\\"b\\\\\\\\c\\"]}"'
    ),
    'bulk getWithMetadata request keys': resolved(
      { Map: [] },
      'POST https://fake-host/bulk/get body="{\\"keys\\":[\\"\\",\\"..\\",\\"���������������������������������������������������������������������������������������������������������������������������������������������������������������������������������������������������������������������������������������������������������������������������������������������������������������������������������������������������������������������������������������������������������������������������������������������������������������������������������������������������������������������������������\\"],\\"withMetadata\\":true}"'
    ),
    'bulk duplicate request keys': resolved(
      { Map: [['a', 1]] },
      'POST https://fake-host/bulk/get body="{\\"keys\\":[\\"a\\",\\"a\\"]}"'
    ),
    'bulk 404': rejected(
      'Error: KV GET_BULK failed: 404 Not Found',
      'POST https://fake-host/bulk/get body="{\\"keys\\":[\\"a\\"]}"'
    ),
  },
};
