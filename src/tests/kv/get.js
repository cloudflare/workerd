// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Single-key get() and getWithMetadata(): the request each sends and how the
// response becomes a result for every type, including the
// CF-KV-Metadata and CF-Cache-Status headers and compressed bodies.
//
// Current behaviour, pinned on purpose:
// - get() parses the CF-KV-Metadata header too, and rejects with its
//   SyntaxError when the header is not JSON, although it discards the
//   metadata.
// - A key with a lone surrogate is percent-encoded as the surrogate's
//   three-byte generalized UTF-8 form (%ED%A0%80), not as U+FFFD.
// - get(key, type) with an unknown type still sends the request; the type is
//   rejected only once a value comes back (see errors.js).

import { ok, strictEqual, deepStrictEqual } from 'node:assert';
import { call, KV, MOCK, rejected, resolved, runVectors } from 'harness';
import { usingTsStreams } from 'which-impl';

const META = '{"someMetadataKey":"someMetadataValue","someUnicodeMeta":"🤓"}';

// The cases of src/workerd/api/tests/kv-test.js's getTest.
export const getBasics = {
  async test() {
    await MOCK.reset([
      { body: 'value-success' },
      { status: 404 },
      { status: 500 },
      { body: '{"example":"values"}' },
      { body: '{"example":"values"}' },
      { body: 'value-success' },
      { body: 'value-success' },
    ]);
    strictEqual(await KV.get('success', {}), 'value-success');
    strictEqual(await KV.get('fail-client'), null);
    await KV.get('fail-server').then(
      () => {
        throw new Error('resolved');
      },
      (e) => strictEqual(e.message, 'KV GET failed: 500 Internal Server Error')
    );
    strictEqual(await KV.get('get-json'), '{"example":"values"}');
    deepStrictEqual(await KV.get('get-json', 'json'), { example: 'values' });
    const stream = await KV.get('success', 'stream');
    ok(stream instanceof ReadableStream);
    strictEqual(await new Response(stream).text(), 'value-success');
    const buffer = await KV.get('success', 'arrayBuffer');
    ok(buffer instanceof ArrayBuffer);
    strictEqual(new TextDecoder().decode(buffer), 'value-success');
    const { requests, unusedResponses } = await MOCK.takeLog();
    strictEqual(unusedResponses, 0);
    deepStrictEqual(
      requests.map((r) => r.url),
      [
        'https://fake-host/success?urlencoded=true',
        'https://fake-host/fail-client?urlencoded=true',
        'https://fake-host/fail-server?urlencoded=true',
        'https://fake-host/get-json?urlencoded=true',
        'https://fake-host/get-json?urlencoded=true',
        'https://fake-host/success?urlencoded=true',
        'https://fake-host/success?urlencoded=true',
      ]
    );
  },
};

// The stream get() returns comes from the cell's streams implementation, and
// so does the global ReadableStream: only the C++ one is native code.
export const streamImplementation = {
  async test() {
    await MOCK.reset([{ body: 'v' }]);
    const stream = await KV.get('k', 'stream');
    ok(stream instanceof ReadableStream);
    strictEqual(
      Function.prototype.toString
        .call(ReadableStream)
        .includes('[native code]'),
      !usingTsStreams
    );
    strictEqual(await new Response(stream).text(), 'v');
    await MOCK.takeLog();
  },
};

const bodies = {
  text: { body: 'hello' },
  'empty body': { body: '' },
  'no body': {},
  'JSON body': { body: '{"a":[1,2,{"b":null}]}' },
  'JSON scalar body': { body: '42' },
  'invalid JSON body': { body: '{not json' },
  'invalid UTF-8 body': { body: new Uint8Array([0x61, 0xff, 0x62]) },
  'UTF-8 BOM body': { body: '\ufeff{"a":1}' },
  'gzip body': { gzip: '{"zipped":true}' },
  'unknown content-encoding': {
    body: 'raw',
    headers: { 'content-encoding': 'br-unknown' },
  },
  'content-type ignored': {
    body: '{"a":1}',
    headers: { 'content-type': 'application/octet-stream' },
  },
};

// The bodies each type tells apart: text decoding for text, parsing for
// json, raw bytes for arrayBuffer and stream. Every type decodes gzip.
const bodiesByType = {
  text: [
    'text',
    'empty body',
    'no body',
    'invalid UTF-8 body',
    'UTF-8 BOM body',
    'gzip body',
    'unknown content-encoding',
  ],
  json: [
    'JSON body',
    'JSON scalar body',
    'invalid JSON body',
    'empty body',
    'UTF-8 BOM body',
    'gzip body',
    'content-type ignored',
  ],
  arrayBuffer: ['no body', 'invalid UTF-8 body', 'UTF-8 BOM body', 'gzip body'],
  stream: ['text', 'no body', 'gzip body', 'unknown content-encoding'],
};

