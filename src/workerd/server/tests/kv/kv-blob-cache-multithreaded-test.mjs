// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// End-to-end test for shared KV `BLOB_CACHE` under `workerd serve --multithreaded`:
//   1. Coordinator background sweeper removes stale generation dirs, legacy 16-hex dirs, and
//      leftover flat files under `<root>/c` without touching sibling DO storage.
//   2. Writing a >64 KiB value populates `c/<processId>/<dir>-b-<hex>` on disk.
//   3. Concurrent reads across multiple worker threads share the single `c/<processId>/`
//      directory with zero additional backend reads and without wiping each other's cache.
//   4. Missing or truncated (<=64 KiB) cache files miss and repopulate from `BLOBS`.
//   5. Restarting with corrupted >64 KiB files in a prior `c/<old-processId>/` dir and flat in
//      `c/` serves the authoritative value from `BLOBS` on the very first GET (new `processId`
//      generation) and cleans stale entries in the background.
//   6. Deleting the key + `/gc` sweeps the cached blob from `c/<processId>/`.
//   7. On Unix (non-root), restarting with a read-only `c/` containing an unremovable corrupted
//      prior generation still starts cleanly and serves genuine values from `BLOBS`.
//   8. Shutdown exits cleanly under `KJ_CLEAN_SHUTDOWN=1`.

import assert from 'node:assert/strict';
import http from 'node:http';
import {
  chmod,
  mkdir,
  mkdtemp,
  readdir,
  readFile,
  rm,
  unlink,
  writeFile,
} from 'node:fs/promises';
import { tmpdir } from 'node:os';
import { join } from 'node:path';
import process, { env, platform } from 'node:process';
import { test } from 'node:test';

import { WorkerdServerHarness } from '../server-harness.mjs';

assert.ok(env.WORKERD_BINARY, 'WORKERD_BINARY must be set');

const UUID_RE =
  /^[0-9a-f]{8}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{12}$/;
const BLOB_NAME_RE = /^[0-9a-f]{64}-b-[0-9a-f]{64}$/;

const MAIN_WORKER = `
let isolateId = null;
function getIsolateId() {
  if (isolateId === null) {
    isolateId = crypto.randomUUID();
  }
  return isolateId;
}

export default {
  async fetch(request, env) {
    const url = new URL(request.url);
    const id = getIsolateId();
    if (request.method === 'POST' && url.pathname === '/gc') {
      const r = await env.KV_WORKER.fetch('http://kv/gc', { method: 'POST' });
      return new Response(null, {
        status: r.status,
        headers: { 'X-Isolate-Id': id },
      });
    }
    if (!url.pathname.startsWith('/kv/')) {
      return new Response('not found', { status: 404 });
    }
    const key = decodeURIComponent(url.pathname.slice('/kv/'.length));
    if (request.method === 'PUT') {
      await env.KV.put(key, await request.arrayBuffer());
      return new Response(null, {
        status: 204,
        headers: { 'X-Isolate-Id': id },
      });
    }
    if (request.method === 'DELETE') {
      await env.KV.delete(key);
      return new Response(null, {
        status: 204,
        headers: { 'X-Isolate-Id': id },
      });
    }
    if (request.method === 'GET') {
      const value = await env.KV.get(key, 'arrayBuffer');
      const barrier = url.searchParams.get('barrier');
      if (barrier) {
        const gate = await env.BARRIER.fetch(\`http://barrier/\${barrier}\`);
        await gate.text();
      }
      if (value === null) {
        return new Response(null, {
          status: 404,
          headers: { 'X-Isolate-Id': id },
        });
      }
      return new Response(value, {
        status: 200,
        headers: { 'X-Isolate-Id': id },
      });
    }
    return new Response('method not allowed', { status: 405 });
  },
};
`;

