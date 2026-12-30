// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0
//
// `workerd serve` of project configs (`cloudflare.config.json`,
// `.cloudflare/output` build output as `cf build` and the Vite plugin write
// it, and `wrangler.jsonc`): the entry Worker answers, a module that only the
// scan of bundle/ finds loads, and a Durable Object keeps its storage across a
// restart, in the project's .cloudflare/state rather than the Worker's
// directory. Then the real output of `cf build` (cf 1.0.0-rc.9, Vite plugin
// 2.0.0-rc.10, 2026-12-07; formatted by prettier) in fixtures/: hello is the
// `cf init` template; full adds a Durable Object, a KV namespace with no id,
// a lazily imported chunk in bundle/assets/ and public/hello.txt, which is in
// assets/ with no assets field in worker.config.json.

import { execFileSync } from 'node:child_process';
import { cp, mkdir, mkdtemp, readdir, writeFile } from 'node:fs/promises';
import { createRequire } from 'node:module';
import { tmpdir } from 'node:os';
import { dirname, join } from 'node:path';
import { arch, env, platform } from 'node:process';
import { test as nodeTest } from 'node:test';
import assert from 'node:assert';
import { serve } from '../wrangler-serve.mjs';

// Each case starts one or more `workerd` processes, so Bazel runs the cases
// in shards (`shard_count`): a shard runs every SHARDS-th case declared,
// starting at its SHARD-th.
const SHARDS = Number(env.TEST_TOTAL_SHARDS ?? 1);
const SHARD = Number(env.TEST_SHARD_INDEX ?? 0);
assert.ok(
  Number.isInteger(SHARDS) &&
    SHARDS >= 1 &&
    Number.isInteger(SHARD) &&
    SHARD >= 0 &&
    SHARD < SHARDS,
  `invalid shard ${env.TEST_SHARD_INDEX}/${env.TEST_TOTAL_SHARDS}`
);
if (env.TEST_SHARD_STATUS_FILE !== undefined) {
  await writeFile(env.TEST_SHARD_STATUS_FILE, '');
}
let declared = 0;
function test(...args) {
  if (declared++ % SHARDS === SHARD) {
    nodeTest(...args);
  }
}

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

const require = createRequire(import.meta.resolve('esbuild'));
const bin = platform === 'win32' ? 'esbuild.exe' : 'bin/esbuild';
const esbuild = require.resolve(`@esbuild/${platform}-${arch}/${bin}`);

test('serve without a path bundles the current project', async () => {
  const dir = await mkdtemp(join(env.TEST_TMPDIR ?? tmpdir(), 'source-'));
  await write(dir, {
    'cloudflare.config.json': JSON.stringify({
      $schema: './schema.json',
      accountId: 'a',
      containers: [],
      future: {},
      worker: {
        name: 'app',
        compatibilityDate: '2026-01-01',
        entrypoint: 'src/app.ts',
        compatibility_flags: [],
        env: { TOKEN: { type: 'secret' } },
      },
    }),
    'src/app.ts': `import { greeting } from './message';
      export default { fetch: (_, env) => Response.json({ greeting, env }) };`,
    'src/message.ts': 'export const greeting: string = "hello";',
    'assets/index.html': 'not a build output',
    '.env': 'TOKEN=test\nEXTRA=unused\n',
  });
  const vars = { WORKERD_ESBUILD: esbuild, TOKEN: undefined };
  if (platform === 'win32') {
    // Mirror npm install -g esbuild, with the npm prefix on PATH.
    const prefix = join(dir, 'npm');
    const exe = join(
      prefix,
      'node_modules/esbuild/node_modules/@esbuild/win32-x64/esbuild.exe'
    );
    await cp(esbuild, exe, { dereference: true });
    vars.PATH = prefix;
    vars.WORKERD_ESBUILD = undefined;
  }
  const server = await serve(dir, ['--env-file=.env'], vars, null);
  assert.ok(server.stop, server.stderr);
  const body = await get(server).finally(server.stop);
  assert.match(server.stderr(), /ignoring "future"/);
  assert.match(server.stderr(), /ignoring "worker\.compatibility_flags"/);
  assert.deepStrictEqual(JSON.parse(body), {
    greeting: 'hello',
    env: { TOKEN: 'test' },
  });
});

