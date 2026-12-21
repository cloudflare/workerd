// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// The cache behind the test worker's cacheApiOutbound, which is the worker
// itself: fetch() records each request the Cache API sends and answers it
// with the next scripted response, or else with the cache's answer to a
// request it has no script for (a MISS for a match, 204 for a put, 404 for a
// delete).

let requests = [];
let responses = [];
// The payload bytes read so far of the latest PUT, as chunks.
let putChunks = [];

// The requests received since the last call, each:
//   method, url;
//   headers: the request's headers as the Headers class lists them (names
//     lowercased, sorted, values of one name joined with ", ");
//   namespace: the CF-Cache-Namespace header, or null;
//   cf: the cf blob the cache received, or null (the suite runs with
//     no_cf_botmanagement_default, so that workerd adds no botManagement
//     defaults of its own and a botManagement the caller set shows);
//   body: for a PUT, the payload: the serialized response, as text, or
//     `hex:` and its bytes when any byte is not printable ASCII;
//     `<error: message>` when reading it failed; or `<aborted after: read>`
//     when the Cache API gave up on the PUT and so cancelled this request,
//     `read` being the payload read until then, listed as the payload is
//     (the abort reason is workerd's, for any request whose client went
//     away, not the Cache API's, so it is left out).
//
// Headers is all a JS backend sees of the request's headers: it can't keep
// the raw header lines, so a header sent as two lines reads the same as one
// line holding both values joined with ", " (only Set-Cookie keeps its lines,
// and the Cache API never sends one), and the names' case and the lines'
// order are lost too. The tail's fetch event info joins them the same way.
//
// A request is recorded before its body is read, so that a PUT whose body
// never completes is recorded all the same.
export function takeRequests() {
  const taken = requests;
  requests = [];
  return taken;
}

// Answers the next requests with `specs`, in order, each
// { status, statusText, headers, body, encodeBody }, or { throws: message },
// for which fetch() throws an Error with that message instead of answering;
// once they are used up, with the default answer.
export function respondWith(...specs) {
  responses.push(...specs);
}

// The payload read so far of the latest PUT, listed as the requests list
// it, or null before any PUT. put.js polls it to error a body midway.
export function putBodyRead() {
  return requests.some((r) => r.method === 'PUT')
    ? decode(concat(putChunks))
    : null;
}

// Resolves once every PUT received so far has its body read, or its read
// failed. It polls with its own timers, as the reads run in the backend's own
// requests.
export async function bodiesRead() {
  for (let waited = 0; waited < 30_000; waited += 5) {
    if (requests.every((r) => r.method !== 'PUT' || r.body !== undefined)) {
      return;
    }
    await new Promise((resolve) => setTimeout(resolve, 5));
  }
  throw new Error('a PUT body was not read within 30 s');
}

// Drops the requests and scripted responses left from a test.
export function reset() {
  requests = [];
  responses = [];
  putChunks = [];
}

// A payload as the requests list it; put.js builds expected payloads with it.
export function decode(bytes) {
  if (bytes.every((b) => (b >= 0x20 && b < 0x7f) || b === 0x0d || b === 0x0a)) {
    return new TextDecoder().decode(bytes);
  }
  const hex = Array.from(bytes, (b) => b.toString(16).padStart(2, '0'));
  return `hex:${hex.join('')}`;
}

function concat(chunks) {
  const bytes = new Uint8Array(chunks.reduce((n, c) => n + c.length, 0));
  let offset = 0;
  for (const chunk of chunks) {
    bytes.set(chunk, offset);
    offset += chunk.length;
  }
  return bytes;
}

function defaultAnswer(method) {
  switch (method) {
    case 'GET':
      return { status: 504, headers: { 'CF-Cache-Status': 'MISS' } };
    case 'PUT':
      return { status: 204 };
    default:
      return { status: 404 };
  }
}

export async function fetch(request) {
  const recorded = {
    method: request.method,
    url: request.url,
    headers: [...request.headers].filter(
      ([name]) => name !== 'cf-cache-namespace'
    ),
    namespace: request.headers.get('CF-Cache-Namespace'),
    cf: request.cf ?? null,
  };
  requests.push(recorded);
  if (request.method === 'PUT') {
    // A PUT the Cache API gives up on cancels this request, so that the read
    // never settles; the request's signal (enable_request_signal) says so.
    const settleBody = (body) => {
      recorded.body ??= body;
    };
    const chunks = [];
    putChunks = chunks;
    request.signal.addEventListener('abort', () =>
      settleBody(`<aborted after: ${decode(concat(chunks))}>`)
    );
    try {
      for await (const chunk of request.body) chunks.push(chunk);
      settleBody(decode(concat(chunks)));
    } catch (e) {
      settleBody(`<error: ${e.message}>`);
    }
  }

  const spec = responses.shift() ?? defaultAnswer(request.method);
  if (spec.throws !== undefined) {
    throw new Error(spec.throws);
  }
  return new Response(spec.body ?? null, {
    status: spec.status ?? 200,
    statusText: spec.statusText,
    headers: spec.headers,
    encodeBody: spec.encodeBody,
  });
}
