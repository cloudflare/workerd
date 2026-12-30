// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

import assert from 'node:assert/strict';
import { execFile, spawn } from 'node:child_process';
import { once } from 'node:events';
import { mkdtemp, rm, writeFile } from 'node:fs/promises';
import { createServer } from 'node:http';
import { tmpdir } from 'node:os';
import { join } from 'node:path';
import { argv, env, platform } from 'node:process';
import { createInterface } from 'node:readline';
import { test as nodeTest } from 'node:test';
import { promisify } from 'node:util';

import { FakeS3Server } from '../cluster/fake-s3.mjs';

// Each case spawns one or more `workerd` subprocesses, so Bazel shards the
// cases (`shard_count`): each shard runs every SHARDS-th declared case
// starting at SHARD.
const SHARDS = Number(env.TEST_TOTAL_SHARDS ?? 1);
const SHARD = Number(env.TEST_SHARD_INDEX ?? 0);
if (env.TEST_SHARD_STATUS_FILE !== undefined) {
  await writeFile(env.TEST_SHARD_STATUS_FILE, '');
}
let declared = 0;
function test(...args) {
  if (declared++ % SHARDS === SHARD) {
    nodeTest(...args);
  }
}

const workerd = env.WORKERD_BINARY;
const run = promisify(execFile);
const buildFallback =
  platform === 'win32'
    ? 'Windows'
    : argv.includes('--tsan')
      ? 'ThreadSanitizer'
      : null;
const inspector = '--inspector-addr=127.0.0.1:0';
const localInspector =
  'compatibilityFlags = ["enable_nodejs_inspector_local_dev"],';

const router = `
let id;
export default {
  async fetch(request, env) {
    const url = new URL(request.url);
    if (url.pathname === '/') {
      id ??= crypto.randomUUID();
      await (await fetch(url.searchParams.get('barrier'))).text();
      return new Response(id);
    }
    try {
      return await env[url.pathname.slice(1)].fetch(request);
    } catch (err) {
      return new Response(String(err), { status: 500 });
    }
  }
};
`;

const schema = 'using Workerd = import "/workerd/workerd.capnp";';
const clusterConfig = `
  cluster = (
    bucket = "s3://wdtest/cluster",
    address = "127.0.0.1:0",
    key = "test-cluster-shared-secret-of-32-bytes",
    stopTimeoutMs = 200,
  ),
`;

async function deploy(dir, childEnv, name, feature) {
  const path = join(dir, `${name}.capnp`);
  await writeFile(
    path,
    `${schema}
    const config :Workerd.Config = (
      services = [(name = "${name}", worker = (
        compatibilityDate = "2026-01-01",
        modules = [(name = "app.js", esModule =
          "export default { fetch() { return new Response('${name}'); } };")],
        ${feature}
      ))],
    );`
  );
  await run(
    workerd,
    [
      'deploy',
      '--experimental',
      path,
      `--name=${name}`,
      '--bucket=s3://wdtest/cluster',
      `--endpoint=${childEnv.AWS_ENDPOINT_URL_S3}`,
      '--region=us-east-1',
    ],
    { env: childEnv }
  );
}

// Keep all four connections busy until every request has reached its Worker.
async function isolateCount(base) {
  const waiting = [];
  const barrier = createServer((_, response) => {
    waiting.push(response);
    if (waiting.length === 4) {
      for (const res of waiting) res.end('go');
    }
  });
  barrier.listen(0, '127.0.0.1');
  await once(barrier, 'listening');
  try {
    const url = new URL(base);
    url.searchParams.set(
      'barrier',
      `http://127.0.0.1:${barrier.address().port}/`
    );
    const signal = AbortSignal.timeout(30000);
    const ids = await Promise.all(
      Array.from({ length: 4 }, async () => {
        const res = await fetch(url, {
          signal,
          headers: { connection: 'close' },
        });
        const id = await res.text();
        assert.equal(res.status, 200, id);
        return id;
      })
    );
    assert.equal(waiting.length, 4);
    return new Set(ids).size;
  } finally {
    barrier.close();
    barrier.closeAllConnections();
  }
}

