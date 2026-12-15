// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

import assert from 'node:assert';
import { spawnSync } from 'node:child_process';
import { mkdtemp, writeFile } from 'node:fs/promises';
import { createServer } from 'node:http';
import { tmpdir } from 'node:os';
import { join } from 'node:path';
import { env, platform } from 'node:process';
import { test } from 'node:test';
import { CdpClient, enableRuntime } from '../inspector/cdp-client.mjs';
import { WorkerdServerHarness } from '../server-harness.mjs';
import { serve } from '../wrangler-serve.mjs';

const LEAKY_WORKER = `let count = 0;
let retained;
export default {
  async fetch(request, env) {
    const url = new URL(request.url);
    if (url.pathname === '/restart-engine') {
      try {
        await env.ENGINE.fetch('http://engine/oom');
        return new Response('unexpected success');
      } catch {
        return env.COUNTER.get(env.COUNTER.idFromName('a')).fetch(request);
      }
    }
    if (url.pathname === '/counter') {
      return env.COUNTER.get(env.COUNTER.idFromName('a')).fetch(request);
    }
    if (url.pathname === '/retain' || url.pathname === '/temporary') {
      const buffer = new Uint8Array(150 * 1024 * 1024).fill(1);
      if (url.pathname === '/retain') retained = buffer;
      return new Response(String(buffer.byteLength));
    }
    if (url.pathname === '/held') {
      return new Response(String(retained?.byteLength ?? 0));
    }
    if (url.pathname === '/oom' || url.pathname === '/small') {
      const sink = [];
      const arrays = url.pathname === '/small' ? 1536 : 6144;
      for (let index = 0; index < arrays; ++index) {
        sink.push(new Array(8192).fill(index));
      }
      return new Response(String(sink.length));
    }
    if (url.pathname === '/large-allocation') {
      // Each array fits on its own. V8 retries the second allocation only once.
      retained = new Array(22 * 1024 * 1024).fill(1);
      retained = [retained, new Array(22 * 1024 * 1024).fill(2)];
      return new Response(String(retained.length));
    }
    if (url.pathname === '/oom-external') {
      const sink = [];
      for (let index = 0; index < 320; ++index) {
        sink.push(new Uint8Array(1024 * 1024).fill(1));
      }
    }
    count += 1;
    return new Response(String(count));
  },
};
`;

