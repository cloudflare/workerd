// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0
//
// `workerd serve` of a wrangler.jsonc with ratelimits: a binding allows its
// limit and then refuses, and without --experimental the server refuses to
// start and says why.

import http from 'node:http';
import { mkdtemp, writeFile } from 'node:fs/promises';
import { tmpdir } from 'node:os';
import { join } from 'node:path';
import { env } from 'node:process';
import { test } from 'node:test';
import assert from 'node:assert';
import { serve } from '../wrangler-serve.mjs';

const MULTITHREADED =
  env.WORKERD_MULTITHREADED === '1' || process.argv.includes('--multithreaded');
const MULTITHREADED_ARGS = MULTITHREADED
  ? ['--multithreaded', '--loops=3']
  : [];

const WRANGLER = {
  name: 'ratelimit',
  main: 'index.js',
  compatibility_date: '2026-01-01',
  no_bundle: true,
  ratelimits: [
    { name: 'LIMITER', namespace_id: '1001', simple: { limit: 2, period: 60 } },
  ],
};

const WORKER = `export default {
  async fetch(request, env) {
    const key = new URL(request.url).searchParams.get('key') ?? 'k';
    const { success } = await env.LIMITER.limit({ key });
    return new Response(null, { status: success ? 200 : 429 });
  },
};
`;

function requestStatus(port, path, agent) {
  return new Promise((resolve, reject) => {
    const req = http.get({ host: '127.0.0.1', port, path, agent }, (res) => {
      res.resume();
      res.on('end', () => resolve(res.statusCode));
    });
    req.on('error', reject);
  });
}

test('ratelimits in a wrangler.jsonc', async () => {
  const dir = await mkdtemp(join(env.TEST_TMPDIR ?? tmpdir(), 'ratelimit-'));
  await writeFile(join(dir, 'wrangler.jsonc'), JSON.stringify(WRANGLER));
  await writeFile(join(dir, 'index.js'), WORKER);

  const refused = await serve(dir, [...MULTITHREADED_ARGS]);
  assert.notStrictEqual(refused.code, 0);
  assert.match(refused.stderr, /rate-limit bindings.*--experimental/s);

  const server = await serve(dir, ['--experimental', ...MULTITHREADED_ARGS]);
  const agent = new http.Agent({ keepAlive: true, maxSockets: 1 });
  try {
    // Requests over one keep-alive connection hit a single worker thread and
    // observe its exact per-thread limit. Retry with a fresh key if the 3 calls
    // straddled a 60 s window boundary.
    let statuses;
    let sameWindow = false;
    for (let attempt = 0; attempt < 3; attempt++) {
      const startWindow = Math.floor(Date.now() / 60_000);
      const status = () =>
        requestStatus(server.port, `/?key=k${attempt}`, agent);
      statuses = [await status(), await status(), await status()];
      const endWindow = Math.floor(Date.now() / 60_000);
      if (startWindow === endWindow) {
        sameWindow = true;
        break;
      }
    }
    assert.ok(sameWindow, 'rate-limit requests kept straddling 60 s windows');
    assert.deepStrictEqual(statuses, [200, 200, 429]);
  } finally {
    agent.destroy();
    await server.stop();
  }
});
