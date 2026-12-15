import assert from 'node:assert/strict';
import { mkdtemp, writeFile } from 'node:fs/promises';
import { tmpdir } from 'node:os';
import { join } from 'node:path';
import { env } from 'node:process';
import { test } from 'node:test';
import { WorkerdServerHarness } from '../server-harness.mjs';

const child = `import { DurableObject } from 'cloudflare:workers';

export class Counter extends DurableObject {
  count = 0;
  async increment() {
    const stored = (await this.ctx.storage.get('count') ?? 0) + 1;
    await this.ctx.storage.put('count', stored);
    return [++this.count, stored];
  }
}

export default {
  fetch() {
    const sink = [];
    for (let index = 0; index < 1536; ++index) sink.push(new Array(8192).fill(index));
    return new Response(String(sink.length));
  },
};`;

const host = `import { DurableObject } from 'cloudflare:workers';

function dynamic(env, failStartup = false) {
  const prefix = failStartup
    ? 'globalThis.buffer = new Uint8Array(40 * 1024 * 1024).fill(1);'
    : '';
  return env.LOADER.get('child', () => ({
    compatibilityDate: '2026-04-01',
    mainModule: 'child.js',
    modules: { 'child.js': prefix + ${JSON.stringify(child)} },
  }));
}

export class Parent extends DurableObject {
  count = 0;
  async fetch(request) {
    const path = new URL(request.url).pathname;
    const startup = path === '/startup';
    const loaded = () => this.ctx.facets.get('loaded', () => ({
      class: dynamic(this.env, startup).getDurableObjectClass('Counter'),
    }));
    if (startup) return Response.json(await loaded().increment());
    const configured = () => this.ctx.facets.get('configured', () => ({
      class: this.env.COUNTER,
    }));
    if (path === '/configured' || path === '/loaded') {
      const isLoaded = path === '/loaded';
      const service = isLoaded ? dynamic(this.env).getEntrypoint() : this.env.CHILD;
      try {
        return await service.fetch(request);
      } catch {
        const facet = isLoaded ? loaded() : configured();
        return Response.json(await facet.increment());
      }
    }
    return Response.json([
      ++this.count, await configured().increment(), await loaded().increment(),
    ]);
  }
}

export default {
  async fetch(request, env) {
    try {
      return await env.PARENT.getByName('root').fetch(request);
    } catch {
      return new Response('failed', { status: 503 });
    }
  },
};`;

test('recycling a Worker resets only its facets and preserves their storage', async () => {
  const dir = await mkdtemp(join(env.TEST_TMPDIR ?? tmpdir(), 'mem-facets-'));
  await writeFile(join(dir, 'host.js'), host);
  await writeFile(join(dir, 'child.js'), child);
  const cfg = join(dir, 'facets.capnp');
  await writeFile(
    cfg,
    `using Workerd = import "/workerd/workerd.capnp";
const config :Workerd.Config = (
  services = [
    (name = "store", disk = (path = ${JSON.stringify(dir)}, writable = true)),
    (name = "host", worker = (
      compatibilityDate = "2026-04-01",
      modules = [(name = "host.js", esModule = embed "host.js")],
      durableObjectNamespaces = [(className = "Parent", uniqueKey = "parent")],
      durableObjectStorage = (localDisk = "store"),
      bindings = [
        (name = "PARENT", durableObjectNamespace = "Parent"),
        (name = "CHILD", service = "child"),
        (name = "COUNTER", durableObjectClass = (name = "child", entrypoint = "Counter")),
        (name = "LOADER", workerLoader = (limits = (memoryMb = 32))),
      ],
    )),
    (name = "child", worker = (
      compatibilityDate = "2026-04-01",
      modules = [(name = "child.js", esModule = embed "child.js")],
      limits = (memoryMb = 32),
    )),
  ],
  sockets = [(name = "http", address = "127.0.0.1:0", http = (), service = "host")],
);`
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
    const counts = async (path = '') => (await fetch(url + path)).json();
    const overflow = async (path) => {
      const response = await fetch(url + path);
      assert.ok(response.status >= 500, await response.text());
    };
    await overflow('/startup');
    assert.deepEqual(await counts(), [1, [1, 1], [1, 1]]);
    assert.deepEqual(await counts('/configured'), [1, 2]);
    assert.deepEqual(await counts(), [2, [2, 3], [2, 2]]);
    assert.deepEqual(await counts('/loaded'), [1, 3]);
    assert.deepEqual(await counts(), [3, [3, 4], [2, 4]]);
  } finally {
    await server.stop();
  }
});
