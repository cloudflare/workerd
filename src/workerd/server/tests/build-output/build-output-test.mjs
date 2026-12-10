// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0
//
// `workerd serve` of a project's build output, as `cf build` and the Vite
// plugin write it: the entry Worker answers, a module that only the scan of
// bundle/ finds loads, and a Durable Object keeps its storage across a
// restart, in the project's .cloudflare/state rather than the Worker's
// directory. Then the real output of `cf build` (cf 1.0.0-rc.9, Vite plugin
// 2.0.0-rc.10, 2026-12-07; formatted by prettier) in fixtures/: hello is the
// `cf init` template; full adds a Durable Object, a KV namespace with no id,
// a lazily imported chunk in bundle/assets/ and public/hello.txt, which is in
// assets/ with no assets field in worker.config.json.

import { cp, mkdir, mkdtemp, readdir, writeFile } from 'node:fs/promises';
import { tmpdir } from 'node:os';
import { dirname, join } from 'node:path';
import { env } from 'node:process';
import { test } from 'node:test';
import assert from 'node:assert';
import { serve } from '../wrangler-serve.mjs';

const WORKER = '.cloudflare/output/v1/workers/default';

const CONFIG = {
  name: 'app',
  compatibilityDate: '2026-01-01',
  env: {
    GREETING: { type: 'text', value: 'hi' },
    COUNTER: { type: 'durable-object', worker: 'app', exportName: 'Counter' },
  },
  exports: {
    Counter: { type: 'durable-object', storage: 'sqlite' },
    default: { type: 'worker' },
  },
  manifest: { type: 'partial', mainModule: 'index.js', modules: {} },
};

const INDEX = `import { DurableObject } from 'cloudflare:workers';
import { name } from './lib/name.js';

export class Counter extends DurableObject {
  async increment() {
    const n = ((await this.ctx.storage.get('n')) ?? 0) + 1;
    await this.ctx.storage.put('n', n);
    return n;
  }
}

export default {
  async fetch(request, env) {
    const counter = env.COUNTER.get(env.COUNTER.idFromName('c'));
    return new Response(\`\${env.GREETING} \${name} \${await counter.increment()}\`);
  },
};
`;

const get = async (server, path = '/') =>
  (await fetch(`http://127.0.0.1:${server.port}${path}`)).text();

async function write(dir, files) {
  for (const [path, text] of Object.entries(files)) {
    await mkdir(dirname(join(dir, path)), { recursive: true });
    await writeFile(join(dir, path), text);
  }
}

test('a project with a build output', async (t) => {
  const dir = await mkdtemp(join(env.TEST_TMPDIR ?? tmpdir(), 'build-output-'));
  await write(dir, {
    [`${WORKER}/worker.config.json`]: JSON.stringify(CONFIG),
    [`${WORKER}/bundle/index.js`]: INDEX,
    [`${WORKER}/bundle/lib/name.js`]: "export const name = 'from lib';",
    'wrangler.json': '{}',
  });

  let server = await serve(dir, [], {}, '');
  t.after(server.stop);
  assert.strictEqual(await get(server), 'hi from lib 1');
  assert.strictEqual(await get(server), 'hi from lib 2');
  await server.stop();
  assert.match(server.stderr(), /using the build output, not .*wrangler\.json/);

  server = await serve(dir, [], {}, '');
  t.after(server.stop);
  assert.strictEqual(await get(server), 'hi from lib 3');
  await server.stop();
  const state = join(dir, '.cloudflare/state/workerd/v1');
  assert.ok((await readdir(state)).some((e) => e.startsWith('app-')));
  assert.ok(!(await readdir(join(dir, WORKER))).includes('.cloudflare'));
});

// A project holding `fixture` as its .cloudflare/output/v1.
async function built(fixture) {
  const dir = await mkdtemp(join(env.TEST_TMPDIR ?? tmpdir(), `${fixture}-`));
  const from = new URL(`fixtures/${fixture}`, import.meta.url);
  const to = join(dir, '.cloudflare/output/v1');
  await cp(from, to, { recursive: true, dereference: true });
  return dir;
}

test("cf build's output of the cf init template", async (t) => {
  const server = await serve(await built('hello'), [], {}, '');
  t.after(server.stop);
  assert.strictEqual(await get(server), 'Hello World!');
});

test("cf build's output with a Durable Object, KV, a chunk and assets", async (t) => {
  const dir = await built('full');
  const refused = await serve(dir, [], {}, '');
  assert.notStrictEqual(refused.code, 0);
  assert.match(refused.stderr, /--experimental/);

  const server = await serve(dir, ['--experimental'], {}, '');
  t.after(server.stop);
  assert.strictEqual(await get(server), 'Hello World! 1');
  assert.strictEqual(await get(server), 'Hello World! 2');
  assert.strictEqual(await get(server, '/kv'), 'v');
  assert.strictEqual(await get(server, '/hello.txt'), 'hello asset\n');
});
