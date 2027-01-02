// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0
//
// `workerd serve --env-file`: the variables of .env files become a wrangler
// config's string bindings and join workerd's environment, as wrangler dev
// reads them.

import { spawnSync } from 'node:child_process';
import { mkdtemp, writeFile } from 'node:fs/promises';
import { tmpdir } from 'node:os';
import { join } from 'node:path';
import { env } from 'node:process';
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

const WRANGLER = {
  main: 'index.js',
  compatibility_date: '2026-01-01',
  no_bundle: true,
  vars: { V: 'v', A: 'from-vars' },
  secrets_store_secrets: [{ binding: 'S', store_id: 'x', secret_name: 'sec' }],
};

// GET / answers the string bindings, and as S the variable SEC
// of workerd's environment.
const WORKER = `export default {
  async fetch(request, env) {
    const strings = Object.entries(env).filter(([, v]) => typeof v === 'string');
    let s;
    try {
      s = await env.S.get();
    } catch (e) {
      s = e.message;
    }
    return Response.json({ ...Object.fromEntries(strings), S: s });
  },
};
`;

async function project() {
  const dir = await mkdtemp(join(env.TEST_TMPDIR ?? tmpdir(), 'env-files-'));
  await writeFile(join(dir, 'wrangler.jsonc'), JSON.stringify(WRANGLER));
  await writeFile(join(dir, 'index.js'), WORKER);
  return dir;
}

const get = async (port) => (await fetch(`http://127.0.0.1:${port}/`)).json();

test('without --env-file', async (t) => {
  const dir = await project();
  await writeFile(join(dir, '.env'), 'A=env\n');
  const server = await serve(dir, ['--experimental'], { SEC: undefined });
  t.after(() => server.stop());
  const want = { A: 'from-vars', V: 'v', S: 'Secret "sec" not found' };
  assert.deepStrictEqual(await get(server.port), want);
});

test('--env-file', async (t) => {
  const dir = await project();
  const file = join(dir, 'x.env');
  await writeFile(
    file,
    'A=x\nB=${A}y\nH=$HOME\nSEC=file\nWORKERD_FOO=ignored\n'
  );
  const vars = { SEC: 'process', HOME: '/home' };
  const server = await serve(
    dir,
    ['--experimental', `--env-file=${file}`],
    vars
  );
  t.after(() => server.stop());
  // Bindings are expanded without the process's environment, and leave out
  // WORKERD_* and Secrets Store variables; a variable the process already has
  // keeps its value.
  assert.deepStrictEqual(await get(server.port), {
    A: 'x',
    B: 'xy',
    H: '',
    V: 'v',
    S: 'process',
  });
});

test('--env-file matches reserved and Secrets Store names as the OS does', async (t) => {
  const dir = await project();
  const file = join(dir, '.env');
  await writeFile(file, 'sec=lower\nworkerd_mode=mode\n');
  const server = await serve(dir, ['--experimental', `--env-file=${file}`], {
    SEC: undefined,
    sec: undefined,
  });
  t.after(server.stop);
  const vars = { A: 'from-vars', V: 'v' };
  const want =
    process.platform === 'win32'
      ? { ...vars, S: 'lower' }
      : {
          ...vars,
          S: 'Secret "sec" not found',
          sec: 'lower',
          workerd_mode: 'mode',
        };
  assert.deepStrictEqual(await get(server.port), want);
});

test('--env-file of a missing file', async () => {
  const dir = await project();
  const file = join(dir, 'missing.env');
  const { code, stderr } = await serve(dir, [`--env-file=${file}`]);
  assert.strictEqual(code, 1);
  assert.ok(stderr.includes(`--env-file=${file}: `), stderr);
});

test(
  '--watch reads an edited --env-file',
  { skip: process.platform === 'win32' },
  async (t) => {
    const dir = await project();
    const file = join(dir, '.env');
    await writeFile(file, 'SEC=one\n');
    const args = ['--experimental', '--watch', `--env-file=${file}`];
    const server = await serve(dir, args, { SEC: undefined });
    t.after(() => server.stop());
    const want = {
      A: 'from-vars',
      V: 'v',
      S: 'one',
    };
    assert.deepStrictEqual(await get(server.port), want);
    // The reload starts from the environment workerd started with, so the
    // edited value wins over the one the first run set.
    const port = server.relisten();
    await writeFile(file, 'SEC=two\n');
    const two = { ...want, S: 'two' };
    assert.deepStrictEqual(await get(await port), two);
  }
);