export const responseTypes = {
  async test() {
    const vectors = [];
    for (const [type, labels] of Object.entries(bodiesByType)) {
      for (const label of labels) {
        vectors.push({
          name: `get ${type} ${label}`,
          run: () => KV.get('k', type),
          responses: [bodies[label]],
        });
      }
    }
    await runVectors(EXPECTED, 'responseTypes', vectors);
  },
};

export const getWithMetadataResults = {
  async test() {
    await runVectors(EXPECTED, 'getWithMetadataResults', [
      {
        name: 'getWithMetadata with metadata and cache status',
        run: () => KV.getWithMetadata('key1'),
        responses: [
          {
            body: 'value-key1',
            headers: { 'CF-KV-Metadata': META, 'CF-Cache-Status': 'HIT' },
          },
        ],
      },
      {
        name: 'getWithMetadata without headers',
        run: () => KV.getWithMetadata('k'),
        responses: [{ body: 'v' }],
      },
      {
        name: 'getWithMetadata json type',
        run: () => KV.getWithMetadata('k', 'json'),
        responses: [{ body: '[1]', headers: { 'CF-KV-Metadata': '"s"' } }],
      },
      {
        name: 'getWithMetadata options object',
        run: () =>
          KV.getWithMetadata('k', { type: 'arrayBuffer', cacheTtl: 90 }),
        responses: [{ body: 'ab', headers: { 'CF-KV-Metadata': 'null' } }],
      },
      {
        name: 'getWithMetadata stream',
        run: () => KV.getWithMetadata('k', 'stream'),
        responses: [
          { body: 'streamed', headers: { 'CF-KV-Metadata': '{"m":1}' } },
        ],
      },
      {
        name: 'getWithMetadata invalid metadata JSON',
        run: () => KV.getWithMetadata('k'),
        responses: [{ body: 'v', headers: { 'CF-KV-Metadata': '{bad' } }],
      },
      {
        name: 'getWithMetadata empty metadata header',
        run: () => KV.getWithMetadata('k'),
        responses: [{ body: 'v', headers: { 'CF-KV-Metadata': '' } }],
      },
      {
        name: 'getWithMetadata 404 with cache status',
        run: () => KV.getWithMetadata('k'),
        responses: [
          {
            status: 404,
            headers: { 'CF-Cache-Status': 'MISS', 'CF-KV-Metadata': '{"m":1}' },
          },
        ],
      },
      {
        name: 'getWithMetadata 410',
        run: () => KV.getWithMetadata('k'),
        responses: [{ status: 410 }],
      },
      {
        name: 'getWithMetadata unusual cache status',
        run: () => KV.getWithMetadata('k'),
        responses: [
          { body: 'v', headers: { 'CF-Cache-Status': ' Some Value ' } },
        ],
      },
      {
        name: 'get parses the metadata header it discards',
        run: () => KV.get('k'),
        responses: [{ body: 'v', headers: { 'CF-KV-Metadata': '{bad' } }],
      },
    ]);
  },
};

export const getWithMetadataKeyOrder = {
  async test() {
    await MOCK.reset([
      { body: 'v', headers: { 'CF-Cache-Status': 'HIT' } },
      { status: 404 },
    ]);
    deepStrictEqual(Object.keys(await KV.getWithMetadata('k')), [
      'value',
      'metadata',
      'cacheStatus',
    ]);
    deepStrictEqual(Object.keys(await KV.getWithMetadata('k')), [
      'value',
      'metadata',
      'cacheStatus',
    ]);
    await MOCK.takeLog();
  },
};

// Each JSON result is a fresh object, not shared or frozen.
export const resultsAreFresh = {
  async test() {
    const actual = await call(async () => {
      const a = await KV.get('k', 'json');
      const b = await KV.get('k', 'json');
      return {
        same: a === b,
        frozen: Object.isFrozen(a),
      };
    }, [{ body: '{}' }, { body: '{}' }]);
    deepStrictEqual(actual.resolved, { same: false, frozen: false });
  },
};