function startBlobsServer() {
  const store = new Map();
  const counts = { puts: 0, gets: 0, deletes: 0 };
  const server = http.createServer(async (req, res) => {
    const key = new URL(req.url, 'http://blobs').pathname;
    if (req.method === 'PUT') {
      const chunks = [];
      for await (const chunk of req) chunks.push(chunk);
      store.set(key, Buffer.concat(chunks));
      counts.puts += 1;
      res.writeHead(204);
      res.end();
      return;
    }
    if (req.method === 'GET') {
      counts.gets += 1;
      const value = store.get(key);
      if (value === undefined) {
        res.writeHead(404);
        res.end();
        return;
      }
      res.writeHead(200, { 'Content-Length': String(value.byteLength) });
      res.end(value);
      return;
    }
    if (req.method === 'DELETE') {
      counts.deletes += 1;
      const existed = store.delete(key);
      res.writeHead(existed ? 204 : 404);
      res.end();
      return;
    }
    res.writeHead(405);
    res.end();
  });

  return new Promise((resolve, reject) => {
    server.once('error', reject);
    server.listen(0, '127.0.0.1', () => {
      const { port } = server.address();
      resolve({
        port,
        counts,
        store,
        close: () => new Promise((done) => server.close(done)),
      });
    });
  });
}

function startBarrierServer() {
  const groups = new Map();
  const server = http.createServer((req, res) => {
    const url = new URL(req.url, 'http://barrier');
    const name = url.pathname.slice(1);
    const expected = Number(url.searchParams.get('count') ?? 1);
    let waiting = groups.get(name);
    if (waiting === undefined) {
      waiting = [];
      groups.set(name, waiting);
    }
    waiting.push(res);
    if (waiting.length >= expected) {
      groups.delete(name);
      for (const peer of waiting) {
        peer.writeHead(200);
        peer.end('go');
      }
    }
  });

  return new Promise((resolve, reject) => {
    server.once('error', reject);
    server.listen(0, '127.0.0.1', () => {
      const { port } = server.address();
      resolve({
        port,
        close: () => {
          for (const waiting of groups.values()) {
            for (const peer of waiting) peer.destroy();
          }
          groups.clear();
          return new Promise((done) => server.close(done));
        },
      });
    });
  });
}

function httpRequest({ port, method, path, body, timeoutMs = 15_000 }) {
  return new Promise((resolve, reject) => {
    let settled = false;
    const finish = (fn, value) => {
      if (settled) return;
      settled = true;
      clearTimeout(timer);
      fn(value);
    };
    const headers = { connection: 'close' };
    if (body !== undefined) {
      headers['content-length'] = String(body.byteLength);
    }
    const req = http.request(
      { host: '127.0.0.1', port, method, path, headers, agent: false },
      (res) => {
        const chunks = [];
        res.on('data', (chunk) => chunks.push(chunk));
        res.once('error', (err) => finish(reject, err));
        res.once('aborted', () =>
          finish(reject, new Error(`${method} ${path} aborted`))
        );
        res.once('end', () => {
          finish(resolve, {
            status: res.statusCode,
            headers: res.headers,
            body: Buffer.concat(chunks),
          });
        });
      }
    );
    const timer = setTimeout(() => {
      const err = new Error(`${method} ${path} timed out after ${timeoutMs}ms`);
      req.destroy(err);
      finish(reject, err);
    }, timeoutMs);
    req.once('error', (err) => finish(reject, err));
    if (body !== undefined) req.write(body);
    req.end();
  });
}

async function waitFor(predicate, timeoutMs = 5000) {
  const deadline = Date.now() + timeoutMs;
  while (Date.now() < deadline) {
    if (await predicate()) return;
    await new Promise((resolve) => setTimeout(resolve, 25));
  }
  assert.fail(`condition not met within ${timeoutMs}ms`);
}

function capnpString(value) {
  return JSON.stringify(value);
}

