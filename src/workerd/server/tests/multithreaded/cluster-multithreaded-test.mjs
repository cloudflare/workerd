// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// End-to-end test for `workerd serve --multithreaded` combined with cluster mode.
// Runs two multithreaded cluster nodes backed by a fake S3 bucket and verifies:
//   1. Stateless worker threads replicate and scale concurrently on each node.
//   2. Durable Objects shard across multiple threads on each node, preserve single-writer SQLite
//      state across cross-node forwarding, preserve empty names (`idFromName("")`) distinctly
//      from unnamed IDs over cluster peer RPC, and support cross-DO / self calls.
//   3. Broken DO isolation: a held stub to a remote DO keeps failing after abort (including under
//      concurrent calls racing an abort on a freshly created stub), while a fresh stub
//      re-instantiates the DO cleanly with persisted state.
//   4. Dormant leadership preservation: evicted DOs on distinct worker threads resume epoch 1 in
//      place without creating epoch-2 session snapshots.
//   5. Clustered Cache API (proxied from worker threads through the coordinator) shares entries
//      across nodes.
//   6. Clustered bucket service (R2 on stateless threads via SharedCluster) shares objects across
//      nodes.
//   7. Durable Object alarms fire once on the owning leader (forwarded through the coordinator's
//      alarm hub and cluster alarm index).
//   8. Graceful SIGTERM drain hands off DOs from the stopping node to the surviving node without
//      losing state and exits cleanly.

import assert from 'node:assert/strict';
import { execFile, spawn } from 'node:child_process';
import { createHash } from 'node:crypto';
import http from 'node:http';
import { mkdir, mkdtemp, readdir, rm, writeFile } from 'node:fs/promises';
import { tmpdir } from 'node:os';
import { join } from 'node:path';
import { env, platform } from 'node:process';
import { test } from 'node:test';
import { promisify } from 'node:util';

import { FakeS3Server } from '../cluster/fake-s3.mjs';

assert.ok(env.WORKERD_BINARY, 'WORKERD_BINARY must be set');

const CONTROL_FD = 3;
const COUNTER_UNIQUE_KEY = 'mt-cluster-counter';

function objectPrefix(id, uniqueKey = COUNTER_UNIQUE_KEY) {
  const hash = createHash('sha256');
  for (const part of ['workerd cluster namespace v1', '', uniqueKey]) {
    const length = Buffer.alloc(8);
    length.writeBigUInt64BE(BigInt(Buffer.byteLength(part)));
    hash.update(length).update(part);
  }
  return `do/${hash.digest().subarray(0, 16).toString('base64url')}/${id}`;
}

async function s3GetText(s3Port, key) {
  const res = await fetch(
    `http://127.0.0.1:${s3Port}/wdtest/cluster/v1/${key}`
  );
  if (res.status === 404) return null;
  const text = await res.text();
  assert.equal(
    res.status,
    200,
    `s3GetText(${key}) returned HTTP ${res.status}: ${text}`
  );
  return text;
}

async function s3ListKeys(s3Port, prefix) {
  const query = new URLSearchParams({
    'list-type': '2',
    prefix: `cluster/v1/${prefix}`,
  });
  const res = await fetch(`http://127.0.0.1:${s3Port}/wdtest/?${query}`);
  const xml = await res.text();
  assert.equal(
    res.status,
    200,
    `s3ListKeys(${prefix}) returned HTTP ${res.status}: ${xml}`
  );
  return [...xml.matchAll(/<Key>([^<]*)<\/Key>/g)].map((m) =>
    m[1].slice('cluster/v1/'.length)
  );
}

