// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

import assert from 'node:assert/strict';
import { execFile } from 'node:child_process';
import http from 'node:http';
import { mkdtemp, mkdir, rm, writeFile } from 'node:fs/promises';
import { availableParallelism, tmpdir } from 'node:os';
import { join } from 'node:path';
import { env, platform } from 'node:process';
import { test } from 'node:test';
import { promisify } from 'node:util';

import { WorkerdServerHarness } from '../server-harness.mjs';

const execFileAsync = promisify(execFile);

assert.ok(env.WORKERD_BINARY, 'WORKERD_BINARY must be set');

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
    this.memCount = 0;
    ctx.storage.sql.exec(
      "CREATE TABLE IF NOT EXISTS kv (k TEXT PRIMARY KEY, v INTEGER)"
    );
  }

  async increment() {
    this.memCount += 1;
    const rows = this.ctx.storage.sql
      .exec("SELECT v FROM kv WHERE k = 'n'")
      .toArray();
    const next = (rows.length > 0 ? rows[0].v : 0) + 1;
    this.ctx.storage.sql.exec(
      "INSERT OR REPLACE INTO kv (k, v) VALUES ('n', ?)",
      next
    );
    return {
      isolateId: getIsolateId(),
      idName: this.ctx.id.name,
      idHex: this.ctx.id.toString(),
      memCount: this.memCount,
      sqlCount: next,
    };
  }

  async add(a, b) {
    return { sum: a + b, isolateId: getIsolateId() };
  }

  async callOther(otherName) {
    const other = this.env.COUNTER.get(this.env.COUNTER.idFromName(otherName));
    const otherRes = await other.increment();
    return { callerIsolateId: getIsolateId(), other: otherRes };
  }

  async callSelf() {
    const selfStub = this.env.COUNTER.get(this.ctx.id);
    const res = await selfStub.add(20, 22);
    return { callerIsolateId: getIsolateId(), selfResult: res };
  }

  async triggerAbort() {
    this.ctx.abort("intentional-test-abort");
  }

  async scheduleAlarm(callbackUrl) {
    this.ctx.storage.sql.exec(
      "CREATE TABLE IF NOT EXISTS meta (k TEXT PRIMARY KEY, v TEXT)"
    );
    this.ctx.storage.sql.exec(
      "INSERT OR REPLACE INTO meta (k, v) VALUES ('cb', ?)",
      callbackUrl
    );
    await this.ctx.storage.setAlarm(Date.now() + 25);
    return { isolateId: getIsolateId(), scheduled: true };
  }

  async alarm() {
    const rows = this.ctx.storage.sql
      .exec("SELECT v FROM meta WHERE k = 'cb'")
      .toArray();
    const callbackUrl = rows[0].v;
    await fetch(callbackUrl, {
      method: "POST",
      body: JSON.stringify({
        isolateId: getIsolateId(),
        idName: this.ctx.id.name,
      }),
    });
  }

  async fetch(request) {
    const url = new URL(request.url);
    if (url.pathname === "/ws") {
      const pair = new WebSocketPair();
      const [client, server] = Object.values(pair);
      server.accept();
      server.addEventListener("message", (event) => {
        server.send("echo:" + event.data + ":" + getIsolateId());
      });
      server.addEventListener("close", () => {
        server.close();
      });
      return new Response(null, { status: 101, webSocket: client });
    }
    if (url.pathname === "/inc") {
      return Response.json(await this.increment());
    }
    return new Response("not found", { status: 404 });
  }
}