test('multithreaded KV shares per-process BLOB_CACHE generation and cleans stale generations', async () => {
  const workDir = await mkdtemp(
    join(env.TEST_TMPDIR ?? tmpdir(), 'kv-mt-blob-cache-')
  );
  let blobs = null;
  let barrier = null;
  let harness = null;
  let stopped = false;
  const chmodPaths = [];

  try {
    const localDir = join(workDir, 'local');
    const cacheDir = join(localDir, 'c');
    const oldGenDir = join(cacheDir, 'aaaaaaaa-bbbb-4ccc-8ddd-eeeeeeeeeeee');
    const legacyGen = '0123456789abcdef';
    const legacyDir = join(cacheDir, legacyGen, 'ns', 'b');
    const orphanTmp = `.${'a'.repeat(64)}-b-${'b'.repeat(64)}.999999999.0.tmp`;
    const staleBlob = `${'c'.repeat(64)}-b-${'d'.repeat(64)}`;
    await mkdir(oldGenDir, { recursive: true });
    await writeFile(join(oldGenDir, staleBlob), 'prior-process-gen-blob');
    await mkdir(legacyDir, { recursive: true });
    await writeFile(join(legacyDir, 'old-blob'), 'legacy-data');
    await writeFile(join(cacheDir, orphanTmp), 'tmp');
    await writeFile(join(cacheDir, staleBlob), 'prior-process-flat-blob');
    const siblingMarker = join(localDir, 'sibling-do-marker.txt');
    await writeFile(siblingMarker, 'keep-me');

    blobs = await startBlobsServer();
    barrier = await startBarrierServer();
    const configPath = join(workDir, 'config.capnp');
    await writeFile(join(workDir, 'worker.js'), MAIN_WORKER);
    await writeFile(
      configPath,
      `using Workerd = import "/workerd/workerd.capnp";

const config :Workerd.Config = (
  services = [
    ( name = "local",
      disk = (
        path = ${capnpString(localDir)},
        writable = true,
      )
    ),
    ( name = "blobs",
      external = (
        address = "127.0.0.1:${blobs.port}",
        http = (),
      )
    ),
    ( name = "barrier",
      external = (
        address = "127.0.0.1:${barrier.port}",
        http = (),
      )
    ),
    ( name = "kv",
      worker = (
        modules = [ ( name = "kv.js", bundled = "/workerd/kv.js" ) ],
        compatibilityDate = "2026-01-01",
        bindings = [
          ( name = "SHARD", durableObjectNamespace = "KVNamespace" ),
          ( name = "BLOBS", service = "blobs" ),
          ( name = "BLOB_CACHE", service = "local" ),
          ( name = "CLUSTERED", json = "true" ),
          ( name = "TEST_CLOCK", json = "true" ),
        ],
        durableObjectNamespaces = [
          ( className = "KVNamespace", uniqueKey = "kv-mt-cache-test", enableSql = true ),
        ],
        durableObjectStorage = ( localDisk = "local" ),
      )
    ),
    ( name = "main",
      worker = (
        modules = [ ( name = "worker.js", esModule = embed "worker.js" ) ],
        compatibilityDate = "2026-01-01",
        bindings = [
          ( name = "KV",
            kvNamespace = ( name = "kv", props = ( json = "{\\"namespace\\": \\"mt-kv\\"}" ) ) ),
          ( name = "KV_WORKER",
            service = ( name = "kv", props = ( json = "{\\"namespace\\": \\"mt-kv\\"}" ) ) ),
          ( name = "BARRIER", service = "barrier" ),
        ],
      )
    ),
  ],
  sockets = [
    ( name = "http", address = "127.0.0.1:0", http = (), service = "main" ),
  ],
);
`
    );

    const startServer = async () => {
      stopped = false;
      harness = new WorkerdServerHarness({
        workerdBinary: env.WORKERD_BINARY,
        workerdConfig: configPath,
        listenPortNames: ['http'],
        extraArgs: ['--multithreaded', '--loops=4', '--experimental'],
        inspector: false,
      });
      await harness.start();
      return harness.getListenPort('http');
    };

    const stopServerCleanly = async () => {
      stopped = true;
      const [code, signal] = await harness.stop();
      harness = null;
      if (platform !== 'win32') {
        assert.equal(
          code,
          0,
          `expected clean exit 0, got code=${code} signal=${signal}`
        );
        assert.equal(signal, null);
      }
    };

    let port = await startServer();

    // 1. Background startup cleanup removes stale generation dirs, legacy 16-hex dirs, and
    //    leftover flat files under `c/`, leaving sibling DO storage untouched.
    await waitFor(async () => {
      const names = await readdir(cacheDir);
      return names.length === 0;
    });
    assert.equal(await readFile(siblingMarker, 'utf8'), 'keep-me');

    // 2. Writing a >64 KiB value populates `c/<processId>/<dir>-b-<hex>` on disk.
    const big = Buffer.alloc(128 * 1024);
    for (let i = 0; i < big.length; i++) big[i] = (i * 31 + 7) & 0xff;
    const putRes = await httpRequest({
      port,
      method: 'PUT',
      path: '/kv/big',
      body: big,
    });
    assert.equal(putRes.status, 204);
    assert.equal(blobs.counts.puts, 1);
    assert.equal(blobs.counts.gets, 0);

    const genEntries1 = await readdir(cacheDir, { withFileTypes: true });
    assert.equal(genEntries1.length, 1);
    assert.ok(
      genEntries1[0].isDirectory(),
      'c/ must hold a processId generation directory'
    );
    const gen1 = genEntries1[0].name;
    assert.match(gen1, UUID_RE);

    const gen1Dir = join(cacheDir, gen1);
    const cacheEntries = await readdir(gen1Dir, { withFileTypes: true });
    assert.equal(cacheEntries.length, 1);
    assert.ok(cacheEntries[0].isFile(), 'cached blob must be a regular file');
    const cachedName = cacheEntries[0].name;
    assert.match(cachedName, BLOB_NAME_RE);

    // 3. Concurrent reads held at an arrival barrier across multiple worker threads hit the
    //    shared `c/<processId>/` cache with zero backend reads and without wiping `c/`.
    const warmReads = await Promise.all(
      Array.from({ length: 8 }, () =>
        httpRequest({
          port,
          method: 'GET',
          path: '/kv/big?barrier=warm%3Fcount%3D8',
        })
      )
    );
    const warmIsolates = new Set();
    for (const r of warmReads) {
      assert.equal(r.status, 200);
      assert.equal(Buffer.compare(r.body, big), 0);
      warmIsolates.add(r.headers['x-isolate-id']);
    }
    assert.ok(
      warmIsolates.size >= 2,
      `expected reads across >= 2 worker threads, saw ${warmIsolates.size}`
    );
    assert.equal(
      blobs.counts.gets,
      0,
      'all worker threads should hit the shared disk cache'
    );
    assert.deepEqual(await readdir(cacheDir), [gen1]);
    assert.deepEqual(await readdir(gen1Dir), [cachedName]);

    // 4. Deleting the cached file simulates cold cache; one miss repopulates `c/<processId>/` and
    //    subsequent concurrent reads across threads hit disk with zero additional backend reads.
    await unlink(join(gen1Dir, cachedName));
    const coldRes = await httpRequest({ port, method: 'GET', path: '/kv/big' });
    assert.equal(coldRes.status, 200);
    assert.equal(Buffer.compare(coldRes.body, big), 0);
    assert.equal(blobs.counts.gets, 1);
    assert.deepEqual(await readdir(gen1Dir), [cachedName]);

    const repopulatedReads = await Promise.all(
      Array.from({ length: 8 }, () =>
        httpRequest({
          port,
          method: 'GET',
          path: '/kv/big?barrier=repop%3Fcount%3D8',
        })
      )
    );
    const repopulatedIsolates = new Set();
    for (const r of repopulatedReads) {
      assert.equal(r.status, 200);
      assert.equal(Buffer.compare(r.body, big), 0);
      repopulatedIsolates.add(r.headers['x-isolate-id']);
    }
    assert.ok(
      repopulatedIsolates.size >= 2,
      `expected repopulated reads across >= 2 worker threads, saw ${repopulatedIsolates.size}`
    );
    assert.equal(
      blobs.counts.gets,
      1,
      'repopulated cache entry should serve all worker threads without extra backend GETs'
    );

    // A truncated (<=64 KiB) cached file on disk is treated as a cache miss and refetched.
    await writeFile(join(gen1Dir, cachedName), Buffer.alloc(0));
    const truncatedRes = await httpRequest({
      port,
      method: 'GET',
      path: '/kv/big',
    });
    assert.equal(truncatedRes.status, 200);
    assert.equal(Buffer.compare(truncatedRes.body, big), 0);
    assert.equal(blobs.counts.gets, 2);

    // 5. Restart with corrupted >64 KiB files in both the prior generation `c/<gen1>/<cachedName>`
    //    and flat `c/<cachedName>`: the restarted process uses a fresh `bundled.processId`
    //    generation so the very first GET misses the stale cache and serves the genuine value from
    //    `BLOBS`, while the background sweeper removes the stale entries and keeps the new
    //    generation intact.
    await stopServerCleanly();
    await writeFile(join(gen1Dir, cachedName), Buffer.alloc(128 * 1024, 0xee));
    await writeFile(join(cacheDir, cachedName), Buffer.alloc(128 * 1024, 0xdd));
    port = await startServer();

    const firstAfterRestart = await httpRequest({
      port,
      method: 'GET',
      path: '/kv/big',
    });
    assert.equal(firstAfterRestart.status, 200);
    assert.equal(Buffer.compare(firstAfterRestart.body, big), 0);
    assert.equal(
      blobs.counts.gets,
      3,
      'first GET after restart must miss prior-process generation'
    );

    let gen2 = null;
    await waitFor(async () => {
      const names = await readdir(cacheDir);
      if (names.length === 1 && names[0] !== gen1 && UUID_RE.test(names[0])) {
        gen2 = names[0];
        return true;
      }
      return false;
    });
    const gen2Dir = join(cacheDir, gen2);
    assert.deepEqual(await readdir(gen2Dir), [cachedName]);

    // 6. Deleting the key + `/gc` sweeps the cached blob from `c/<gen2>/` and keeps siblings
    //    intact.
    const delRes = await httpRequest({
      port,
      method: 'DELETE',
      path: '/kv/big',
    });
    assert.equal(delRes.status, 204);
    const gcRes = await httpRequest({ port, method: 'POST', path: '/gc' });
    assert.equal(gcRes.status, 200);
    assert.equal(blobs.counts.deletes, 1);
    assert.deepEqual(await readdir(gen2Dir), []);
    assert.equal(await readFile(siblingMarker, 'utf8'), 'keep-me');

    const goneRes = await httpRequest({ port, method: 'GET', path: '/kv/big' });
    assert.equal(goneRes.status, 404);

    // 7. On Unix (non-root), restarting with a read-only `c/` containing an unremovable corrupted
    //    prior generation still starts cleanly, serves genuine values directly from `BLOBS`, and
    //    shuts down cleanly.
    if (platform !== 'win32' && process.getuid?.() !== 0) {
      const putRoRes = await httpRequest({
        port,
        method: 'PUT',
        path: '/kv/ro-big',
        body: big,
      });
      assert.equal(putRoRes.status, 204);
      const roEntries = await readdir(gen2Dir);
      assert.equal(roEntries.length, 1);
      const roCachedName = roEntries[0];

      await stopServerCleanly();
      await writeFile(
        join(gen2Dir, roCachedName),
        Buffer.alloc(128 * 1024, 0xcc)
      );
      await chmod(gen2Dir, 0o555);
      chmodPaths.push(gen2Dir);
      await chmod(cacheDir, 0o555);
      chmodPaths.push(cacheDir);

      port = await startServer();
      const getsBeforeRo = blobs.counts.gets;
      const roGetRes = await httpRequest({
        port,
        method: 'GET',
        path: '/kv/ro-big',
      });
      assert.equal(roGetRes.status, 200);
      assert.equal(Buffer.compare(roGetRes.body, big), 0);
      assert.equal(
        blobs.counts.gets,
        getsBeforeRo + 1,
        'read-only cache must fall back to BLOBS without serving stale generation'
      );
    }

    // 8. Shutdown exits cleanly under `KJ_CLEAN_SHUTDOWN=1`.
    await stopServerCleanly();
  } finally {
    if (barrier !== null) await barrier.close();
    if (harness !== null && !stopped) {
      await harness.stop().catch(() => {});
    }
    if (blobs !== null) await blobs.close();
    for (const p of chmodPaths.reverse()) {
      await chmod(p, 0o755).catch(() => {});
    }
    await rm(workDir, { recursive: true, force: true });
  }
});
