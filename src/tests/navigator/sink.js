// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// The service every beacon of the suite is sent to: the test workers' global
// outbound. It records each POST by its path, and answers
// GET /received?path=... with that beacon once it has arrived.

// The record of each path's beacon, settled when the beacon arrives.
const beacons = new Map();

// How long a GET waits for its beacon before reporting that none arrived. The
// deadline only reports a failure: a GET answers as soon as its beacon
// arrives. It is well under the 15 s timeout of a medium test, so a missing
// beacon fails with its path rather than as a timeout.
const kDeadlineMs = 5_000;

function recordFor(path) {
  let record = beacons.get(path);
  if (record === undefined) {
    const { promise, resolve } = Promise.withResolvers();
    record = { promise, resolve };
    beacons.set(path, record);
  }
  return record;
}

export default {
  async fetch(request) {
    const url = new URL(request.url);
    if (request.method === 'GET' && url.pathname === '/received') {
      // Resolved by the request that delivers the beacon, which
      // handle_cross_request_promise_resolution lets this request await.
      // Awaiting it registers no event of this request's own, which would
      // then be aborted as hung whenever the thread went idle before the
      // beacon arrived; the deadline's timer is that event.
      const path = url.searchParams.get('path');
      let timer;
      const deadline = new Promise((resolve) => {
        timer = setTimeout(resolve, kDeadlineMs);
      });
      try {
        const beacon = await Promise.race([recordFor(path).promise, deadline]);
        if (beacon === undefined) {
          return new Response(`no beacon arrived at ${path}`, { status: 504 });
        }
        return Response.json(beacon);
      } finally {
        clearTimeout(timer);
      }
    }
    const bytes = new Uint8Array(await request.arrayBuffer());
    recordFor(url.pathname).resolve({
      method: request.method,
      contentType: request.headers.get('content-type'),
      body: new TextDecoder().decode(bytes),
      size: bytes.length,
    });
    return new Response(null, { status: 204 });
  },
};