const WORKER_JS = `
import { DurableObject } from "cloudflare:workers";
import unsafe from "workerd:unsafe";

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

  memoryCount = 0;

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
      memoryCount: ++this.memoryCount,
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

  async concurrentAbortRace(targetName) {
    const stub = this.env.COUNTER.get(this.env.COUNTER.idFromName(targetName));
    this.held.set(targetName, stub);
    // Fire concurrent calls on one freshly created stub while it is still
    // unbound/dialing, with one call triggering ctx.abort() on the remote DO.
    const [firstGet, abortRes, secondGet, thirdGet] = await Promise.allSettled([
      stub.get(),
      stub.triggerAbort(),
      stub.get(),
      stub.get(),
    ]);
    let afterAbortError = null;
    try {
      await stub.get();
    } catch (err) {
      afterAbortError = String(err);
    }
    return {
      callerNodeId: this.env.NODE_ID,
      callerIsolateId: getIsolateId(),
      abortStatus: abortRes.status,
      concurrentStatuses: [firstGet.status, secondGet.status, thirdGet.status],
      afterAbortError,
    };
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
export class PinnedCounter extends Counter {}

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

      const nsParam = url.searchParams.get("ns");
      const ns =
        nsParam === "b"
          ? env.COUNTER_B
          : nsParam === "pinned"
            ? env.PINNED
            : env.COUNTER;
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
      if (url.pathname === "/evict") {
        const opts = url.searchParams.has("close")
          ? { webSockets: "close" }
          : undefined;
        await unsafe.evict(stub, opts);
        return Response.json({ evicted: true });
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
      if (url.pathname === "/concurrent-abort-race") {
        return Response.json(
          await stub.concurrentAbortRace(url.searchParams.get("target"))
        );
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
  return nodeConfig(`
    ( name = "main",
      worker = (
        modules = [
          ( name = "worker.js", esModule = embed "worker.js" ),
        ],
        compatibilityDate = "2026-01-01",
        compatibilityFlags = ["unsafe_module"],
        cacheApiOutbound = "cache",
        durableObjectNamespaces = [
          ( className = "Counter", uniqueKey = "mt-cluster-counter", enableSql = true ),
          ( className = "CounterB", uniqueKey = "mt-cluster-counter-b", enableSql = true ),
          ( className = "PinnedCounter", uniqueKey = "mt-cluster-pinned-counter", enableSql = true, preventEviction = true ),
        ],
        durableObjectStorage = ( localDisk = "local" ),
        bindings = [
          ( name = "COUNTER", durableObjectNamespace = "Counter" ),
          ( name = "COUNTER_B", durableObjectNamespace = "CounterB" ),
          ( name = "PINNED", durableObjectNamespace = "PinnedCounter" ),
          ( name = "NODE_ID", fromEnvironment = "NODE_ID" ),
          ( name = "R2", r2Bucket = ( name = "r2", props = ( json = "{\\"bucket\\": \\"mt-r2\\"}" ) ) ),
        ],
      )
    ),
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
  `);
}

function nodeConfig(services, extensions = '') {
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
    ( name = "cache", cache = () ),
    ${services}
  ],
  extensions = [${extensions}],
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
    '--loops=2',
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
  let closedInfo = null;
  const stderrWaiters = [];
  const checkStderrWaiters = () => {
    for (let i = stderrWaiters.length - 1; i >= 0; i--) {
      const waiter = stderrWaiters[i];
      if (waiter.pattern.test(stderr)) {
        stderrWaiters.splice(i, 1);
        clearTimeout(waiter.timer);
        waiter.resolve();
      }
    }
  };
  child.stderr.on('data', (chunk) => {
    const text = chunk.toString('utf8');
    stderr += text;
    process.stderr.write(`[${nodeId}] ${text}`);
    checkStderrWaiters();
  });
  child.stdout.on('data', (chunk) => {
    process.stdout.write(`[${nodeId}] ${chunk.toString('utf8')}`);
  });

  // Reject pending stderr waiters on `close` (not `exit`) so final buffered stderr chunks flush
  // before deciding a pattern was not matched.
  child.once('close', (code, signal) => {
    closedInfo = { code, signal };
    checkStderrWaiters();
    for (const waiter of stderrWaiters.splice(0)) {
      clearTimeout(waiter.timer);
      waiter.reject(
        new Error(
          `${nodeId} closed (code=${code}, signal=${signal}) before stderr matched ${waiter.pattern}`
        )
      );
    }
  });

  const exited = new Promise((resolve) => {
    child.once('close', (code, signal) => resolve({ code, signal }));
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
    get stderr() {
      return stderr;
    },
    waitForStderr(pattern, timeoutMs = 10_000) {
      if (pattern.test(stderr)) return Promise.resolve();
      if (closedInfo !== null) {
        return Promise.reject(
          new Error(
            `${nodeId} closed (code=${closedInfo.code}, signal=${closedInfo.signal}) before stderr matched ${pattern}`
          )
        );
      }
      return new Promise((resolve, reject) => {
        const timer = setTimeout(() => {
          const idx = stderrWaiters.indexOf(waiter);
          if (idx !== -1) stderrWaiters.splice(idx, 1);
          reject(
            new Error(
              `${nodeId} stderr did not match ${pattern} within ${timeoutMs}ms`
            )
          );
        }, timeoutMs);
        const waiter = { pattern, timer, resolve, reject };
        stderrWaiters.push(waiter);
      });
    },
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

    // Only the coordinator empties the cluster directory at startup; worker
    // threads must not unlink the coordinator's alarm database (`metadata.sqlite`).
    for (const [label, disk] of [
      ['node0', disk0],
      ['node1', disk1],
    ]) {
      const entries = await readdir(join(disk, COUNTER_UNIQUE_KEY));
      assert.ok(
        entries.includes('metadata.sqlite'),
        `${label} missing metadata.sqlite after multithreaded startup: ${entries}`
      );
      assert.ok(
        entries.includes('.cluster'),
        `${label} missing .cluster after multithreaded startup: ${entries}`
      );
    }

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

    // 3b. Concurrent calls racing ctx.abort() on a held stub: create a remote DO led by node1,
    //     warm the route on node0, then run concurrent requests (one triggering ctx.abort()) on
    //     one freshly created held stub from two dedicated holder DOs on distinct worker threads
    //     of node0. Verify the held stub stays broken with the abort reason both before and after
    //     a fresh stub recovers cleanly.
    const raceHolders = [];
    for (let i = 0; i < 12 && raceHolders.length < 2; i++) {
      const name = `race-holder-${i}`;
      const r = await fetchJson(node0.httpPort, `/inc?name=${name}`);
      assert.equal(r.status, 200, JSON.stringify(r.body));
      assert.equal(r.body.nodeId, 'node0');
      if (
        raceHolders.length === 0 ||
        r.body.isolateId !== raceHolders[0].isolateId
      ) {
        raceHolders.push({ name, isolateId: r.body.isolateId });
      }
    }
    assert.equal(
      raceHolders.length,
      2,
      'expected two race holder DOs on distinct worker threads of node0'
    );

    const raceInit = await fetchJson(node1.httpPort, '/inc?name=race-target');
    assert.equal(raceInit.status, 200, JSON.stringify(raceInit.body));
    assert.equal(raceInit.body.nodeId, 'node1');
    assert.equal(raceInit.body.count, 1);
    const warmRoute = await fetchJson(node0.httpPort, '/get?name=race-target');
    assert.equal(warmRoute.status, 200, JSON.stringify(warmRoute.body));
    assert.equal(warmRoute.body.nodeId, 'node1');

    let expectedRaceCount = 1;
    for (const holder of raceHolders) {
      const race = await fetchJson(
        node0.httpPort,
        `/concurrent-abort-race?name=${holder.name}&target=race-target`
      );
      assert.equal(race.status, 200, JSON.stringify(race.body));
      assert.equal(race.body.callerNodeId, 'node0');
      assert.equal(race.body.callerIsolateId, holder.isolateId);
      assert.equal(
        race.body.abortStatus,
        'rejected',
        JSON.stringify(race.body)
      );
      assert.deepEqual(
        race.body.concurrentStatuses.slice(1),
        ['rejected', 'rejected'],
        `calls queued after triggerAbort() on ${holder.name} must reject: ${JSON.stringify(race.body)}`
      );
      assert.match(
        race.body.afterAbortError ?? '',
        /broken on purpose/,
        `held stub on ${holder.name} must stay broken with abort reason: ${JSON.stringify(race.body)}`
      );

      const heldRaceBeforeRecovery = await fetchJson(
        node0.httpPort,
        `/call-held?name=${holder.name}&target=race-target`
      );
      assert.equal(
        heldRaceBeforeRecovery.status,
        500,
        `subsequent call on held stub (${holder.name}) must still fail: ${JSON.stringify(heldRaceBeforeRecovery.body)}`
      );
      assert.match(
        heldRaceBeforeRecovery.body.error ?? '',
        /broken on purpose/,
        JSON.stringify(heldRaceBeforeRecovery.body)
      );

      expectedRaceCount += 1;
      const freshRaceAfter = await fetchJson(
        node0.httpPort,
        '/inc?name=race-target'
      );
      assert.equal(
        freshRaceAfter.status,
        200,
        JSON.stringify(freshRaceAfter.body)
      );
      assert.equal(freshRaceAfter.body.nodeId, 'node1');
      assert.equal(freshRaceAfter.body.count, expectedRaceCount);

      // The previously held stub must remain broken even after a fresh stub has recovered the DO.
      const heldRaceAfterRecovery = await fetchJson(
        node0.httpPort,
        `/call-held?name=${holder.name}&target=race-target`
      );
      assert.equal(
        heldRaceAfterRecovery.status,
        500,
        `held stub (${holder.name}) must remain broken after fresh stub recovery: ${JSON.stringify(heldRaceAfterRecovery.body)}`
      );
      assert.match(
        heldRaceAfterRecovery.body.error ?? '',
        /broken on purpose/,
        JSON.stringify(heldRaceAfterRecovery.body)
      );
    }

    // 4. Leaders::dormant preservation across worker threads: evict two DOs on distinct worker
    //    threads of node0, observe the dormancy log, wake both on node0, and verify leader.json
    //    stays at epoch 1 with no epoch-2 session snapshots.
    const dormantPair = [];
    for (let i = 0; i < 12 && dormantPair.length < 2; i++) {
      const name = `dormant-${i}`;
      const first = await fetchJson(node0.httpPort, `/inc?name=${name}`);
      assert.equal(first.status, 200, JSON.stringify(first.body));
      if (
        dormantPair.length === 0 ||
        first.body.isolateId !== dormantPair[0].isolateId
      ) {
        const second = await fetchJson(node0.httpPort, `/inc?name=${name}`);
        assert.equal(second.status, 200, JSON.stringify(second.body));
        assert.equal(second.body.count, 2);
        dormantPair.push({
          name,
          id: second.body.id,
          isolateId: second.body.isolateId,
        });
      }
    }
    assert.equal(
      dormantPair.length,
      2,
      'expected two dormant test DOs on distinct worker threads of node0'
    );

    for (const d of dormantPair) {
      const beforeRaw = await s3GetText(
        s3.port,
        `${objectPrefix(d.id)}/leader.json`
      );
      assert.ok(
        beforeRaw !== null,
        `expected leader.json for ${d.name} (${d.id}) before eviction`
      );
      const beforeRecord = JSON.parse(beforeRaw);
      assert.equal(beforeRecord.epoch, 1, JSON.stringify(beforeRecord));
      // Non-hibernating eviction drops the container and closes SQLite, running
      // Leaders::evict into dormancy.
      const ev = await fetchJson(
        node0.httpPort,
        `/evict?name=${d.name}&close=1`
      );
      assert.equal(ev.status, 200, JSON.stringify(ev.body));
    }
    for (const d of dormantPair) {
      await node0.waitForStderr(new RegExp(`/${d.id} epoch 1 dormant at \\d+`));
    }

    for (const d of dormantPair) {
      const woken = await fetchJson(node0.httpPort, `/inc?name=${d.name}`);
      assert.equal(woken.status, 200, JSON.stringify(woken.body));
      assert.equal(woken.body.nodeId, 'node0');
      assert.equal(woken.body.isolateId, d.isolateId);
      assert.equal(woken.body.count, 3);

      const prefix = objectPrefix(d.id);
      const afterRaw = await s3GetText(s3.port, `${prefix}/leader.json`);
      assert.ok(
        afterRaw !== null,
        `expected leader.json for ${d.name} (${d.id}) after wake`
      );
      const afterRecord = JSON.parse(afterRaw);
      assert.equal(
        afterRecord.epoch,
        1,
        `dormant DO ${d.name} should resume epoch 1: ${JSON.stringify(afterRecord)}`
      );
      // No session 2 (`zd`) snapshot should have been created.
      assert.deepEqual(await s3ListKeys(s3.port, `${prefix}/snapshot/zd/`), []);
      await node0.waitForStderr(new RegExp(`/${d.id} epoch 1 resumes at \\d+`));
    }

    // 4b. A cross-thread stub held on another worker thread must not block
    //     non-hibernating test eviction from entering dormancy, and reusing
    //     that held stub afterward must re-resolve and resume epoch 1 cleanly.
    const dormantTarget = dormantPair[1];
    let dormantHolder = null;
    for (let i = 0; i < 12 && dormantHolder === null; i++) {
      const name = `dormant-holder-${i}`;
      const probe = await fetchJson(
        node0.httpPort,
        `/get?ns=pinned&name=${name}`
      );
      assert.equal(probe.status, 200, JSON.stringify(probe.body));
      assert.equal(probe.body.nodeId, 'node0');
      if (probe.body.isolateId !== dormantTarget.isolateId) {
        dormantHolder = name;
      }
    }
    assert.ok(
      dormantHolder !== null,
      'expected a pinned holder DO on a distinct worker thread of node0'
    );
    const heldBefore = await fetchJson(
      node0.httpPort,
      `/hold-stub?ns=pinned&name=${dormantHolder}&target=${dormantTarget.name}`
    );
    assert.equal(heldBefore.status, 200, JSON.stringify(heldBefore.body));
    assert.equal(heldBefore.body.count, 3);
    const evHeld = await fetchJson(
      node0.httpPort,
      `/evict?name=${dormantTarget.name}&close=1`
    );
    assert.equal(evHeld.status, 200, JSON.stringify(evHeld.body));
    await node0.waitForStderr(
      new RegExp(
        `/${dormantTarget.id} epoch 1 dormant at \\d+[\\s\\S]*/${dormantTarget.id} epoch 1 dormant at \\d+`
      )
    );
    const wokenHeld = await fetchJson(
      node0.httpPort,
      `/call-held?ns=pinned&name=${dormantHolder}&target=${dormantTarget.name}`
    );
    assert.equal(wokenHeld.status, 200, JSON.stringify(wokenHeld.body));
    assert.equal(wokenHeld.body.nodeId, 'node0');
    assert.equal(wokenHeld.body.isolateId, dormantTarget.isolateId);
    assert.equal(wokenHeld.body.count, 3);
    await node0.waitForStderr(
      new RegExp(
        `/${dormantTarget.id} epoch 1 resumes at \\d+[\\s\\S]*/${dormantTarget.id} epoch 1 resumes at \\d+`
      )
    );
    const heldAfterRecord = JSON.parse(
      await s3GetText(s3.port, `${objectPrefix(dormantTarget.id)}/leader.json`)
    );
    assert.equal(
      heldAfterRecord.epoch,
      1,
      `dormant DO ${dormantTarget.name} should resume epoch 1 via held stub: ${JSON.stringify(heldAfterRecord)}`
    );

    // 5. Clustered Cache API (proxied from worker threads to coordinator) shares entries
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

    // 6. Clustered bucket service (R2 on stateless threads via SharedCluster) shares objects.
    const r2Put = await fetchJson(node0.httpPort, '/r2?key=obj1', {
      method: 'PUT',
      body: 'r2-payload-across-nodes',
    });
    assert.equal(r2Put.status, 200, JSON.stringify(r2Put.body));
    const r2Get = await fetchJson(node1.httpPort, '/r2?key=obj1');
    assert.equal(r2Get.status, 200, JSON.stringify(r2Get.body));
    assert.equal(r2Get.body.value, 'r2-payload-across-nodes');

    // 7. DO alarm fires once on its owning leader through AlarmHub + cluster alarm index.
    const alarmReq = await fetchJson(
      node0.httpPort,
      `/alarm?name=do-2&cb=${encodeURIComponent(helper.baseUrl + '/alarm')}`
    );
    assert.equal(alarmReq.status, 200, JSON.stringify(alarmReq.body));
    const alarmFired = await helper.waitForAlarm();
    assert.equal(alarmFired.nodeId, 'node0');
    assert.equal(alarmFired.idName, 'do-2');
    assert.equal(helper.alarmCount(), 1);

    // 7b. A preventEviction DO namespace runs in cluster mode, rejects unsafe.evict(stub)
    //     on both the owning node and a peer, and still hands off on drain.
    const pinned0 = await fetchJson(
      node0.httpPort,
      '/inc?ns=pinned&name=pinned-0'
    );
    assert.equal(pinned0.status, 200, JSON.stringify(pinned0.body));
    assert.equal(pinned0.body.nodeId, 'node0');
    assert.equal(pinned0.body.count, 1);
    assert.equal(pinned0.body.memoryCount, 1);

    const pinnedFwd = await fetchJson(
      node1.httpPort,
      '/inc?ns=pinned&name=pinned-0'
    );
    assert.equal(pinnedFwd.status, 200, JSON.stringify(pinnedFwd.body));
    assert.equal(pinnedFwd.body.nodeId, 'node0');
    assert.equal(pinnedFwd.body.count, 2);
    assert.equal(pinnedFwd.body.memoryCount, 2);

    for (const port of [node0.httpPort, node1.httpPort]) {
      const evicted = await fetchJson(port, '/evict?ns=pinned&name=pinned-0');
      assert.equal(evicted.status, 500, JSON.stringify(evicted.body));
      assert.match(evicted.body.error, /namespace has preventEviction set/);
    }

    // Evicting a cold evictable DO fails as not running without claiming leadership on node0,
    // so node1 can claim it cleanly afterwards, and node0 then sees it owned by another instance.
    const coldEvict = await fetchJson(node0.httpPort, '/evict?name=cold-evict');
    assert.equal(coldEvict.status, 500, JSON.stringify(coldEvict.body));
    assert.match(coldEvict.body.error, /not currently running/);

    const claimedOnNode1 = await fetchJson(
      node1.httpPort,
      '/inc?name=cold-evict'
    );
    assert.equal(
      claimedOnNode1.status,
      200,
      JSON.stringify(claimedOnNode1.body)
    );
    assert.equal(claimedOnNode1.body.nodeId, 'node1');

    const remoteEvict = await fetchJson(
      node0.httpPort,
      '/evict?name=cold-evict'
    );
    assert.equal(remoteEvict.status, 500, JSON.stringify(remoteEvict.body));
    assert.match(remoteEvict.body.error, /another instance owns/);

    const pinnedAfterEvict = await fetchJson(
      node0.httpPort,
      '/inc?ns=pinned&name=pinned-0'
    );
    assert.equal(
      pinnedAfterEvict.status,
      200,
      JSON.stringify(pinnedAfterEvict.body)
    );
    assert.equal(pinnedAfterEvict.body.nodeId, 'node0');
    assert.equal(pinnedAfterEvict.body.count, 3);
    assert.equal(pinnedAfterEvict.body.memoryCount, 3);

    // 8. Graceful SIGTERM drain hands off node0's DOs (both evictable and preventEviction) to
    //    node1 with preserved SQLite state.
    if (platform !== 'win32') {
      const exit0 = await node0.stop('SIGTERM');
      assert.deepEqual(exit0, { code: 0, signal: null });

      // Unlike stub.fetch(), a JS RPC call is not retried automatically in workerd serve.
      // If node1's peer listing has not yet observed node0's deregistration, the first call
      // hits the stale cached route to node0, forgets it, and fails as retryable; the next
      // call claims the DO on node1 (matching cluster-test.mjs).
      async function claimAfterDrain(path) {
        let res = await fetchJson(node1.httpPort, path);
        if (res.status === 500) {
          assert.equal(res.body.retryable, true, JSON.stringify(res.body));
          res = await fetchJson(node1.httpPort, path);
        }
        assert.equal(res.status, 200, JSON.stringify(res.body));
        return res.body;
      }

      const afterDrain = await claimAfterDrain('/inc?name=do-0');
      assert.equal(afterDrain.nodeId, 'node1');
      assert.equal(afterDrain.count, 3);
      assert.equal(afterDrain.memoryCount, 1);

      // Cluster drain hands off preventEviction objects too: the new leader recovers SQLite
      // state and starts a fresh in-memory instance.
      const pinnedAfterDrain = await claimAfterDrain(
        '/inc?ns=pinned&name=pinned-0'
      );
      assert.equal(pinnedAfterDrain.nodeId, 'node1');
      assert.equal(pinnedAfterDrain.count, 4);
      assert.equal(pinnedAfterDrain.memoryCount, 1);

      const exit1 = await node1.stop('SIGTERM');
      assert.deepEqual(exit1, { code: 0, signal: null });
      assert.doesNotMatch(node0.stderr, /a service leaked/);
      assert.doesNotMatch(node1.stderr, /a service leaked/);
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

function worker(name, source, settings = '') {
  return `(name = "${name}", worker = (
    modules = [(name = "${name}.js", esModule = ${JSON.stringify(source)})],
    compatibilityDate = "2026-01-01",
    ${settings}
  ))`;
}

function deployedWorkflow(name, { className = 'Flow' } = {}) {
  const binding = `(name = "${name}-workflows", entrypoint = "WorkflowBinding",
    props = (json = ${JSON.stringify(JSON.stringify({ workflow: name }))}))`;
  return `${worker(
    name,
    `
    import { WorkflowEntrypoint } from 'cloudflare:workers';
    export class Flow extends WorkflowEntrypoint {
      async run(event, step) {
        const value = await step.do('echo', async () => 'ok:' + event.payload);
        return value;
      }
    }
    export default {
      async fetch(request, env) {
        const id = new URL(request.url).searchParams.get('id') ?? crypto.randomUUID();
        const inst = await env.FLOW.create({ id, params: id });
        const sub = await inst.subscribe();
        for (;;) {
          const { done, value } = await sub.next();
          if (done) return new Response('ended', { status: 500 });
          if (value.type === 'workflow_completed') return new Response(String(value.output));
        }
      }
    }
  `,
    `bindings = [
      (name = "FLOW", wrapped = (
        moduleName = "cloudflare-internal:workflows-api",
        innerBindings = [(name = "fetcher", service = ${binding})])),
    ],
    workflowsEngine = (
      actorClass = (name = "${name}-workflows", entrypoint = "Engine"),
      workflows = [(className = "${className}", name = "${name}", bindingService = ${binding})],
    )`
  )},
    (name = "${name}-workflows", worker = (
      modules = [(name = "workflows.js", bundled = "/workerd/workflows.js")],
      compatibilityDate = "2026-01-01",
      bindings = [
        (name = "workflow:${name}", durableObjectNamespace = (className = "miniflare-workflows-${name}", serviceName = "${name}")),
        (name = "WORKFLOWS", json = "{}"),
      ],
      durableObjectStorage = (localDisk = "local"),
    ))`;
}

const BINDER = worker(
  'binder',
  `
  import { DurableObject } from "cloudflare:workers";
  export class Parent extends DurableObject {
    async check() {
      try {
        const child = this.ctx.facets.get("child", () => ({ class: this.env.CLASS }));
        await child.ping();
      } catch (err) {
        return String(err);
      }
    }
  }
  export default {
    async fetch(request, env) {
      const binding = new URL(request.url).pathname.slice(1);
      if (!binding) return new Response("binder");
      try {
        if (binding === "CLASS") {
          return new Response(await env.PARENT.getByName("parent").check());
        }
        const target = binding === "NS" ? env.NS.getByName("child") : env[binding];
        return await target.fetch(request);
      } catch (err) {
        return new Response(String(err));
      }
    }
  };