test('Worker.limits.memoryMb terminates and recycles only the overflowing Worker', async () => {
  const dir = await mkdtemp(join(env.TEST_TMPDIR ?? tmpdir(), 'mem-oom-'));
  await writeFile(
    join(dir, 'leaky.js'),
    `${LEAKY_WORKER}
export class Counter {
  constructor(state) { this.storage = state.storage; }
  async fetch() {
    const value = (await this.storage.get('value') ?? 0) + 1;
    await this.storage.put('value', value);
    return new Response(String(value));
  }
}`
  );
  const cfg = join(dir, 'oom.capnp');
  await writeFile(
    cfg,
    `using Workerd = import "/workerd/workerd.capnp";
const config :Workerd.Config = (
  services = [
    (name = "store", disk = (path = ${JSON.stringify(dir)}, writable = true)),
    (name = "leaky", worker = (
      limits = (memoryMb = 128),
      modules = [(name = "leaky.js", esModule = embed "leaky.js")],
      compatibilityDate = "2026-01-01",
      durableObjectNamespaces = [(className = "Counter", uniqueKey = "counter")],
      durableObjectStorage = (localDisk = "store"),
      bindings = [(name = "COUNTER", durableObjectNamespace = "Counter")],
    )),
    (name = "healthy", worker = (
      modules = [(name = "leaky.js", esModule = embed "leaky.js")],
      compatibilityDate = "2026-01-01",
    )),
  ],
  sockets = [
    (name = "leaky", address = "127.0.0.1:0", http = (), service = "leaky"),
    (name = "healthy", address = "127.0.0.1:0", http = (), service = "healthy"),
  ],
);
`
  );

  // Run with --inspector-addr enabled to verify isolate re-registration succeeds on recycle.
  const server = new WorkerdServerHarness({
    workerdBinary: env.WORKERD_BINARY,
    workerdConfig: cfg,
    listenPortNames: ['leaky', 'healthy'],
    extraArgs: ['--experimental'],
  });
  await server.start();
  try {
    const leaky = `http://127.0.0.1:${await server.getListenPort('leaky')}`;
    const healthy = `http://127.0.0.1:${await server.getListenPort('healthy')}`;
    assert.strictEqual(await (await fetch(healthy)).text(), '1');
    assert.strictEqual(await (await fetch(leaky)).text(), '1');
    assert.strictEqual(await (await fetch(`${leaky}/small`)).text(), '1536');
    const counter = async () => (await fetch(`${leaky}/counter`)).text();
    assert.strictEqual(await counter(), '1');
    // The reply may already be sent when exitJs detects the excess. The next request
    // must see a fresh isolate and the sibling must still be running.
    await (await fetch(leaky + '/large-allocation')).text();
    assert.strictEqual(await (await fetch(leaky)).text(), '1');
    for (const path of ['/oom', '/oom-external']) {
      const response = await fetch(leaky + path);
      assert.ok(response.status >= 500, `${path} returned ${response.status}`);
      await response.text();
      assert.strictEqual(await (await fetch(leaky)).text(), '1');
    }
    assert.strictEqual(await counter(), '2');
    assert.strictEqual(
      await (await fetch(`${leaky}/temporary`)).text(),
      String(150 * 1024 * 1024)
    );
    assert.strictEqual(await (await fetch(leaky)).text(), '2');
    await (await fetch(`${leaky}/retain`)).text();
    assert.strictEqual(await counter(), '3');
    assert.strictEqual(await (await fetch(`${leaky}/held`)).text(), '0');
    assert.strictEqual(await (await fetch(leaky)).text(), '1');
    assert.strictEqual(await (await fetch(healthy)).text(), '2');
    const inspector = await server.getListenInspectorPort();
    const targets = await (
      await fetch(`http://127.0.0.1:${inspector}/json/list`)
    ).json();
    assert.deepStrictEqual(targets.map(({ id }) => id).sort(), [
      'healthy',
      'leaky',
    ]);
    // Exceed the cap from DevTools while the incoming message queue is locked.
    const client = await CdpClient.connect(inspector, '/leaky');
    const contextId = await enableRuntime(client);
    await client.send('Runtime.evaluate', {
      contextId,
      expression: 'globalThis.leak = new Uint8Array(150 * 1024 * 1024); 0',
    });
    await client.closed;
    assert.strictEqual(await (await fetch(leaky)).text(), '1');
    assert.strictEqual(await (await fetch(healthy)).text(), '3');
    await (await fetch(`${healthy}/retain`)).text();
    assert.strictEqual(
      await (await fetch(`${healthy}/held`)).text(),
      String(150 * 1024 * 1024)
    );
  } finally {
    await server.stop();
  }
});

test('retained startup buffers fail startup instead of causing endless recycling', async () => {
  const dir = await mkdtemp(join(env.TEST_TMPDIR ?? tmpdir(), 'mem-startup-'));
  await writeFile(
    join(dir, 'leaky.js'),
    'globalThis.buffer = new Uint8Array(40 * 1024 * 1024).fill(1);' +
      LEAKY_WORKER
  );
  const badCfg = join(dir, 'too-big.capnp');
  await writeFile(
    badCfg,
    `using Workerd = import "/workerd/workerd.capnp";
const config :Workerd.Config = (
  services = [(name = "big", worker = (
    modules = [(name = "leaky.js", esModule = embed "leaky.js")],
    compatibilityDate = "2026-01-01",
    limits = (memoryMb = 32),
  ))],
  sockets = [(name = "http", address = "127.0.0.1:0", http = (), service = "big")],
);
`
  );
  const rejected = spawnSync(env.WORKERD_BINARY, ['serve', badCfg], {
    encoding: 'utf8',
    timeout: 15000,
  });
  assert.ifError(rejected.error);
  assert.notStrictEqual(rejected.status, 0);
  assert.match(rejected.stderr, /Worker has exceeded memory limit/);

  const args =
    platform === 'win32' ? ['serve', badCfg] : ['serve', '--watch', badCfg];
  const invalid = spawnSync(env.WORKERD_BINARY, args, {
    env: { ...env, WORKERD_ISOLATE_MEMORY_MB: '3585' },
    encoding: 'utf8',
    timeout: 15000,
  });
  assert.ifError(invalid.error);
  assert.strictEqual(invalid.status, 1);
  assert.match(invalid.stderr, /WORKERD_ISOLATE_MEMORY_MB=3585/);

  if (platform !== 'win32') {
    const server = await serve(dir, ['--watch'], {}, 'too-big.capnp');
    assert.ok(server.port, server.stderr);
    try {
      const failed = await fetch(`http://127.0.0.1:${server.port}/`);
      assert.ok(failed.status >= 500, await failed.text());
      const ready = server.relisten();
      await writeFile(join(dir, 'leaky.js'), LEAKY_WORKER);
      const fixed = await fetch(`http://127.0.0.1:${await ready}/`);
      assert.strictEqual(await fixed.text(), '1');
    } finally {
      await server.stop();
    }
  }
});

