// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// The queue behind a QUEUE binding. fetch() records each request and
// answers with the next scripted response, or else a successful send's.

let requests = [];
let responses = [];

// The requests received since the last call: the method, the path, the
// Content-Type, X-Msg-Fmt, X-Msg-Delay-Secs, CF-Queue-Batch-Count,
// CF-Queue-Batch-Bytes and CF-Queue-Largest-Msg headers (null if absent),
// and the body. A batch's body is its messages as sent, each message's body
// decoded from base64. Bodies are text, or `hex:` and their bytes when any
// byte is not ASCII.
export function takeRequests() {
  const taken = requests;
  requests = [];
  return taken;
}

// Answers the next requests with `specs`, in order, each
// { status, statusText, headers, body }; once they are used up, with a
// successful send's response.
export function respondWith(...specs) {
  responses.push(...specs);
}

// Drops the requests and scripted responses left from a test.
export function reset() {
  requests = [];
  responses = [];
}

function decode(bytes) {
  if (bytes.every((b) => b < 0x80)) {
    return new TextDecoder().decode(bytes);
  }
  const hex = Array.from(bytes, (b) => b.toString(16).padStart(2, '0'));
  return `hex:${hex.join('')}`;
}

function base64Bytes(text) {
  return Uint8Array.from(atob(text), (c) => c.charCodeAt(0));
}

export async function fetch(request) {
  const { pathname } = new URL(request.url);
  const header = (name) => request.headers.get(name);
  const recorded = {
    method: request.method,
    path: pathname,
    contentType: header('Content-Type'),
    format: header('X-Msg-Fmt'),
    delay: header('X-Msg-Delay-Secs'),
    batchCount: header('CF-Queue-Batch-Count'),
    batchBytes: header('CF-Queue-Batch-Bytes'),
    largestMsg: header('CF-Queue-Largest-Msg'),
  };
  if (pathname === '/batch') {
    const { messages } = await request.json();
    recorded.body = messages.map((m) => ({
      ...m,
      body: decode(base64Bytes(m.body)),
    }));
  } else {
    recorded.body = decode(new Uint8Array(await request.arrayBuffer()));
  }
  requests.push(recorded);

  const spec = responses.shift();
  if (spec !== undefined) {
    return new Response(spec.body ?? null, {
      status: spec.status ?? 200,
      statusText: spec.statusText,
      headers: spec.headers,
    });
  }
  return Response.json({
    metadata: {
      metrics: { backlogCount: 0, backlogBytes: 0, oldestMessageTimestamp: 0 },
    },
  });
}