`,
  `
  compatibilityFlags = ["experimental"],
  durableObjectNamespaces = [(className = "Parent", uniqueKey = "parent")],
  durableObjectStorage = (localDisk = "local"),
  accessBindingService = (name = "inspected", entrypoint = "Access"),
  tails = ["inspected"],
  bindings = [
    (name = "PARENT", durableObjectNamespace = "Parent"),
    (name = "ENTRYPOINT", service = (name = "inspected", entrypoint = "Named")),
    (name = "PROPS", service = (name = "inspected", props = (json = "{\\"a\\":1}"))),
    (name = "CLASS", durableObjectClass = (name = "inspected", entrypoint = "Obj")),
    (name = "NS", durableObjectNamespace = (className = "Obj", serviceName = "inspected")),
  ]`
);

const DEPLOYMENTS = {
  healthy: worker(
    'healthy',
    'export default { fetch() { return new Response("healthy") } }'
  ),
  binder: BINDER,
  app: deployedWorkflow('app'),
  brokenwf: deployedWorkflow('brokenwf', { className: 'NoSuchClass' }),
  memory: worker(
    'memory',
    `
    import { DurableObject } from "cloudflare:workers";
    export class Mem extends DurableObject {
      async inc() {
        const next = ((await this.ctx.storage.get("n")) ?? 0) + 1;
        await this.ctx.storage.put("n", next);
        return next;
      }
    }
    export default {
      async fetch(_request, env) {
        const stub = env.MEM.getByName("shared");
        return new Response(String(await stub.inc()));
      }
    };
    `,
    `durableObjectNamespaces = [(className = "Mem", uniqueKey = "mem")],
    durableObjectStorage = (inMemory = void),
    bindings = [(name = "MEM", durableObjectNamespace = "Mem")]`
  ),
  inspected: worker(
    'inspected',
    'export class Obj {}',
    `
    compatibilityFlags = ["nodejs_compat", "enable_nodejs_inspector_local_dev"],
    durableObjectNamespaces = [(className = "Obj", uniqueKey = "inspected")],
    durableObjectStorage = (localDisk = "local"),
    bindings = [(name = "PROBE", wrapped = (moduleName = "probe:binding"))]`
  ),
};

const REFUSED = ['inspected'];

function deploymentNode() {
  const bindings = [
    ...REFUSED,
    'memory',
    'binder',
    'healthy',
    'app',
    'brokenwf',
  ].map((name) => `(name = "${name}", service = "${name}")`);
  const router = worker(
    'main',
    `
    let isolate;
    export default {
      async fetch(request, env) {
        const url = new URL(request.url);
        const [, service, binding = ""] = url.pathname.split("/");
        if (service === "own") return new Response(isolate ??= crypto.randomUUID());
        url.pathname = "/" + binding;
        try {
          return await env[service].fetch(url);
        } catch (err) {
          return new Response(String(err), {status: 500});
        }
      }
    };
  `,
    `bindings = [${bindings.join(',')}]`
  );
  return nodeConfig(
    router,
    `(modules = [
    (name = "probe:binding", internal = true,
     esModule = "export default function () { throw new Error('extension binding factory ran'); }"),
  ])`
  );
}

// Publish the encoded services and manifests before the cluster catalog selects them.
async function deploy(dir, port) {
  async function put(key, body) {
    const res = await fetch(
      `http://127.0.0.1:${port}/wdtest/cluster/v1/deploy/${key}`,
      { method: 'PUT', body }
    );
    assert.equal(res.status, 200, key);
  }

  const catalog = { format: 1, revision: 1, deployments: {} };
  for (const [name, services] of Object.entries(DEPLOYMENTS)) {
    const path = join(dir, `${name}.capnp`);
    await writeFile(
      path,
      `using Workerd = import "/workerd/workerd.capnp";
      const deployment :Workerd.Config = (services = [${services}]);`
    );
    const { stdout } = await promisify(execFile)(
      env.WORKERD_BINARY,
      ['compile', '--config-only', path],
      { encoding: 'buffer' }
    );
    const version = createHash('sha256').update(stdout).digest('hex');
    await put(`${name}/${version}/config.bin`, stdout);
    await put(
      `${name}/${version}/manifest.json`,
      JSON.stringify({ format: 1, name, version, requires: [] })
    );
    catalog.deployments[name] = { version };
  }
  await put('catalog.json', JSON.stringify(catalog));
}

