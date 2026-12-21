// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Helpers shared by the call tests: how a call settles, the outcomes the
// flags decide, and a runner that pins each case's outcome together with the
// requests the cache received.

import { deepStrictEqual } from 'node:assert';
import { bodiesRead, reset, respondWith, takeRequests } from 'backend';

// The date-gated flags the cells set or clear (cache-modules.capnp), read the
// same way as the opt-ins api-surface.js reads.
const compatFlags = globalThis.Cloudflare.compatibilityFlags;
const captureAsyncApiThrows = compatFlags['capture_async_api_throws'] === true;
export const standardUrl = compatFlags['fetch_standard_url'] === true;
export const setToStringTag = compatFlags['set_tostring_tag'] === true;

// Messages of other modules that the Cache API's calls surface, and that a
// port has to produce as they are. Kept here so that a change of wording
// upstream is a one-line edit.
//   Body:
export const BODY_USED =
  'Body has already been used. It can only be used once. Use tee() first ' +
  'if you need to read it twice.';
//   streams:
export const STREAM_LOCKED = 'The ReadableStream has been locked to a reader.';
//   Headers:
export const IMMUTABLE_HEADERS = "Can't modify immutable headers.";
//   IoContext, for I/O outside a request:
export const DISALLOWED_IO =
  'Disallowed operation called within global scope. Asynchronous I/O ' +
  '(ex: fetch() or connect()), setting a timeout, and generating random ' +
  'values are not allowed within global scope. To fix this error, perform ' +
  'this operation within a handler. ' +
  'https://developers.cloudflare.com/workers/runtime-apis/handlers/';
//   JSG, for a method called on a wrong receiver, a constructor called by
//   script, and an instance passed to structuredClone():
export const ILLEGAL_INVOCATION =
  'Illegal invocation: function called with incorrect `this` reference. ' +
  'See https://developers.cloudflare.com/workers/observability/errors/' +
  '#illegal-invocation-errors for details.';
export const ILLEGAL_CONSTRUCTOR = 'Illegal constructor';
export function dataCloneMessage(typeName) {
  return (
    `Could not serialize object of type "${typeName}". This type does not ` +
    'support serialization.'
  );
}

// An error as the tests compare it. Its type is the name of its constructor,
// prefixed with "foreign" unless the error is an instance of this realm's
// global of that name, so that an error made with another realm's class does
// not pass for one of this realm's. A thrown value that is not an object is
// described by its type and its string.
function describe(e) {
  if (e === null || (typeof e !== 'object' && typeof e !== 'function')) {
    return { type: typeof e, value: String(e) };
  }
  const ctor = globalThis[e.constructor.name];
  const type =
    typeof ctor === 'function' && e instanceof ctor
      ? e.constructor.name
      : `foreign ${e.constructor.name}`;
  return { type, name: e.name, message: e.message };
}

// What a synchronous call throws, described, or 'no error'.
export function caught(fn) {
  try {
    fn();
    return 'no error';
  } catch (e) {
    return describe(e);
  }
}

// How a call settles: thrown, rejected or resolved, with the error described
// or the value, which `describeValue` turns into something comparable. A
// call that returns something other than a Promise settles as resolved with
// `sync: true`, so that a value returned in place of a promise doesn't pass
// for a promise of it. An exception from `describeValue` propagates, rather
// than passing for a rejection.
export async function settle(fn, describeValue = (v) => v) {
  let promise;
  try {
    promise = fn();
  } catch (e) {
    return { thrown: describe(e) };
  }
  const sync = !(promise instanceof Promise);
  let value;
  try {
    value = await promise;
  } catch (e) {
    return { rejected: describe(e) };
  }
  const resolved = { resolved: await describeValue(value) };
  return sync ? { ...resolved, sync } : resolved;
}

// `outcome` with the error's message cut to its first line, for errors whose
// message V8 writes (the rest is V8's detail, which V8 updates change).
function firstLine(outcome) {
  for (const key of ['thrown', 'rejected']) {
    const error = outcome[key];
    if (typeof error?.message === 'string') {
      return { [key]: { ...error, message: error.message.split('\n')[0] } };
    }
  }
  return outcome;
}

// A failure where C++ JSG converts the arguments, or before the call's
// evalNow(): a rejection under capture_async_api_throws, a throw without it.
export function early(type, message, name = type) {
  return captureAsyncApiThrows
    ? { rejected: { type, name, message } }
    : { thrown: { type, name, message } };
}

