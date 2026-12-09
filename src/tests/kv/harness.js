// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Shared helpers. call() runs one KV operation against the mock and returns
// a plain, comparable record of everything observable about it: whether it
// threw synchronously, rejected or resolved, the error's constructor, name
// and message or the described result, and every request the mock received.
//
// Expectations live in each module's EXPECTED constant, one table per test
// id, and pinner() compares against them. A table can have overlays, whose
// entries replace the table's in some cells:
//   `<id>:legacy` in the cell with the date-gated flags off (LEGACY_FLAGS);
//   `<id>:ts` in a cell running the TypeScript KvNamespace (USING_TS_IMPL),
//     holding the differences a TypeScript class is allowed to have;
//   `<id>:ts:legacy` in a TypeScript cell with the flags off.
// They are merged in that order, so `:ts` wins over `:legacy`. An expected
// value can be a matching() predicate where only a weaker contract is
// pinned, as for a divergence whose exact TypeScript value is not known yet.
//
// Regenerating expectations: a value without an expectation is logged as
// `PIN\t<id>\t<name>\t<json>`, and one that differs as `MISMATCH\t...`, both
// with the actual value. To re-pin, delete the table or the entries, run the
// test against the C++ implementation, turn the log into table literals with
//   node src/tests/kv/pins-to-tables.mjs <test.log>
// paste them into EXPECTED and format the file. Only a run against the C++
// class re-pins a value: the tables are its observed behaviour.

import { deepStrictEqual } from 'node:assert';
import { env } from 'cloudflare:workers';
import { legacyFlags, usingTsImpl } from 'which-impl';

export const KV = env.KV;
export const MOCK = env.MOCK;

// An error as `<name>: <message>`, prefixed with its constructor's name when
// that differs from `name` (as for a DOMException).
export function describeError(e) {
  if (e === null || typeof e !== 'object') return { thrownValue: e };
  const ctor = e.constructor?.name;
  const label = ctor === e.name ? e.name : `${ctor} ${e.name}`;
  return `${label}: ${e.message}`;
}

// The headers whose values the wire-format test (wire.js) pins for each kind
// of request. Other tests leave them out, so that their requests read
// `METHOD URL body`, plus any other header, such as CF-KV-Metadata.
// CF-KV-FLPROD-405 is left out only when its value is the request URL.
const WIRE_HEADERS = new Set([
  'cf-kv-flprod-405',
  'content-length',
  'content-type',
  'transfer-encoding',
]);

// A request the mock received, on one line: method, URL, the headers as the
// receiving Headers object lists them, and the body (as hex when it is not
// valid UTF-8, or the error reading it failed with). The CF-KV-FLPROD-405
// header's value is shown as `=url` when it is the request URL. A
// deleteBulk() call shows as `rpc delete(<args>)`.
function formatRequest(r, allHeaders) {
  if (r.rpc !== undefined) {
    return `rpc ${r.rpc}(${JSON.stringify(r.args).slice(1, -1)})`;
  }
  const headers = [];
  for (const [k, v] of r.headers) {
    const isUrl = k === 'cf-kv-flprod-405' && v === r.url;
    const isWire = WIRE_HEADERS.has(k) && (isUrl || k !== 'cf-kv-flprod-405');
    if (allHeaders || !isWire) headers.push(`[${k}: ${isUrl ? '=url' : v}]`);
  }
  let body;
  if (r.bodyError !== undefined) body = `bodyError=${r.bodyError}`;
  else if (r.bodyHex !== undefined) body = `bodyHex=${r.bodyHex}`;
  else body = `body=${JSON.stringify(r.body)}`;
  return [r.method, r.url, ...headers, body].join(' ');
}

function hex(bytes) {
  return Array.from(bytes, (b) => b.toString(16).padStart(2, '0')).join('');
}

async function readStream(stream) {
  const chunks = [];
  for await (const chunk of stream) chunks.push(...chunk);
  return new TextDecoder('utf-8', { ignoreBOM: true }).decode(
    new Uint8Array(chunks)
  );
}

// A JSON-safe description of a result. Objects keep their own enumerable
// string keys; key order is pinned separately where it matters.
export async function describe(value) {
  if (value === undefined) return '<undefined>';
  if (value === null || typeof value !== 'object') return value;
  if (value instanceof Map) {
    const entries = [];
    for (const [k, v] of value) entries.push([k, await describe(v)]);
    return { Map: entries };
  }
  if (value instanceof ArrayBuffer) {
    return { ArrayBuffer: hex(new Uint8Array(value)) };
  }
  if (value instanceof ReadableStream) {
    return { ReadableStream: await readStream(value) };
  }
  if (Array.isArray(value)) {
    const out = [];
    for (const v of value) out.push(await describe(v));
    return out;
  }
  const proto = Object.getPrototypeOf(value);
  if (proto !== Object.prototype && proto !== null) {
    return { unexpectedPrototype: proto?.constructor?.name };
  }
  const entries = [];
  for (const [k, v] of Object.entries(value))
    entries.push([k, await describe(v)]);
  // fromEntries defines each key, so an own `__proto__` key stays a key.
  return Object.fromEntries(entries);
}