function request(agent, port, path) {
  return new Promise((resolve, reject) => {
    http
      .get({ agent, host: '127.0.0.1', port, path }, (res) => {
        let body = '';
        res.setEncoding('utf8');
        res.on('data', (chunk) => {
          body += chunk;
        });
        res.on('error', reject);
        res.on('end', () => resolve({ status: res.statusCode, body }));
      })
      .on('error', reject);
  });
}

test('multithreaded cluster workers isolate refused deployment services', async () => {
  const dir = await mkdtemp(join(tmpdir(), 'workerd-mt-deploy-'));
  const s3 = new FakeS3Server();
  const agents = Array.from(
    { length: 2 },
    () => new http.Agent({ keepAlive: true, maxSockets: 1 })
  );
  let node;
  let exit;
  try {
    await s3.listen();
    await deploy(dir, s3.port);
    const configPath = join(dir, 'node.capnp');
    const localPath = join(dir, 'local');
    const cachePath = join(dir, 'cache');
    await mkdir(localPath);
    await mkdir(cachePath);
    await writeFile(configPath, deploymentNode());
    node = await startClusterNode({
      configPath,
      localPath,
      cachePath,
      s3Port: s3.port,
      nodeId: 'deploy',
    });

    // Each open connection occupies a worker slot, so the pool chooses distinct isolates.
    const results = await Promise.all(
      agents.map(async (agent) => {
        const get = (path) => request(agent, node.httpPort, path);
        const own = await get('/own');
        assert.equal(own.status, 200);
        for (const name of REFUSED) {
          const res = await get('/' + name);
          assert.equal(res.status, 500, name);
          assert.match(
            res.body,
            /Service cannot handle requests because its config is invalid/,
            name
          );
        }
        for (const name of ['healthy', 'binder']) {
          assert.deepEqual(await get('/' + name), { status: 200, body: name });
        }
        const mem = await get('/memory');
        assert.equal(mem.status, 200, mem.body);
        const wfId = `dep-${own.body.slice(0, 8)}`;
        assert.deepEqual(await get(`/app?id=${wfId}`), {
          status: 200,
          body: `ok:${wfId}`,
        });
        const brokenWf = await get('/brokenwf');
        assert.equal(brokenWf.status, 500, brokenWf.body);
        assert.match(
          brokenWf.body,
          /Service cannot handle requests because its config is invalid/
        );
        for (const [binding, reason] of [
          [
            'ENTRYPOINT',
            /Service cannot handle requests because its config is invalid/,
          ],
          [
            'PROPS',
            /Service cannot handle requests because its config is invalid/,
          ],
          ['NS', /Actor namespace configuration was invalid/],
          [
            'CLASS',
            /Cannot instantiate Durable Object class because its config is invalid/,
          ],
        ]) {
          const res = await get('/binder/' + binding);
          assert.equal(res.status, 200, res.body);
          assert.match(res.body, reason, binding);
        }
        assert.deepEqual(await get('/own'), own);
        return { isolate: own.body, memCount: mem.body };
      })
    );
    assert.notEqual(results[0].isolate, results[1].isolate);
    assert.deepEqual(results.map((r) => r.memCount).sort(), ['1', '2']);
    assert.ok(
      !(await readdir(localPath)).includes('mem'),
      'inMemory DO namespace must stay local and never create a cluster disk directory'
    );
  } finally {
    for (const agent of agents) agent.destroy();
    exit = await node?.stop();
    s3.close();
    await rm(dir, { recursive: true, force: true });
  }
  if (platform !== 'win32') assert.deepEqual(exit, { code: 0, signal: null });
  const log = node.stderr;
  assert.doesNotMatch(log, /a service leaked/);
  assert.doesNotMatch(log, /extension binding factory ran/);
  assert.deepEqual(log.match(/deployment "binder":.*/g), [
    'deployment "binder": service binder: binds refused service inspected',
  ]);
  assert.match(
    log,
    /deployment "inspected": service inspected: enable_nodejs_inspector_local_dev is not supported with --multithreaded\./
  );
  assert.match(
    log,
    /deployment "brokenwf": service brokenwf: Workflow "brokenwf" refers to class "NoSuchClass"/
  );
});

