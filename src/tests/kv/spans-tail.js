// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Streaming tail worker for the spans service: records the spans of each
// invocation, with their attributes, then checks the KV spans that each test
// in spans.js produced. Integer attributes arrive as BigInts and are
// recorded as strings with an `n` suffix.
//
// Tail events can arrive after the test that caused them has finished, and
// the streams of different invocations interleave in any order. So kvSpans
// waits for an outcome from every invocation it expects, the tests named in
// its table, and groups spans by invocation, keyed by the invocation's
// entrypoint (the spans.js test's name), in the order they opened within it.
//
// Current behaviour, pinned on purpose: a span is made before the key is
// validated, so an invalid key leaves a span with only the binding tags; a
// bulk get's keys tag cut in the middle of a character arrives with U+FFFD
// in its place; deleteBulk() makes no KV span.

import { pinner } from 'harness';

// How long kvSpans waits for the expected invocations' outcomes: they
// normally arrive within milliseconds, and a failure should be reported well
// before the test's own timeout.
const ARRIVAL_TIMEOUT_MS = 3_000;
const POLL_MS = 10;

// Entrypoint name to { spans: Map(spanId -> span), done }.
const invocations = new Map();
// Events for spans that were never seen open, which the test reports.
const orphans = [];

function plain(value) {
  return typeof value === 'bigint' ? `${value}n` : value;
}

export default {
  tailStream(onset) {
    const name = onset.event.entrypoint ?? '<no entrypoint>';
    const topLevelSpanId = onset.event.spanId;
    const invocation = { spans: new Map(), done: false };
    invocations.set(name, invocation);
    const spanOf = (event, kind) => {
      const span = invocation.spans.get(event.spanContext.spanId);
      if (span === undefined) orphans.push({ invocation: name, kind });
      return span;
    };
    return (event) => {
      switch (event.event.type) {
        case 'spanOpen':
          invocation.spans.set(event.event.spanId, {
            name: event.event.name,
            attributes: [],
          });
          break;
        case 'attributes': {
          if (event.spanContext.spanId === topLevelSpanId) break;
          const span = spanOf(event, 'attributes');
          for (const { name, value } of event.event.info) {
            span?.attributes.push([name, plain(value)]);
          }
          break;
        }
        case 'spanClose': {
          const span = spanOf(event, 'spanClose');
          if (span !== undefined) span.closed = true;
          break;
        }
        case 'outcome':
          invocation.done = true;
          break;
      }
    };
  },
};

// Waits until every name in `names` has an invocation with an outcome, or
// until the timeout, and returns the names still missing. It polls with its
// own timers, so that nothing resolves the test's promises from a tail
// event's request.
async function waitForInvocations(names) {
  const missing = () =>
    names.filter((name) => invocations.get(name)?.done !== true);
  for (let waited = 0; waited < ARRIVAL_TIMEOUT_MS; waited += POLL_MS) {
    if (missing().length === 0) break;
    await new Promise((resolve) => setTimeout(resolve, POLL_MS));
  }
  return missing();
}

export const kvSpans = {
  async test() {
    const pin = pinner(EXPECTED, 'kvSpans');
    const expected = Object.keys(EXPECTED.kvSpans).filter(
      (name) => name !== 'orphans' && name !== 'unexpected invocations'
    );
    const missing = await waitForInvocations(expected);
    if (missing.length > 0) {
      throw new Error(
        `No outcome within ${ARRIVAL_TIMEOUT_MS} ms from: ${missing.join(', ')}`
      );
    }
    for (const name of expected) {
      const spans = [...invocations.get(name).spans.values()];
      pin(
        name,
        spans.filter((s) => s.name.startsWith('kv_'))
      );
    }
    pin(
      'unexpected invocations',
      [...invocations.keys()].filter((name) => !expected.includes(name))
    );
    pin('orphans', orphans);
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
