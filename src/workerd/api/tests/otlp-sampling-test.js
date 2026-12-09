// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0
//
// Tests `tracing.sampleRatio = 0` with `exportLogs`: no trace is sampled, so no spans are
// exported, but the invocations' logs still are.
import * as assert from 'node:assert';

export default {
  async fetch(request, env) {
    const { pathname } = new URL(request.url);
    if (pathname === '/leaf') {
      console.log('from the leaf');
      return new Response('leaf');
    }
    console.log('from the root');
    return env.SELF.fetch('http://traced/leaf');
  },
};

export const test = {
  async test(ctrl, env) {
    assert.strictEqual(
      await (await env.SELF.fetch('http://traced/')).text(),
      'leaf'
    );
    const posts = await (
      await env.COLLECTOR.fetch('http://c/?logRecords=2')
    ).json();
    const logs = posts.filter((p) => p.pathname === '/otlp/v1/logs');
    for (const post of logs) {
      assert.strictEqual(post.origin, 'http://localhost');
      assert.strictEqual(post.contentType, 'application/json');
    }
    const lines = logs
      .flatMap((p) => p.body.resourceLogs)
      .flatMap((r) => r.scopeLogs.flatMap((s) => s.logRecords))
      .map((r) => r.body.arrayValue.values[0].stringValue);
    assert.deepStrictEqual(
      posts.filter((p) => p.pathname !== '/otlp/v1/logs'),
      []
    );
    assert.deepStrictEqual(lines.sort(), ['from the leaf', 'from the root']);
  },
};
