// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0
//
// Records the OTLP/JSON requests POSTed to it. A GET returns them once they hold at least
// `?logRecords=` log records.

const posts = [];
const waiters = [];

const logRecords = () =>
  posts
    .flatMap((p) => p.body.resourceLogs ?? [])
    .flatMap((r) => r.scopeLogs.flatMap((s) => s.logRecords)).length;

export default {
  async fetch(request) {
    const { origin, pathname, searchParams } = new URL(request.url);
    if (request.method === 'POST') {
      const contentType = request.headers.get('content-type');
      posts.push({ origin, pathname, contentType, body: await request.json() });
      for (const waiter of waiters.splice(0)) waiter();
      return Response.json({});
    }
    const count = Number(searchParams.get('logRecords') ?? 0);
    while (logRecords() < count) {
      await new Promise((resolve) => waiters.push(resolve));
    }
    return Response.json(posts);
  },
};
