// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// End-to-end test for `workerd serve --multithreaded` combined with cluster mode.
// Runs two multithreaded cluster nodes backed by a fake S3 bucket and verifies:
//   1. Stateless worker threads replicate and scale concurrently on each node.
//   2. Durable Objects shard across multiple threads on each node, preserve single-writer SQLite
//      state across cross-node forwarding, preserve empty names (`idFromName("")`) distinctly
//      from unnamed IDs over cluster peer RPC, and support cross-DO / self calls.
//   3. Broken DO isolation: a held stub to a remote DO keeps failing after abort, while a fresh
//      stub re-instantiates the DO cleanly with persisted state.
//   4. Clustered Cache API (proxied from worker threads through the coordinator) shares entries
//      across nodes.
//   5. Clustered bucket service (R2 on stateless threads via SharedCluster) shares objects across
//      nodes.
//   6. Durable Object alarms fire once on the owning leader (forwarded through the coordinator's
//      alarm hub and cluster alarm index).
//   7. Graceful SIGTERM drain hands off DOs from the stopping node to the surviving node without
//      losing state and exits cleanly.

import assert from 'node:assert/strict';
import { spawn } from 'node:child_process';
import http from 'node:http';
import { mkdir, mkdtemp, rm, writeFile } from 'node:fs/promises';
import { tmpdir } from 'node:os';
import { join } from 'node:path';
import { env, platform } from 'node:process';
import { test } from 'node:test';

import { FakeS3Server } from '../cluster/fake-s3.mjs';

assert.ok(env.WORKERD_BINARY, 'WORKERD_BINARY must be set');

const CONTROL_FD = 3;

