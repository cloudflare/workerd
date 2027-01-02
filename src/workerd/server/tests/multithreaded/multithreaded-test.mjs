// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

import assert from 'node:assert/strict';
import { execFile } from 'node:child_process';
import http from 'node:http';
import net from 'node:net';
import { mkdtemp, mkdir, rm, writeFile } from 'node:fs/promises';
import { availableParallelism, tmpdir } from 'node:os';
import { join } from 'node:path';
import { env, platform } from 'node:process';
import { test as nodeTest } from 'node:test';
import { promisify } from 'node:util';

import { WorkerdServerHarness } from '../server-harness.mjs';

// Each heavy case boots one or more multithreaded `workerd serve` processes
// (which can take tens of seconds under ASan/TSan debug builds), so Bazel
// shards the cases (`shard_count`): each shard runs every SHARDS-th declared
// case starting at SHARD.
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

const execFileAsync = promisify(execFile);

assert.ok(env.WORKERD_BINARY, 'WORKERD_BINARY must be set');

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

// Each object holds its peer's stub and has active subrequests when the server shuts down.
class ProtectedCounter extends DurableObject {
  count = 0;
  timer = setInterval(() => {}, 60000);
  background = false;

  fetch(request) {
    if (new URL(request.url).pathname === "/hold") {
      return new Promise(() => {});
    }
    if (!this.background) {
      this.background = true;
      this.ctx.waitUntil(this.peer.fetch("http://do/hold").catch(() => {}));
      if (this.self) {
        this.ctx.waitUntil(this.self.fetch("http://do/hold").catch(() => {}));
      }
    }
    return Response.json({ count: ++this.count, isolateId: getIsolateId() });
  }
}

export class Resident extends ProtectedCounter {
  peer = this.env.LOCAL.get("local");
  self = this.env.RESIDENT.get(this.ctx.id);
}

export class Local extends ProtectedCounter {
  peer = this.env.RESIDENT.getByName("resident");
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

    if (url.pathname === "/resident") {
      const stub = url.searchParams.has("local")
        ? env.LOCAL.get("local")
        : env.RESIDENT.getByName("resident");
      const barrier = url.searchParams.get("barrier");
      if (barrier) await (await fetch(barrier)).text();
      const state = await (await stub.fetch("http://do/")).json();
      try {
        await unsafe.evict(stub);
      } catch (err) {
        return Response.json({ ...state, caller: getIsolateId(), error: err.message });
      }
      throw new Error("evicted a protected namespace");
    }