test('a missing entrypoint never resolves to an npm package', async (t) => {
  const dir = await mkdtemp(join(env.TEST_TMPDIR ?? tmpdir(), 'source-'));
  await write(dir, {
    'cloudflare.config.json': JSON.stringify({
      worker: {
        name: 'app',
        compatibilityDate: '2026-01-01',
        entrypoint: 'sample-pkg',
      },
    }),
    'node_modules/sample-pkg/index.js': 'export default { fetch() {} };',
  });
  const server = await serve(dir, [], { WORKERD_ESBUILD: esbuild }, null);
  if (server.stop) t.after(server.stop);
  assert.strictEqual(server.stop, undefined);
  assert.match(server.stderr, /Could not resolve .*sample-pkg/);
});

test('serve reports when cloudflare.config.json overrides Wrangler', async () => {
  const dir = await mkdtemp(join(env.TEST_TMPDIR ?? tmpdir(), 'source-'));
  await write(dir, {
    'cloudflare.config.json': JSON.stringify({
      worker: {
        name: 'app',
        compatibilityDate: '2026-01-01',
        entrypoint: 'app.ts',
      },
      containers: [{}],
    }),
    'wrangler.jsonc': '{}',
  });
  const { code, stderr } = await serve(dir, [], {}, '');
  assert.notStrictEqual(code, 0);
  assert.match(stderr, /using cloudflare\.config\.json, not .*wrangler\.jsonc/);
  assert.match(stderr, /containers are not supported yet/);
});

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

test('a build output with secret bindings', async (t) => {
  const dir = await mkdtemp(join(env.TEST_TMPDIR ?? tmpdir(), 'bo-secrets-'));
  const config = {
    name: 'app',
    compatibilityDate: '2026-01-01',
    env: {
      GREETING: { type: 'text', value: 'hi' },
      API_KEY: { type: 'secret' },
    },
    manifest: { type: 'partial', mainModule: 'index.js', modules: {} },
  };
  await write(dir, {
    [`${WORKER}/worker.config.json`]: JSON.stringify(config),
    [`${WORKER}/bundle/index.js`]:
      'export default { fetch: (_, env) => Response.json(env) };',
  });
  const file = join(dir, '.env');
  await writeFile(
    file,
    'API_KEY=from-file\nGREETING=override\nAWS_SECRET_ACCESS_KEY=nope\n'
  );

  // Missing secret fails at startup without requiring --experimental.
  const clear = { API_KEY: undefined };
  const missing = await serve(dir, [], clear, '');
  t.after(() => missing.stop?.());
  assert.strictEqual(missing.code, 1);
  assert.match(missing.stderr, /missing secret: API_KEY/);

  const fetchEnv = async (args, extraEnv = {}, target = '') => {
    const server = await serve(dir, args, { ...clear, ...extraEnv }, target);
    t.after(server.stop);
    const body = JSON.parse(await get(server));
    await server.stop();
    return body;
  };
  // --env-file supplies the secret without overriding text bindings or leaking
  // undeclared keys; process env beats --env-file.
  assert.deepStrictEqual(await fetchEnv([`--env-file=${file}`]), {
    GREETING: 'hi',
    API_KEY: 'from-file',
  });
  assert.deepStrictEqual(
    await fetchEnv([`--env-file=${file}`], { API_KEY: 'from-process' }),
    { GREETING: 'hi', API_KEY: 'from-process' }
  );

  // compile succeeds with or without the secret set and never embeds its value.
  const cleanEnv = { ...env };
  delete cleanEnv.API_KEY;
  execFileSync(env.WORKERD_BINARY, ['compile', '--config-only', dir], {
    env: cleanEnv,
  });
  await writeFile(
    join(dir, 'app.bin'),
    execFileSync(env.WORKERD_BINARY, ['compile', '--config-only', dir], {
      env: { ...cleanEnv, API_KEY: 'compile-time' },
    })
  );
  assert.deepStrictEqual(
    await fetchEnv(
      ['-b', '--experimental', `--env-file=${file}`],
      {},
      'app.bin'
    ),
    { GREETING: 'hi', API_KEY: 'from-file' }
  );
});

const WORKER_LOADER_SOURCE = `
  export default {
    async fetch(request, env) {
      const make = (label) => ({
        compatibilityDate: '2026-01-01',
        mainModule: 'main.js',
        modules: {
          'main.js': \`export default { fetch() { return new Response(\${JSON.stringify(label)}); } };\`,
        },
      });
      const a = env.LOADER_A.get('shared-name', () => make('from-a'));
      const b = env.LOADER_B.get('shared-name', () => make('from-b'));
      const [ra, rb] = await Promise.all([
        a.getEntrypoint().fetch(request).then((r) => r.text()),
        b.getEntrypoint().fetch(request).then((r) => r.text()),
      ]);
      return Response.json({ ra, rb });
    },
  };
`;