test(
  '--watch recovers from a misspelled secret without --env-file',
  { skip: process.platform === 'win32' },
  async (t) => {
    const dir = await project();
    const config = join(dir, 'wrangler.jsonc');
    const write = (name) =>
      writeFile(
        config,
        JSON.stringify({ ...WRANGLER, secrets: { required: [name] } })
      );
    await write('API_KEY');
    const server = await serve(dir, ['--experimental', '--watch'], {
      API_KEY: 'from-process',
      API_KEYY: undefined,
    });
    t.after(server.stop);
    await write('API_KEYY');
    await server.waitForStderr('waiting for config files to change');
    assert.match(server.stderr(), /missing secret: API_KEYY.*restart workerd/);
    const port = server.relisten();
    await write('API_KEY');
    assert.strictEqual((await get(await port)).API_KEY, 'from-process');
  }
);

async function secretsProject() {
  const dir = await mkdtemp(join(env.TEST_TMPDIR ?? tmpdir(), 'env-secrets-'));
  await writeFile(
    join(dir, 'wrangler.jsonc'),
    JSON.stringify({
      main: 'index.js',
      compatibility_date: '2026-01-01',
      no_bundle: true,
      vars: { A: 'from-vars', V: 'v' },
      secrets: { required: ['API_KEY'] },
    })
  );
  await writeFile(
    join(dir, 'index.js'),
    `export default {
      fetch: (_, env) => Response.json(env),
      test(_, env) {
        if ('API_KEY' in env) throw new Error('API_KEY should be absent');
      },
    };`
  );
  return dir;
}

test('secrets.required: missing secret on serve and test', async (t) => {
  const dir = await secretsProject();

  // Without --watch, a missing secret stops serve.
  const missing = await serve(dir, [], { API_KEY: undefined });
  t.after(() => missing.stop?.());
  assert.strictEqual(missing.code, 1);
  assert.match(missing.stderr, /missing secret: API_KEY.*--env-file/);

  // `workerd test` warns and omits a missing secret from env.
  const testEnv = { ...env };
  delete testEnv.API_KEY;
  const tested = spawnSync(
    env.WORKERD_BINARY,
    ['test', join(dir, 'wrangler.jsonc')],
    { env: testEnv, encoding: 'utf8' }
  );
  assert.strictEqual(tested.status, 0, tested.stderr);
  assert.match(tested.stderr, /warning: missing secret: API_KEY/);
});

test('secrets.required: --env-file and shell precedence', async (t) => {
  const dir = await secretsProject();
  const clear = { API_KEY: undefined };
  const watch = process.platform === 'win32' ? [] : ['--watch'];

  // With secrets declared, --env-file supplies API_KEY and overrides existing
  // vars, while excluding undeclared keys; --watch reloads edits to the secret.
  const file = join(dir, '.env');
  await writeFile(
    file,
    'API_KEY=from-file\nA=from-env-file\nEXTRA=ignored\nAWS_SECRET_ACCESS_KEY=nope\n'
  );
  let server = await serve(dir, [...watch, `--env-file=${file}`], clear);
  t.after(server.stop);
  assert.deepStrictEqual(await get(server.port), {
    A: 'from-env-file',
    V: 'v',
    API_KEY: 'from-file',
  });
  if (watch.length) {
    const port = server.relisten();
    await writeFile(file, 'API_KEY=reloaded\nA=from-env-file\n');
    assert.deepStrictEqual(await get(await port), {
      A: 'from-env-file',
      V: 'v',
      API_KEY: 'reloaded',
    });
  }
  await server.stop();

  // A nonempty shell value wins verbatim, even if it contains a dotenv escape.
  server = await serve(dir, [`--env-file=${file}`], {
    API_KEY: 'from\\$process',
  });
  t.after(server.stop);
  assert.deepStrictEqual(await get(server.port), {
    A: 'from-env-file',
    V: 'v',
    API_KEY: 'from\\$process',
  });
});