    if (url.pathname === "/dynamic") {
      const worker = env.LOADER.get("inspector", () => ({
        compatibilityDate: "2026-01-01",
        allowExperimental: true,
        compatibilityFlags: ["nodejs_compat", "enable_nodejs_inspector_local_dev"],
        mainModule: "main.js",
        modules: { "main.js": "export default {}" },
      }));
      try {
        return await worker.getEntrypoint().fetch(request);
      } catch (err) {
        return Response.json({ error: err.message });
      }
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
        compatibilityFlags = ["experimental", "unsafe_module"],
        durableObjectNamespaces = [
          ( className = "Resident", uniqueKey = "resident", preventEviction = true ),
          ( className = "Local", ephemeralLocal = void, preventEviction = true ),
          ( className = "Counter", uniqueKey = "counter-ns", enableSql = true ),
        ],
        durableObjectStorage = ( localDisk = "storage" ),
        bindings = [
          ( name = "RESIDENT", durableObjectNamespace = "Resident" ),
          ( name = "LOCAL", durableObjectNamespace = "Local" ),
          ( name = "LOADER", workerLoader = () ),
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

// A tiny HTTP server with an N-party barrier (/barrier) and an alarm callback catcher (/alarm-cb).
async function startHelperServer(barrierSize = 2) {
  let barrierWaiters = [];
  let alarmResolve;
  const alarmFired = new Promise((resolve) => {
    alarmResolve = resolve;
  });

  const server = http.createServer((req, res) => {
    if (req.url === '/barrier') {
      barrierWaiters.push(res);
      if (barrierWaiters.length === barrierSize) {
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
function freshGetJson(port, path, timeoutMs = 15_000) {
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
    req.setTimeout(timeoutMs, () => {
      req.destroy(new Error(`HTTP GET ${path} timed out after ${timeoutMs}ms`));
    });
    req.on('error', reject);
  });
}

// Decodes a complete HTTP/1.1 chunked body from `buf`, returning `null` if more data is needed.
function tryDecodeChunkedBody(buf) {
  const parts = [];
  let offset = 0;
  while (offset < buf.length) {
    const lineEnd = buf.indexOf('\r\n', offset);
    if (lineEnd === -1) return null;
    const sizeText = buf
      .subarray(offset, lineEnd)
      .toString('ascii')
      .split(';', 1)[0]
      .trim();
    if (!/^[0-9a-fA-F]+$/.test(sizeText)) {
      return buf.toString('utf8');
    }
    const size = Number.parseInt(sizeText, 16);
    offset = lineEnd + 2;
    if (size === 0) {
      if (buf.subarray(offset, offset + 2).toString('ascii') === '\r\n') {
        return Buffer.concat(parts).toString('utf8');
      }
      const trailerEnd = buf.indexOf('\r\n\r\n', offset);
      if (trailerEnd === -1) return null;
      return Buffer.concat(parts).toString('utf8');
    }
    if (buf.length < offset + size + 2) return null;
    parts.push(buf.subarray(offset, offset + size));
    offset += size + 2;
  }
  return null;
}

// Sends one HTTP/1.1 keep-alive GET over an existing TCP socket and waits for a complete
// 200 JSON response without `Connection: close`, bounded by `timeoutMs`.
function sendKeepAliveGet(socket, port, path = '/isolate', timeoutMs = 15_000) {
  return new Promise((resolve, reject) => {
    if (socket.destroyed || socket.readableEnded || socket.writableEnded) {
      const err = new Error(
        `keep-alive socket already closed before GET ${path} ` +
          `(destroyed=${socket.destroyed}, ` +
          `readableEnded=${socket.readableEnded}, ` +
          `writableEnded=${socket.writableEnded})`
      );
      socket.destroy();
      reject(err);
      return;
    }

    let buf = Buffer.alloc(0);
    let settled = false;
    let non200Head = null;

    const cleanup = () => {
      clearTimeout(timer);
      socket.off('data', onData);
      socket.off('error', fail);
      socket.off('close', onClose);
      socket.off('end', onEnd);
    };

    const fail = (err) => {
      if (settled) return;
      settled = true;
      cleanup();
      socket.destroy();
      reject(err);
    };

    const failNon200 = (head, body) => {
      const suffix = body ? `\n${body}` : '';
      fail(
        new Error(`unexpected keep-alive status for ${path}: ${head}${suffix}`)
      );
    };

    const bufferedBody = () => {
      const headerEnd = buf.indexOf('\r\n\r\n');
      return headerEnd === -1
        ? ''
        : buf.subarray(headerEnd + 4).toString('utf8');
    };

    const timer = setTimeout(() => {
      if (non200Head !== null) {
        failNon200(non200Head, bufferedBody());
        return;
      }
      fail(new Error(`keep-alive request timed out after ${timeoutMs}ms`));
    }, timeoutMs);

    const onClose = () => {
      if (non200Head !== null) {
        failNon200(non200Head, bufferedBody());
        return;
      }
      fail(new Error('keep-alive socket closed before response completed'));
    };

    const onEnd = () => {
      if (non200Head !== null) {
        failNon200(non200Head, bufferedBody());
        return;
      }
      fail(new Error('keep-alive socket ended before response completed'));
    };

    const onData = (chunk) => {
      buf = Buffer.concat([buf, chunk]);
      const headerEnd = buf.indexOf('\r\n\r\n');
      if (headerEnd === -1) return;
      const head = buf.subarray(0, headerEnd).toString('utf8');
      const statusMatch = head.match(/^HTTP\/1\.1 (\d+)/);
      const lenMatch = head.match(/^content-length:\s*(\d+)/im);
      if (!statusMatch || Number(statusMatch[1]) !== 200) {
        non200Head = head;
        const rawBody = buf.subarray(headerEnd + 4);
        if (lenMatch) {
          const expectedBodyLen = Number(lenMatch[1]);
          if (rawBody.length < expectedBodyLen) return;
          failNon200(
            head,
            rawBody.subarray(0, expectedBodyLen).toString('utf8')
          );
          return;
        }
        if (/^transfer-encoding:.*\bchunked\b/im.test(head)) {
          const decoded = tryDecodeChunkedBody(rawBody);
          if (decoded === null) return;
          failNon200(head, decoded);
          return;
        }
        if (/^connection:\s*close\b/im.test(head)) {
          return;
        }
        failNon200(head, rawBody.toString('utf8'));
        return;
      }
      if (/^connection:\s*close\b/im.test(head)) {
        fail(new Error(`server closed keep-alive connection: ${head}`));
        return;
      }
      if (!lenMatch) {
        fail(new Error(`missing Content-Length header: ${head}`));
        return;
      }
      const expectedTotal = headerEnd + 4 + Number(lenMatch[1]);
      if (buf.length < expectedTotal) return;
      const body = buf.subarray(headerEnd + 4, expectedTotal).toString('utf8');
      let parsed;
      try {
        parsed = JSON.parse(body);
      } catch (err) {
        fail(err);
        return;
      }
      settled = true;
      cleanup();
      resolve(parsed);
    };

    socket.on('error', fail);
    socket.on('close', onClose);
    socket.on('end', onEnd);
    socket.on('data', onData);
    socket.write(
      `GET ${path} HTTP/1.1\r\nHost: 127.0.0.1:${port}\r\nConnection: keep-alive\r\n\r\n`,
      (err) => {
        if (err) fail(err);
      }
    );
  });
}

// Opens a raw HTTP/1.1 keep-alive TCP socket, completes one GET /isolate request so the server
// has accepted and routed the connection onto a worker thread, and returns the live idle socket.
function openIdleKeepAlive(
  port,
  { path = '/isolate', timeoutMs = 15_000, track = null } = {}
) {
  return new Promise((resolve, reject) => {
    const socket = net.createConnection({ host: '127.0.0.1', port });
    if (track) track.push(socket);
    let settled = false;

    const fail = (err) => {
      if (settled) return;
      settled = true;
      clearTimeout(timer);
      socket.destroy();
      reject(err);
    };

    const timer = setTimeout(() => {
      fail(new Error(`keep-alive connect timed out after ${timeoutMs}ms`));
    }, timeoutMs);

    const onClose = () => {
      fail(new Error('keep-alive socket closed before connecting'));
    };

    socket.once('error', fail);
    socket.once('close', onClose);

    socket.once('connect', () => {
      clearTimeout(timer);
      socket.off('error', fail);
      socket.off('close', onClose);
      sendKeepAliveGet(socket, port, path, timeoutMs).then(
        (body) => {
          settled = true;
          // Ignore late errors after test cleanup destroys the socket.
          socket.on('error', () => {});
          resolve({ socket, body, lastActiveAt: Date.now() });
        },
        (err) => {
          settled = true;
          reject(err);
        }
      );
    });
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
  const minLoops = Math.min(64, Math.max(2, availableParallelism()));
  const harness = new WorkerdServerHarness({
    workerdBinary: env.WORKERD_BINARY,
    workerdConfig: configPath,
    listenPortNames: ['http'],
    extraArgs: [
      '--multithreaded',
      ...(availableParallelism() < 2 ? ['--loops=2'] : []),
      '--experimental',
    ],
    inspector: false,
    captureStderr: true,
  });

  let stopped = false;
  const keepAliveSockets = [];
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
    //    number of isolates per DO namespace bounded to `minLoops` (at least 2 on 1-CPU runners).
    const maxExpectedIsolates = minLoops;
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

    // 10. Hold 300 simultaneous process-wide idle keep-alive connections and verify new HTTP
    //     requests continue to be accepted and served cleanly while all 300 remain live. Open in
    //     bounded batches of 32 so macOS/Windows `SOMAXCONN = 128` listen backlogs do not drop or
    //     retry SYNs, and refresh any held socket approaching hyper's 15 s `header_timeout` so a
    //     slow CI runner cannot trip legitimate idle expiry during setup.
    const IDLE_KEEP_ALIVE_COUNT = 300;
    const OPEN_BATCH_SIZE = 32;
    const KEEP_ALIVE_REFRESH_MS = 5_000;
    const opened = [];
    let unexpectedKeepAliveClosures = 0;
    const onUnexpectedClose = () => {
      unexpectedKeepAliveClosures += 1;
    };
    while (opened.length < IDLE_KEEP_ALIVE_COUNT) {
      const batchSize = Math.min(
        OPEN_BATCH_SIZE,
        IDLE_KEEP_ALIVE_COUNT - opened.length
      );
      const batch = await Promise.all(
        Array.from({ length: batchSize }, () =>
          openIdleKeepAlive(port, { track: keepAliveSockets })
        )
      );
      for (const entry of batch) {
        const { socket, body } = entry;
        assert.ok(body.isolateId);
        assert.equal(socket.destroyed, false);
        assert.equal(socket.readableEnded, false);
        assert.equal(socket.writableEnded, false);
        socket.once('end', onUnexpectedClose);
        socket.once('close', onUnexpectedClose);
        opened.push(entry);
      }
      const now = Date.now();
      const stale = opened.filter(
        (entry) => now - entry.lastActiveAt >= KEEP_ALIVE_REFRESH_MS
      );
      if (stale.length > 0) {
        await Promise.all(
          stale.map(async (entry) => {
            const refreshed = await sendKeepAliveGet(entry.socket, port);
            assert.equal(refreshed.isolateId, entry.body.isolateId);
            entry.lastActiveAt = Date.now();
          })
        );
      }
    }
    assert.equal(keepAliveSockets.length, IDLE_KEEP_ALIVE_COUNT);

    // While all 300 keep-alive connections remain open and idle, issue fresh requests to both
    // stateless Workers and a Durable Object.
    const [freshStateless, freshDo] = await Promise.all([
      freshGetJson(port, '/isolate'),
      freshGetJson(port, '/do/inc?name=counter-a'),
    ]);
    assert.ok(freshStateless.isolateId);
    assert.equal(freshDo.isolateId, doAIsolate);
    assert.equal(freshDo.sqlCount, 23);

    // Confirm none of the 300 held sockets were closed by the server and that a held socket can
    // still serve another request on the same keep-alive connection.
    assert.equal(
      unexpectedKeepAliveClosures,
      0,
      'held keep-alive sockets must remain open while fresh requests are served'
    );
    for (const socket of keepAliveSockets) {
      assert.equal(socket.destroyed, false);
      assert.equal(socket.readableEnded, false);
      assert.equal(socket.writableEnded, false);
      socket.off('end', onUnexpectedClose);
      socket.off('close', onUnexpectedClose);
    }
    // Pick a second held socket on a distinct worker isolate before refreshing so both sockets
    // retained for Step 11 start with a fresh idle timer. Step 11 cannot rely on two fresh
    // connections landing on distinct threads while 300 keep-alive sockets are still closing
    // asynchronously on worker threads (which can transiently skew Spread's least-loaded pick).
    const otherCaller = opened.findLast(
      (entry) => entry.body.isolateId !== opened[0].body.isolateId
    );
    assert.ok(
      otherCaller,
      'expected held keep-alive sockets to span at least two worker isolates'
    );
    const lastEntry = opened[opened.length - 1];
    if (lastEntry !== otherCaller) {
      const reusedLast = await sendKeepAliveGet(lastEntry.socket, port);
      assert.equal(reusedLast.isolateId, lastEntry.body.isolateId);
    }
    const [reusedFirst, reusedOther] = await Promise.all([
      sendKeepAliveGet(opened[0].socket, port),
      sendKeepAliveGet(otherCaller.socket, port),
    ]);
    assert.equal(reusedFirst.isolateId, opened[0].body.isolateId);
    assert.equal(reusedOther.isolateId, otherCaller.body.isolateId);

    const residentCallers = [opened[0], otherCaller];
    const kept = new Set(residentCallers.map((entry) => entry.socket));
    for (const socket of keepAliveSockets.splice(0)) {
      if (kept.has(socket)) {
        keepAliveSockets.push(socket);
      } else {
        socket.destroy();
      }
    }

    // 11. preventEviction DO namespaces (durable and ephemeral) reject unsafe.evict(stub), and
    //     dynamic workerLoader workers refuse unsupported multithreaded compatibility flags.
    //     Two callers on distinct threads guarantee at least one routed eviction per namespace.
    const residentKinds = ['durable', 'local'];
    for (const kind of residentKinds) {
      const path = `/resident?${kind}&barrier=${barrierUrl}`;
      const pair = await Promise.all([
        sendKeepAliveGet(residentCallers[0].socket, port, path),
        sendKeepAliveGet(residentCallers[1].socket, port, path),
      ]);
      assert.equal(pair[0].caller, residentCallers[0].body.isolateId);
      assert.equal(pair[1].caller, residentCallers[1].body.isolateId);
      assert.notEqual(pair[0].caller, pair[1].caller);
      assert.equal(pair[0].isolateId, pair[1].isolateId);
      assert.deepEqual(pair.map((r) => r.count).sort(), [1, 2]);
      for (const result of pair) {
        assert.match(result.error, /namespace has preventEviction set/);
      }
    }

    // Close the retained keep-alive sockets immediately after the barrier pairs, before the
    // follow-up checks and SIGTERM drain.
    for (const socket of keepAliveSockets.splice(0)) {
      socket.destroy();
    }

    for (const kind of residentKinds) {
      assert.equal((await freshGetJson(port, `/resident?${kind}`)).count, 3);
    }

    const result = await freshGetJson(port, '/dynamic');
    assert.match(
      result.error,
      /enable_nodejs_inspector_local_dev is not supported with --multithreaded/
    );

    // 12. Clean SIGTERM shutdown (code 0, not SIGKILL) with no leaked services. On Windows,
    //     Node's child.kill('SIGTERM') terminates the process via TerminateProcess so exit code is
    //     null.
    const [code, signal] = await harness.stop();
    stopped = true;
    if (platform !== 'win32') {
      assert.equal(
        code,
        0,
        'workerd --multithreaded should exit cleanly on SIGTERM'
      );
      assert.equal(signal, null);
      assert.doesNotMatch(
        harness.stderr,
        /a service leaked/,
        'workerd --multithreaded should break preventEviction stub cycles on shutdown'
      );
    }
  } finally {
    for (const socket of keepAliveSockets) {
      socket.destroy();
    }
    if (!stopped) {
      await harness.stop();
    }
    await helper.close();
    await rm(dir, { recursive: true, force: true });
  }
});

for (const [flag, pattern] of [
  ['--inspector-addr=127.0.0.1:0', /--multithreaded.*--inspector-addr/i],
  ['--python-save-snapshot', /--multithreaded.*--python-save-snapshot/i],
  [
    '--python-save-baseline-snapshot',
    /--multithreaded.*--python-save-baseline-snapshot/i,
  ],
]) {
  test(`workerd serve --multithreaded rejects ${flag}`, async () => {
    const dir = await mkdtemp(join(tmpdir(), 'workerd-mt-flag-'));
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
          '--loops=2',
          flag,
          configPath,
        ]),
        (err) => {
          assert.notEqual(err.code, 0);
          const output = `${err.stdout ?? ''}\n${err.stderr ?? ''}`;
          assert.match(output, pattern);
          return true;
        }
      );
    } finally {
      await rm(dir, { recursive: true, force: true });
    }
  });
}

for (const [feature, settings, reason] of [
  [
    'enable_nodejs_inspector_local_dev',
    'compatibilityFlags = ["nodejs_compat", "enable_nodejs_inspector_local_dev"]',
    'enable_nodejs_inspector_local_dev is not supported with --multithreaded.',
  ],
]) {
  test(`workerd serve --multithreaded refuses node-owned ${feature} before binding`, async (t) => {
    const dir = await mkdtemp(join(tmpdir(), 'workerd-mt-refused-'));
    t.after(() => rm(dir, { recursive: true, force: true }));
    const configPath = join(dir, 'config.capnp');
    // A socket with no address would itself fail if the server tried to bind it.
    await writeFile(
      configPath,
      `using Workerd = import "/workerd/workerd.capnp";
      const config :Workerd.Config = (
        services = [(name = "main", worker = (
          modules = [(name = "main.js", esModule = "throw new Error('top level ran')")],
          compatibilityDate = "2026-01-01",
          ${settings},
        ))],
        sockets = [(name = "http", http = (), service = "main")],
      );`
    );
    await assert.rejects(
      execFileAsync(env.WORKERD_BINARY, [
        'serve',
        '--experimental',
        '--multithreaded',
        '--loops=2',
        configPath,
      ]),
      (err) => {
        assert.equal(err.code, 1, err.stderr);
        assert.ok(err.stderr.includes(`service main: ${reason}`), err.stderr);
        assert.doesNotMatch(err.stderr, /top level ran|socket "http"/i);
        return true;
      }
    );
  });
}

test('workerd serve --multithreaded --loops=1 runs single-threaded and skips obstacle checks', async () => {
  const dir = await mkdtemp(join(tmpdir(), 'workerd-mt-loops1-'));
  await writeFile(
    join(dir, 'worker.js'),
    `import { DurableObject } from "cloudflare:workers";

let isolateId = null;
function getIsolateId() {
  if (isolateId === null) {
    isolateId = crypto.randomUUID();
  }
  return isolateId;
}

export class Counter extends DurableObject {
  async increment() {
    const next = ((await this.ctx.storage.get("n")) ?? 0) + 1;
    await this.ctx.storage.put("n", next);
    return { isolateId: getIsolateId(), count: next };
  }
}

export default {
  async fetch(request, env) {
    const url = new URL(request.url);
    if (url.pathname === "/isolate") {
      return Response.json({ isolateId: getIsolateId() });
    }
    if (url.pathname === "/do/inc") {
      const name = url.searchParams.get("name") ?? "default";
      const stub = env.COUNTER.get(env.COUNTER.idFromName(name));
      return Response.json(await stub.increment());
    }
    return new Response("not found", { status: 404 });
  },
};
`
  );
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
        compatibilityFlags = ["nodejs_compat", "enable_nodejs_inspector_local_dev"],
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

  // Both `--inspector-addr` (enabled by `inspector: true`) and `enable_nodejs_inspector_local_dev`
  // are multithreaded obstacles; `--loops=1` runs single-threaded and skips them.
  const harness = new WorkerdServerHarness({
    workerdBinary: env.WORKERD_BINARY,
    workerdConfig: configPath,
    listenPortNames: ['http'],
    extraArgs: ['--experimental', '--multithreaded', '--loops=1'],
    inspector: true,
  });

  let stopped = false;
  try {
    await harness.start();
    const inspectorPort = await harness.getListenInspectorPort();
    assert.ok(
      inspectorPort > 0,
      `expected --loops=1 to start inspector listener, got port ${inspectorPort}`
    );
    const port = await harness.getListenPort('http');

    const stateless = await freshGetJson(port, '/isolate');
    assert.ok(stateless.isolateId);
    const doResults = await Promise.all(
      Array.from({ length: 6 }, (_, i) =>
        freshGetJson(port, `/do/inc?name=single-${i}`)
      )
    );
    const isolates = new Set([
      stateless.isolateId,
      ...doResults.map((r) => r.isolateId),
    ]);
    assert.equal(
      isolates.size,
      1,
      `--loops=1 must run on a single isolate, saw ${isolates.size}`
    );

    const [code, signal] = await harness.stop();
    stopped = true;
    if (platform !== 'win32') {
      assert.equal(code, 0);
      assert.equal(signal, null);
    }
  } finally {
    if (!stopped) {
      await harness.stop();
    }
    await rm(dir, { recursive: true, force: true });
  }
});

test('workerd serve --multithreaded --loops overrides default worker thread count', async () => {
  // Check two distinct explicit counts (2 and 3) so the test proves `--loops` controls the worker
  // pool size regardless of host CPU count or cgroup CPU quota.
  for (const explicitLoops of [2, 3]) {
    const dir = await mkdtemp(
      join(tmpdir(), `workerd-mt-loops-${explicitLoops}-`)
    );
    const storageDir = join(dir, 'storage');
    await mkdir(storageDir);
    await writeFile(join(dir, 'worker.js'), WORKER_JS);
    const configPath = join(dir, 'config.capnp');
    await writeFile(configPath, makeConfig(storageDir));

    const helper = await startHelperServer(explicitLoops);
    const harness = new WorkerdServerHarness({
      workerdBinary: env.WORKERD_BINARY,
      workerdConfig: configPath,
      listenPortNames: ['http'],
      extraArgs: [
        '--multithreaded',
        `--loops=${explicitLoops}`,
        '--experimental',
      ],
      inspector: false,
    });

    let stopped = false;
    try {
      await harness.start();
      const port = await harness.getListenPort('http');

      const barrierUrl = encodeURIComponent(
        `http://127.0.0.1:${helper.port}/barrier`
      );
      const statelessResults = await Promise.all(
        Array.from({ length: explicitLoops }, () =>
          freshGetJson(port, `/isolate?barrier=${barrierUrl}`)
        )
      );
      const statelessIsolates = new Set(
        statelessResults.map((r) => r.isolateId)
      );
      assert.equal(
        statelessIsolates.size,
        explicitLoops,
        `--loops=${explicitLoops} must serve ${explicitLoops} concurrent stateless requests on ${explicitLoops} distinct isolates, saw ${statelessIsolates.size}`
      );

      const probeResults = await Promise.all(
        Array.from({ length: explicitLoops * 8 }, (_, i) =>
          freshGetJson(port, `/do/inc?name=counter-loop-${i}`)
        )
      );
      const doIsolates = new Set(probeResults.map((r) => r.isolateId));
      assert.equal(
        doIsolates.size,
        explicitLoops,
        `--loops=${explicitLoops} must shard DOs across exactly ${explicitLoops} isolates, saw ${doIsolates.size}`
      );
      const allIsolates = new Set([...statelessIsolates, ...doIsolates]);
      assert.equal(
        allIsolates.size,
        explicitLoops,
        `--loops=${explicitLoops} must stay bounded to ${explicitLoops} total worker isolates, saw ${allIsolates.size}`
      );

      const [code, signal] = await harness.stop();
      stopped = true;
      if (platform !== 'win32') {
        assert.equal(code, 0);
        assert.equal(signal, null);
      }
    } finally {
      if (!stopped) {
        await harness.stop();
      }
      await helper.close();
      await rm(dir, { recursive: true, force: true });
    }
  }
});

function getJsonWithAgent(port, path, agent, timeoutMs = 15_000) {
  return new Promise((resolve, reject) => {
    const req = http.get({ host: '127.0.0.1', port, path, agent }, (res) => {
      let body = '';
      res.setEncoding('utf8');
      res.on('data', (chunk) => {
        body += chunk;
      });
      res.on('end', () => {
        if (res.statusCode !== 200) {
          reject(new Error(`GET ${path} -> ${res.statusCode}: ${body}`));
          return;
        }
        resolve(JSON.parse(body));
      });
    });
    if (timeoutMs > 0) {
      req.setTimeout(timeoutMs, () => {
        req.destroy(new Error(`GET ${path} timed out after ${timeoutMs}ms`));
      });
    }
    req.on('error', reject);
  });
}

test('bundled queues, ratelimit, cron, and kv share process identity and test clock under --multithreaded', async () => {
  const dir = await mkdtemp(join(tmpdir(), 'workerd-mt-bundled-'));
  const queueStore = join(dir, 'queue-store');
  const cronStore = join(dir, 'cron-store');
  const kvStore = join(dir, 'kv-store');
  const appStore = join(dir, 'app-store');
  await mkdir(queueStore);
  await mkdir(cronStore);
  await mkdir(kvStore);
  await mkdir(appStore);

  const BUNDLED_APP_JS = `
import { DurableObject } from "cloudflare:workers";

let isolateId = null;
function getIsolateId() {
  return (isolateId ??= crypto.randomUUID());
}

export class Recorder extends DurableObject {
  #queues = [];
  #crons = [];

  recordQueue(bodies) {
    this.#queues.push(...bodies);
  }
  recordCron(event) {
    this.#crons.push(event);
  }
  snapshot() {
    return { queues: [...this.#queues], crons: [...this.#crons] };
  }
}

export default {
  async fetch(request, env) {
    const url = new URL(request.url);
    const recorder = env.RECORDER.get(env.RECORDER.idFromName("singleton"));
    if (url.pathname === "/no-bounce") {
      const counts = [];
      for (let i = 0; i < 12; i++) {
        const q = env["Q" + i];
        await q.send("m1");
        await q.send("m2");
        counts.push((await q.metrics()).backlogCount);
      }
      return Response.json({ isolateId: getIsolateId(), counts });
    }
    if (url.pathname === "/spread") {
      const barrier = url.searchParams.get("barrier");
      if (barrier) {
        const res = await fetch(barrier);
        await res.text();
      }
      await env.SPREAD0.send("s");
      const c0 = (await env.SPREAD0.metrics()).backlogCount;
      await env.SPREAD1.send("s");
      const c1 = (await env.SPREAD1.metrics()).backlogCount;
      return Response.json({ isolateId: getIsolateId(), counts: [c0, c1] });
    }
    if (url.pathname === "/queue/send-delayed") {
      const body = url.searchParams.get("body") ?? "d";
      const delaySeconds = Number(url.searchParams.get("delay") ?? 0);
      await env.DELAYED.send(body, { contentType: "text", delaySeconds });
      return Response.json({ isolateId: getIsolateId(), ok: true });
    }
    if (url.pathname === "/queues/clock") {
      const res = await env.QUEUES.fetch(
        "http://queues/clock" + url.search,
        { method: "POST" }
      );
      return Response.json({ isolateId: getIsolateId(), ...(await res.json()) });
    }
    if (url.pathname === "/ratelimit") {
      const key = url.searchParams.get("key") ?? "k";
      const { success } = await env.LIMITER.limit({ key });
      return Response.json({ isolateId: getIsolateId(), success });
    }
    if (url.pathname === "/ratelimit/clock") {
      const res = await env.RATELIMIT.fetch(
        "http://ratelimit/clock" + url.search,
        { method: "POST" }
      );
      return Response.json({ isolateId: getIsolateId(), ...(await res.json()) });
    }
    if (url.pathname === "/cron/clock") {
      const res = await env.CRON.fetch(
        "http://cron/clock" + url.search,
        { method: "POST" }
      );
      return Response.json({ isolateId: getIsolateId(), ...(await res.json()) });
    }
    if (url.pathname === "/kv/put") {
      const key = url.searchParams.get("key") ?? "k";
      const value = url.searchParams.get("value") ?? "v";
      const expirationTtl = Number(url.searchParams.get("ttl") ?? 60);
      await env.KV.put(key, value, { expirationTtl });
      return Response.json({ isolateId: getIsolateId(), ok: true });
    }
    if (url.pathname === "/kv/read") {
      const key = url.searchParams.get("key") ?? "k";
      const value = await env.KV.get(key);
      const listed = await env.KV.list();
      return Response.json({
        isolateId: getIsolateId(),
        value,
        keys: listed.keys.map((k) => k.name),
      });
    }
    if (url.pathname === "/kv/clock") {
      const res = await env.KV_WORKER.fetch(
        "http://kv/clock" + url.search,
        { method: "POST" }
      );
      return Response.json({ isolateId: getIsolateId(), status: res.status });
    }
    if (url.pathname === "/recorded") {
      return Response.json(await recorder.snapshot());
    }
    return new Response("not found", { status: 404 });
  },
  async queue(batch, env) {
    const recorder = env.RECORDER.get(env.RECORDER.idFromName("singleton"));
    await recorder.recordQueue(batch.messages.map((m) => m.body));
  },
  async scheduled(controller, env) {
    const recorder = env.RECORDER.get(env.RECORDER.idFromName("singleton"));
    await recorder.recordCron({
      cron: controller.cron,
      scheduledTime: controller.scheduledTime,
    });
  },
};
`;

  const queueBinding = (binding, name) =>
    `( name = "${binding}", queue = ( name = "queues", props = ( json = "{\\"queue\\": \\"${name}\\"}" ) ) )`;

  const qBindings = [
    ...Array.from({ length: 12 }, (_, i) => queueBinding(`Q${i}`, `q${i}`)),
    queueBinding('SPREAD0', 'spread0'),
    queueBinding('SPREAD1', 'spread1'),
    queueBinding('DELAYED', 'delayed'),
  ].join(',\n          ');

  const configPath = join(dir, 'config.capnp');
  await writeFile(join(dir, 'app.js'), BUNDLED_APP_JS);
  await writeFile(
    configPath,
    `using Workerd = import "/workerd/workerd.capnp";
const config :Workerd.Config = (
  services = [
    ( name = "internet", network = ( allow = ["public", "private"] ) ),
    ( name = "queue-store", disk = ( path = ${JSON.stringify(queueStore)}, writable = true ) ),
    ( name = "cron-store", disk = ( path = ${JSON.stringify(cronStore)}, writable = true ) ),
    ( name = "kv-store", disk = ( path = ${JSON.stringify(kvStore)}, writable = true ) ),
    ( name = "app-store", disk = ( path = ${JSON.stringify(appStore)}, writable = true ) ),
    ( name = "app",
      worker = (
        modules = [ ( name = "app.js", esModule = embed "app.js" ) ],
        compatibilityDate = "2026-01-01",
        globalOutbound = "internet",
        bindings = [
          ${qBindings},
          ( name = "QUEUES", service = "queues" ),
          ( name = "RATELIMIT", service = "ratelimit" ),
          ( name = "CRON", service = "cron" ),
          ( name = "KV", kvNamespace = ( name = "kv", props = ( json = "{\\"namespace\\": \\"mt\\"}" ) ) ),
          ( name = "KV_WORKER", service = ( name = "kv", props = ( json = "{\\"namespace\\": \\"mt\\"}" ) ) ),
          ( name = "LIMITER", service = (
              name = "ratelimit",
              entrypoint = "RateLimit",
              props = ( json = "{\\"namespace\\": \\"mt\\", \\"limit\\": 2, \\"period\\": 60}" ) ) ),
          ( name = "RECORDER", durableObjectNamespace = "Recorder" ),
        ],
        durableObjectNamespaces = [
          ( className = "Recorder", uniqueKey = "Recorder", enableSql = true ),
        ],
        durableObjectStorage = ( localDisk = "app-store" ),
      )
    ),
    ( name = "queues",
      worker = (
        modules = [ ( name = "queues.js", bundled = "/workerd/queues.js" ) ],
        compatibilityDate = "2026-01-01",
        compatibilityFlags = [ "service_binding_extra_handlers" ],
        bindings = [
          ( name = "SHARD", durableObjectNamespace = "QueueShard" ),
          ( name = "CONSUMERS", json = "{\\"delayed\\": {\\"consumer\\": \\"app\\", \\"maxBatchTimeout\\": 0}}" ),
          ( name = "app", service = "app" ),
          ( name = "CLUSTERED", json = "true" ),
          ( name = "TEST_CLOCK", json = "true" ),
        ],
        durableObjectNamespaces = [
          ( className = "QueueShard", uniqueKey = "QueueShard", enableSql = true ),
        ],
        durableObjectStorage = ( localDisk = "queue-store" ),
      )
    ),
    ( name = "ratelimit",
      worker = (
        modules = [ ( name = "ratelimit.js", bundled = "/workerd/ratelimit.js" ) ],
        compatibilityDate = "2026-01-01",
        bindings = [
          ( name = "TEST_CLOCK", json = "true" ),
        ],
      )
    ),
    ( name = "cron",
      worker = (
        modules = [ ( name = "cron.js", bundled = "/workerd/cron.js" ) ],
        compatibilityDate = "2026-01-01",
        compatibilityFlags = [ "service_binding_extra_handlers" ],
        bindings = [
          ( name = "SCHEDULE", durableObjectNamespace = "Schedule" ),
          ( name = "CRONS", json = "{\\"app\\": [\\"0 * * * *\\"]}" ),
          ( name = "app", service = "app" ),
          ( name = "TEST_CLOCK", json = "true" ),
        ],
        durableObjectNamespaces = [
          ( className = "Schedule", uniqueKey = "Schedule", enableSql = true ),
        ],
        durableObjectStorage = ( localDisk = "cron-store" ),
      )
    ),
    ( name = "kv",
      worker = (
        modules = [ ( name = "kv.js", bundled = "/workerd/kv.js" ) ],
        compatibilityDate = "2026-01-01",
        bindings = [
          ( name = "SHARD", durableObjectNamespace = "KVNamespace" ),
          ( name = "BLOBS", service = "kv-store" ),
          ( name = "TEST_CLOCK", json = "true" ),
        ],
        durableObjectNamespaces = [
          ( className = "KVNamespace", uniqueKey = "KVNamespace", enableSql = true ),
        ],
        durableObjectStorage = ( localDisk = "kv-store" ),
      )
    ),
  ],
  sockets = [ ( name = "http", address = "127.0.0.1:0", http = (), service = "app" ) ],
);
`
  );

  const helper = await startHelperServer(3);
  const harness = new WorkerdServerHarness({
    workerdBinary: env.WORKERD_BINARY,
    workerdConfig: configPath,
    listenPortNames: ['http'],
    extraArgs: ['--multithreaded', '--loops=3', '--experimental'],
    inspector: false,
    captureStderr: true,
  });

  let stopped = false;
  const agents = Array.from(
    { length: 3 },
    () => new http.Agent({ keepAlive: true, maxSockets: 1 })
  );
  try {
    await harness.start();
    const port = await harness.getListenPort('http');

    // 1. Distinct per-thread shard seeds + pin one keep-alive agent to each of the 3 loops:
    //    3 concurrent threads each send 1 message to SPREAD0 and SPREAD1. If all 3 shared a shard
    //    seed, their 3 serial DO enqueues on each single shard would yield max(count) === 3 for
    //    both queues; with independent random seeds across 1024 shards, all 3 colliding on both
    //    queues has p < 1e-12.
    const barrierUrl = encodeURIComponent(
      `http://127.0.0.1:${helper.port}/barrier`
    );
    const spread = await Promise.all(
      agents.map((agent) =>
        getJsonWithAgent(port, `/spread?barrier=${barrierUrl}`, agent)
      )
    );
    assert.equal(
      new Set(spread.map((r) => r.isolateId)).size,
      3,
      'expected 3 distinct worker threads to participate in spread test'
    );
    assert.ok(
      Math.max(...spread.map((r) => r.counts[0])) < 3 ||
        Math.max(...spread.map((r) => r.counts[1])) < 3,
      `expected distinct per-thread shard seeds across threads, got ${JSON.stringify(spread)}`
    );
    const [pinnedAgent, siblingAgent, thirdAgent] = agents;
    thirdAgent.destroy();
    const pinnedIsolateId = spread[0].isolateId;
    const siblingIsolateId = spread[1].isolateId;
    assert.notEqual(pinnedIsolateId, siblingIsolateId);

    // Poll `/recorded` alternating across `pinnedAgent` and `siblingAgent` so neither keep-alive
    // connection sits idle past hyper's 15 s header timeout while waiting.
    const waitFor = async (pred, timeoutMs = 10_000) => {
      const deadline = Date.now() + timeoutMs;
      let pollIdx = 0;
      while (Date.now() < deadline) {
        const agent = pollIdx++ % 2 === 0 ? pinnedAgent : siblingAgent;
        const snap = await getJsonWithAgent(port, '/recorded', agent);
        if (pred(snap)) return snap;
        await new Promise((r) => setTimeout(r, 50));
      }
      const last = await getJsonWithAgent(port, '/recorded', pinnedAgent);
      throw new Error(
        `timed out waiting for condition; last=${JSON.stringify(last)}`
      );
    };

    // 2. Clustered queues.js must not bounce when a shard lives on a sibling thread:
    //    all 12 queues sent twice from one thread must each hold both messages on their first shard.
    const noBounce = await getJsonWithAgent(port, '/no-bounce', pinnedAgent);
    assert.equal(noBounce.isolateId, pinnedIsolateId);
    assert.deepEqual(
      noBounce.counts,
      Array(12).fill(2),
      `expected every clustered queue shard to stay pinned without bouncing, got ${JSON.stringify(noBounce.counts)}`
    );

    // 3. Shared TEST_CLOCK for queues.js across threads: both sends stay on pinnedAgent so the
    //    second send wakes the same shard holding `later`, while the 60 s advance is split across
    //    two confirmed-distinct threads (30 s each). Regardless of which loop hosts the shard DO,
    //    at least 30 s of the advance runs on a sibling thread, so `later` cannot become due
    //    within the 10 s wait unless clockSkew is shared across threads.
    const send1 = await getJsonWithAgent(
      port,
      '/queue/send-delayed?body=later&delay=60',
      pinnedAgent
    );
    assert.equal(send1.isolateId, pinnedIsolateId);
    const qClock1 = await getJsonWithAgent(
      port,
      '/queues/clock?advance=30000',
      pinnedAgent
    );
    assert.equal(qClock1.isolateId, pinnedIsolateId);
    const qClock2 = await getJsonWithAgent(
      port,
      '/queues/clock?advance=30000',
      siblingAgent
    );
    assert.equal(qClock2.isolateId, siblingIsolateId);
    const send2 = await getJsonWithAgent(
      port,
      '/queue/send-delayed?body=now&delay=0',
      pinnedAgent
    );
    assert.equal(send2.isolateId, pinnedIsolateId);
    const afterQueue = await waitFor((s) => s.queues.length >= 2);
    assert.deepEqual([...afterQueue.queues].sort(), ['later', 'now']);

    // 4. ratelimit.js enforces per-thread limits and shares TEST_CLOCK across threads.
    //    Ensure > 29 s remain in the current 60 s window so the first 3 calls cannot naturally
    //    straddle a boundary and only the cross-thread advance can open the next window.
    const rlInit = await getJsonWithAgent(
      port,
      '/ratelimit/clock?advance=0',
      pinnedAgent
    );
    const remInWindow = 60_000 - (rlInit.now % 60_000);
    if (remInWindow < 30_000) {
      await getJsonWithAgent(
        port,
        `/ratelimit/clock?advance=${remInWindow + 1000}`,
        pinnedAgent
      );
    }
    const r1 = await getJsonWithAgent(
      port,
      '/ratelimit?key=shared-clk',
      pinnedAgent
    );
    const r2 = await getJsonWithAgent(
      port,
      '/ratelimit?key=shared-clk',
      pinnedAgent
    );
    const r3 = await getJsonWithAgent(
      port,
      '/ratelimit?key=shared-clk',
      pinnedAgent
    );
    assert.equal(r1.isolateId, pinnedIsolateId);
    assert.equal(r2.isolateId, pinnedIsolateId);
    assert.equal(r3.isolateId, pinnedIsolateId);
    assert.deepEqual([r1.success, r2.success, r3.success], [true, true, false]);
    const rlClock = await getJsonWithAgent(
      port,
      '/ratelimit/clock?advance=60000',
      siblingAgent
    );
    assert.equal(rlClock.isolateId, siblingIsolateId);
    const r4 = await getJsonWithAgent(
      port,
      '/ratelimit?key=shared-clk',
      pinnedAgent
    );
    assert.equal(
      r4.isolateId,
      pinnedIsolateId,
      'keep-alive connection should remain on the same worker thread'
    );
    assert.equal(
      r4.success,
      true,
      'clock advance on another thread must open a new rate-limit window on the original thread'
    );

    // 5. cron.js shares TEST_CLOCK across threads and fires its hourly scheduled handler.
    //    If we are within 30 s of the top of the hour, let that imminent occurrence fire first so
    //    the next armed occurrence is a full hour away (jumping past an already-armed occurrence
    //    keeps it and pulls its alarm forward to fire immediately). Then split the advance across
    //    pinnedAgent and siblingAgent so at least half (> 14 s) runs on a sibling thread of the
    //    Schedule DO.
    let cronState = await getJsonWithAgent(
      port,
      '/cron/clock?advance=0',
      pinnedAgent
    );
    assert.equal(cronState.isolateId, pinnedIsolateId);
    if (cronState.at.app - cronState.now < 30_000) {
      const imminent = cronState.at.app;
      const nudge = imminent - 1000 - cronState.now;
      if (nudge > 0) {
        await getJsonWithAgent(
          port,
          `/cron/clock?advance=${nudge}`,
          pinnedAgent
        );
      }
      await waitFor(
        (s) => s.crons.some((c) => c.scheduledTime >= imminent),
        15_000
      );
      cronState = await getJsonWithAgent(
        port,
        '/cron/clock?advance=0',
        pinnedAgent
      );
      assert.equal(cronState.isolateId, pinnedIsolateId);
    }
    const targetOccurrence = cronState.at.app;
    const firstHalf = Math.floor((targetOccurrence - 2000 - cronState.now) / 2);
    assert.ok(
      firstHalf > 10_000,
      `expected first half > 10 s, got ${firstHalf}`
    );
    const cronClock1 = await getJsonWithAgent(
      port,
      `/cron/clock?advance=${firstHalf}`,
      pinnedAgent
    );
    assert.equal(cronClock1.isolateId, pinnedIsolateId);
    const secondHalf = targetOccurrence - 1500 - cronClock1.now;
    assert.ok(
      secondHalf > 10_000,
      `expected second half > 10 s, got ${secondHalf}`
    );
    let cronClock2 = await getJsonWithAgent(
      port,
      `/cron/clock?advance=${secondHalf}`,
      siblingAgent
    );
    assert.equal(cronClock2.isolateId, siblingIsolateId);
    if (cronClock2.now >= targetOccurrence) {
      // Dispatch took more than 1.5 s and crossed the occurrence before arm() ran; step back just
      // before targetOccurrence so arm() re-arms it to fire in ~2.5 s.
      cronClock2 = await getJsonWithAgent(
        port,
        `/cron/clock?advance=${targetOccurrence - 2500 - cronClock2.now}`,
        siblingAgent
      );
      assert.equal(cronClock2.isolateId, siblingIsolateId);
    }
    const afterCron = await waitFor((s) =>
      s.crons.some((c) => c.scheduledTime >= targetOccurrence)
    );
    assert.ok(afterCron.crons.some((c) => c.cron === '0 * * * *'));

    // 6. kv.js shares TEST_CLOCK across threads: write a key with a 60 s TTL, split a 70 s
    //    clock advance across pinnedAgent and siblingAgent (35 s each) so at least 35 s always
    //    runs on a sibling thread of the KVNamespace DO, and verify both get() and list() observe
    //    expiry from another thread.
    const kvPut = await getJsonWithAgent(
      port,
      '/kv/put?key=ttl-key&value=val&ttl=60',
      pinnedAgent
    );
    assert.equal(kvPut.isolateId, pinnedIsolateId);
    const kvBefore = await getJsonWithAgent(
      port,
      '/kv/read?key=ttl-key',
      siblingAgent
    );
    assert.equal(kvBefore.isolateId, siblingIsolateId);
    assert.equal(kvBefore.value, 'val');
    assert.deepEqual(kvBefore.keys, ['ttl-key']);
    const kvClock1 = await getJsonWithAgent(
      port,
      '/kv/clock?advance=35000',
      pinnedAgent
    );
    assert.equal(kvClock1.isolateId, pinnedIsolateId);
    assert.equal(kvClock1.status, 200);
    const kvMid = await getJsonWithAgent(
      port,
      '/kv/read?key=ttl-key',
      siblingAgent
    );
    assert.equal(kvMid.isolateId, siblingIsolateId);
    assert.equal(kvMid.value, 'val');
    assert.deepEqual(kvMid.keys, ['ttl-key']);
    const kvClock2 = await getJsonWithAgent(
      port,
      '/kv/clock?advance=35000',
      siblingAgent
    );
    assert.equal(kvClock2.isolateId, siblingIsolateId);
    assert.equal(kvClock2.status, 200);
    const kvAfter = await getJsonWithAgent(
      port,
      '/kv/read?key=ttl-key',
      pinnedAgent
    );
    assert.equal(kvAfter.isolateId, pinnedIsolateId);
    assert.equal(kvAfter.value, null);
    assert.deepEqual(kvAfter.keys, []);

    // 7. Advancing TEST_CLOCK via one built-in Worker is visible to another across threads.
    const crossBefore = await getJsonWithAgent(
      port,
      '/cron/clock?advance=0',
      pinnedAgent
    );
    assert.equal(crossBefore.isolateId, pinnedIsolateId);
    const crossAdv = await getJsonWithAgent(
      port,
      '/queues/clock?advance=5000',
      siblingAgent
    );
    assert.equal(crossAdv.isolateId, siblingIsolateId);
    const crossAfter = await getJsonWithAgent(
      port,
      '/cron/clock?advance=0',
      pinnedAgent
    );
    assert.equal(crossAfter.isolateId, pinnedIsolateId);
    assert.ok(crossAfter.now - crossBefore.now >= 4_500);

    for (const agent of agents) agent.destroy();
    const [code, signal] = await harness.stop();
    stopped = true;
    if (platform !== 'win32') {
      assert.equal(code, 0);
      assert.equal(signal, null);
    }
  } finally {
    for (const agent of agents) agent.destroy();
    if (!stopped) {
      await harness.stop();
    }
    await helper.close();
    await rm(dir, { recursive: true, force: true });
  }
});

test('workerd serve --multithreaded runs Workflows across worker threads', async () => {
  const dir = await mkdtemp(join(tmpdir(), 'workerd-mt-workflows-'));
  const storeDir = join(dir, 'store');
  await mkdir(storeDir);

  const workerCode = `
import { WorkflowEntrypoint } from 'cloudflare:workers';

let isolateId = null;
function getIsolateId() {
  return (isolateId ??= crypto.randomUUID());
}

export class Flow extends WorkflowEntrypoint {
  async run(event, step) {
    const mode = event.payload?.mode ?? 'simple';
    if (mode === 'simple') {
      const ranOn = await step.do('work', async () => getIsolateId());
      return { id: event.instanceId, ranOn };
    }
    if (mode === 'full') {
      const stream = await step.do('stream', async () => {
        return new ReadableStream({
          start(c) {
            c.enqueue(new TextEncoder().encode('hello '));
            c.enqueue(new TextEncoder().encode('stream'));
            c.close();
          },
        });
      });
      const text = await new Response(stream).text();
      await step.sleep('nap', '1 minute');
      const ev = await step.waitForEvent('signal', { type: 'go', timeout: '5 minutes' });
      const done = await step.do('finish', async () => ({
        text,
        payload: ev.payload,
        ranOn: getIsolateId(),
      }));
      return done;
    }
    if (mode === 'rollback') {
      await step.do(
        'first',
        async () => 'v1',
        { rollback: async () => {} }
      );
      await step.waitForEvent('hold', { type: 'never', timeout: '5 minutes' });
      return 'unreachable';
    }
    if (mode === 'hang') {
      await step.do('hang', () => new Promise(() => {}));
      return 'never';
    }
    return mode;
  }
}

export default {
  async fetch(request, env, ctx) {
    const url = new URL(request.url);
    const id = url.searchParams.get('id');
    const binding = url.searchParams.get('via') === 'exports' ? ctx.exports.Flow : env.FLOW;
    if (url.pathname === '/whoami') {
      return Response.json({ isolateId: getIsolateId() });
    }
    if (url.pathname === '/clock') {
      const res = await env.WORKFLOWS.fetch(request);
      const body = await res.json();
      return Response.json({ isolateId: getIsolateId(), status: res.status, ...body });
    }
    if (url.pathname === '/create') {
      const mode = url.searchParams.get('mode') ?? 'simple';
      const inst = await binding.create({ id, params: { mode } });
      return Response.json({ isolateId: getIsolateId(), id: inst.id });
    }
    if (url.pathname === '/create-batch') {
      const ids = url.searchParams.get('ids').split(',');
      const created = await binding.createBatch(ids.map((i) => ({ id: i, params: { mode: 'simple' } })));
      return Response.json({ isolateId: getIsolateId(), ids: created.map((x) => x.id) });
    }
    if (url.pathname === '/delete-batch') {
      const ids = url.searchParams.get('ids').split(',');
      const result = await binding.deleteBatch(ids);
      return Response.json({ isolateId: getIsolateId(), ...result });
    }
    if (url.pathname === '/status') {
      try {
        const inst = await binding.get(id);
        return Response.json({ isolateId: getIsolateId(), ...(await inst.status()) });
      } catch (err) {
        return new Response(err.message, { status: 404 });
      }
    }
    const inst = await binding.get(id);
    if (url.pathname === '/pause') {
      await inst.pause();
      return Response.json({ isolateId: getIsolateId() });
    }
    if (url.pathname === '/resume') {
      await inst.resume();
      return Response.json({ isolateId: getIsolateId() });
    }
    if (url.pathname === '/restart') {
      await inst.restart();
      return Response.json({ isolateId: getIsolateId() });
    }
    if (url.pathname === '/terminate') {
      const rollback = url.searchParams.get('rollback') === '1';
      await inst.terminate({ rollback });
      return Response.json({ isolateId: getIsolateId() });
    }
    if (url.pathname === '/delete') {
      await inst.delete();
      return Response.json({ isolateId: getIsolateId() });
    }
    if (url.pathname === '/event') {
      await inst.sendEvent({
        type: url.searchParams.get('type'),
        payload: url.searchParams.get('payload'),
      });
      return Response.json({ isolateId: getIsolateId() });
    }
    if (url.pathname === '/until') {
      const type = url.searchParams.get('type');
      const sub = await inst.subscribe();
      let streamOutput = null;
      for (;;) {
        const { done, value } = await sub.next();
        if (done) return new Response('ended', { status: 500 });
        if (value.output instanceof ReadableStream) {
          streamOutput = await new Response(value.output).text();
          value.output = streamOutput;
        }
        if (value.type === type) {
          return Response.json({ isolateId: getIsolateId(), event: value, streamOutput });
        }
      }
    }
    return new Response('not found', { status: 404 });
  },
};
`;

  const flow = `( name = "workflows", entrypoint = "WorkflowBinding",
    props = ( json = "{\\"workflow\\": \\"flow\\"}" ) )`;

  const configPath = join(dir, 'config.capnp');
  await writeFile(join(dir, 'app.js'), workerCode);
  await writeFile(
    configPath,
    `using Workerd = import "/workerd/workerd.capnp";
const config :Workerd.Config = (
  services = [
    ( name = "store",
      disk = ( path = ${JSON.stringify(storeDir)}, writable = true ) ),
    ( name = "app",
      worker = (
        modules = [ ( name = "app.js", esModule = embed "app.js" ) ],
        compatibilityDate = "2026-01-01",
        compatibilityFlags = [ "enable_ctx_exports" ],
        bindings = [
          ( name = "FLOW", wrapped = (
              moduleName = "cloudflare-internal:workflows-api",
              innerBindings = [ ( name = "fetcher", service = ${flow} ) ] ) ),
          ( name = "WORKFLOWS", service = "workflows" ),
        ],
        workflowsEngine = (
          actorClass = ( name = "workflows", entrypoint = "Engine" ),
          workflows = [
            ( className = "Flow", name = "flow", bindingService = ${flow} ) ],
        ),
      )
    ),
    ( name = "workflows",
      worker = (
        modules = [
          ( name = "workflows.js", bundled = "/workerd/workflows.js" ) ],
        compatibilityDate = "2026-01-01",
        bindings = [
          ( name = "workflow:flow", durableObjectNamespace = (
              className = "miniflare-workflows-flow", serviceName = "app" ) ),
          ( name = "TEST_CLOCK", json = "true" ),
        ],
        durableObjectStorage = ( localDisk = "store" ),
      )
    ),
  ],
  sockets = [
    ( name = "http", address = "127.0.0.1:0", http = (), service = "app" ),
  ],
);`
  );

  const harness = new WorkerdServerHarness({
    workerdBinary: env.WORKERD_BINARY,
    workerdConfig: configPath,
    listenPortNames: ['http'],
    extraArgs: ['--experimental', '--multithreaded', '--loops=3'],
    inspector: false,
    captureStderr: true,
  });
  await harness.start();
  let stopped = false;
  const agents = Array.from(
    { length: 6 },
    () => new http.Agent({ keepAlive: true, maxSockets: 1 })
  );
  try {
    const port = await harness.getListenPort('http');
    // Pin distinct worker threads across keep-alive agents.
    const byIsolate = new Map();
    for (const agent of agents) {
      const who = await getJsonWithAgent(port, '/whoami', agent);
      if (!byIsolate.has(who.isolateId)) {
        byIsolate.set(who.isolateId, agent);
      }
    }
    assert.ok(
      byIsolate.size >= 2,
      `expected at least 2 distinct worker isolates, got ${byIsolate.size}`
    );
    const [agentA, agentB] = [...byIsolate.values()];
    const [isolateA, isolateB] = [...byIsolate.keys()];

    // 1. Shard multiple instances across worker threads (including via ctx.exports.Flow).
    const ranIsolates = new Set();
    for (let i = 0; i < 12; i++) {
      const id = `shard-${i}`;
      const via = i % 2 === 0 ? 'env' : 'exports';
      await getJsonWithAgent(
        port,
        `/create?id=${id}&mode=simple&via=${via}`,
        agentA
      );
      const done = await getJsonWithAgent(
        port,
        `/until?id=${id}&type=workflow_completed&via=${via}`,
        agentB
      );
      assert.equal(done.event.output.id, id);
      ranIsolates.add(done.event.output.ranOn);
    }
    assert.ok(
      ranIsolates.size >= 2,
      `expected Workflow instances to shard across >=2 worker isolates, got ${ranIsolates.size}`
    );

    // 2. Full lifecycle across threads: ReadableStream step output via subscribe(), sleep with
    //    shared TEST_CLOCK advanced on both sibling threads, pause/resume, and waitForEvent.
    await getJsonWithAgent(port, '/create?id=full-1&mode=full', agentA);
    const slept = await getJsonWithAgent(
      port,
      '/until?id=full-1&type=sleep_started',
      agentB
    );
    assert.equal(slept.streamOutput, 'hello stream');

    // Pause and resume while sleeping across threads.
    await getJsonWithAgent(port, '/pause?id=full-1', agentA);
    assert.equal(
      (await getJsonWithAgent(port, '/status?id=full-1', agentB)).status,
      'paused'
    );
    await getJsonWithAgent(port, '/resume?id=full-1', agentB);

    // Split a 65s TEST_CLOCK advance across both sibling threads so at least one advance runs on
    // a thread other than the owning Engine DO thread.
    const clk1 = await getJsonWithAgent(port, '/clock?advance=35000', agentA);
    assert.equal(clk1.isolateId, isolateA);
    const clk2 = await getJsonWithAgent(port, '/clock?advance=30000', agentB);
    assert.equal(clk2.isolateId, isolateB);
    assert.ok(
      clk2.now - Date.now() >= 64_000,
      `expected shared TEST_CLOCK skew >= 64s on sibling isolate, got clk2.now=${clk2.now}`
    );
    assert.ok(
      clk2.now - clk1.now >= 29_000,
      `expected clk2.now (${clk2.now}) to advance past clk1.now (${clk1.now}) by >= 29s`
    );

    let waitTimer;
    try {
      await Promise.race([
        getJsonWithAgent(port, '/until?id=full-1&type=wait_started', agentA),
        new Promise((_, reject) => {
          waitTimer = setTimeout(
            () =>
              reject(
                new Error(
                  'timed out waiting for wait_started after TEST_CLOCK advance'
                )
              ),
            10_000
          );
        }),
      ]);
    } finally {
      clearTimeout(waitTimer);
    }
    await getJsonWithAgent(
      port,
      '/event?id=full-1&type=go&payload=cross-thread',
      agentB
    );
    const fullDone = await getJsonWithAgent(
      port,
      '/until?id=full-1&type=workflow_completed',
      agentA
    );
    assert.equal(fullDone.event.output.text, 'hello stream');
    assert.equal(fullDone.event.output.payload, 'cross-thread');

    // 3. Terminate with rollback across threads, then restart and verify it resumes waiting.
    await getJsonWithAgent(port, '/create?id=undo-1&mode=rollback', agentA);
    await getJsonWithAgent(port, '/until?id=undo-1&type=wait_started', agentB);
    await getJsonWithAgent(port, '/terminate?id=undo-1&rollback=1', agentB);
    await getJsonWithAgent(
      port,
      '/until?id=undo-1&type=rollback_completed',
      agentA
    );
    assert.equal(
      (await getJsonWithAgent(port, '/status?id=undo-1', agentB)).status,
      'terminated'
    );
    await getJsonWithAgent(port, '/restart?id=undo-1', agentA);
    await getJsonWithAgent(port, '/until?id=undo-1&type=wait_started', agentB);

    // 4. Delete a live (hanging) instance across threads (exercises ctx.abort(DELETED) over RPC).
    await getJsonWithAgent(port, '/create?id=hang-1&mode=hang', agentA);
    await getJsonWithAgent(
      port,
      '/until?id=hang-1&type=attempt_started',
      agentB
    );
    await getJsonWithAgent(port, '/delete?id=hang-1', agentB);
    await assert.rejects(
      getJsonWithAgent(port, '/status?id=hang-1', agentA),
      /404:.*instance\.not_found/
    );

    // 5. createBatch + deleteBatch across threads.
    const batch = await getJsonWithAgent(
      port,
      '/create-batch?ids=batch-1,batch-2,batch-3',
      agentA
    );
    assert.deepEqual(batch.ids, ['batch-1', 'batch-2', 'batch-3']);
    for (const id of batch.ids) {
      await getJsonWithAgent(
        port,
        `/until?id=${id}&type=workflow_completed`,
        agentB
      );
    }
    const deleted = await getJsonWithAgent(
      port,
      '/delete-batch?ids=batch-1,batch-2,batch-3',
      agentB
    );
    assert.deepEqual(
      deleted.deleted.map((d) => d.id),
      ['batch-1', 'batch-2', 'batch-3']
    );
    assert.deepEqual(deleted.errors, []);

    for (const agent of agents) agent.destroy();
    const [code, signal] = await harness.stop();
    stopped = true;
    if (platform !== 'win32') {
      assert.equal(code, 0);
      assert.equal(signal, null);
    }
    assert.doesNotMatch(harness.stderr, /a service leaked/);
  } finally {
    for (const agent of agents) agent.destroy();
    if (!stopped) {
      await harness.stop();
    }
    await rm(dir, { recursive: true, force: true });
  }
});

test('workerd serve --multithreaded supports inMemory Durable Object storage', async () => {
  const dir = await mkdtemp(join(tmpdir(), 'workerd-mt-inmemory-'));
  await writeFile(
    join(dir, 'worker.js'),
    `import { DurableObject } from "cloudflare:workers";
import unsafe from "workerd:unsafe";

let isolateId = null;
function getIsolateId() {
  if (isolateId === null) {
    isolateId = crypto.randomUUID();
  }
  return isolateId;
}

// Module-scoped alarm delivery counter: survives actor eviction so tests can verify whether a
// cancelled alarm ran before or after eviction without waking the evicted actor.
const isolateAlarmHits = new Map();

class BaseInMemoryCounter extends DurableObject {
  constructor(ctx, env) {
    super(ctx, env);
    this.instanceId = crypto.randomUUID();
    this.memCount = 0;
  }

  async inc() {
    this.memCount += 1;
    const kvCount = ((await this.ctx.storage.get("count")) ?? 0) + 1;
    await this.ctx.storage.put("count", kvCount);
    return {
      isolateId: getIsolateId(),
      instanceId: this.instanceId,
      idName: this.ctx.id.name ?? null,
      idString: this.ctx.id.toString(),
      memCount: this.memCount,
      kvCount,
    };
  }

  async state() {
    const key = this.ctx.id.name ?? this.ctx.id.toString();
    return {
      isolateId: getIsolateId(),
      instanceId: this.instanceId,
      idName: this.ctx.id.name ?? null,
      idString: this.ctx.id.toString(),
      memCount: this.memCount,
      kvCount: (await this.ctx.storage.get("count")) ?? 0,
      alarm: await this.ctx.storage.getAlarm(),
      alarmCount: (await this.ctx.storage.get("alarmCount")) ?? 0,
      alarmIsolate: (await this.ctx.storage.get("alarmIsolate")) ?? null,
      alarmIdName: (await this.ctx.storage.get("alarmIdName")) ?? null,
      isolateAlarmHits: isolateAlarmHits.get(key) ?? 0,
    };
  }

  alarmHitsFor(name) {
    return {
      isolateId: getIsolateId(),
      hits: isolateAlarmHits.get(name) ?? 0,
    };
  }

  async setAlarmAfter(delayMs) {
    const at = Date.now() + delayMs;
    await this.ctx.storage.setAlarm(at);
    return {
      isolateId: getIsolateId(),
      instanceId: this.instanceId,
      alarm: await this.ctx.storage.getAlarm(),
    };
  }

  async clearAlarm() {
    await this.ctx.storage.deleteAlarm();
    return {
      isolateId: getIsolateId(),
      alarm: await this.ctx.storage.getAlarm(),
    };
  }

  async alarm() {
    const key = this.ctx.id.name ?? this.ctx.id.toString();
    isolateAlarmHits.set(key, (isolateAlarmHits.get(key) ?? 0) + 1);
    const next = ((await this.ctx.storage.get("alarmCount")) ?? 0) + 1;
    await this.ctx.storage.put("alarmCount", next);
    await this.ctx.storage.put("alarmIsolate", getIsolateId());
    await this.ctx.storage.put("alarmIdName", this.ctx.id.name ?? null);
  }
}

export class MemCounter extends BaseInMemoryCounter {}
export class PinnedMemCounter extends BaseInMemoryCounter {}

export default {
  async fetch(request, env) {
    const url = new URL(request.url);
    if (url.pathname === "/whoami") {
      return Response.json({ isolateId: getIsolateId() });
    }
    const ns = url.searchParams.get("pinned") === "1" ? env.PINNED : env.MEM;
    const getStub = () => {
      const idStr = url.searchParams.get("id");
      if (idStr) return ns.get(ns.idFromString(idStr));
      const name = url.searchParams.get("name") ?? "default";
      return ns.get(ns.idFromName(name));
    };
    if (url.pathname === "/new-id") {
      return Response.json({
        caller: getIsolateId(),
        id: ns.newUniqueId().toString(),
      });
    }
    if (url.pathname === "/inc") {
      const result = await getStub().inc();
      return Response.json({ ...result, caller: getIsolateId() });
    }
    if (url.pathname === "/state") {
      const result = await getStub().state();
      return Response.json({ ...result, caller: getIsolateId() });
    }
    if (url.pathname === "/alarm/hits") {
      const target = url.searchParams.get("target") ?? "default";
      const result = await getStub().alarmHitsFor(target);
      return Response.json({ ...result, caller: getIsolateId() });
    }
    if (url.pathname === "/evict") {
      try {
        await unsafe.evict(getStub());
        return Response.json({ evicted: true, caller: getIsolateId() });
      } catch (err) {
        return Response.json({
          evicted: false,
          caller: getIsolateId(),
          error: err.message,
        });
      }
    }
    if (url.pathname === "/alarm/set") {
      const delayMs = Number(url.searchParams.get("delayMs") ?? "80");
      const result = await getStub().setAlarmAfter(delayMs);
      return Response.json({ ...result, caller: getIsolateId() });
    }
    if (url.pathname === "/alarm/delete") {
      const result = await getStub().clearAlarm();
      return Response.json({ ...result, caller: getIsolateId() });
    }
    return new Response("not found", { status: 404 });
  },
};
`
  );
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
        compatibilityFlags = ["experimental", "unsafe_module"],
        durableObjectNamespaces = [
          ( className = "MemCounter", uniqueKey = "inmem-counter" ),
          ( className = "PinnedMemCounter", uniqueKey = "inmem-pinned", preventEviction = true ),
        ],
        durableObjectStorage = ( inMemory = void ),
        bindings = [
          ( name = "MEM", durableObjectNamespace = "MemCounter" ),
          ( name = "PINNED", durableObjectNamespace = "PinnedMemCounter" ),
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

  const harness = new WorkerdServerHarness({
    workerdBinary: env.WORKERD_BINARY,
    workerdConfig: configPath,
    listenPortNames: ['http'],
    extraArgs: ['--experimental', '--multithreaded', '--loops=3'],
    inspector: false,
    captureStderr: true,
  });

  let stopped = false;
  const agents = Array.from(
    { length: 6 },
    () => new http.Agent({ keepAlive: true, maxSockets: 1 })
  );
  try {
    await harness.start();
    const port = await harness.getListenPort('http');

    // Pin at least two distinct worker threads across keep-alive agents.
    const byIsolate = new Map();
    for (const agent of agents) {
      const who = await getJsonWithAgent(port, '/whoami', agent);
      if (!byIsolate.has(who.isolateId)) {
        byIsolate.set(who.isolateId, agent);
      }
    }
    assert.ok(
      byIsolate.size >= 2,
      `expected at least 2 distinct worker isolates, got ${byIsolate.size}`
    );
    const [agentA, agentB] = [...byIsolate.values()];
    const [isolateA, isolateB] = [...byIsolate.keys()];
    const siblingAgentFor = (ownerIsolate) =>
      ownerIsolate === isolateA ? agentB : agentA;

    // 1. Single-thread DO affinity & serialized in-memory KV state across 20 concurrent requests.
    const concurrent = await Promise.all(
      Array.from({ length: 20 }, () =>
        freshGetJson(port, '/inc?name=counter-a')
      )
    );
    assert.equal(new Set(concurrent.map((r) => r.isolateId)).size, 1);
    assert.equal(new Set(concurrent.map((r) => r.instanceId)).size, 1);
    for (const r of concurrent) {
      assert.equal(r.idName, 'counter-a');
    }
    assert.deepEqual(
      concurrent.map((r) => r.memCount).sort((a, b) => a - b),
      Array.from({ length: 20 }, (_, i) => i + 1)
    );
    assert.deepEqual(
      concurrent.map((r) => r.kvCount).sort((a, b) => a - b),
      Array.from({ length: 20 }, (_, i) => i + 1)
    );

    // 2. Deterministic sharding across multiple worker threads (bounded by --loops=3) and
    //    cross-thread consistency for both idFromName and newUniqueId/idFromString.
    const shards = await Promise.all(
      Array.from({ length: 12 }, (_, i) =>
        freshGetJson(port, `/inc?name=shard-${i}`)
      )
    );
    const shardIsolates = new Set(shards.map((r) => r.isolateId));
    assert.ok(
      shardIsolates.size >= 2 && shardIsolates.size <= 3,
      `expected 2..=3 shard isolates, got ${shardIsolates.size}`
    );
    const checkA = await getJsonWithAgent(port, '/inc?name=shard-0', agentA);
    const checkB = await getJsonWithAgent(port, '/inc?name=shard-0', agentB);
    assert.equal(checkA.isolateId, shards[0].isolateId);
    assert.equal(checkB.isolateId, shards[0].isolateId);
    assert.equal(checkA.instanceId, shards[0].instanceId);
    assert.equal(checkB.instanceId, shards[0].instanceId);
    assert.equal(checkA.kvCount, 2);
    assert.equal(checkB.kvCount, 3);

    const unique = await getJsonWithAgent(port, '/new-id', agentA);
    const uniq1 = await getJsonWithAgent(port, `/inc?id=${unique.id}`, agentA);
    const uniq2 = await getJsonWithAgent(port, `/inc?id=${unique.id}`, agentB);
    assert.equal(uniq1.idName, null);
    assert.equal(uniq2.idName, null);
    assert.equal(uniq1.isolateId, uniq2.isolateId);
    assert.equal(uniq1.instanceId, uniq2.instanceId);
    assert.equal(uniq1.kvCount, 1);
    assert.equal(uniq2.kvCount, 2);

    // 3. Cross-thread eviction resets in-memory KV storage and reruns constructor on the same
    //    deterministic owning thread; evicting a non-running actor rejects cleanly.
    const beforeEvict = await getJsonWithAgent(
      port,
      '/inc?name=evict-target',
      agentA
    );
    assert.equal(beforeEvict.kvCount, 1);
    const evictRes = await getJsonWithAgent(
      port,
      '/evict?name=evict-target',
      siblingAgentFor(beforeEvict.isolateId)
    );
    assert.equal(evictRes.evicted, true);
    assert.notEqual(evictRes.caller, beforeEvict.isolateId);

    const afterEvict = await getJsonWithAgent(
      port,
      '/state?name=evict-target',
      siblingAgentFor(beforeEvict.isolateId)
    );
    assert.equal(afterEvict.isolateId, beforeEvict.isolateId);
    assert.notEqual(afterEvict.instanceId, beforeEvict.instanceId);
    assert.equal(afterEvict.kvCount, 0);
    assert.equal(afterEvict.memCount, 0);

    const evictIdle = await getJsonWithAgent(
      port,
      '/evict?name=never-started',
      agentA
    );
    assert.equal(evictIdle.evicted, false);
    assert.match(evictIdle.error, /not currently running/);

    // 4. preventEviction inMemory namespace rejects cross-thread unsafe.evict and keeps state.
    const pin1 = await getJsonWithAgent(
      port,
      '/inc?pinned=1&name=resident',
      agentA
    );
    const pin2 = await getJsonWithAgent(
      port,
      '/inc?pinned=1&name=resident',
      agentB
    );
    assert.equal(pin1.isolateId, pin2.isolateId);
    assert.equal(pin1.instanceId, pin2.instanceId);
    assert.equal(pin2.kvCount, 2);
    for (const agent of [agentA, agentB]) {
      const rejected = await getJsonWithAgent(
        port,
        '/evict?pinned=1&name=resident',
        agent
      );
      assert.equal(rejected.evicted, false);
      assert.match(rejected.error, /namespace has preventEviction set/);
    }
    const pinAfter = await getJsonWithAgent(
      port,
      '/state?pinned=1&name=resident',
      siblingAgentFor(pin1.isolateId)
    );
    assert.equal(pinAfter.instanceId, pin1.instanceId);
    assert.equal(pinAfter.kvCount, 2);

    // 5. In-memory alarms: schedule, fire on owning thread with ctx.id.name, reschedule, delete,
    //    and cancel when the owning actor is evicted.
    const pollAlarm = async (name, expectedCount, agent) => {
      const deadline = Date.now() + 10_000;
      while (true) {
        const remaining = deadline - Date.now();
        if (remaining <= 0) {
          throw new Error(`timed out waiting for alarm on ${name}`);
        }
        const st = await getJsonWithAgent(
          port,
          `/state?name=${name}`,
          agent,
          remaining
        );
        if (st.alarmCount >= expectedCount) return st;
        const sleepMs = Math.min(25, Math.max(1, deadline - Date.now()));
        await new Promise((r) => setTimeout(r, sleepMs));
      }
    };

    const findSameThreadBarrier = async (targetIsolate, prefix) => {
      for (let i = 0; i < 32; i++) {
        const candidate = `${prefix}-${i}`;
        const st = await getJsonWithAgent(
          port,
          `/state?name=${candidate}`,
          agentA,
          5_000
        );
        if (st.isolateId === targetIsolate) {
          return candidate;
        }
      }
      throw new Error(
        `failed to find a barrier actor on isolate ${targetIsolate}`
      );
    };

    const setFire = await getJsonWithAgent(
      port,
      '/alarm/set?name=alarm-fire&delayMs=80',
      agentA
    );
    assert.equal(typeof setFire.alarm, 'number');
    const fired = await pollAlarm(
      'alarm-fire',
      1,
      siblingAgentFor(setFire.isolateId)
    );
    assert.equal(fired.alarmCount, 1);
    assert.equal(fired.alarmIsolate, setFire.isolateId);
    assert.equal(fired.alarmIdName, 'alarm-fire');
    assert.equal(fired.alarm, null);

    // Reschedule a far-future alarm to fire promptly from a sibling thread.
    const setFar = await getJsonWithAgent(
      port,
      '/alarm/set?name=alarm-resched&delayMs=60000',
      agentA
    );
    assert.ok(setFar.alarm > Date.now() + 30_000);
    await getJsonWithAgent(
      port,
      '/alarm/set?name=alarm-resched&delayMs=80',
      siblingAgentFor(setFar.isolateId)
    );
    const reschedFired = await pollAlarm('alarm-resched', 1, agentA);
    assert.equal(reschedFired.alarmCount, 1);
    assert.equal(reschedFired.alarmIsolate, setFar.isolateId);

    // Delete a scheduled alarm and wait on a later control alarm on the same owning thread so
    // the check runs strictly after the deleted alarm's deadline while the actor stays alive.
    const delInit = await getJsonWithAgent(
      port,
      '/state?name=alarm-delete',
      agentA
    );
    const delBarrier = await findSameThreadBarrier(
      delInit.isolateId,
      'barrier-delete'
    );
    const setDel = await getJsonWithAgent(
      port,
      '/alarm/set?name=alarm-delete&delayMs=2000',
      agentA
    );
    assert.equal(typeof setDel.alarm, 'number');
    const deleted = await getJsonWithAgent(
      port,
      '/alarm/delete?name=alarm-delete',
      siblingAgentFor(setDel.isolateId)
    );
    assert.equal(deleted.alarm, null);
    const delBarrierDelay = Math.max(80, setDel.alarm - Date.now() + 80);
    await getJsonWithAgent(
      port,
      `/alarm/set?name=${delBarrier}&delayMs=${delBarrierDelay}`,
      agentA
    );
    await pollAlarm(delBarrier, 1, agentB);
    const delState = await getJsonWithAgent(
      port,
      '/state?name=alarm-delete',
      agentB
    );
    assert.equal(delState.instanceId, setDel.instanceId);
    assert.equal(delState.alarmCount, 0);
    assert.equal(delState.isolateAlarmHits, 0);
    assert.equal(delState.alarm, null);

    // Evicting an inMemory DO cancels its pending in-memory alarm: check the module-scoped
    // counter via a sibling actor on the same owning thread both immediately after eviction
    // (confirming the alarm did not sneak in before eviction) and after a later control alarm on
    // the same thread fires (confirming the cancelled timer did not fire past its deadline).
    const evictInit = await getJsonWithAgent(
      port,
      '/state?name=alarm-evict',
      agentA
    );
    const evictBarrier = await findSameThreadBarrier(
      evictInit.isolateId,
      'barrier-evict'
    );
    const setEvict = await getJsonWithAgent(
      port,
      '/alarm/set?name=alarm-evict&delayMs=2000',
      agentA
    );
    const evictedAlarm = await getJsonWithAgent(
      port,
      '/evict?name=alarm-evict',
      siblingAgentFor(setEvict.isolateId)
    );
    assert.equal(evictedAlarm.evicted, true);
    assert.notEqual(evictedAlarm.caller, setEvict.isolateId);
    const hitsRightAfterEvict = await getJsonWithAgent(
      port,
      `/alarm/hits?name=${evictBarrier}&target=alarm-evict`,
      agentB
    );
    assert.equal(hitsRightAfterEvict.isolateId, setEvict.isolateId);
    assert.equal(hitsRightAfterEvict.hits, 0);

    const evictBarrierDelay = Math.max(80, setEvict.alarm - Date.now() + 80);
    await getJsonWithAgent(
      port,
      `/alarm/set?name=${evictBarrier}&delayMs=${evictBarrierDelay}`,
      agentA
    );
    await pollAlarm(evictBarrier, 1, agentB);
    const hitsAfterDeadline = await getJsonWithAgent(
      port,
      `/alarm/hits?name=${evictBarrier}&target=alarm-evict`,
      agentB
    );
    assert.equal(hitsAfterDeadline.hits, 0);

    const afterAlarmEvict = await getJsonWithAgent(
      port,
      '/state?name=alarm-evict',
      agentB
    );
    assert.notEqual(afterAlarmEvict.instanceId, setEvict.instanceId);
    assert.equal(afterAlarmEvict.alarmCount, 0);
    assert.equal(afterAlarmEvict.isolateAlarmHits, 0);
    assert.equal(afterAlarmEvict.alarm, null);

    for (const agent of agents) agent.destroy();
    const [code, signal] = await harness.stop();
    stopped = true;
    if (platform !== 'win32') {
      assert.equal(code, 0);
      assert.equal(signal, null);
    }
    assert.doesNotMatch(harness.stderr, /a service leaked/);
  } finally {
    for (const agent of agents) agent.destroy();
    if (!stopped) {
      await harness.stop();
    }
    await rm(dir, { recursive: true, force: true });
  }
});