const WORKER_JS = `
import { DurableObject } from "cloudflare:workers";

let isolateId = null;
function getIsolateId() {
  if (isolateId === null) {
    isolateId = crypto.randomUUID();
  }
  return isolateId;
}

export class Counter extends DurableObject {
  constructor(ctx, env) {
    super(ctx, env);
    this.instanceId = crypto.randomUUID();
    this.held = new Map();
    ctx.storage.sql.exec(
      "CREATE TABLE IF NOT EXISTS kv (k TEXT PRIMARY KEY, v INTEGER)"
    );
    ctx.storage.sql.exec(
      "CREATE TABLE IF NOT EXISTS meta (k TEXT PRIMARY KEY, v TEXT)"
    );
  }

  async increment() {
    const rows = this.ctx.storage.sql
      .exec("SELECT v FROM kv WHERE k = 'n'")
      .toArray();
    const next = (rows.length > 0 ? rows[0].v : 0) + 1;
    this.ctx.storage.sql.exec(
      "INSERT OR REPLACE INTO kv (k, v) VALUES ('n', ?)",
      next
    );
    return {
      id: this.ctx.id.toString(),
      nodeId: this.env.NODE_ID,
      isolateId: getIsolateId(),
      instanceId: this.instanceId,
      hasName: this.ctx.id.name !== undefined,
      idName: this.ctx.id.name ?? null,
      count: next,
    };
  }

  async get() {
    const rows = this.ctx.storage.sql
      .exec("SELECT v FROM kv WHERE k = 'n'")
      .toArray();
    return {
      id: this.ctx.id.toString(),
      nodeId: this.env.NODE_ID,
      isolateId: getIsolateId(),
      instanceId: this.instanceId,
      hasName: this.ctx.id.name !== undefined,
      idName: this.ctx.id.name ?? null,
      count: rows.length > 0 ? rows[0].v : 0,
    };
  }

  async holdStub(targetName) {
    const stub = this.env.COUNTER.get(this.env.COUNTER.idFromName(targetName));
    this.held.set(targetName, stub);
    return await stub.get();
  }

  async callHeld(targetName) {
    const stub = this.held.get(targetName);
    return await stub.get();
  }

  async callOther(otherName) {
    const other = this.env.COUNTER.get(this.env.COUNTER.idFromName(otherName));
    return {
      callerNodeId: this.env.NODE_ID,
      callerIsolateId: getIsolateId(),
      other: await other.increment(),
    };
  }

  async triggerAbort() {
    this.ctx.abort("broken on purpose");
  }

  async scheduleAlarm(callbackUrl) {
    this.ctx.storage.sql.exec(
      "INSERT OR REPLACE INTO meta (k, v) VALUES ('cb', ?)",
      callbackUrl
    );
    await this.ctx.storage.setAlarm(Date.now() + 25);
    return { nodeId: this.env.NODE_ID, isolateId: getIsolateId() };
  }

  async alarm() {
    const rows = this.ctx.storage.sql
      .exec("SELECT v FROM meta WHERE k = 'cb'")
      .toArray();
    const callbackUrl = rows[0].v;
    await fetch(callbackUrl, {
      method: "POST",
      body: JSON.stringify({
        nodeId: this.env.NODE_ID,
        isolateId: getIsolateId(),
        idName: this.ctx.id.name,
      }),
    });
  }
}

export class CounterB extends Counter {}

export default {
  async fetch(request, env) {
    const url = new URL(request.url);
    try {
      if (url.pathname === "/isolate") {
        const barrier = url.searchParams.get("barrier");
        if (barrier) {
          const res = await fetch(barrier);
          await res.text();
        }
        return Response.json({
          nodeId: env.NODE_ID,
          isolateId: getIsolateId(),
        });
      }

      if (url.pathname === "/cache") {
        const key = url.searchParams.get("key");
        const cacheReq = new Request("https://cache.test/" + key);
        if (request.method === "PUT") {
          const body = await request.text();
          await caches.default.put(
            cacheReq,
            new Response(body, {
              headers: { "cache-control": "max-age=60" },
            })
          );
          return Response.json({ stored: true, nodeId: env.NODE_ID });
        }
        const hit = await caches.default.match(cacheReq);
        return Response.json({
          hit: hit !== undefined,
          value: hit ? await hit.text() : null,
          nodeId: env.NODE_ID,
        });
      }

      if (url.pathname === "/r2") {
        const key = url.searchParams.get("key");
        if (request.method === "PUT") {
          await env.R2.put(key, await request.text());
          return Response.json({ stored: true, nodeId: env.NODE_ID });
        }
        const obj = await env.R2.get(key);
        return Response.json({
          value: obj ? await obj.text() : null,
          nodeId: env.NODE_ID,
        });
      }

      const ns = url.searchParams.get("ns") === "b" ? env.COUNTER_B : env.COUNTER;
      let doId;
      if (url.searchParams.has("unique")) {
        doId = ns.newUniqueId();
      } else if (url.searchParams.has("id")) {
        doId = ns.idFromString(url.searchParams.get("id"));
      } else {
        const name = url.searchParams.get("name") ?? "default";
        doId = ns.idFromName(name);
      }
      const stub = ns.get(doId);
      if (url.pathname === "/inc") {
        return Response.json(await stub.increment());
      }
      if (url.pathname === "/get") {
        return Response.json(await stub.get());
      }
      if (url.pathname === "/hold-stub") {
        return Response.json(await stub.holdStub(url.searchParams.get("target")));
      }
      if (url.pathname === "/call-held") {
        return Response.json(await stub.callHeld(url.searchParams.get("target")));
      }
      if (url.pathname === "/call-other") {
        return Response.json(
          await stub.callOther(url.searchParams.get("other"))
        );
      }
      if (url.pathname === "/break") {
        await stub.triggerAbort();
        return Response.json({ aborted: true });
      }
      if (url.pathname === "/alarm") {
        return Response.json(
          await stub.scheduleAlarm(url.searchParams.get("cb"))
        );
      }
      return new Response("not found", { status: 404 });
    } catch (err) {
      return Response.json(
        { error: String(err), retryable: err?.retryable === true },
        { status: 500 }
      );
    }
  },
};
`;

