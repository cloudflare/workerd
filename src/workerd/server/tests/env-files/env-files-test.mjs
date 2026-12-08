// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0
//
// `workerd serve --env-file`: the variables of .env files become a wrangler
// config's string bindings and join workerd's environment, as wrangler dev
// reads them.

import { mkdtemp, writeFile } from 'node:fs/promises';
import { tmpdir } from 'node:os';
import { join } from 'node:path';
import { env } from 'node:process';
import { test } from 'node:test';
import assert from 'node:assert';
import { serve } from '../wrangler-serve.mjs';

const WRANGLER = {
  main: 'index.js',
  compatibility_date: '2026-01-01',
  no_bundle: true,
  vars: { V: 'v', A: 'from-vars' },
  secrets_store_secrets: [{ binding: 'S', store_id: 'x', secret_name: 'sec' }],
};

// GET / answers the string bindings, and as S the variable WORKERD_SECRET_SEC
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
  const server = await serve(dir, ['--experimental']);
  t.after(() => server.stop());
  const want = { A: 'from-vars', V: 'v', S: 'Secret "sec" not found' };
  assert.deepStrictEqual(await get(server.port), want);
});

test('--env-file', async (t) => {
  const dir = await project();
  const file = join(dir, 'x.env');
  await writeFile(file, 'A=x\nB=${A}y\nH=$HOME\nWORKERD_SECRET_SEC=file\n');
  const vars = { WORKERD_SECRET_SEC: 'process', HOME: '/home' };
  const server = await serve(
    dir,
    ['--experimental', `--env-file=${file}`],
    vars
  );
  t.after(() => server.stop());
  // Bindings are expanded without the process's environment, and leave out
  // WORKERD_* variables; a variable the process already has keeps its value.
  assert.deepStrictEqual(await get(server.port), {
    A: 'x',
    B: 'xy',
    H: '',
    V: 'v',
    S: 'process',
  });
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
    await writeFile(file, 'WORKERD_SECRET_SEC=one\n');
    const args = ['--experimental', '--watch', `--env-file=${file}`];
    const server = await serve(dir, args);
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
    await writeFile(file, 'WORKERD_SECRET_SEC=two\n');
    const two = { ...want, S: 'two' };
    assert.deepStrictEqual(await get(await port), two);
  }
);