async function wranglerLoaderProject() {
  const dir = await mkdtemp(
    join(env.TEST_TMPDIR ?? tmpdir(), 'loader-wrangler-')
  );
  await write(dir, {
    'wrangler.jsonc': JSON.stringify({
      name: 'app',
      main: 'index.js',
      compatibility_date: '2026-01-01',
      no_bundle: true,
      worker_loaders: [{ binding: 'LOADER_A' }, { binding: 'LOADER_B' }],
    }),
    'index.js': WORKER_LOADER_SOURCE,
  });
  return dir;
}

test('worker-loader in cloudflare.config.json and build output', async (t) => {
  // 1. cloudflare.config.json
  const sourceDir = await mkdtemp(
    join(env.TEST_TMPDIR ?? tmpdir(), 'loader-source-')
  );
  await write(sourceDir, {
    'cloudflare.config.json': JSON.stringify({
      worker: {
        name: 'app',
        compatibilityDate: '2026-01-01',
        entrypoint: 'index.js',
        env: {
          LOADER_A: { type: 'worker-loader' },
          LOADER_B: { type: 'worker-loader' },
        },
      },
    }),
    'index.js': WORKER_LOADER_SOURCE,
  });
  const sourceServer = await serve(
    sourceDir,
    [],
    { WORKERD_ESBUILD: esbuild },
    null
  );
  assert.ok(sourceServer.stop, sourceServer.stderr);
  t.after(sourceServer.stop);
  assert.deepStrictEqual(JSON.parse(await get(sourceServer)), {
    ra: 'from-a',
    rb: 'from-b',
  });
  await sourceServer.stop();

  // 2. .cloudflare/output build output
  const outputDir = await mkdtemp(
    join(env.TEST_TMPDIR ?? tmpdir(), 'loader-output-')
  );
  await write(outputDir, {
    [`${WORKER}/worker.config.json`]: JSON.stringify({
      name: 'app',
      compatibilityDate: '2026-01-01',
      env: {
        LOADER_A: { type: 'worker-loader' },
        LOADER_B: { type: 'worker-loader' },
      },
      manifest: { type: 'partial', mainModule: 'index.js', modules: {} },
    }),
    [`${WORKER}/bundle/index.js`]: WORKER_LOADER_SOURCE,
  });
  const outputServer = await serve(outputDir, [], {}, '');
  assert.ok(outputServer.stop, outputServer.stderr);
  t.after(outputServer.stop);
  assert.deepStrictEqual(JSON.parse(await get(outputServer)), {
    ra: 'from-a',
    rb: 'from-b',
  });
  await outputServer.stop();
});

test('worker-loader in wrangler.jsonc and --multithreaded', async (t) => {
  const wranglerDir = await wranglerLoaderProject();

  const wranglerServer = await serve(wranglerDir, [], {}, 'wrangler.jsonc');
  assert.ok(wranglerServer.stop, wranglerServer.stderr);
  t.after(wranglerServer.stop);
  assert.deepStrictEqual(JSON.parse(await get(wranglerServer)), {
    ra: 'from-a',
    rb: 'from-b',
  });
  await wranglerServer.stop();

  const mtServer = await serve(
    wranglerDir,
    ['--multithreaded', '--loops=2'],
    {},
    'wrangler.jsonc'
  );
  assert.ok(mtServer.stop, mtServer.stderr);
  t.after(mtServer.stop);
  assert.deepStrictEqual(JSON.parse(await get(mtServer)), {
    ra: 'from-a',
    rb: 'from-b',
  });
  await mtServer.stop();
});

test('worker-loader in a compiled wrangler.jsonc binary', async (t) => {
  const wranglerDir = await wranglerLoaderProject();

  await writeFile(
    join(wranglerDir, 'app.bin'),
    execFileSync(env.WORKERD_BINARY, [
      'compile',
      '--config-only',
      join(wranglerDir, 'wrangler.jsonc'),
    ])
  );
  // Compiled project binaries include the Cache API service, which requires --experimental.
  const compiledServer = await serve(
    wranglerDir,
    ['-b', '--experimental'],
    {},
    'app.bin'
  );
  assert.ok(compiledServer.stop, compiledServer.stderr);
  t.after(compiledServer.stop);
  assert.deepStrictEqual(JSON.parse(await get(compiledServer)), {
    ra: 'from-a',
    rb: 'from-b',
  });
  await compiledServer.stop();
});