function makeConfig() {
  return `using Workerd = import "/workerd/workerd.capnp";

const config :Workerd.Config = (
  services = [
    ( name = "internet",
      network = (
        allow = ["public", "private"],
      )
    ),
    ( name = "local",
      disk = (
        writable = true,
        allowDotfiles = true,
      )
    ),
    ( name = "main",
      worker = (
        modules = [
          ( name = "worker.js", esModule = embed "worker.js" ),
        ],
        compatibilityDate = "2026-01-01",
        cacheApiOutbound = "cache",
        durableObjectNamespaces = [
          ( className = "Counter", uniqueKey = "mt-cluster-counter", enableSql = true ),
          ( className = "CounterB", uniqueKey = "mt-cluster-counter-b", enableSql = true ),
        ],
        durableObjectStorage = ( localDisk = "local" ),
        bindings = [
          ( name = "COUNTER", durableObjectNamespace = "Counter" ),
          ( name = "COUNTER_B", durableObjectNamespace = "CounterB" ),
          ( name = "NODE_ID", fromEnvironment = "NODE_ID" ),
          ( name = "R2", r2Bucket = ( name = "r2", props = ( json = "{\\"bucket\\": \\"mt-r2\\"}" ) ) ),
        ],
      )
    ),
    ( name = "cache", cache = () ),
    ( name = "r2",
      worker = (
        modules = [ ( name = "r2.js", bundled = "/workerd/r2.js" ) ],
        compatibilityDate = "2026-01-01",
        bindings = [
          ( name = "BLOBS", service = "r2-blobs" ),
        ],
      )
    ),
    ( name = "r2-blobs", bucket = ( path = "r2" ) ),
  ],
  sockets = [
    ( name = "http",
      address = "127.0.0.1:0",
      http = (),
      service = "main" ),
  ],
  cluster = (
    bucket = "s3://wdtest/cluster",
    bucketOptions = [
      "aws_region=us-east-1",
      "aws_access_key_id=wdtest",
      "aws_secret_access_key=wdtest-secret",
    ],
    address = "127.0.0.1:0",
    key = "test-cluster-shared-secret-of-32-bytes",
    stopTimeoutMs = 10000,
    unsafeTimeDivisor = 4,
  ),
);
`;
}

// Helper HTTP server for stateless concurrency barriers and alarm callbacks.
function startHelperServer() {
  let alarmResolve = null;
  const alarmBodies = [];
  const barrierWaiters = [];
  let barrierTarget = 0;

  const server = http.createServer((req, res) => {
    const url = new URL(req.url, 'http://127.0.0.1');
    if (url.pathname === '/barrier') {
      barrierWaiters.push(res);
      if (barrierWaiters.length >= barrierTarget) {
        for (const r of barrierWaiters.splice(0)) {
          r.writeHead(200);
          r.end('go');
        }
      }
      return;
    }
    if (url.pathname === '/alarm') {
      let body = '';
      req.on('data', (chunk) => {
        body += chunk;
      });
      req.on('end', () => {
        alarmBodies.push(JSON.parse(body));
        res.writeHead(200);
        res.end('ok');
        if (alarmResolve) {
          const resolve = alarmResolve;
          alarmResolve = null;
          resolve(alarmBodies[alarmBodies.length - 1]);
        }
      });
      return;
    }
    res.writeHead(404);
    res.end();
  });

  return new Promise((resolve) => {
    server.listen(0, '127.0.0.1', () => {
      const { port } = server.address();
      resolve({
        baseUrl: `http://127.0.0.1:${port}`,
        setBarrier(count) {
          barrierTarget = count;
        },
        waitForAlarm(timeoutMs = 15_000) {
          if (alarmBodies.length > 0) {
            return Promise.resolve(alarmBodies[alarmBodies.length - 1]);
          }
          return new Promise((res, rej) => {
            const timer = setTimeout(() => {
              if (alarmResolve === onAlarm) {
                alarmResolve = null;
              }
              rej(
                new Error(`timed out after ${timeoutMs}ms waiting for alarm`)
              );
            }, timeoutMs);
            const onAlarm = (body) => {
              clearTimeout(timer);
              res(body);
            };
            alarmResolve = onAlarm;
          });
        },
        alarmCount() {
          return alarmBodies.length;
        },
        close() {
          return new Promise((res) => server.close(res));
        },
      });
    });
  });
}