export default {
  async fetch(request, env) {
    const url = new URL(request.url);

    if (url.pathname === "/isolate") {
      const barrier = url.searchParams.get("barrier");
      if (barrier) {
        const res = await fetch(barrier);
        await res.text();
      }
      return Response.json({ isolateId: getIsolateId() });
    }

    if (url.pathname === "/do/inc") {
      const name = url.searchParams.get("name") ?? "default";
      const stub = env.COUNTER.get(env.COUNTER.idFromName(name));
      return stub.fetch(new Request("http://do/inc"));
    }

    if (url.pathname === "/do/rpc-add") {
      const name = url.searchParams.get("name") || "default";
      const a = Number(url.searchParams.get("a") || "0");
      const b = Number(url.searchParams.get("b") || "0");
      const stub = env.COUNTER.get(env.COUNTER.idFromName(name));
      return Response.json(await stub.add(a, b));
    }

    if (url.pathname === "/do/call-other") {
      const from = url.searchParams.get("from");
      const to = url.searchParams.get("to");
      const stub = env.COUNTER.get(env.COUNTER.idFromName(from));
      return Response.json(await stub.callOther(to));
    }

    if (url.pathname === "/do/call-self") {
      const name = url.searchParams.get("name");
      const stub = env.COUNTER.get(env.COUNTER.idFromName(name));
      return Response.json(await stub.callSelf());
    }

    if (url.pathname === "/do/abort") {
      const name = url.searchParams.get("name");
      const id = env.COUNTER.idFromName(name);
      const stub = env.COUNTER.get(id);
      let abortMessage = null;
      try {
        await stub.triggerAbort();
      } catch (err) {
        abortMessage = String(err);
      }
      let retainedStubError = null;
      try {
        await stub.increment();
      } catch (err) {
        retainedStubError = String(err);
      }
      return Response.json({
        aborted: abortMessage !== null,
        message: abortMessage,
        retainedStubError,
      });
    }

    if (url.pathname === "/do/string-then-named") {
      const name = url.searchParams.get("name");
      const namedId = env.COUNTER.idFromName(name);
      const stringStub = env.COUNTER.get(env.COUNTER.idFromString(namedId.toString()));
      const fromString = await stringStub.increment();
      try {
        await stringStub.triggerAbort();
      } catch {}
      const namedStub = env.COUNTER.get(namedId);
      const fromNamed = await namedStub.increment();
      return Response.json({
        fromStringName: fromString.idName ?? null,
        fromNamedName: fromNamed.idName ?? null,
      });
    }

    if (url.pathname === "/do/alarm") {
      const name = url.searchParams.get("name");
      const cb = url.searchParams.get("cb");
      const stub = env.COUNTER.get(env.COUNTER.idFromName(name));
      return Response.json(await stub.scheduleAlarm(cb));
    }

    if (url.pathname === "/do/ws") {
      const name = url.searchParams.get("name") || "ws-do";
      const stub = env.COUNTER.get(env.COUNTER.idFromName(name));
      return stub.fetch(new Request("http://do/ws", request));
    }

    if (url.pathname === "/cache") {
      const key = url.searchParams.get("key") || "k";
      const write = url.searchParams.get("write");
      const barrier = url.searchParams.get("barrier");
      let populated = false;
      const value = await env.CACHE.read(key, async () => {
        populated = true;
        return { value: write ?? getIsolateId() };
      });
      if (barrier) {
        const res = await fetch(barrier);
        await res.text();
      }
      return Response.json({ isolateId: getIsolateId(), value, populated });
    }

    return new Response("not found", { status: 404 });
  },
};
`;

function makeConfig(storageDir) {
  return `using Workerd = import "/workerd/workerd.capnp";