test('a failed restart is not retried on every request', async (t) => {
  // Count compilations with a module that fails on the second load.
  let loads = 0;
  const fallback = createServer((request, response) => {
    request.resume();
    const esModule =
      ++loads === 1 ? 'export {}' : 'throw new Error("restart failed")';
    response.writeHead(200, { 'content-type': 'application/json' });
    response.end(JSON.stringify({ esModule }));
  });
  await new Promise((resolve) => fallback.listen(0, '127.0.0.1', resolve));
  t.after(() => fallback.close());

  const dir = await mkdtemp(join(env.TEST_TMPDIR ?? tmpdir(), 'mem-restart-'));
  await writeFile(join(dir, 'main.js'), "import './init.js';" + LEAKY_WORKER);
  await writeFile(
    join(dir, 'config.capnp'),
    `using Workerd = import "/workerd/workerd.capnp";
const config :Workerd.Config = (
  services = [(name = "app", worker = (
    modules = [(name = "main.js", esModule = embed "main.js")],
    moduleFallback = "127.0.0.1:${fallback.address().port}",
    compatibilityDate = "2026-01-01",
    limits = (memoryMb = 32),
  ))],
  sockets = [(name = "http", address = "127.0.0.1:0", http = (), service = "app")],
);`
  );
  const server = await serve(dir, ['--experimental'], {}, 'config.capnp');
  assert.ok(server.port, server.stderr);
  t.after(() => server.stop());
  const url = `http://127.0.0.1:${server.port}`;
  assert.strictEqual(await (await fetch(url)).text(), '1');
  for (const path of ['/small', '/', '/']) {
    const response = await fetch(url + path);
    assert.ok(response.status >= 500, await response.text());
  }
  assert.strictEqual(loads, 2);
});

test('Workflow actors restart with the engine isolate, not the app', async () => {
  const dir = await mkdtemp(join(env.TEST_TMPDIR ?? tmpdir(), 'mem-flow-'));
  await writeFile(
    join(dir, 'app.js'),
    `import { WorkflowEntrypoint } from 'cloudflare:workers';
export class Flow extends WorkflowEntrypoint { async run() {} }
${LEAKY_WORKER}`
  );
  await writeFile(
    join(dir, 'engine.js'),
    `${LEAKY_WORKER}
export class Engine {
  count = 0;
  fetch() { return new Response(String(++this.count)); }
}`
  );
  const cfg = join(dir, 'flow.capnp');
  await writeFile(
    cfg,
    `using Workerd = import "/workerd/workerd.capnp";
const config :Workerd.Config = (
  services = [
    (name = "store", disk = (path = ${JSON.stringify(dir)}, writable = true)),
    (name = "app", worker = (
      limits = (memoryMb = 128),
      modules = [(name = "app.js", esModule = embed "app.js")],
      compatibilityDate = "2026-01-01",
      bindings = [
        (name = "COUNTER", durableObjectNamespace = "miniflare-workflows-flow"),
        (name = "ENGINE", service = "engine"),
      ],
      workflowsEngine = (
        actorClass = (name = "engine", entrypoint = "Engine"),
        workflows = [(className = "Flow", name = "flow", bindingService = "engine")],
      ),
    )),
    (name = "engine", worker = (
      limits = (memoryMb = 128),
      modules = [(name = "engine.js", esModule = embed "engine.js")],
      compatibilityDate = "2026-01-01",
      durableObjectStorage = (localDisk = "store"),
    )),
  ],
  sockets = [
    (name = "app", address = "127.0.0.1:0", http = (), service = "app"),
    (name = "engine", address = "127.0.0.1:0", http = (), service = "engine"),
  ],
);`
  );
  const server = new WorkerdServerHarness({
    workerdBinary: env.WORKERD_BINARY,
    workerdConfig: cfg,
    listenPortNames: ['app', 'engine'],
    extraArgs: ['--experimental'],
  });
  await server.start();
  try {
    const app = `http://127.0.0.1:${await server.getListenPort('app')}`;
    const engine = `http://127.0.0.1:${await server.getListenPort('engine')}`;
    const counter = async () => (await fetch(`${app}/counter`)).text();
    assert.strictEqual(await counter(), '1');
    for (const [worker, expected] of [
      [app, '2'],
      [engine, '1'],
    ]) {
      const response = await fetch(`${worker}/oom`);
      assert.ok(response.status >= 500);
      await response.text();
      assert.strictEqual(await counter(), expected);
    }
    assert.strictEqual(
      await (await fetch(`${app}/restart-engine`)).text(),
      '1'
    );
    assert.strictEqual(await counter(), '2');
  } finally {
    await server.stop();
  }
});