function isThenable(value) {
  return (
    value !== null &&
    (typeof value === 'object' || typeof value === 'function') &&
    typeof value.then === 'function'
  );
}

export async function settle(fn) {
  let returned;
  try {
    returned = fn();
  } catch (e) {
    return { threw: describeError(e) };
  }
  if (!isThenable(returned)) return { returned: await describe(returned) };
  const extra = returned instanceof Promise ? {} : { notAPromise: true };
  try {
    return { ...extra, resolved: await describe(await returned) };
  } catch (e) {
    return { ...extra, rejected: describeError(e) };
  }
}

// Options, for call() and runVectors():
//   headers: true shows every header of each request (see WIRE_HEADERS);
//   requestsUnpinned: true leaves the requests out of the record.
function record(outcome, { requests, unusedResponses }, options) {
  const result = { ...outcome };
  if (options.requestsUnpinned !== true) {
    result.requests = requests.map((r) =>
      formatRequest(r, options.headers === true)
    );
  }
  if (unusedResponses !== 0) result.unusedResponses = unusedResponses;
  return result;
}

// Shorthands for the records that call() and runVectors() make of one
// outcome and the requests sent.
export const resolved = (value, ...requests) => ({ resolved: value, requests });
export const rejected = (error, ...requests) => ({ rejected: error, requests });
export const threw = (error, ...requests) => ({ threw: error, requests });

// Runs fn with `responses` queued at the mock.
export async function call(fn, responses = [], options = {}) {
  await MOCK.reset(responses);
  const outcome = await settle(fn);
  return record(outcome, await MOCK.takeLog(), options);
}

// Runs a table of { name, run, responses, options } vectors and compares
// each one's record with expected[id][name]. Each takeLog() queues the next
// vector's responses, so that a vector costs one round trip to the mock.
// `options` apply to every vector, under each vector's own.
export async function runVectors(expected, id, vectors, options = {}) {
  const pin = pinner(expected, id);
  await MOCK.reset(vectors[0]?.responses ?? []);
  for (const [i, v] of vectors.entries()) {
    const outcome = await settle(v.run);
    const log = await MOCK.takeLog(vectors[i + 1]?.responses ?? []);
    pin(v.name, record(outcome, log, { ...options, ...v.options }));
  }
  pin.done();
}

class Matcher {
  constructor(description, test) {
    this.description = description;
    this.test = test;
  }

  toJSON() {
    return `<matching ${this.description}>`;
  }
}

// An expected value that accepts whatever the predicate accepts.
export function matching(description, test) {
  return new Matcher(description, test);
}

function conforms(actual, expected) {
  if (expected instanceof Matcher) return expected.test(actual) === true;
  if (expected === null || typeof expected !== 'object') {
    return Object.is(actual, expected);
  }
  if (actual === null || typeof actual !== 'object') return false;
  if (Array.isArray(actual) !== Array.isArray(expected)) return false;
  const keys = Object.keys(expected);
  if (Object.keys(actual).length !== keys.length) return false;
  return keys.every(
    (k) => Object.hasOwn(actual, k) && conforms(actual[k], expected[k])
  );
}

// Compares actual values against a table of expectations, keyed by name,
// collecting every mismatch so that one run reports all of them. A mismatch
// or a missing expectation is logged with the actual value as JSON. An
// expectation that nothing compared against is a failure too.
export function pinner(expected, id) {
  const table = {};
  for (const [overlay, applies] of [
    [id, true],
    [`${id}:legacy`, legacyFlags],
    [`${id}:ts`, usingTsImpl],
    [`${id}:ts:legacy`, usingTsImpl && legacyFlags],
  ]) {
    if (applies) Object.assign(table, expected[overlay]);
  }
  const failures = [];
  const seen = new Set();
  function pin(name, actual) {
    seen.add(name);
    if (!Object.hasOwn(table, name)) {
      console.log(`PIN\t${id}\t${name}\t${JSON.stringify(actual)}`);
      failures.push(`${name}: no expectation`);
      return;
    }
    if (conforms(actual, table[name])) return;
    console.log(`MISMATCH\t${id}\t${name}\t${JSON.stringify(actual)}`);
    let message = `expected ${JSON.stringify(table[name])}`;
    try {
      deepStrictEqual(actual, table[name]);
    } catch (e) {
      message = e.message;
    }
    failures.push(`${name}: ${message}`);
  }
  pin.done = () => {
    for (const name of Object.keys(table)) {
      if (!seen.has(name)) failures.push(`${name}: expectation not used`);
    }
    if (failures.length > 0) throw new Error(failures.join('\n\n'));
  };
  return pin;
}