const config :Workerd.Config = (
  services = [
    ( name = "internet",
      network = ( allow = ["public", "private"] ) ),
    ( name = "storage",
      disk = ( path = ${JSON.stringify(storageDir)}, writable = true ) ),
    ( name = "main",
      worker = (
        modules = [
          ( name = "worker.js", esModule = embed "worker.js" ),
        ],
        compatibilityDate = "2026-01-01",
        durableObjectNamespaces = [
          ( className = "Counter", uniqueKey = "counter-ns", enableSql = true ),
        ],
        durableObjectStorage = ( localDisk = "storage" ),
        bindings = [
          ( name = "COUNTER", durableObjectNamespace = "Counter" ),
          ( name = "CACHE", memoryCache = (
              id = "shared-cache",
              limits = (
                maxKeys = 16,
                maxValueSize = 1024,
                maxTotalValueSize = 4096,
              ),
            ) ),
        ],
      ) ),
  ],
  sockets = [
    ( name = "http",
      address = "127.0.0.1:0",
      http = (),
      service = "main" ),
  ],
);
`;
}

// A tiny HTTP server with a 2-party barrier (/barrier) and an alarm callback catcher (/alarm-cb).
async function startHelperServer() {
  let barrierWaiters = [];
  let alarmResolve;
  const alarmFired = new Promise((resolve) => {
    alarmResolve = resolve;
  });

  const server = http.createServer((req, res) => {
    if (req.url === '/barrier') {
      barrierWaiters.push(res);
      if (barrierWaiters.length === 2) {
        const toRelease = barrierWaiters;
        barrierWaiters = [];
        for (const r of toRelease) {
          r.writeHead(200);
          r.end('released');
        }
      }
      return;
    }
    if (req.url === '/alarm-cb') {
      let body = '';
      req.on('data', (chunk) => {
        body += chunk;
      });
      req.on('end', () => {
        res.writeHead(200);
        res.end('ok');
        alarmResolve(JSON.parse(body));
      });
      return;
    }
    res.writeHead(404);
    res.end();
  });

  await new Promise((resolve) => server.listen(0, '127.0.0.1', resolve));
  const { port } = server.address();
  return {
    port,
    alarmFired,
    close: () => new Promise((resolve) => server.close(resolve)),
  };
}

// Performs an HTTP GET over a fresh TCP connection (Connection: close) so concurrent calls are
// guaranteed to use distinct connections and exercise multiple stateless worker threads.
function freshGetJson(port, path) {
  return new Promise((resolve, reject) => {
    const req = http.get(
      {
        host: '127.0.0.1',
        port,
        path,
        agent: false,
        headers: { Connection: 'close' },
      },
      (res) => {
        let body = '';
        res.setEncoding('utf8');
        res.on('data', (chunk) => {
          body += chunk;
        });
        res.on('end', () => {
          if (res.statusCode !== 200) {
            reject(new Error(`HTTP ${res.statusCode} for ${path}: ${body}`));
            return;
          }
          try {
            resolve(JSON.parse(body));
          } catch (err) {
            reject(err);
          }
        });
      }
    );
    req.on('error', reject);
  });
}

test('workerd serve --multithreaded replicates Workers and shards DOs across bounded threads', async () => {
  const dir = await mkdtemp(join(tmpdir(), 'workerd-mt-'));
  const storageDir = join(dir, 'storage');
  await mkdir(storageDir);
  await writeFile(join(dir, 'worker.js'), WORKER_JS);
  const configPath = join(dir, 'config.capnp');
  await writeFile(configPath, makeConfig(storageDir));

  const helper = await startHelperServer();
  const harness = new WorkerdServerHarness({
    workerdBinary: env.WORKERD_BINARY,
    workerdConfig: configPath,
    listenPortNames: ['http'],
    extraArgs: ['--multithreaded', '--experimental'],
    inspector: false,
  });

  let stopped = false;
  try {
    await harness.start();
    const port = await harness.getListenPort('http');

    // 1. Replicated stateless Workers: two simultaneously in-flight connections run on two
    //    distinct stateless threads with distinct V8 isolates.
    const barrierUrl = encodeURIComponent(
      `http://127.0.0.1:${helper.port}/barrier`
    );
    const [statelessA, statelessB] = await Promise.all([
      freshGetJson(port, `/isolate?barrier=${barrierUrl}`),
      freshGetJson(port, `/isolate?barrier=${barrierUrl}`),
    ]);
    assert.ok(statelessA.isolateId);
    assert.ok(statelessB.isolateId);
    assert.notEqual(
      statelessA.isolateId,
      statelessB.isolateId,
      'two concurrent stateless connections should run on distinct replicated Worker isolates'
    );

    // 2. Single-thread DO affinity & serialized SQLite state: 20 concurrent requests from multiple
    //    stateless threads all route to the single dedicated thread for counter-a.
    const results = await Promise.all(
      Array.from({ length: 20 }, () =>
        freshGetJson(port, '/do/inc?name=counter-a')
      )
    );
    const doAIds = new Set(results.map((r) => r.isolateId));
    assert.equal(
      doAIds.size,
      1,
      'all requests to the same DO must execute on the same dedicated isolate'
    );
    const doAIsolate = results[0].isolateId;
    for (const r of results) {
      assert.equal(r.idName, 'counter-a');
    }
    const memCounts = results.map((r) => r.memCount).sort((a, b) => a - b);
    const sqlCounts = results.map((r) => r.sqlCount).sort((a, b) => a - b);
    assert.deepEqual(
      memCounts,
      Array.from({ length: 20 }, (_, i) => i + 1)
    );
    assert.deepEqual(
      sqlCounts,
      Array.from({ length: 20 }, (_, i) => i + 1)
    );

    // 3. Durable Objects in a namespace scale across multiple shard isolates while keeping the
    //    number of isolates per DO namespace bounded to `availableParallelism().clamp(2, 64)`.
    const maxExpectedIsolates = Math.min(
      64,
      Math.max(2, availableParallelism())
    );
    const probeCount = maxExpectedIsolates + 8;
    const probeResults = await Promise.all(
      Array.from({ length: probeCount }, (_, i) =>
        freshGetJson(port, `/do/inc?name=counter-shard-${i}`)
      )
    );
    const doIsolates = new Set([doAIsolate]);
    let doBName = null;
    let doBRes = null;
    for (let i = 0; i < probeCount; i++) {
      const r = probeResults[i];
      const name = `counter-shard-${i}`;
      assert.equal(r.idName, name);
      assert.equal(r.memCount, 1);
      assert.equal(r.sqlCount, 1);
      doIsolates.add(r.isolateId);
      if (doBName === null && r.isolateId !== doAIsolate) {
        doBName = name;
        doBRes = r;
      }
    }
    assert.ok(
      doIsolates.size >= 2,
      `expected Durable Objects to span multiple shard isolates, saw ${doIsolates.size}`
    );
    assert.ok(
      doIsolates.size <= maxExpectedIsolates,
      `DO namespace isolate count (${doIsolates.size}) exceeded per-namespace cap (${maxExpectedIsolates})`
    );
    assert.ok(
      doBName !== null && doBRes !== null,
      'expected at least one probed DO on a different shard isolate from counter-a'
    );

    // 4. JS RPC to a DO, DO-to-DO cross-thread RPC, and DO self-call.
    const rpcAdd = await freshGetJson(
      port,
      '/do/rpc-add?name=counter-a&a=17&b=25'
    );
    assert.equal(rpcAdd.sum, 42);
    assert.equal(rpcAdd.isolateId, doAIsolate);

    const crossDo = await freshGetJson(
      port,
      `/do/call-other?from=counter-a&to=${doBName}`
    );
    assert.equal(crossDo.callerIsolateId, doAIsolate);
    assert.equal(crossDo.other.isolateId, doBRes.isolateId);
    assert.equal(crossDo.other.memCount, 2);
    assert.equal(crossDo.other.sqlCount, 2);

    // Reverse DO-to-DO call establishes mutual cached RPC sessions between counter-a and doBName,
    // also verifying that SIGTERM tears down bidirectional DO-to-DO caches cleanly without hanging.
    const reverseCrossDo = await freshGetJson(
      port,
      `/do/call-other?from=${doBName}&to=counter-a`
    );
    assert.equal(reverseCrossDo.callerIsolateId, doBRes.isolateId);
    assert.equal(reverseCrossDo.other.isolateId, doAIsolate);
    assert.equal(reverseCrossDo.other.memCount, 21);
    assert.equal(reverseCrossDo.other.sqlCount, 21);

    const selfCall = await freshGetJson(port, '/do/call-self?name=counter-a');
    assert.equal(selfCall.callerIsolateId, doAIsolate);
    assert.equal(selfCall.selfResult.isolateId, doAIsolate);
    assert.equal(selfCall.selfResult.sum, 42);

    // 4b. ctx.abort() breaks the DO container: a retained stub stays broken with the abort
    //     reason until replaced, while a fresh stub recovers with a fresh container (memCount
    //     resets to 1, SQLite persists at 22).
    const aborted = await freshGetJson(port, '/do/abort?name=counter-a');
    assert.equal(aborted.aborted, true);
    assert.ok(
      aborted.retainedStubError?.includes('intentional-test-abort'),
      `expected retained stub to stay broken with abort reason, got ${aborted.retainedStubError}`
    );
    const afterAbort = await freshGetJson(port, '/do/inc?name=counter-a');
    assert.equal(afterAbort.isolateId, doAIsolate);
    assert.equal(afterAbort.memCount, 1);
    assert.equal(afterAbort.sqlCount, 22);

    // 4c. An idFromString() stub followed by an idFromName() stub on the same caller after
    //     ctx.abort() gets its own loopback session and preserves ctx.id.name.
    const stringThenNamed = await freshGetJson(
      port,
      '/do/string-then-named?name=named-after-string'
    );
    assert.equal(stringThenNamed.fromStringName, null);
    assert.equal(stringThenNamed.fromNamedName, 'named-after-string');

    // 5. Alarms scheduled on a DO thread fire via the coordinator back on that same DO thread.
    const alarmCb = encodeURIComponent(
      `http://127.0.0.1:${helper.port}/alarm-cb`
    );
    const scheduled = await freshGetJson(
      port,
      `/do/alarm?name=alarm-do&cb=${alarmCb}`
    );
    assert.equal(scheduled.scheduled, true);
    const fired = await helper.alarmFired;
    assert.equal(fired.idName, 'alarm-do');
    assert.equal(fired.isolateId, scheduled.isolateId);

    // 6. Empty DO name (`idFromName("")`) preserves `ctx.id.name === ""` across threads.
    const emptyNameRes = await freshGetJson(port, '/do/inc?name=');
    assert.equal(emptyNameRes.idName, '');
    assert.equal(emptyNameRes.memCount, 1);

    // 7. WebSocket proxied from a stateless thread to a Durable Object thread.
    const wsReply = await new Promise((resolve, reject) => {
      const ws = new WebSocket(`ws://127.0.0.1:${port}/do/ws?name=counter-a`);
      let reply = null;
      ws.addEventListener('open', () => ws.send('hello'));
      ws.addEventListener('message', (event) => {
        reply = String(event.data);
        ws.close();
      });
      ws.addEventListener('close', () => resolve(reply));
      ws.addEventListener('error', (err) => reject(err));
    });
    assert.equal(wsReply, `echo:hello:${doAIsolate}`);

    // 8. Named memoryCache bindings share state across replicated stateless threads.
    const cacheWrite = await freshGetJson(
      port,
      '/cache?key=shared-key&write=from-process-cache'
    );
    assert.equal(cacheWrite.value, 'from-process-cache');
    assert.equal(cacheWrite.populated, true);
    const [cacheReadA, cacheReadB] = await Promise.all([
      freshGetJson(port, `/cache?key=shared-key&barrier=${barrierUrl}`),
      freshGetJson(port, `/cache?key=shared-key&barrier=${barrierUrl}`),
    ]);
    assert.notEqual(
      cacheReadA.isolateId,
      cacheReadB.isolateId,
      'two concurrent cache readers should execute on distinct stateless isolates'
    );
    assert.equal(cacheReadA.value, 'from-process-cache');
    assert.equal(cacheReadB.value, 'from-process-cache');
    assert.equal(cacheReadA.populated, false);
    assert.equal(cacheReadB.populated, false);

    // 9. Connection: close churn stays bounded to the stateless thread cap without hitting EMFILE.
    const churnIsolates = new Set();
    await Promise.all(
      Array.from({ length: 32 }, async () => {
        for (let i = 0; i < 8; i++) {
          const res = await freshGetJson(port, '/isolate');
          assert.ok(res.isolateId);
          churnIsolates.add(res.isolateId);
        }
      })
    );
    // Step 8 proves isolate replication with an explicit barrier; here we only verify that
    // connection churn stays within the stateless thread cap (under fast scheduling a short
    // `/isolate` request can finish before the next dispatch, reusing a single idle thread).
    assert.ok(
      churnIsolates.size >= 1 && churnIsolates.size <= maxExpectedIsolates,
      `stateless isolate count (${churnIsolates.size}) outside [1, ${maxExpectedIsolates}]`
    );

    // 10. Clean SIGTERM shutdown (code 0, not SIGKILL). On Windows, Node's child.kill('SIGTERM')
    //     terminates the process via TerminateProcess so exit code is null.
    const [code, signal] = await harness.stop();
    stopped = true;
    if (platform !== 'win32') {
      assert.equal(
        code,
        0,
        'workerd --multithreaded should exit cleanly on SIGTERM'
      );
      assert.equal(signal, null);
    }
  } finally {
    if (!stopped) {
      await harness.stop();
    }
    await helper.close();
    await rm(dir, { recursive: true, force: true });
  }
});