async function serve(
  t,
  {
    cluster = true,
    cpus = 4,
    memoryLimit = 'none',
    flags = [],
    feature = '',
    deployments = false,
    forcedError,
  } = {}
) {
  const dir = await mkdtemp(join(tmpdir(), 'workerd-cluster-auto-'));
  t.after(() => rm(dir, { recursive: true, force: true }));
  const s3 = new FakeS3Server();
  await s3.listen();
  t.after(() => s3.close());
  const childEnv = {
    ...env,
    WORKERD_TEST_AUTO_CPUS: String(cpus),
    WORKERD_TEST_AUTO_MEMORY_BYTES: String(memoryLimit),
    AWS_ENDPOINT_URL_S3: `http://127.0.0.1:${s3.port}`,
    AWS_REGION: 'us-east-1',
    AWS_ACCESS_KEY_ID: 'wdtest',
    AWS_SECRET_ACCESS_KEY: 'wdtest-secret',
  };
  const config = join(dir, 'node.capnp');
  await writeFile(join(dir, 'router.js'), router);
  await writeFile(
    config,
    `${schema}
    const config :Workerd.Config = (
      services = [
        (name = "internet", network = (allow = ["private"])),
        (name = "router", worker = (
          compatibilityDate = "2026-01-01",
          modules = [(name = "router.js", esModule = embed "router.js")],
          ${feature}
          ${deployments ? 'bindings = [(name = "healthy", service = "healthy"), (name = "broken", service = "broken")],' : ''}
        )),
      ],
      sockets = [(name = "http", address = "127.0.0.1:0", http = (), service = "router")],
      ${cluster ? clusterConfig : ''}
    );`
  );
  const args = ['serve', '--experimental', '--verbose', ...flags, config];
  if (forcedError) {
    await assert.rejects(
      run(workerd, [...args, '--multithreaded'], {
        env: childEnv,
        timeout: 30000,
      }),
      (error) => {
        assert.ok(error.code > 0, error);
        assert.match(error.stderr, forcedError);
        return true;
      }
    );
    s3.reset();
  }
  if (deployments) {
    await deploy(dir, childEnv, 'healthy', '');
    await deploy(dir, childEnv, 'broken', localInspector);
  }

  const child = spawn(workerd, [...args, '--control-fd=3'], {
    env: childEnv,
    stdio: ['ignore', 'ignore', 'pipe', 'pipe'],
  });
  let log = '';
  child.stderr.setEncoding('utf8').on('data', (chunk) => {
    log += chunk;
  });
  const closed = once(child, 'close');
  let count;
  let tryFailed = false;
  try {
    const control = createInterface({ input: child.stdio[3] });
    let listenTimedOut = false;
    const listenTimer = setTimeout(() => {
      listenTimedOut = true;
      control.close();
    }, 30000);
    listenTimer.unref();
    let base;
    try {
      for await (const line of control) {
        const msg = JSON.parse(line);
        if (msg.event !== 'listen' || msg.socket !== 'http') continue;
        base = `http://127.0.0.1:${msg.port}`;
        break;
      }
    } finally {
      clearTimeout(listenTimer);
      control.close();
    }
    assert.ok(
      !listenTimedOut,
      `Timed out waiting for workerd to listen:\n${log}`
    );
    assert.ok(base, `workerd exited before listening:\n${log}`);
    count = await isolateCount(base);
    if (deployments) {
      const signal = AbortSignal.timeout(30000);
      const broken = await fetch(`${base}/broken`, { signal });
      assert.equal(broken.status, 500);
      assert.match(
        await broken.text(),
        /Service cannot handle requests because its config is invalid/
      );
      const healthy = await fetch(`${base}/healthy`, { signal });
      assert.equal(healthy.status, 200);
      assert.equal(await healthy.text(), 'healthy');
    }
  } catch (err) {
    tryFailed = true;
    throw err;
  } finally {
    child.kill('SIGTERM');
    const killTimer = setTimeout(() => {
      child.kill('SIGKILL');
    }, 15000);
    killTimer.unref();
    const [code, signal] = await closed.finally(() => clearTimeout(killTimer));
    if (!tryFailed && platform !== 'win32') {
      assert.equal(code, 0, log);
      assert.equal(signal, null, log);
    }
  }
  assert.ok(count, log);
  return { count, log };
}

