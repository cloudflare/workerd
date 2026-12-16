// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Streaming tail worker for the spans service and its cache backend. It
// records, in a SpansRecorder (spans-recorder.js), the spans of each
// invocation of the spans service, with their parents and attributes, and
// the invocation's logs; and, for each invocation of the backend, the cache
// request and the span it continues. Its cacheSpans test fetches each case
// of spans.js through a service binding, then checks the cache spans each
// case produced, any spans under them, the cache requests sent under each
// (each must continue the case's trace under its cache span), and the logs.
// It waits for an outcome from every invocation it expects; the spans
// service's are keyed by the case name in the invocation's URL.

import { env } from 'cloudflare:workers';
import { deepStrictEqual } from 'node:assert';
import { SpansRecorder } from 'spans-recorder';

// The spans service's host, as cacheSpans fetches it. Any other invocation is
// the backend's, for a cache request.
const SPANS_HOST = 'cache-spans';

const recorder = new SpansRecorder({
  parent: (parentName) => ({ parent: parentName }),
});
// The backend's invocations: { request, traceId, parentId, done }, where
// request is the cache request's method and path, and parentId the span the
// invocation continues.
const backendInvocations = [];

export default {
  tailStream(onset) {
    const url = new URL(onset.event.info?.url ?? 'invalid:');
    if (url.host === SPANS_HOST) {
      return recorder.record(onset, url.pathname.slice(1));
    }
    const backend = {
      request: `${onset.event.info?.method} ${url.pathname}`,
      traceId: onset.spanContext.traceId,
      parentId: onset.spanContext.spanId,
      done: false,
    };
    backendInvocations.push(backend);
    return (event) => {
      if (event.event.type === 'outcome') backend.done = true;
    };
  },
};

// A cache span, whose parent is the invocation's own span: the Cache API
// opens no spans under its own. `requests` are the cache requests sent under
// it, each `METHOD /path`.
function span(name, attributes, requests) {
  return { name, parent: '<invocation>', attributes, closed: true, requests };
}

const URL_BASE = 'https://example.com';