// A failure inside the call's evalNow() or later, which rejects either way.
export function late(type, message, name = type) {
  return { rejected: { type, name, message } };
}

// What validateUrl() in cache.c++ rejects a key with.
export const invalidKey = late(
  'TypeError',
  'Invalid URL. Cache API keys must be fully-qualified, valid URLs.'
);

// A relative URL as a key: under fetch_standard_url, coercing it to a Request
// fails; without it, validateUrl() does.
export function relativeKey(url) {
  return standardUrl ? late('TypeError', `Invalid URL: ${url}`) : invalidKey;
}

export function resolved(value) {
  return { resolved: value };
}

// The request a match sends for `url`, with `headers` besides the
// Cache-Control it always sets.
export function matchRequest(url, extra = {}) {
  return {
    method: 'GET',
    url,
    headers: [['cache-control', 'only-if-cached']],
    namespace: null,
    cf: null,
    ...extra,
  };
}

export function purgeRequest(url, extra = {}) {
  return {
    method: 'PURGE',
    url,
    headers: [['x-real-ip', '127.0.0.1']],
    namespace: null,
    cf: null,
    ...extra,
  };
}

// The bytes in a payload as the requests list it (backend.js decode()).
function payloadLength(body) {
  return body.startsWith('hex:')
    ? (body.length - 'hex:'.length) / 2
    : new TextEncoder().encode(body).length;
}

// The PUT that put() sends with payload `body`, and `headers` besides the
// Content-Length it sets to the payload's length. A payload of unknown
// length goes chunked instead: pass `chunked: true`.
export function putRequest(
  url,
  body,
  { headers = [], chunked, ...extra } = {}
) {
  const length = chunked
    ? ['transfer-encoding', 'chunked']
    : ['content-length', String(payloadLength(body))];
  return {
    method: 'PUT',
    url,
    headers: [...headers, length].sort(([a], [b]) => (a < b ? -1 : 1)),
    namespace: null,
    cf: null,
    body,
    ...extra,
  };
}

// Runs each case from a clean backend: the backend answers with `responses`,
// and `call` must settle as `outcome` (its value passed through `describe`)
// after sending `requests`. Each case is
//   { name, call, describe, responses, outcome, requests, after, afterwards,
//     firstLine },
// where `after()`, if given, runs once the call has settled and must return
// `afterwards` (say, whether the call used a body), and `firstLine` compares
// only the first line of the error's message (firstLine() above). Leaves the
// backend clean.
export async function runCases(cases) {
  const mismatches = [];
  try {
    for (const c of cases) {
      reset();
      respondWith(...(c.responses ?? []));
      let actual;
      try {
        let outcome = await settle(c.call, c.describe);
        if (c.firstLine) outcome = firstLine(outcome);
        await bodiesRead();
        actual = { outcome, requests: takeRequests() };
        if (c.after !== undefined) actual.afterwards = c.after();
      } catch (e) {
        mismatches.push(`${c.name}: the case failed: ${e?.stack ?? e}`);
        continue;
      }
      const expected = { outcome: c.outcome, requests: c.requests };
      if (c.after !== undefined) expected.afterwards = c.afterwards;
      try {
        deepStrictEqual(actual, expected);
      } catch {
        mismatches.push(`${c.name}: ${JSON.stringify(actual)}`);
      }
    }
  } finally {
    reset();
  }
  if (mismatches.length > 0) {
    throw new Error(`mismatched cases:\n${mismatches.join('\n')}`);
  }
}

// `text` gzipped, as CompressionStream does it.
export async function gzip(text) {
  const stream = new Blob([text])
    .stream()
    .pipeThrough(new CompressionStream('gzip'));
  return new Uint8Array(await new Response(stream).arrayBuffer());
}

// A response as the tests compare it: its type, status, status text, headers,
// whether it has a body, and the body's text. `statusText: false` leaves the
// status text out, for a response whose status text only the backend's own
// Response constructor chose.
export async function describeResponse(response, { statusText = true } = {}) {
  if (response === undefined) return '<undefined>';
  return {
    type: response.type,
    status: response.status,
    ...(statusText ? { statusText: response.statusText } : {}),
    headers: [...response.headers],
    hasBody: response.body !== null,
    body: await response.text(),
  };
}