test('workerLoader.limits.memoryMb bounds and reloads dynamic Workers without affecting host', async () => {
  const dir = await mkdtemp(join(env.TEST_TMPDIR ?? tmpdir(), 'mem-dyn-'));
  const hostWorker = `let hostCount = 0;
const DYNAMIC_SRC = ${JSON.stringify(LEAKY_WORKER)};

function getSandbox(env, name = 'sandbox', source = DYNAMIC_SRC) {
  return env.LOADER.get(name, () => ({
    compatibilityDate: '2026-01-01',
    mainModule: 'dyn.js',
    modules: { 'dyn.js': source },
  }));
}

export default {
  async fetch(request, env) {
    const url = new URL(request.url);
    if (url.pathname === '/host') {
      hostCount += 1;
      return new Response('host ' + hostCount);
    }
    if (url.pathname === '/startup') {
      const source = 'globalThis.buffer = new Uint8Array(40 * 1024 * 1024).fill(1);' + DYNAMIC_SRC;
      try {
        await getSandbox(env, 'startup', source).getEntrypoint().fetch('http://sandbox/');
        return new Response('unexpected success');
      } catch {
        return getSandbox(env, 'startup').getEntrypoint().fetch('http://sandbox/');
      }
    }
    if (url.pathname === '/oom-and-reload') {
      const old = getSandbox(env).getEntrypoint();
      try {
        await old.fetch('http://sandbox/small');
        return new Response('unexpected success', { status: 200 });
      } catch {
        // Immediately reload the same name before deferred on_abort runs.
        const fresh = await getSandbox(env).getEntrypoint().fetch('http://sandbox/');
        try {
          await old.fetch('http://sandbox/');
          return new Response('stale worker still accepts requests');
        } catch {
          return new Response('reloaded:' + (await fresh.text()));
        }
      }
    }
    try {
      return await getSandbox(env).getEntrypoint().fetch(request);
    } catch (e) {
      return new Response(String(e), { status: 503 });
    }
  },
};
`;
  await writeFile(join(dir, 'host.js'), hostWorker);
  const cfg = join(dir, 'dyn.capnp');
  await writeFile(
    cfg,
    `using Workerd = import "/workerd/workerd.capnp";
const config :Workerd.Config = (
  services = [(name = "host", worker = (
    modules = [(name = "host.js", esModule = embed "host.js")],
    compatibilityDate = "2026-01-01",
    bindings = [(name = "LOADER", workerLoader = (limits = (memoryMb = 32)))],
  ))],
  sockets = [(name = "http", address = "127.0.0.1:0", http = (), service = "host")],
);
`
  );

  const server = new WorkerdServerHarness({
    workerdBinary: env.WORKERD_BINARY,
    workerdConfig: cfg,
    listenPortNames: ['http'],
    extraArgs: ['--experimental'],
    inspector: false,
  });
  await server.start();
  try {
    const url = `http://127.0.0.1:${await server.getListenPort('http')}`;
    const text = async (path) => (await fetch(url + path)).text();
    assert.strictEqual(await text('/host'), 'host 1');
    assert.strictEqual(await text('/startup'), '1');
    assert.strictEqual(await text('/'), '1');
    assert.strictEqual(await text('/'), '2');

    // OOM + synchronous same-turn reload must neither double-borrow RefCell
    // nor let the condemned stub's deferred on_abort evict the fresh stub.
    assert.strictEqual(await text('/oom-and-reload'), 'reloaded:1');
    assert.strictEqual(await text('/host'), 'host 2');
    assert.strictEqual(await text('/'), '2');

    const response = await fetch(`${url}/oom-external`);
    assert.ok(response.status >= 500);
    await response.text();
    assert.strictEqual(await text('/host'), 'host 3');
    assert.strictEqual(await text('/'), '1');
  } finally {
    await server.stop();
  }
});