test('multithreaded cluster Workflows route across peers and survive drain and crash failover', async () => {
  const dir = await mkdtemp(join(tmpdir(), 'workerd-mt-cluster-wf-'));
  const s3 = new FakeS3Server();
  const helper = await startHelperServer();
  let node0;
  let node1;
  try {
    await s3.listen();
    const binding = `(name = "workflows", entrypoint = "WorkflowBinding",
      props = (json = "{\\"workflow\\": \\"flow\\"}"))`;
    const mainWorker = worker(
      'main',
      `
      import { WorkflowEntrypoint } from 'cloudflare:workers';
      export class Flow extends WorkflowEntrypoint {
        async run(event, step) {
          const mode = event.payload?.mode ?? 'drain';
          const first = await step.do('one', async () => this.env.NODE_ID);
          if (mode === 'drain') {
            const ev = await step.waitForEvent('signal', { type: 'go', timeout: '5 minutes' });
            await step.sleep('nap', '1 minute');
            const second = await step.do('two', async () => this.env.NODE_ID);
            return { first, payload: ev.payload, second };
          }
          await step.sleep('short-nap', '8 seconds');
          const second = await step.do('two', async () => {
            const out = { first, second: this.env.NODE_ID };
            await fetch(this.env.HELPER_URL + '/alarm', {
              method: 'POST',
              body: JSON.stringify(out),
            });
            return this.env.NODE_ID;
          });
          return { first, second };
        }
      }
      export default {
        async fetch(request, env) {
          try {
            const url = new URL(request.url);
            const id = url.searchParams.get('id');
            if (url.pathname === '/clock') return env.WORKFLOWS.fetch(request);
            if (url.pathname === '/create') {
              const mode = url.searchParams.get('mode') ?? 'drain';
              const inst = await env.FLOW.create({ id, params: { mode } });
              return Response.json({ id: inst.id, node: env.NODE_ID });
            }
            const inst = await env.FLOW.get(id);
            if (url.pathname === '/status') {
              return Response.json(await inst.status());
            }
            if (url.pathname === '/event') {
              await inst.sendEvent({
                type: url.searchParams.get('type'),
                payload: url.searchParams.get('payload'),
              });
              return Response.json({ ok: true });
            }
            if (url.pathname === '/until') {
              const type = url.searchParams.get('type');
              const sub = await inst.subscribe();
              for (;;) {
                const { done, value } = await sub.next();
                if (done) return new Response('ended', { status: 500 });
                if (value.type === type) return Response.json(value);
              }
            }
            return new Response('not found', { status: 404 });
          } catch (err) {
            return Response.json(
              { error: err.message, retryable: Boolean(err.retryable) },
              { status: 500 }
            );
          }
        }
      };
      `,
      `bindings = [
        (name = "NODE_ID", fromEnvironment = "NODE_ID"),
        (name = "HELPER_URL", text = ${JSON.stringify(helper.baseUrl)}),
        (name = "WORKFLOWS", service = "workflows"),
        (name = "FLOW", wrapped = (
          moduleName = "cloudflare-internal:workflows-api",
          innerBindings = [(name = "fetcher", service = ${binding})])),
      ],
      workflowsEngine = (
        actorClass = (name = "workflows", entrypoint = "Engine"),
        workflows = [(className = "Flow", name = "flow", bindingService = ${binding})],
      )`
    );
    const engineWorker = `(name = "workflows", worker = (
      modules = [(name = "workflows.js", bundled = "/workerd/workflows.js")],
      compatibilityDate = "2026-01-01",
      bindings = [
        (name = "workflow:flow", durableObjectNamespace = (className = "miniflare-workflows-flow", serviceName = "main")),
        (name = "WORKFLOWS", json = "{}"),
        (name = "TEST_CLOCK", json = "true"),
      ],
      durableObjectStorage = (localDisk = "local"),
    ))`;
    const configPath = join(dir, 'node.capnp');
    await writeFile(configPath, nodeConfig(`${mainWorker}, ${engineWorker}`));

    const start = async (id) => {
      const localPath = join(dir, `${id}-local`);
      const cachePath = join(dir, `${id}-cache`);
      await mkdir(localPath, { recursive: true });
      await mkdir(cachePath, { recursive: true });
      return startClusterNode({
        configPath,
        localPath,
        cachePath,
        s3Port: s3.port,
        nodeId: id,
      });
    };

    node0 = await start('node0');
    node1 = await start('node1');

    // 1. Create on node0, interact via peer RPC from node1, then drain node0 and finish on node1.
    const created = await fetchJson(
      node0.httpPort,
      '/create?id=drain-wf&mode=drain'
    );
    assert.equal(created.status, 200, JSON.stringify(created.body));
    const waitStarted = await fetchJson(
      node1.httpPort,
      '/until?id=drain-wf&type=wait_started'
    );
    assert.equal(waitStarted.status, 200, JSON.stringify(waitStarted.body));

    const sent = await fetchJson(
      node1.httpPort,
      '/event?id=drain-wf&type=go&payload=from-peer'
    );
    assert.equal(sent.status, 200, JSON.stringify(sent.body));
    const sleepStarted = await fetchJson(
      node1.httpPort,
      '/until?id=drain-wf&type=sleep_started'
    );
    assert.equal(sleepStarted.status, 200, JSON.stringify(sleepStarted.body));

    // Graceful drain of node0 hands off the preventEviction Workflow DO to the bucket.
    // On Windows SIGTERM terminates rather than draining, so skip the graceful-drain assertions
    // there while keeping peer RPC routing above and SIGKILL alarm adoption below.
    if (platform !== 'win32') {
      const drainExit = await node0.stop('SIGTERM');
      assert.deepEqual(drainExit, { code: 0, signal: null });
      assert.doesNotMatch(node0.stderr, /a service leaked/);

      // Advance TEST_CLOCK on node1 and wait for completion: step 'one' stayed from node0, step 'two' runs on node1.
      // As with regular DO JS RPC after a peer drains, if node1's cached route to node0 has not
      // expired yet, the first RPC call forgets the stale route and fails as retryable; the retry
      // claims the Workflow DO on node1.
      const advanced = await fetchJson(node1.httpPort, '/clock?advance=65000');
      assert.equal(advanced.status, 200, JSON.stringify(advanced.body));
      let drainDone = await fetchJson(
        node1.httpPort,
        '/until?id=drain-wf&type=workflow_completed'
      );
      if (drainDone.status === 500) {
        assert.equal(
          drainDone.body.retryable,
          true,
          JSON.stringify(drainDone.body)
        );
        drainDone = await fetchJson(
          node1.httpPort,
          '/until?id=drain-wf&type=workflow_completed'
        );
      }
      assert.equal(drainDone.status, 200, JSON.stringify(drainDone.body));
      assert.deepEqual(drainDone.body.output, {
        first: 'node0',
        payload: 'from-peer',
        second: 'node1',
      });

      node0 = await start('node0');
    }

    // 2. Create a sleeping Workflow on node0, SIGKILL node0 well before the 8s sleep elapses,
    //    and verify node1 adopts its alarm from the cluster alarm index without any HTTP request
    //    touching node1.
    const crashCreated = await fetchJson(
      node0.httpPort,
      '/create?id=crash-wf&mode=crash'
    );
    assert.equal(crashCreated.status, 200, JSON.stringify(crashCreated.body));
    const crashSleep = await fetchJson(
      node0.httpPort,
      '/until?id=crash-wf&type=sleep_started'
    );
    assert.equal(crashSleep.status, 200, JSON.stringify(crashSleep.body));

    await node0.stop('SIGKILL');
    node0 = null;

    // Wait for node1 to adopt the dead peer's alarm and run step 'two' autonomously.
    const adopted = await helper.waitForAlarm(30_000);
    assert.deepEqual(adopted, { first: 'node0', second: 'node1' });
    assert.equal(helper.alarmCount(), 1);
    const crashDone = await fetchJson(
      node1.httpPort,
      '/until?id=crash-wf&type=workflow_completed'
    );
    assert.equal(crashDone.status, 200, JSON.stringify(crashDone.body));
    assert.deepEqual(crashDone.body.output, {
      first: 'node0',
      second: 'node1',
    });

    // Alarms are indexed exclusively in the System DO (`system/alarms/`), with no `alarms/` files.
    const sysLeaderRaw = await s3GetText(s3.port, 'system/alarms/leader.json');
    assert.ok(sysLeaderRaw !== null, 'expected system/alarms/leader.json');
    assert.deepEqual(await s3ListKeys(s3.port, 'alarms/'), []);

    const exit1 = await node1.stop('SIGTERM');
    if (platform !== 'win32') {
      assert.deepEqual(exit1, { code: 0, signal: null });
    }
    assert.doesNotMatch(node1.stderr, /a service leaked/);
  } finally {
    await node0?.stop('SIGKILL');
    await node1?.stop('SIGKILL');
    await helper.close();
    s3.close();
    await rm(dir, { recursive: true, force: true });
  }
});