test('workerd serve --multithreaded rejects --inspector-addr', async () => {
  const dir = await mkdtemp(join(tmpdir(), 'workerd-mt-insp-'));
  const storageDir = join(dir, 'storage');
  await mkdir(storageDir);
  await writeFile(join(dir, 'worker.js'), WORKER_JS);
  const configPath = join(dir, 'config.capnp');
  await writeFile(configPath, makeConfig(storageDir));

  try {
    await assert.rejects(
      execFileAsync(env.WORKERD_BINARY, [
        'serve',
        '--multithreaded',
        '--inspector-addr=127.0.0.1:0',
        configPath,
      ]),
      (err) => {
        assert.notEqual(err.code, 0);
        const output = `${err.stdout ?? ''}\n${err.stderr ?? ''}`;
        assert.match(output, /--multithreaded.*--inspector-addr/i);
        return true;
      }
    );
  } finally {
    await rm(dir, { recursive: true, force: true });
  }
});

test('workerd serve --multithreaded rejects inMemory Durable Object storage', async () => {
  const dir = await mkdtemp(join(tmpdir(), 'workerd-mt-inmem-'));
  await writeFile(join(dir, 'worker.js'), WORKER_JS);
  const configPath = join(dir, 'config.capnp');
  await writeFile(
    configPath,
    `using Workerd = import "/workerd/workerd.capnp";

const config :Workerd.Config = (
  services = [
    ( name = "main",
      worker = (
        modules = [
          ( name = "worker.js", esModule = embed "worker.js" ),
        ],
        compatibilityDate = "2026-01-01",
        durableObjectNamespaces = [
          ( className = "Counter", uniqueKey = "counter-ns" ),
        ],
        durableObjectStorage = ( inMemory = void ),
        bindings = [
          ( name = "COUNTER", durableObjectNamespace = "Counter" ),
        ],
      ) ),
  ],
  sockets = [
    ( name = "http",
      address = "127.0.0.1:0",
      http = (),
      service = "main" ),
  ],
);
`
  );

  try {
    await assert.rejects(
      execFileAsync(env.WORKERD_BINARY, [
        'serve',
        '--multithreaded',
        configPath,
      ]),
      (err) => {
        assert.notEqual(err.code, 0);
        const output = `${err.stdout ?? ''}\n${err.stderr ?? ''}`;
        assert.match(output, /--multithreaded.*inMemory/i);
        return true;
      }
    );
  } finally {
    await rm(dir, { recursive: true, force: true });
  }
});
