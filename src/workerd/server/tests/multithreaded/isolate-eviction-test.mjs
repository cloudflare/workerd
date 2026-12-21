// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

import assert from 'node:assert/strict';
import { spawn } from 'node:child_process';
import { EventEmitter, once } from 'node:events';
import { mkdtemp, rm, writeFile } from 'node:fs/promises';
import http from 'node:http';
import { tmpdir } from 'node:os';
import { join } from 'node:path';
import { env, platform } from 'node:process';
import { createInterface } from 'node:readline';
import { test } from 'node:test';

const binary = env.WORKERD_BINARY;

function idWorker(name, extraBody = '', options = '') {
  const source = `
    let isolateId;
    export default {
      async fetch(req, env, ctx) {
        isolateId ??= crypto.randomUUID();
        ${extraBody}
        return new Response(isolateId);
      }
    };
  `;
  return `(name = "${name}", worker = (
    modules = [(name = "main.js", esModule = ${JSON.stringify(source)})],
    compatibilityDate = "2026-01-01",
    ${options}
  ))`;
}

function service(name, source, options = '') {
  return `(name = "${name}", worker = (
    modules = [(name = "main.js", esModule = ${JSON.stringify(source)})],
    compatibilityDate = "2026-01-01",
    ${options}
  ))`;
}

function config(services, extra = '') {
  return `using Workerd = import "/workerd/workerd.capnp";
    const config :Workerd.Config = (
      services = [${services.join(',')}],
      sockets = [(name = "http", address = "127.0.0.1:0", http = (), service = "main")],
      ${extra}
    );`;
}

async function start(t, contents, extraEnv = {}, extraArgs = []) {
  const dir = await mkdtemp(join(tmpdir(), 'isolate-eviction-'));
  t.after(() => rm(dir, { recursive: true, force: true }));
  const path = join(dir, 'config.capnp');
  await writeFile(path, contents.replaceAll('$DIR', dir.replaceAll('\\', '/')));

  const hasLoops = extraArgs.some((arg) => arg.startsWith('--loops'));
  const child = spawn(
    binary,
    [
      'serve',
      path,
      '--experimental',
      '--verbose',
      '--control-fd=3',
      '--multithreaded',
      ...(hasLoops ? [] : ['--loops=2']),
      ...extraArgs,
    ],
    {
      stdio: ['ignore', 'pipe', 'pipe', 'pipe'],
      env: {
        ...env,
        KJ_CLEAN_SHUTDOWN: '1',
        WORKERD_TEST_LAZY_COMPILE: '1',
        ...extraEnv,
      },
    }
  );
  const closed = once(child, 'close');
  let output = '';
  const events = new EventEmitter();
  const append = (chunk) => {
    output += chunk;
    events.emit('output');
  };
  child.stdout.on('data', append);
  child.stderr.on('data', append);

  const control = createInterface({ input: child.stdio[3] });
  let port;
  control.on('line', (line) => {
    const message = JSON.parse(line);
    if (message.event === 'listen') port = message.port;
    events.emit('output');
  });

  let done = false;
  t.after(async () => {
    if (!done) {
      child.kill('SIGKILL');
      await closed;
    }
  });

  async function until(predicate) {
    const signal = AbortSignal.timeout(20000);
    while (!predicate()) {
      if (
        child.exitCode !== null ||
        child.signalCode !== null ||
        signal.aborted
      ) {
        assert.fail(`workerd stopped or timed out:\n${output}`);
      }
      await once(events, 'output', { signal }).catch(() => {});
    }
  }
  void closed.then(() => events.emit('output'));
  await until(() => port);

  return {
    port,
    url: `http://127.0.0.1:${port}/`,
    output: () => output,
    waitFor: (pattern) => until(() => pattern.test(output)),
    async stop(timeout = 10000, { allowUncaught = false } = {}) {
      child.kill('SIGTERM');
      const watchdog = setTimeout(() => child.kill('SIGKILL'), timeout);
      const status = await closed;
      clearTimeout(watchdog);
      done = true;
      if (platform !== 'win32') assert.deepEqual(status, [0, null], output);
      assert.doesNotMatch(
        output,
        allowUncaught
          ? /a service leaked|pending event/i
          : /a service leaked|pending event|uncaught exception/i
      );
      return output;
    },
  };
}