const EXPECTED = {
  spanMatchHit: [
    span(
      'cache_match',
      [
        ['cache.request.ignore_method', false],
        ['cache.request.url', `${URL_BASE}/hit`],
        ['cache.request.method', 'GET'],
        ['cache.request.header.range', 'bytes=0-1'],
        [
          'cache.request.header.if_modified_since',
          'Wed, 21 Oct 2020 07:28:00 GMT',
        ],
        ['cache.request.header.if_none_match', '"e"'],
        ['cache.response.status_code', 200n],
        ['cache.response.body.size', 3n],
        ['cache.response.cache_status', 'HIT'],
        ['cache.response.success', true],
      ],
      ['GET /hit']
    ),
  ],
  spanMatchMiss: [
    span(
      'cache_match',
      [
        ['cache.request.url', `${URL_BASE}/miss`],
        ['cache.request.method', 'GET'],
        ['cache.response.status_code', 504n],
        ['cache.response.body.size', 0n],
        ['cache.response.cache_status', 'MISS'],
        ['cache.response.success', false],
      ],
      ['GET /miss']
    ),
  ],
  spanMatchNoStatus: [
    span(
      'cache_match',
      [
        ['cache.request.url', `${URL_BASE}/no-status`],
        ['cache.request.method', 'GET'],
        ['cache.response.status_code', 200n],
        ['cache.response.body.size', 1n],
        ['cache.response.success', false],
      ],
      ['GET /no-status']
    ),
  ],
  spanMatchBypass: [
    span(
      'cache_match',
      [
        ['cache.request.url', `${URL_BASE}/bypass`],
        ['cache.request.method', 'GET'],
        ['cache.response.status_code', 200n],
        ['cache.response.body.size', 1n],
        ['cache.response.cache_status', 'BYPASS'],
        ['cache.response.success', false],
      ],
      ['GET /bypass']
    ),
  ],
  spanMatchExpired: [
    span(
      'cache_match',
      [
        ['cache.request.url', `${URL_BASE}/expired`],
        ['cache.request.method', 'GET'],
        ['cache.response.status_code', 200n],
        ['cache.response.body.size', 1n],
        ['cache.response.cache_status', 'EXPIRED'],
        ['cache.response.success', false],
      ],
      ['GET /expired']
    ),
  ],
  // The backend throws: no response tags.
  spanMatchFailure: [
    span(
      'cache_match',
      [
        ['cache.request.url', `${URL_BASE}/fail`],
        ['cache.request.method', 'GET'],
      ],
      ['GET /fail']
    ),
  ],
  // No body.size, as the body's length is unknown.
  spanMatchHitUnknownLength: [
    span(
      'cache_match',
      [
        ['cache.request.url', `${URL_BASE}/hit-stream`],
        ['cache.request.method', 'GET'],
        ['cache.response.status_code', 200n],
        ['cache.response.cache_status', 'HIT'],
        ['cache.response.success', true],
      ],
      ['GET /hit-stream']
    ),
  ],
  spanMatchPost: [
    span(
      'cache_match',
      [
        ['cache.request.ignore_method', true],
        ['cache.request.url', `${URL_BASE}/post`],
        ['cache.request.method', 'POST'],
        ['cache.response.status_code', 504n],
        ['cache.response.body.size', 0n],
        ['cache.response.cache_status', 'MISS'],
        ['cache.response.success', false],
      ],
      ['GET /post']
    ),
  ],
  spanMatchSkipped: [
    span(
      'cache_match',
      [
        ['cache.request.url', `${URL_BASE}/post`],
        ['cache.request.method', 'POST'],
      ],
      []
    ),
  ],
  spanPut: [
    span(
      'cache_put',
      [
        ['cache.request.url', `${URL_BASE}/put`],
        ['cache.request.method', 'GET'],
        ['cache.request.payload.status_code', 200n],
        ['cache.request.payload.header.cache_control', 'max-age=60'],
        ['cache.request.payload.header.cache_tag', 'a,b'],
        ['cache.request.payload.header.etag', '"e"'],
        [
          'cache.request.payload.header.expires',
          'Wed, 21 Oct 2037 07:28:00 GMT',
        ],
        [
          'cache.request.payload.header.last_modified',
          'Wed, 21 Oct 2020 07:28:00 GMT',
        ],
        // The serialized head (the status line, Content-Length, Content-Type,
        // the five headers above and the blank line: 218 bytes) and the
        // 5-byte body.
        ['cache.request.payload.size', 223n],
        ['cache.response.success', true],
      ],
      ['PUT /put']
    ),
  ],
  // No payload.size, as the payload's length is unknown.
  spanPutStream: [
    span(
      'cache_put',
      [
        ['cache.request.url', `${URL_BASE}/put-stream`],
        ['cache.request.method', 'GET'],
        ['cache.request.payload.status_code', 200n],
        ['cache.response.success', true],
      ],
      ['PUT /put-stream']
    ),
  ],
  // Neither 204 nor 413: no success tag.
  spanPut200: [
    span(
      'cache_put',
      [
        ['cache.request.url', `${URL_BASE}/put-200`],
        ['cache.request.method', 'GET'],
        ['cache.request.payload.status_code', 200n],
        ['cache.request.payload.size', 38n],
      ],
      ['PUT /put-200']
    ),
  ],
  spanPut500: [
    span(
      'cache_put',
      [
        ['cache.request.url', `${URL_BASE}/put-500`],
        ['cache.request.method', 'GET'],
        ['cache.request.payload.status_code', 200n],
        ['cache.request.payload.size', 38n],
      ],
      ['PUT /put-500']
    ),
  ],
  // The backend throws.
  spanPutFailure: [
    span(
      'cache_put',
      [
        ['cache.request.url', `${URL_BASE}/fail`],
        ['cache.request.method', 'GET'],
        ['cache.request.payload.status_code', 200n],
        ['cache.request.payload.size', 38n],
        ['cache.response.success', false],
      ],
      ['PUT /fail']
    ),
  ],
  spanPutTooLarge: [
    span(
      'cache_put',
      [
        ['cache.request.url', `${URL_BASE}/too-large`],
        ['cache.request.method', 'GET'],
        ['cache.request.payload.status_code', 200n],
        ['cache.request.payload.size', 38n],
        ['cache.response.success', false],
      ],
      ['PUT /too-large']
    ),
  ],
  spanPutRefused: [
    span(
      'cache_put',
      [
        ['cache.request.url', `${URL_BASE}/refused`],
        ['cache.request.method', 'GET'],
        ['cache.request.payload.status_code', 206n],
      ],
      []
    ),
  ],
  // Refused for its Vary: * before the payload's headers are tagged.
  spanPutVary: [
    span(
      'cache_put',
      [
        ['cache.request.url', `${URL_BASE}/vary`],
        ['cache.request.method', 'GET'],
        ['cache.request.payload.status_code', 200n],
      ],
      []
    ),
  ],
  spanPut304: [
    span(
      'cache_put',
      [
        ['cache.request.url', `${URL_BASE}/not-modified`],
        ['cache.request.method', 'GET'],
        ['cache.request.payload.status_code', 304n],
      ],
      []
    ),
  ],
  spanDelete: [
    span(
      'cache_delete',
      [
        ['cache.request.url', `${URL_BASE}/delete`],
        ['cache.request.method', 'GET'],
        ['cache.response.status_code', 200n],
        ['cache.response.success', true],
      ],
      ['PURGE /delete']
    ),
  ],
  // Neither 200, 404 nor 429: no success tag.
  spanDelete204: [
    span(
      'cache_delete',
      [
        ['cache.request.url', `${URL_BASE}/delete-204`],
        ['cache.request.method', 'GET'],
        ['cache.response.status_code', 204n],
      ],
      ['PURGE /delete-204']
    ),
  ],
  spanDelete500: [
    span(
      'cache_delete',
      [
        ['cache.request.url', `${URL_BASE}/delete-500`],
        ['cache.request.method', 'GET'],
        ['cache.response.status_code', 500n],
      ],
      ['PURGE /delete-500']
    ),
  ],
  // The backend throws: no response tags.
  spanDeleteFailure: [
    span(
      'cache_delete',
      [
        ['cache.request.url', `${URL_BASE}/fail`],
        ['cache.request.method', 'GET'],
      ],
      ['PURGE /fail']
    ),
  ],
  spanDeleteMissing: [
    span(
      'cache_delete',
      [
        ['cache.request.ignore_method', true],
        ['cache.request.url', `${URL_BASE}/missing`],
        ['cache.request.method', 'GET'],
        ['cache.response.status_code', 404n],
        ['cache.response.success', false],
      ],
      ['PURGE /missing']
    ),
  ],
  spanDeleteLimited: [
    span(
      'cache_delete',
      [
        ['cache.request.url', `${URL_BASE}/limited`],
        ['cache.request.method', 'GET'],
        ['cache.response.status_code', 429n],
        ['cache.response.success', false],
      ],
      ['PURGE /limited']
    ),
  ],
};