function silent({ count, log }) {
  assert.equal(count, 1, log);
  assert.doesNotMatch(log, /Serving (multi|single-)threaded/);
}

function auto({ count, log }) {
  assert.match(log, /info: Serving multithreaded on 4 worker threads/);
  assert.doesNotMatch(log, /Serving single-threaded/);
  assert.equal(count, 4, log);
}

test('a cluster chooses a worker per CPU on supported builds', async (t) => {
  const result = await serve(t);
  if (buildFallback) {
    assert.equal(result.count, 1);
    assert.match(
      result.log,
      new RegExp(`info: Serving single-threaded: .*${buildFallback}`)
    );
  } else {
    auto(result);
  }
});

test('one CPU needs no fallback', async (t) =>
  silent(await serve(t, { cpus: 1 })));
test('tight cgroup memory caps or falls back deterministically', async (t) => {
  const mib = 1024 * 1024;
  const low = await serve(t, { memoryLimit: 256 * mib });
  assert.equal(low.count, 1, low.log);
  assert.match(
    low.log,
    /info: Serving single-threaded: cgroup memory limit \(256 MiB\) is below 512 MiB\./
  );

  const capped = await serve(t, { memoryLimit: 512 * mib });
  if (buildFallback) {
    assert.equal(capped.count, 1, capped.log);
    assert.match(
      capped.log,
      new RegExp(`info: Serving single-threaded: .*${buildFallback}`)
    );
  } else {
    assert.equal(capped.count, 2, capped.log);
    assert.match(
      capped.log,
      /info: Serving multithreaded on 2 worker threads \(capped from 4 CPUs by 512 MiB cgroup memory limit\)\./
    );
  }
});
test('explicit opt-out', async (t) =>
  silent(await serve(t, { flags: ['--multithreaded=off'] })));

for (const flags of [[], [inspector]]) {
  test(`no cluster, options [${flags}]`, async (t) =>
    silent(await serve(t, { cluster: false, flags })));
}

for (const [flag, reason, forcedError] of [
  [inspector, '--inspector-addr', /--multithreaded: --inspector-addr/],
  [
    '--python-save-snapshot',
    '--python-save-snapshot',
    /--multithreaded: --python-save-snapshot/,
  ],
  ['--async-trace-promises', '--async-trace', null],
  ...(platform === 'win32' ? [] : [['--watch', '--watch', null]]),
]) {
  test(`${flag} falls back in auto${forcedError ? ' and fails when forced' : ''}`, async (t) => {
    const { log, count } = await serve(t, {
      flags: [flag],
      forcedError,
    });
    assert.equal(count, 1);
    assert.match(
      log,
      new RegExp(`info: Serving single-threaded: .*${buildFallback ?? reason}`)
    );
  });
}

test("the node's enable_nodejs_inspector_local_dev requires single-threaded serving", async (t) => {
  const { log, count } = await serve(t, {
    feature: localInspector,
    forcedError:
      /enable_nodejs_inspector_local_dev is not supported with --multithreaded/,
  });
  assert.equal(count, 1);
  if (buildFallback) {
    assert.match(
      log,
      new RegExp(`info: Serving single-threaded: .*${buildFallback}`)
    );
  } else {
    assert.match(
      log,
      /warning: Serving single-threaded: service router: .*enable_nodejs_inspector_local_dev/
    );
  }
});

test('an incompatible deployment fails in isolation', async (t) => {
  const result = await serve(t, {
    deployments: true,
    flags: buildFallback ? ['--multithreaded'] : [],
  });
  if (buildFallback) {
    assert.equal(result.count, 4, result.log);
  } else {
    auto(result);
  }
  assert.match(
    result.log,
    /deployment "broken": .*enable_nodejs_inspector_local_dev/
  );
});