function jobs(output, name) {
  return [...output.matchAll(/lazy job (\d+) ([\w-]+)/g)]
    .filter(([, , serviceName]) => serviceName === name)
    .map(([, thread]) => thread);
}

function httpGet(url, agent) {
  return new Promise((resolve, reject) => {
    http
      .get(url, { agent }, (res) => {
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

test('evicts oldest idle isolates beyond per-loop cap and transparently recompiles', async (t) => {
  const names = Array.from({ length: 10 }, (_, i) => `w${i}`);
  const bindings = names
    .map((n) => `(name = "${n}", service = "${n}")`)
    .join(',');
  const server = await start(
    t,
    config([
      service(
        'main',
        `export default {
          async fetch(req, env) {
            const first = {};
            for (const name of ${JSON.stringify(names)}) {
              first[name] = await (await env[name].fetch(req.url)).text();
            }
            const w0Again = await (await env.w0.fetch(req.url)).text();
            const w9Again = await (await env.w9.fetch(req.url)).text();
            return Response.json({ first, w0Again, w9Again });
          }
        };`,
        `bindings = [${bindings}],`
      ),
      ...names.map((n) => idWorker(n)),
    ]),
    { WORKERD_TEST_MAX_ISOLATES_PER_LOOP: '4' }
  );

  const response = await fetch(server.url);
  assert.equal(response.status, 200, server.output());
  const data = await response.json();
  const output = await server.stop();

  // `w0` was evicted well before `w9` finished compiling, so calling it again starts a new isolate.
  assert.notEqual(
    data.w0Again,
    data.first.w0,
    'oldest idle isolate w0 should be evicted and recompiled'
  );
  // `w9` stayed within the cap of 4 (main + 3 most recent workers).
  assert.equal(
    data.w9Again,
    data.first.w9,
    'most recently used isolate w9 should remain resident'
  );

  const w0Jobs = jobs(output, 'w0');
  assert.equal(w0Jobs.length, 2, output);
  assert.equal(w0Jobs[0], w0Jobs[1], output);
  assert.equal(jobs(output, 'w9').length, 1, output);
});

test('touching an already-compiled isolate protects it from LRU eviction', async (t) => {
  const names = ['w0', 'w1', 'w2', 'w3'];
  const bindings = names
    .map((n) => `(name = "${n}", service = "${n}")`)
    .join(',');
  const server = await start(
    t,
    config([
      service(
        'main',
        `export default {
          async fetch(req, env) {
            const w0First = await (await env.w0.fetch(req.url)).text();
            const w1First = await (await env.w1.fetch(req.url)).text();
            const w2First = await (await env.w2.fetch(req.url)).text();
            // Cap is 4 (main + w0, w1, w2). Touching w0 makes w1 the oldest idle isolate.
            const w0Touched = await (await env.w0.fetch(req.url)).text();
            const w3First = await (await env.w3.fetch(req.url)).text();
            const w0After = await (await env.w0.fetch(req.url)).text();
            const w1After = await (await env.w1.fetch(req.url)).text();
            return Response.json({
              w0First, w0Touched, w0After, w1First, w1After, w2First, w3First
            });
          }
        };`,
        `bindings = [${bindings}],`
      ),
      ...names.map((n) => idWorker(n)),
    ]),
    { WORKERD_TEST_MAX_ISOLATES_PER_LOOP: '4' }
  );

  const response = await fetch(server.url);
  assert.equal(response.status, 200, server.output());
  const data = await response.json();
  const output = await server.stop();

  assert.equal(data.w0Touched, data.w0First);
  assert.equal(
    data.w0After,
    data.w0First,
    'touching w0 should keep it ahead of w1 in LRU order'
  );
  assert.notEqual(
    data.w1After,
    data.w1First,
    'untouched w1 should be evicted when w3 compiles'
  );
  assert.equal(jobs(output, 'w0').length, 1, output);
  assert.equal(jobs(output, 'w1').length, 2, output);
});

test('never evicts isolates with in-flight requests or pending waitUntil tasks', async (t) => {
  const release = Promise.withResolvers();

  const origin = http.createServer(async (req, res) => {
    if (req.url === '/inflight' || req.url === '/waituntil') {
      await release.promise;
    } else if (req.url === '/release') {
      release.resolve();
    }
    res.end('ok');
  });
  origin.listen(0, '127.0.0.1');
  await once(origin, 'listening');
  t.after(() => {
    release.resolve();
    origin.closeAllConnections();
    origin.close();
  });
  const originUrl = `http://127.0.0.1:${origin.address().port}`;

  const fillers = ['f0', 'f1', 'f2', 'f3'];
  const bindings = ['busy-req', 'busy-wu', ...fillers]
    .map((n) => `(name = "${n.replace('-', '_')}", service = "${n}")`)
    .join(',');

  const server = await start(
    t,
    config([
      '(name = "internet", network = (allow = ["private"]))',
      service(
        'main',
        `export default {
          async fetch(req, env) {
            const url = new URL(req.url);
            if (url.pathname === '/run') {
              const busyReq = env.busy_req.fetch('${originUrl}/inflight?hold=1');
              const busyWuId = await (await env.busy_wu.fetch('${originUrl}/waituntil?wu=1')).text();
              const busyReqId = await (await env.busy_req.fetch('http://local/ping')).text();
              const fillersFirst = {};
              for (const name of ${JSON.stringify(fillers)}) {
                fillersFirst[name] = await (await env[name].fetch(req.url)).text();
              }
              const busyReqAfter = await (await env.busy_req.fetch('http://local/ping')).text();
              const busyWuAfter = await (await env.busy_wu.fetch('http://local/ping')).text();
              const f0After = await (await env.f0.fetch(req.url)).text();
              await fetch('${originUrl}/release');
              const heldId = await (await busyReq).text();
              return Response.json({
                heldId, busyReqId, busyReqAfter, busyWuId, busyWuAfter,
                f0First: fillersFirst.f0, f0After
              });
            }
            return new Response('ok');
          }
        };`,
        `bindings = [${bindings}],`
      ),
      idWorker(
        'busy-req',
        `if (new URL(req.url).searchParams.get('hold') === '1') {
          await fetch('${originUrl}/inflight');
        }`
      ),
      idWorker(
        'busy-wu',
        `if (new URL(req.url).searchParams.get('wu') === '1') {
          ctx.waitUntil(fetch('${originUrl}/waituntil'));
        }`
      ),
      ...fillers.map((n) => idWorker(n)),
    ]),
    { WORKERD_TEST_MAX_ISOLATES_PER_LOOP: '3' }
  );

  const response = await fetch(`${server.url}run`);
  assert.equal(response.status, 200, server.output());
  const data = await response.json();
  const output = await server.stop();

  assert.equal(data.busyReqId, data.heldId);
  assert.equal(
    data.busyReqAfter,
    data.busyReqId,
    'isolate with in-flight request must not be evicted'
  );
  assert.equal(
    data.busyWuAfter,
    data.busyWuId,
    'isolate with pending waitUntil must not be evicted'
  );
  assert.notEqual(
    data.f0After,
    data.f0First,
    'idle filler isolate f0 should be evicted under cap=3'
  );
  assert.equal(jobs(output, 'busy-req').length, 1, output);
  assert.equal(jobs(output, 'busy-wu').length, 1, output);
});

test('never evicts an isolate hosting a live idle Durable Object', async (t) => {
  // Two-party barrier on a 2-loop server guarantees that both worker loops (including whichever
  // loop owns `Counter`) simultaneously receive a `/churn` connection and compile all fillers.
  let barrierCount = 0;
  const barrierRelease = Promise.withResolvers();
  const origin = http.createServer(async (_req, res) => {
    barrierCount += 1;
    if (barrierCount === 2) barrierRelease.resolve();
    await barrierRelease.promise;
    res.end('ok');
  });
  origin.listen(0, '127.0.0.1');
  await once(origin, 'listening');
  t.after(() => {
    barrierRelease.resolve();
    origin.closeAllConnections();
    origin.close();
  });
  const originUrl = `http://127.0.0.1:${origin.address().port}`;

  const fillers = ['f0', 'f1', 'f2'];
  const bindings = [
    '(name = "DO", durableObjectNamespace = (serviceName = "do-svc", className = "Counter"))',
    ...fillers.map((n) => `(name = "${n}", service = "${n}")`),
  ].join(',');

  const server = await start(
    t,
    config([
      '(name = "internet", network = (allow = ["private"]))',
      '(name = "store", disk = (path = "$DIR", writable = true))',
      service(
        'main',
        `export default {
          async fetch(req, env) {
            const url = new URL(req.url);
            if (url.pathname === '/do') {
              return env.DO.get(env.DO.idFromName('pinned')).fetch(req);
            }
            await fetch('${originUrl}/barrier');
            const ids = [];
            for (const name of ${JSON.stringify(fillers)}) {
              ids.push(await (await env[name].fetch(req.url)).text());
            }
            return Response.json(ids);
          }
        };`,
        `bindings = [${bindings}],`
      ),
      service(
        'do-svc',
        `let isolateId;
        export class Counter {
          constructor() { this.count = 0; }
          fetch() {
            isolateId ??= crypto.randomUUID();
            this.count += 1;
            return Response.json({ isolateId, count: this.count });
          }
        }
        export default { fetch() { return new Response(isolateId ??= crypto.randomUUID()); } };`,
        `durableObjectNamespaces = [(className = "Counter", uniqueKey = "eviction-do")],
         durableObjectStorage = (localDisk = "store"),`
      ),
      ...fillers.map((n) => idWorker(n)),
    ]),
    { WORKERD_TEST_MAX_ISOLATES_PER_LOOP: '2' },
    ['--loops', '2']
  );

  const before = await (await fetch(`${server.url}do`)).json();
  assert.equal(before.count, 1);

  // Two concurrent fresh connections on `--loops 2` are routed to both loops by Spread; the
  // barrier holds the first connection active while the second is accepted onto the other loop.
  const churn = await Promise.all([
    httpGet(`${server.url}churn`, false),
    httpGet(`${server.url}churn`, false),
  ]);
  for (const res of churn) assert.equal(res.status, 200, server.output());

  const after = await (await fetch(`${server.url}do`)).json();
  const output = await server.stop();

  const doThreads = jobs(output, 'do-svc');
  assert.equal(doThreads.length, 1, output);
  const [doThread] = doThreads;
  // Prove that eviction pressure actually ran on the loop hosting `Counter`.
  for (const filler of fillers) {
    assert.ok(
      jobs(output, filler).includes(doThread),
      `filler ${filler} should compile on Counter's owning loop ${doThread}:\n${output}`
    );
  }
  assert.equal(
    after.isolateId,
    before.isolateId,
    'isolate hosting a live idle Durable Object must not be evicted'
  );
  assert.equal(after.count, 2, 'live Durable Object state must stay intact');
});

test('deferred sweep reclaims isolates after a busy burst leaves a loop over cap', async (t) => {
  let arrivedCount = 0;
  const allArrived = Promise.withResolvers();
  const release = Promise.withResolvers();
  const origin = http.createServer(async (_req, res) => {
    arrivedCount += 1;
    if (arrivedCount === 3) allArrived.resolve();
    await release.promise;
    res.end('ok');
  });
  origin.listen(0, '127.0.0.1');
  await once(origin, 'listening');
  t.after(() => {
    release.resolve();
    origin.closeAllConnections();
    origin.close();
  });
  const originUrl = `http://127.0.0.1:${origin.address().port}`;

  const names = ['b0', 'b1', 'b2'];
  const bindings = names
    .map((n) => `(name = "${n}", service = "${n}")`)
    .join(',');

  const server = await start(
    t,
    config([
      '(name = "internet", network = (allow = ["private"]))',
      service(
        'main',
        `let isolateId;
        export default {
          async fetch(req, env) {
            isolateId ??= crypto.randomUUID();
            const url = new URL(req.url);
            if (url.pathname === '/burst') {
              const entries = await Promise.all(${JSON.stringify(names)}.map(async (name) => [
                name,
                await (await env[name].fetch('${originUrl}/hold?hold=1')).text(),
              ]));
              return Response.json({ main: isolateId, workers: Object.fromEntries(entries) });
            }
            const target = url.searchParams.get('target');
            const targetId = target
              ? await (await env[target].fetch('http://local/ping')).text()
              : null;
            return Response.json({ main: isolateId, targetId });
          }
        };`,
        `bindings = [${bindings}],`
      ),
      ...names.map((n) =>
        idWorker(
          n,
          `if (new URL(req.url).searchParams.get('hold') === '1') {
            await fetch('${originUrl}/hold');
          }`
        )
      ),
    ]),
    {
      WORKERD_TEST_MAX_ISOLATES_PER_LOOP: '2',
      WORKERD_TEST_SWEEP_INTERVAL_MS: '100',
    }
  );

  // Reuse one keep-alive connection so all requests land on the exact same worker thread.
  const agent = new http.Agent({ keepAlive: true, maxSockets: 1 });
  t.after(() => agent.destroy());

  const burstPromise = httpGet(`${server.url}burst`, agent);
  const burstEndedEarly = burstPromise.then(
    (res) => {
      throw new Error(
        `burst request ended early with status ${res.status} (${arrivedCount}/3 arrived):\n${res.body}\n${server.output()}`
      );
    },
    (err) => {
      throw err;
    }
  );
  // Prevent an unhandled rejection on the losing branch once allArrived wins the race.
  burstEndedEarly.catch(() => {});
  try {
    await Promise.race([allArrived.promise, burstEndedEarly]);
  } finally {
    release.resolve();
  }
  const burstRes = await burstPromise;
  assert.equal(burstRes.status, 200, server.output());
  const burstData = JSON.parse(burstRes.body);
  const [thread] = jobs(server.output(), 'main');
  assert.ok(thread !== undefined, server.output());

  // All 4 isolates (main, b0, b1, b2) were busy simultaneously (> cap=2), arming the deferred
  // sweep. Wait for 2 sweep evictions regardless of which order the workers became idle.
  const twoEvicts = new RegExp(
    `lazy evict ${thread} [\\w-]+[\\s\\S]*lazy evict ${thread} [\\w-]+`
  );
  await server.waitFor(twoEvicts);
  const evicted = [
    ...server
      .output()
      .matchAll(new RegExp(`lazy evict ${thread} ([\\w-]+)`, 'g')),
  ].map(([, name]) => name);
  assert.equal(evicted.length, 2, server.output());

  // Verify every worker evicted by the sweep recompiles with a new isolateId on the same thread.
  let checkedMain = false;
  for (const name of evicted.filter((n) => n !== 'main')) {
    const checkRes = await httpGet(
      `${server.url}check?target=${encodeURIComponent(name)}`,
      agent
    );
    assert.equal(checkRes.status, 200, server.output());
    const checkData = JSON.parse(checkRes.body);
    assert.notEqual(
      checkData.targetId,
      burstData.workers[name],
      `evicted worker ${name} should recompile after deferred sweep`
    );
    if (!checkedMain && evicted.includes('main')) {
      assert.notEqual(
        checkData.main,
        burstData.main,
        'evicted worker main should recompile after deferred sweep'
      );
      checkedMain = true;
    }
  }
  if (evicted.includes('main')) assert.ok(checkedMain);

  const output = await server.stop();
  for (const name of evicted) {
    const nameJobs = jobs(output, name).filter((t) => t === thread);
    assert.equal(nameJobs.length, 2, `${name} jobs on ${thread}:\n${output}`);
  }
});

test('idle lazy workers with limits.memoryMb are evictable and still recycle on OOM', async (t) => {
  const names = ['c0', 'c1', 'c2', 'c3'];
  const bindings = names
    .map((n) => `(name = "${n}", service = "${n}")`)
    .join(',');

  const server = await start(
    t,
    config([
      service(
        'main',
        `export default {
          async fetch(req, env) {
            const url = new URL(req.url);
            if (url.pathname === '/evict') {
              const first = {};
              for (const name of ${JSON.stringify(names)}) {
                first[name] = await (await env[name].fetch('http://local/ping')).text();
              }
              const c0Again = await (await env.c0.fetch('http://local/ping')).text();
              return Response.json({ c0First: first.c0, c0Again });
            }
            if (url.pathname === '/oom') {
              try {
                return await env.c0.fetch('http://local/oom');
              } catch (err) {
                return new Response(String(err), { status: 500 });
              }
            }
            return env.c0.fetch('http://local/ping');
          }
        };`,
        `bindings = [${bindings}],`
      ),
      ...names.map((n) =>
        service(
          n,
          `let isolateId;
          export default {
            fetch(req) {
              isolateId ??= crypto.randomUUID();
              if (new URL(req.url).pathname === '/oom') {
                const sink = [];
                for (let i = 0; i < 6144; ++i) sink.push(new Array(8192).fill(i));
                return new Response(String(sink.length));
              }
              return new Response(isolateId);
            }
          };`,
          'limits = (memoryMb = 128),'
        )
      ),
    ]),
    { WORKERD_TEST_MAX_ISOLATES_PER_LOOP: '3' }
  );

  const agent = new http.Agent({ keepAlive: true, maxSockets: 1 });
  t.after(() => agent.destroy());

  const evictRes = await httpGet(`${server.url}evict`, agent);
  assert.equal(evictRes.status, 200, server.output());
  const evictData = JSON.parse(evictRes.body);
  assert.notEqual(
    evictData.c0Again,
    evictData.c0First,
    'memory-limited worker c0 must be evictable when idle'
  );

  const oomRes = await httpGet(`${server.url}oom`, agent);
  assert.equal(oomRes.status, 500, server.output());

  const recoveredRes = await httpGet(`${server.url}ping`, agent);
  assert.equal(recoveredRes.status, 200, server.output());
  assert.notEqual(
    recoveredRes.body,
    evictData.c0Again,
    'condemned memory-limited worker should recycle after OOM'
  );

  // Run one more eviction pass on the same loop to verify the recycled isolate was re-registered
  // in the LRU cache and remains evictable.
  const postRecycleRes = await httpGet(`${server.url}evict`, agent);
  assert.equal(postRecycleRes.status, 200, server.output());
  const postRecycle = JSON.parse(postRecycleRes.body);
  assert.equal(
    postRecycle.c0First,
    recoveredRes.body,
    'recycled c0 should still be resident before post-recycle eviction pass'
  );
  assert.notEqual(
    postRecycle.c0Again,
    recoveredRes.body,
    'recycled c0 should be registered in LRU and evictable'
  );

  const output = await server.stop(10000, { allowUncaught: true });
  assert.equal(
    jobs(output, 'main').length,
    1,
    `all phases should run on the same worker loop:\n${output}`
  );
  assert.match(
    output,
    /Terminating Worker isolate due to memory pressure/,
    output
  );
});

test('concurrent requests and Durable Object startup survive aggressive eviction churn', async (t) => {
  const names = ['w0', 'w1', 'w2', 'w3', 'w4', 'w5'];
  const bindings = [
    ...names.map((n) => `(name = "${n}", service = "${n}")`),
    '(name = "DO", durableObjectNamespace = (serviceName = "do-churn", className = "Box"))',
  ].join(',');

  const server = await start(
    t,
    config([
      '(name = "store", disk = (path = "$DIR", writable = true))',
      service(
        'main',
        `export default {
          async fetch(req, env) {
            const i = Number(new URL(req.url).searchParams.get('i') ?? 0);
            const target = ${JSON.stringify(names)}[i % ${names.length}];
            const a = await (await env[target].fetch(req.url)).text();
            const b = await (await env.DO.get(env.DO.idFromName('box-' + (i % 4))).fetch(req)).text();
            return Response.json({ a, b });
          }
        };`,
        `bindings = [${bindings}],`
      ),
      ...names.map((n) => idWorker(n)),
      service(
        'do-churn',
        `let isolateId;
        export class Box {
          fetch() { return new Response(isolateId ??= crypto.randomUUID()); }
        }
        export default { fetch() { return new Response(isolateId ??= crypto.randomUUID()); } };`,
        `durableObjectNamespaces = [(className = "Box", uniqueKey = "eviction-churn")],
         durableObjectStorage = (localDisk = "store"),`
      ),
    ]),
    { WORKERD_TEST_MAX_ISOLATES_PER_LOOP: '2' }
  );

  const responses = await Promise.all(
    Array.from({ length: 30 }, (_, i) => fetch(`${server.url}?i=${i}`))
  );
  for (const res of responses) {
    assert.equal(res.status, 200, server.output());
    const body = await res.json();
    assert.match(body.a, /^[0-9a-f-]{36}$/);
    assert.match(body.b, /^[0-9a-f-]{36}$/);
  }
  await server.stop();
});

test('abandoned cold starts still complete and release compile reservations', async (t) => {
  const abandoned = ['ab0', 'ab1', 'ab2', 'ab3'];
  const kept = ['w0', 'w1'];
  const bindings = [...abandoned, ...kept]
    .map((n) => `(name = "${n}", service = "${n}")`)
    .join(',');

  const server = await start(
    t,
    config([
      service(
        'main',
        `export default {
          async fetch(req, env) {
            const url = new URL(req.url);
            if (url.pathname === '/abandon') {
              // Start lazy compilation for ab0..ab3 while main is busy and return immediately
              // without awaiting, dropping every request waiter before compilation finishes.
              for (const name of ${JSON.stringify(abandoned)}) {
                void env[name].fetch(req.url);
              }
              return new Response('abandoned');
            }
            const w0First = await (await env.w0.fetch(req.url)).text();
            const w1First = await (await env.w1.fetch(req.url)).text();
            const w0Again = await (await env.w0.fetch(req.url)).text();
            return Response.json({ w0First, w1First, w0Again });
          }
        };`,
        `bindings = [${bindings}],`
      ),
      ...abandoned.map((n) => idWorker(n)),
      ...kept.map((n) => idWorker(n)),
    ]),
    { WORKERD_TEST_MAX_ISOLATES_PER_LOOP: '3' },
    ['--loops', '2']
  );

  // Reuse one keep-alive connection so `/abandon` and `/verify` run on the same worker loop.
  const agent = new http.Agent({ keepAlive: true, maxSockets: 1 });
  t.after(() => agent.destroy());

  const abandonRes = await httpGet(`${server.url}abandon`, agent);
  assert.equal(abandonRes.status, 200, server.output());
  const [thread] = jobs(server.output(), 'main');
  assert.ok(thread !== undefined, server.output());

  // `main` + `ab0..ab3` = 5 isolates under cap=3. Because `main` was busy when all four
  // `begin_compile()` calls ran, zero pre-compile evictions occurred; seeing 2 post-publish
  // evictions on `thread` proves all four abandoned tasks completed, published, and dropped their
  // `in_flight_compiles` reservations without any waiter polling them.
  const twoEvicts = new RegExp(
    `lazy evict ${thread} [\\w-]+[\\s\\S]*lazy evict ${thread} [\\w-]+`
  );
  await server.waitFor(twoEvicts);

  // With cap=3 and all compile reservations released (`in_flight_compiles == 0`), warming `w0`
  // and `w1` alongside `main` fits within the cap (3 <= 3), so `w0` must remain resident.
  const verifyRes = await httpGet(`${server.url}verify`, agent);
  assert.equal(verifyRes.status, 200, server.output());
  const verify = JSON.parse(verifyRes.body);
  const output = await server.stop();

  assert.equal(
    verify.w0Again,
    verify.w0First,
    'abandoned cold starts must not strand in_flight_compiles and over-evict w0'
  );
  assert.ok(
    jobs(output, 'main').every((t) => t === thread),
    `expected all main jobs on thread ${thread}:\n${output}`
  );
  const w0Jobs = jobs(output, 'w0');
  assert.equal(w0Jobs.length, 1, output);
  assert.equal(w0Jobs[0], thread, output);
});