// The logs that mention Cache, of each invocation that has any. A put() of a
// 304 logs a warning, as a tail worker counts as a warning handler.
const EXPECTED_LOGS = {
  spanPut304: [
    [
      'warn',
      [
        'Ignoring attempt to Cache.put() a 304 status response. 304 ' +
          'responses are not meaningful to cache, and a potential source of ' +
          'bugs. Consider validating that the response status is meaningful ' +
          'to cache before calling Cache.put().',
      ],
    ],
  ],
};

// The order in which a span's attributes are set is not something a tail
// can rely on, so they are compared sorted by name.
function sortedAttributes(spans) {
  return spans.map((s) => ({
    ...s,
    attributes: [...s.attributes].sort(([a], [b]) => (a < b ? -1 : 1)),
  }));
}

export const cacheSpans = {
  async test() {
    const expected = Object.keys(EXPECTED);
    for (const name of expected) {
      const response = await env.SPANS.fetch(`http://${SPANS_HOST}/${name}`);
      deepStrictEqual(await response.text(), 'ok', name);
    }
    const backendCount = Object.values(EXPECTED)
      .flat()
      .reduce((n, s) => n + s.requests.length, 0);
    await recorder.waitFor(expected, () => {
      const done = backendInvocations.filter((b) => b.done).length;
      return done < backendCount
        ? [`${backendCount - done} backend invocations`]
        : [];
    });
    // The cache spans, and any span under one, each with the cache requests
    // whose invocations continue the case's trace under it.
    const actual = {};
    const logs = {};
    const attributed = new Set();
    for (const name of expected) {
      const {
        traceId,
        spans,
        logs: invocationLogs,
      } = recorder.invocations.get(name);
      actual[name] = [];
      for (const [id, s] of spans) {
        if (!s.name.startsWith('cache_') && !s.parent.startsWith('cache_')) {
          continue;
        }
        const under = backendInvocations.filter(
          (b) => b.parentId === id && b.traceId === traceId
        );
        for (const b of under) attributed.add(b);
        actual[name].push({ ...s, requests: under.map((b) => b.request) });
      }
      actual[name] = sortedAttributes(actual[name]);
      const cacheLogs = invocationLogs.filter(([, message]) =>
        message.some((m) => String(m).includes('Cache'))
      );
      if (cacheLogs.length > 0) logs[name] = cacheLogs;
    }
    const expectedSorted = {};
    for (const [name, spans] of Object.entries(EXPECTED)) {
      expectedSorted[name] = sortedAttributes(spans);
    }
    deepStrictEqual(actual, expectedSorted);
    deepStrictEqual(logs, EXPECTED_LOGS);
    deepStrictEqual(
      recorder.unexpected(expected),
      [],
      'unexpected invocations'
    );
    deepStrictEqual(
      backendInvocations
        .filter((b) => !attributed.has(b))
        .map((b) => b.request),
      [],
      'cache requests under no cache span of their case'
    );
    deepStrictEqual(recorder.orphans, [], 'orphans');
  },
};