async function startClusterNode({
  configPath,
  localPath,
  cachePath,
  s3Port,
  nodeId,
}) {
  const args = [
    'serve',
    configPath,
    '--multithreaded',
    '--experimental',
    '--verbose',
    `--control-fd=${CONTROL_FD}`,
    '--socket-addr=http=127.0.0.1:0',
    `--directory-path=local=${localPath}`,
    `--directory-path=cache=${cachePath}`,
  ];
  const child = spawn(env.WORKERD_BINARY, args, {
    stdio: ['ignore', 'pipe', 'pipe', 'pipe'],
    env: {
      ...env,
      KJ_CLEAN_SHUTDOWN: '1',
      NODE_ID: nodeId,
      AWS_ENDPOINT_URL: `http://127.0.0.1:${s3Port}`,
    },
  });
  let stderr = '';
  child.stderr.on('data', (chunk) => {
    const text = chunk.toString('utf8');
    stderr += text;
    process.stderr.write(`[${nodeId}] ${text}`);
  });
  child.stdout.on('data', (chunk) => {
    process.stdout.write(`[${nodeId}] ${chunk.toString('utf8')}`);
  });

  const exited = new Promise((resolve) => {
    child.once('exit', (code, signal) => resolve({ code, signal }));
  });

  let httpPort = null;
  let clusterPort = null;
  await new Promise((resolve, reject) => {
    let buffer = '';
    const onData = (data) => {
      buffer += data.toString('utf8');
      let nl;
      while ((nl = buffer.indexOf('\n')) !== -1) {
        const line = buffer.slice(0, nl).trim();
        buffer = buffer.slice(nl + 1);
        if (!line) continue;
        const parsed = JSON.parse(line);
        if (parsed.event === 'listen-cluster') {
          clusterPort = parsed.port;
        }
        if (parsed.event === 'listen' && parsed.socket === 'http') {
          httpPort = parsed.port;
          child.stdio[CONTROL_FD].off('data', onData);
          resolve();
          return;
        }
      }
    };
    child.stdio[CONTROL_FD].on('data', onData);
    child.once('error', reject);
    child.once('exit', (code, signal) => {
      if (httpPort === null) {
        reject(
          new Error(
            `${nodeId} exited before listening (code=${code}, signal=${signal}):\n${stderr}`
          )
        );
      }
    });
  });

  assert.ok(clusterPort !== null, `${nodeId} did not report listen-cluster`);

  let stopped = false;
  return {
    nodeId,
    httpPort,
    clusterPort,
    async stop(signal = 'SIGTERM') {
      if (stopped) return await exited;
      stopped = true;
      child.kill(signal);
      return await exited;
    },
  };
}

async function fetchJson(port, path, init = {}) {
  const res = await fetch(`http://127.0.0.1:${port}${path}`, init);
  const body = await res.json();
  return { status: res.status, body };
}

