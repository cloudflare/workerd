// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Streaming tail worker for the spans service: records the spans of each
// invocation, with their attributes, in a SpansRecorder (spans-recorder.js),
// then checks the KV spans that each test in spans.js produced. Integer
// attributes arrive as BigInts and are recorded as strings with an `n`
// suffix. kvSpans waits for an outcome from every invocation it expects,
// the tests named in its table, whose spans are keyed by the invocation's
// entrypoint (the spans.js test's name).
//
// Current behaviour, pinned on purpose: a span is made before the key is
// validated, so an invalid key leaves a span with only the binding tags; a
// bulk get's keys tag cut in the middle of a character arrives with U+FFFD
// in its place; deleteBulk() makes no KV span.

import { pinner } from 'harness';
import { SpansRecorder } from 'spans-recorder';

const recorder = new SpansRecorder({
  value: (value) => (typeof value === 'bigint' ? `${value}n` : value),
});

export default {
  tailStream(onset) {
    return recorder.record(onset);
  },
};

export const kvSpans = {
  async test() {
    const pin = pinner(EXPECTED, 'kvSpans');
    const expected = Object.keys(EXPECTED.kvSpans).filter(
      (name) => name !== 'orphans' && name !== 'unexpected invocations'
    );
    await recorder.waitFor(expected);
    for (const name of expected) {
      const spans = [...recorder.invocations.get(name).spans.values()];
      pin(
        name,
        spans.filter((s) => s.name.startsWith('kv_'))
      );
    }
    pin('unexpected invocations', recorder.unexpected(expected));
    pin('orphans', recorder.orphans);
    pin.done();
  },
};

// A KV span with the tags every one starts with, then `tags`.
function kvSpan(name, operation, tags) {
  return {
    name,
    attributes: [
      ['db.system.name', 'cloudflare-kv'],
      ['db.operation.name', operation],
      ['cloudflare.binding.name', 'KV'],
      ['cloudflare.binding.type', 'KV'],
      ...tags,
    ],
    closed: true,
  };
}

const EXPECTED = {
  kvSpans: {
    spanBulkGet: [
      kvSpan('kv_get', 'get', [
        ['cloudflare.kv.query.keys', 'a, b, 0'],
        ['cloudflare.kv.query.keys.count', '3n'],
        ['cloudflare.kv.query.type', 'text'],
        ['cloudflare.kv.query.cache_ttl', '30n'],
        ['cloudflare.kv.response.size', '31n'],
        ['cloudflare.kv.response.returned_rows', '2n'],
      ]),
    ],
    spanBulkGetLongKeys: [
      kvSpan('kv_getWithMetadata', 'get', [
        ['cloudflare.kv.query.keys', `${'a'.repeat(506)}, \ufffd...`],
        ['cloudflare.kv.query.keys.count', '2n'],
        ['cloudflare.kv.query.type', 'json'],
        ['cloudflare.kv.response.size', '2n'],
        ['cloudflare.kv.response.returned_rows', '0n'],
      ]),
    ],
    // deleteBulk() makes no KV span.
    spanDeleteBulk: [],
    spanDelete: [
      kvSpan('kv_delete', 'delete', [
        ['cloudflare.kv.query.keys', 'd'],
        ['cloudflare.kv.query.keys.count', '1n'],
      ]),
    ],
    spanGet: [
      kvSpan('kv_get', 'get', [
        ['cloudflare.kv.query.keys', 'key1'],
        ['cloudflare.kv.query.keys.count', '1n'],
        ['cloudflare.kv.query.type', 'text'],
        ['cloudflare.kv.query.cache_ttl', '60n'],
        ['cloudflare.kv.response.cache_status', 'HIT'],
        ['cloudflare.kv.response.size', '5n'],
        ['cloudflare.kv.response.returned_rows', '1n'],
      ]),
    ],
    spanGetError: [
      kvSpan('kv_get', 'get', [
        ['cloudflare.kv.query.keys', 'broken'],
        ['cloudflare.kv.query.keys.count', '1n'],
      ]),
    ],
    spanGetInvalidKey: [kvSpan('kv_get', 'get', [])],
    spanGetNotFound: [
      kvSpan('kv_get', 'get', [
        ['cloudflare.kv.query.keys', 'missing'],
        ['cloudflare.kv.query.keys.count', '1n'],
        ['cloudflare.kv.query.type', 'json'],
      ]),
    ],
    spanGetStream: [
      kvSpan('kv_get', 'get', [
        ['cloudflare.kv.query.keys', 's'],
        ['cloudflare.kv.query.keys.count', '1n'],
        ['cloudflare.kv.query.type', 'stream'],
        ['cloudflare.kv.response.size', '8n'],
        ['cloudflare.kv.response.returned_rows', '1n'],
      ]),
    ],
    spanGetWithMetadata: [
      kvSpan('kv_getWithMetadata', 'get', [
        ['cloudflare.kv.query.keys', 'meta'],
        ['cloudflare.kv.query.keys.count', '1n'],
        ['cloudflare.kv.query.type', 'json'],
        ['cloudflare.kv.response.metadata', true],
        ['cloudflare.kv.response.size', '7n'],
        ['cloudflare.kv.response.returned_rows', '1n'],
      ]),
    ],
    spanGetWithMetadataInvalidKey: [kvSpan('kv_getWithMetadata', 'get', [])],
    spanList: [
      kvSpan('kv_list', 'list', [
        ['cloudflare.kv.query.limit', '0n'],
        ['cloudflare.kv.query.prefix', 'p'],
        ['cloudflare.kv.query.cursor', 'c'],
        ['cloudflare.kv.response.cache_status', 'MISS'],
        ['cloudflare.kv.response.size', '77n'],
        ['cloudflare.kv.response.list_complete', false],
        ['cloudflare.kv.response.cursor', 'next'],
        ['cloudflare.kv.response.expiration', '99n'],
        ['cloudflare.kv.response.returned_rows', '1n'],
      ]),
    ],
    spanPutBytes: [
      kvSpan('kv_put', 'put', [
        ['cloudflare.kv.query.keys', 'b'],
        ['cloudflare.kv.query.keys.count', '1n'],
        ['cloudflare.kv.query.value_type', 'ArrayBuffer'],
        ['cloudflare.kv.query.payload.size', '7n'],
      ]),
    ],
    spanPutError: [
      kvSpan('kv_put', 'put', [
        ['cloudflare.kv.query.keys', 'big'],
        ['cloudflare.kv.query.keys.count', '1n'],
        ['cloudflare.kv.query.value_type', 'text'],
        ['cloudflare.kv.query.payload.size', '1n'],
      ]),
    ],
    spanPutStream: [
      kvSpan('kv_put', 'put', [
        ['cloudflare.kv.query.keys', 's'],
        ['cloudflare.kv.query.keys.count', '1n'],
        ['cloudflare.kv.query.value_type', 'ReadableStream'],
        ['cloudflare.kv.query.payload.size', '11n'],
      ]),
    ],
    spanPutText: [
      kvSpan('kv_put', 'put', [
        ['cloudflare.kv.query.keys', 't'],
        ['cloudflare.kv.query.keys.count', '1n'],
        ['cloudflare.kv.query.expiration', '10n'],
        ['cloudflare.kv.query.expiration_ttl', '20n'],
        ['cloudflare.kv.query.metadata', true],
        ['cloudflare.kv.query.value_type', 'text'],
        ['cloudflare.kv.query.payload.size', '10n'],
      ]),
    ],
    'unexpected invocations': [],
    orphans: [],
  },
};