// Keys are percent-encoded into the path with kj::Url's path encoding, and
// the urlencoded=true query parameter tells KV so. delete() encodes with
// kj::encodeUriComponent instead.
export const keyEncoding = {
  async test() {
    const keys = {
      'ASCII characters':
        ' !"#$%&\'()*+,/:;<=>?@[\\]^`{|}~\u0000\u0001\n\t\u007f%20%2F%zz',
      'non-ASCII characters and a lone surrogate': 'é水\u{1f600}a\ud800b',
      'leading slash': '/a/b',
      'dot segments inside': 'a/../b/./c',
    };
    const vectors = [];
    for (const [label, key] of Object.entries(keys)) {
      vectors.push({
        name: `get key encoding ${label}`,
        run: () => KV.get(key),
        responses: [{ body: 'v' }],
      });
      vectors.push({
        name: `put key encoding ${label}`,
        run: () => KV.put(key, 'v'),
      });
      vectors.push({
        name: `delete key encoding ${label}`,
        run: () => KV.delete(key),
      });
    }
    await runVectors(EXPECTED, 'keyEncoding', vectors);
  },
};

const EXPECTED = {
  getWithMetadataResults: {
    'getWithMetadata with metadata and cache status': resolved(
      {
        value: 'value-key1',
        metadata: {
          someMetadataKey: 'someMetadataValue',
          someUnicodeMeta: '🤓',
        },
        cacheStatus: 'HIT',
      },
      'GET https://fake-host/key1?urlencoded=true body=""'
    ),
    'getWithMetadata without headers': resolved(
      { value: 'v', metadata: null, cacheStatus: null },
      'GET https://fake-host/k?urlencoded=true body=""'
    ),
    'getWithMetadata json type': resolved(
      { value: [1], metadata: 's', cacheStatus: null },
      'GET https://fake-host/k?urlencoded=true body=""'
    ),
    'getWithMetadata options object': resolved(
      { value: { ArrayBuffer: '6162' }, metadata: null, cacheStatus: null },
      'GET https://fake-host/k?urlencoded=true&cache_ttl=90 body=""'
    ),
    'getWithMetadata stream': resolved(
      {
        value: { ReadableStream: 'streamed' },
        metadata: { m: 1 },
        cacheStatus: null,
      },
      'GET https://fake-host/k?urlencoded=true body=""'
    ),
    'getWithMetadata invalid metadata JSON': rejected(
      "SyntaxError: Expected property name or '}' in JSON at position 1 (line 1 column 2)",
      'GET https://fake-host/k?urlencoded=true body=""'
    ),
    'getWithMetadata empty metadata header': resolved(
      { value: 'v', metadata: null, cacheStatus: null },
      'GET https://fake-host/k?urlencoded=true body=""'
    ),
    'getWithMetadata 404 with cache status': resolved(
      { value: null, metadata: null, cacheStatus: 'MISS' },
      'GET https://fake-host/k?urlencoded=true body=""'
    ),
    'getWithMetadata 410': resolved(
      { value: null, metadata: null, cacheStatus: null },
      'GET https://fake-host/k?urlencoded=true body=""'
    ),
    'getWithMetadata unusual cache status': resolved(
      { value: 'v', metadata: null, cacheStatus: 'Some Value' },
      'GET https://fake-host/k?urlencoded=true body=""'
    ),
    'get parses the metadata header it discards': rejected(
      "SyntaxError: Expected property name or '}' in JSON at position 1 (line 1 column 2)",
      'GET https://fake-host/k?urlencoded=true body=""'
    ),
  },
  keyEncoding: {
    'get key encoding ASCII characters': resolved(
      'v',
      'GET https://fake-host/%20!%22%23$%25&\'()*+,%2F:;%3C=%3E%3F@[%5C]^%60%7B|%7D~%00%01%0A%09%7F%2520%252F%25zz?urlencoded=true body=""'
    ),
    'put key encoding ASCII characters': resolved(
      '<undefined>',
      'PUT https://fake-host/%20!%22%23$%25&\'()*+,%2F:;%3C=%3E%3F@[%5C]^%60%7B|%7D~%00%01%0A%09%7F%2520%252F%25zz?urlencoded=true body="v"'
    ),
    'delete key encoding ASCII characters': resolved(
      '<undefined>',
      'DELETE https://fake-host/%20!%22%23%24%25%26\'()*%2B%2C%2F%3A%3B%3C%3D%3E%3F%40%5B%5C%5D%5E%60%7B%7C%7D~%00%01%0A%09%7F%2520%252F%25zz?urlencoded=true body=""'
    ),
    'get key encoding non-ASCII characters and a lone surrogate': resolved(
      'v',
      'GET https://fake-host/%C3%A9%E6%B0%B4%F0%9F%98%80a%ED%A0%80b?urlencoded=true body=""'
    ),
    'put key encoding non-ASCII characters and a lone surrogate': resolved(
      '<undefined>',
      'PUT https://fake-host/%C3%A9%E6%B0%B4%F0%9F%98%80a%ED%A0%80b?urlencoded=true body="v"'
    ),
    'delete key encoding non-ASCII characters and a lone surrogate': resolved(
      '<undefined>',
      'DELETE https://fake-host/%C3%A9%E6%B0%B4%F0%9F%98%80a%ED%A0%80b?urlencoded=true body=""'
    ),
    'get key encoding leading slash': resolved(
      'v',
      'GET https://fake-host/%2Fa%2Fb?urlencoded=true body=""'
    ),
    'put key encoding leading slash': resolved(
      '<undefined>',
      'PUT https://fake-host/%2Fa%2Fb?urlencoded=true body="v"'
    ),
    'delete key encoding leading slash': resolved(
      '<undefined>',
      'DELETE https://fake-host/%2Fa%2Fb?urlencoded=true body=""'
    ),
    'get key encoding dot segments inside': resolved(
      'v',
      'GET https://fake-host/a%2F..%2Fb%2F.%2Fc?urlencoded=true body=""'
    ),
    'put key encoding dot segments inside': resolved(
      '<undefined>',
      'PUT https://fake-host/a%2F..%2Fb%2F.%2Fc?urlencoded=true body="v"'
    ),
    'delete key encoding dot segments inside': resolved(
      '<undefined>',
      'DELETE https://fake-host/a%2F..%2Fb%2F.%2Fc?urlencoded=true body=""'
    ),
  },
  responseTypes: {
    'get text text': resolved(
      'hello',
      'GET https://fake-host/k?urlencoded=true body=""'
    ),
    'get text empty body': resolved(
      '',
      'GET https://fake-host/k?urlencoded=true body=""'
    ),
    'get text no body': resolved(
      '',
      'GET https://fake-host/k?urlencoded=true body=""'
    ),
    'get text invalid UTF-8 body': resolved(
      'a�b',
      'GET https://fake-host/k?urlencoded=true body=""'
    ),
    'get text UTF-8 BOM body': resolved(
      '﻿{"a":1}',
      'GET https://fake-host/k?urlencoded=true body=""'
    ),
    'get text gzip body': resolved(
      '{"zipped":true}',
      'GET https://fake-host/k?urlencoded=true body=""'
    ),
    'get text unknown content-encoding': resolved(
      'raw',
      'GET https://fake-host/k?urlencoded=true body=""'
    ),
    'get json JSON body': resolved(
      { a: [1, 2, { b: null }] },
      'GET https://fake-host/k?urlencoded=true body=""'
    ),
    'get json JSON scalar body': resolved(
      42,
      'GET https://fake-host/k?urlencoded=true body=""'
    ),
    'get json invalid JSON body': rejected(
      "SyntaxError: Expected property name or '}' in JSON at position 1 (line 1 column 2)",
      'GET https://fake-host/k?urlencoded=true body=""'
    ),
    'get json empty body': rejected(
      'SyntaxError: Unexpected end of JSON input',
      'GET https://fake-host/k?urlencoded=true body=""'
    ),
    'get json UTF-8 BOM body': rejected(
      'SyntaxError: Unexpected token \'﻿\', "﻿{"a":1}" is not valid JSON',
      'GET https://fake-host/k?urlencoded=true body=""'
    ),
    'get json gzip body': resolved(
      { zipped: true },
      'GET https://fake-host/k?urlencoded=true body=""'
    ),
    'get json content-type ignored': resolved(
      { a: 1 },
      'GET https://fake-host/k?urlencoded=true body=""'
    ),
    'get arrayBuffer no body': resolved(
      { ArrayBuffer: '' },
      'GET https://fake-host/k?urlencoded=true body=""'
    ),
    'get arrayBuffer invalid UTF-8 body': resolved(
      { ArrayBuffer: '61ff62' },
      'GET https://fake-host/k?urlencoded=true body=""'
    ),
    'get arrayBuffer UTF-8 BOM body': resolved(
      { ArrayBuffer: 'efbbbf7b2261223a317d' },
      'GET https://fake-host/k?urlencoded=true body=""'
    ),
    'get arrayBuffer gzip body': resolved(
      { ArrayBuffer: '7b227a6970706564223a747275657d' },
      'GET https://fake-host/k?urlencoded=true body=""'
    ),
    'get stream text': resolved(
      { ReadableStream: 'hello' },
      'GET https://fake-host/k?urlencoded=true body=""'
    ),
    'get stream no body': resolved(
      { ReadableStream: '' },
      'GET https://fake-host/k?urlencoded=true body=""'
    ),
    'get stream gzip body': resolved(
      { ReadableStream: '{"zipped":true}' },
      'GET https://fake-host/k?urlencoded=true body=""'
    ),
    'get stream unknown content-encoding': resolved(
      { ReadableStream: 'raw' },
      'GET https://fake-host/k?urlencoded=true body=""'
    ),
  },
};