test('workerd serve --multithreaded works in cluster mode across nodes', async () => {
  const dir = await mkdtemp(join(tmpdir(), 'workerd-mt-cluster-'));
  const disk0 = join(dir, 'node0');
  const disk1 = join(dir, 'node1');
  const cache0 = join(dir, 'cache0');
  const cache1 = join(dir, 'cache1');
  await mkdir(disk0);
  await mkdir(disk1);
  await mkdir(cache0);
  await mkdir(cache1);
  await writeFile(join(dir, 'worker.js'), WORKER_JS);
  const configPath = join(dir, 'config.capnp');
  await writeFile(configPath, makeConfig());

  const s3 = new FakeS3Server({ dialect: 's3' });
  await s3.listen();
  const helper = await startHelperServer();

  let node0 = null;
  let node1 = null;
  try {
    node0 = await startClusterNode({
      configPath,
      localPath: disk0,
      cachePath: cache0,
      s3Port: s3.port,
      nodeId: 'node0',
    });
    node1 = await startClusterNode({
      configPath,
      localPath: disk1,
      cachePath: cache1,
      s3Port: s3.port,
      nodeId: 'node1',
    });

    // 1. Stateless pool scales concurrently across multiple isolates in cluster mode.
    helper.setBarrier(4);
    const statelessResults = await Promise.all(
      Array.from({ length: 4 }, () =>
        fetchJson(
          node0.httpPort,
          `/isolate?barrier=${encodeURIComponent(helper.baseUrl + '/barrier')}`
        )
      )
    );
    for (const r of statelessResults) {
      assert.equal(r.status, 200, JSON.stringify(r.body));
      assert.ok(r.body.isolateId, JSON.stringify(r.body));
    }
    const statelessIsolates = new Set(
      statelessResults.map((r) => r.body.isolateId)
    );
    assert.ok(
      statelessIsolates.size >= 2,
      `expected >= 2 stateless isolates on node0, got ${statelessIsolates.size}`
    );

    // 2. Durable Objects shard across multiple threads on node0 and forward transparently
    //    from node1 with consistent SQLite counts.
    const shardIsolates = new Set();
    const names = Array.from({ length: 8 }, (_, i) => `do-${i}`);
    for (const name of names) {
      const r0 = await fetchJson(node0.httpPort, `/inc?name=${name}`);
      assert.equal(r0.status, 200, JSON.stringify(r0.body));
      assert.equal(r0.body.nodeId, 'node0');
      assert.equal(r0.body.count, 1);
      shardIsolates.add(r0.body.isolateId);
    }
    assert.ok(
      shardIsolates.size >= 2,
      `expected DOs on node0 to shard across >= 2 isolates, got ${shardIsolates.size}`
    );

    // Cross-node forwarding to node0's leader preserves SQLite state.
    const fwd = await fetchJson(node1.httpPort, '/inc?name=do-0');
    assert.equal(fwd.status, 200, JSON.stringify(fwd.body));
    assert.equal(fwd.body.nodeId, 'node0');
    assert.equal(fwd.body.count, 2);

    // Create a DO led by node1, then call it from a DO led by node0.
    const n1Do = await fetchJson(node1.httpPort, '/inc?name=peer-do');
    assert.equal(n1Do.status, 200, JSON.stringify(n1Do.body));
    assert.equal(n1Do.body.nodeId, 'node1');
    assert.equal(n1Do.body.count, 1);

    const cross = await fetchJson(
      node0.httpPort,
      '/call-other?name=do-0&other=peer-do'
    );
    assert.equal(cross.status, 200, JSON.stringify(cross.body));
    assert.equal(cross.body.callerNodeId, 'node0');
    assert.equal(cross.body.other.nodeId, 'node1');
    assert.equal(cross.body.other.count, 2);

    // 2b. Empty DO name (`idFromName("")`) over cluster peer RPC: verify in both directions
    //     (node0-led accessed from node1, and node1-led accessed from node0 via COUNTER_B) that
    //     evicting the DO on its leader and waking it via peer RPC preserves `ctx.id.name === ""`
    //     and routes to the same instance, distinct from unnamed IDs (`newUniqueId()`/`idFromString`).
    const emptyOn0 = await fetchJson(node0.httpPort, '/inc?name=');
    assert.equal(emptyOn0.status, 200, JSON.stringify(emptyOn0.body));
    assert.equal(emptyOn0.body.nodeId, 'node0');
    assert.equal(emptyOn0.body.hasName, true);
    assert.equal(emptyOn0.body.idName, '');
    assert.equal(emptyOn0.body.count, 1);

    const breakEmpty0 = await fetchJson(node0.httpPort, '/break?name=');
    assert.equal(breakEmpty0.status, 500, JSON.stringify(breakEmpty0.body));

    const emptyFrom1 = await fetchJson(node1.httpPort, '/inc?name=');
    assert.equal(emptyFrom1.status, 200, JSON.stringify(emptyFrom1.body));
    assert.equal(emptyFrom1.body.nodeId, 'node0');
    assert.equal(emptyFrom1.body.id, emptyOn0.body.id);
    assert.equal(emptyFrom1.body.isolateId, emptyOn0.body.isolateId);
    assert.notEqual(emptyFrom1.body.instanceId, emptyOn0.body.instanceId);
    assert.equal(emptyFrom1.body.hasName, true);
    assert.equal(emptyFrom1.body.idName, '');
    assert.equal(emptyFrom1.body.count, 2);

    // Waking the same `idFromName("")` hex ID via `idFromString` over peer RPC must remain unnamed.
    const breakEmpty0Again = await fetchJson(node0.httpPort, '/break?name=');
    assert.equal(
      breakEmpty0Again.status,
      500,
      JSON.stringify(breakEmpty0Again.body)
    );

    const emptyByIdFrom1 = await fetchJson(
      node1.httpPort,
      `/inc?id=${emptyOn0.body.id}`
    );
    assert.equal(
      emptyByIdFrom1.status,
      200,
      JSON.stringify(emptyByIdFrom1.body)
    );
    assert.equal(emptyByIdFrom1.body.nodeId, 'node0');
    assert.equal(emptyByIdFrom1.body.id, emptyOn0.body.id);
    assert.equal(emptyByIdFrom1.body.isolateId, emptyOn0.body.isolateId);
    assert.notEqual(emptyByIdFrom1.body.instanceId, emptyFrom1.body.instanceId);
    assert.equal(emptyByIdFrom1.body.hasName, false);
    assert.equal(emptyByIdFrom1.body.idName, null);
    assert.equal(emptyByIdFrom1.body.count, 3);

    const emptyOn1 = await fetchJson(node1.httpPort, '/inc?ns=b&name=');
    assert.equal(emptyOn1.status, 200, JSON.stringify(emptyOn1.body));
    assert.equal(emptyOn1.body.nodeId, 'node1');
    assert.equal(emptyOn1.body.hasName, true);
    assert.equal(emptyOn1.body.idName, '');
    assert.equal(emptyOn1.body.count, 1);

    const breakEmpty1 = await fetchJson(node1.httpPort, '/break?ns=b&name=');
    assert.equal(breakEmpty1.status, 500, JSON.stringify(breakEmpty1.body));

    const emptyFrom0 = await fetchJson(node0.httpPort, '/inc?ns=b&name=');
    assert.equal(emptyFrom0.status, 200, JSON.stringify(emptyFrom0.body));
    assert.equal(emptyFrom0.body.nodeId, 'node1');
    assert.equal(emptyFrom0.body.id, emptyOn1.body.id);
    assert.equal(emptyFrom0.body.isolateId, emptyOn1.body.isolateId);
    assert.notEqual(emptyFrom0.body.instanceId, emptyOn1.body.instanceId);
    assert.equal(emptyFrom0.body.hasName, true);
    assert.equal(emptyFrom0.body.idName, '');
    assert.equal(emptyFrom0.body.count, 2);

    const unnamedOn0 = await fetchJson(node0.httpPort, '/inc?unique=1');
    assert.equal(unnamedOn0.status, 200, JSON.stringify(unnamedOn0.body));
    assert.equal(unnamedOn0.body.nodeId, 'node0');
    assert.equal(unnamedOn0.body.hasName, false);
    assert.equal(unnamedOn0.body.idName, null);
    assert.notEqual(unnamedOn0.body.id, emptyOn0.body.id);
    assert.equal(unnamedOn0.body.count, 1);

    const breakUnnamed0 = await fetchJson(
      node0.httpPort,
      `/break?id=${unnamedOn0.body.id}`
    );
    assert.equal(breakUnnamed0.status, 500, JSON.stringify(breakUnnamed0.body));

    const unnamedFrom1 = await fetchJson(
      node1.httpPort,
      `/inc?id=${unnamedOn0.body.id}`
    );
    assert.equal(unnamedFrom1.status, 200, JSON.stringify(unnamedFrom1.body));
    assert.equal(unnamedFrom1.body.nodeId, 'node0');
    assert.equal(unnamedFrom1.body.id, unnamedOn0.body.id);
    assert.equal(unnamedFrom1.body.isolateId, unnamedOn0.body.isolateId);
    assert.notEqual(unnamedFrom1.body.instanceId, unnamedOn0.body.instanceId);
    assert.equal(unnamedFrom1.body.hasName, false);
    assert.equal(unnamedFrom1.body.idName, null);
    assert.equal(unnamedFrom1.body.count, 2);

    // 3. Broken DO isolation: held stub stays broken after abort, fresh stub recovers.
    const held = await fetchJson(
      node1.httpPort,
      '/hold-stub?name=holder&target=do-1'
    );
    assert.equal(held.status, 200, JSON.stringify(held.body));
    assert.equal(held.body.nodeId, 'node0');
    assert.equal(held.body.count, 1);

    const broken = await fetchJson(node0.httpPort, '/break?name=do-1');
    assert.equal(broken.status, 500, JSON.stringify(broken.body));

    const heldAfter = await fetchJson(
      node1.httpPort,
      '/call-held?name=holder&target=do-1'
    );
    assert.equal(heldAfter.status, 500, JSON.stringify(heldAfter.body));

    const freshAfter = await fetchJson(node1.httpPort, '/inc?name=do-1');
    assert.equal(freshAfter.status, 200, JSON.stringify(freshAfter.body));
    assert.equal(freshAfter.body.count, 2);

    // 4. Clustered Cache API (proxied from worker threads to coordinator) shares entries
    //    once both nodes have passed the cluster cache join window.
    const cacheDeadline = Date.now() + 20_000;
    let cacheSeen = false;
    while (Date.now() < cacheDeadline) {
      const cachePut = await fetchJson(node0.httpPort, '/cache?key=hello', {
        method: 'PUT',
        body: 'cached-across-nodes',
      });
      assert.equal(cachePut.status, 200, JSON.stringify(cachePut.body));
      const cacheGet = await fetchJson(node1.httpPort, '/cache?key=hello');
      assert.equal(cacheGet.status, 200, JSON.stringify(cacheGet.body));
      if (cacheGet.body.hit && cacheGet.body.value === 'cached-across-nodes') {
        cacheSeen = true;
        break;
      }
      await new Promise((r) => setTimeout(r, 200));
    }
    assert.ok(cacheSeen, 'node1 never saw node0 clustered cache entry');

    // 5. Clustered bucket service (R2 on stateless threads via SharedCluster) shares objects.
    const r2Put = await fetchJson(node0.httpPort, '/r2?key=obj1', {
      method: 'PUT',
      body: 'r2-payload-across-nodes',
    });
    assert.equal(r2Put.status, 200, JSON.stringify(r2Put.body));
    const r2Get = await fetchJson(node1.httpPort, '/r2?key=obj1');
    assert.equal(r2Get.status, 200, JSON.stringify(r2Get.body));
    assert.equal(r2Get.body.value, 'r2-payload-across-nodes');

    // 6. DO alarm fires once on its owning leader through AlarmHub + cluster alarm index.
    const alarmReq = await fetchJson(
      node0.httpPort,
      `/alarm?name=do-2&cb=${encodeURIComponent(helper.baseUrl + '/alarm')}`
    );
    assert.equal(alarmReq.status, 200, JSON.stringify(alarmReq.body));
    const alarmFired = await helper.waitForAlarm();
    assert.equal(alarmFired.nodeId, 'node0');
    assert.equal(alarmFired.idName, 'do-2');
    assert.equal(helper.alarmCount(), 1);

    // 7. Graceful SIGTERM drain hands off node0's DOs to node1 with preserved SQLite state.
    if (platform !== 'win32') {
      const exit0 = await node0.stop('SIGTERM');
      assert.deepEqual(exit0, { code: 0, signal: null });

      // Unlike stub.fetch(), a JS RPC call is not retried automatically in workerd serve.
      // If node1's peer listing has not yet observed node0's deregistration, the first call
      // hits the stale cached route to node0, forgets it, and fails as retryable; the next
      // call claims do-0 on node1 (matching cluster-test.mjs).
      let afterDrain = await fetchJson(node1.httpPort, '/inc?name=do-0');
      if (afterDrain.status === 500) {
        assert.equal(
          afterDrain.body.retryable,
          true,
          JSON.stringify(afterDrain.body)
        );
        afterDrain = await fetchJson(node1.httpPort, '/inc?name=do-0');
      }
      assert.equal(afterDrain.status, 200, JSON.stringify(afterDrain.body));
      assert.equal(afterDrain.body.nodeId, 'node1');
      assert.equal(afterDrain.body.count, 3);

      const exit1 = await node1.stop('SIGTERM');
      assert.deepEqual(exit1, { code: 0, signal: null });
    }
    // Re-check after the drain/stop cycle to catch any delayed duplicate alarm delivery.
    assert.equal(helper.alarmCount(), 1);
  } finally {
    await node0?.stop('SIGTERM').catch(() => {});
    await node1?.stop('SIGTERM').catch(() => {});
    await helper.close();
    await s3.close();
    await rm(dir, { recursive: true, force: true });
  }
});
