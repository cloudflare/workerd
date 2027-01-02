// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// End-to-end tests for Python Workers under `workerd serve --multithreaded`:
//   1. Static Python Workers compile lazily across worker loops, share one process-wide
//      PyodideBundleManager, and leave idle Python Workers uncompiled on worker threads.
//   2. Lazy-compiled Python Workers participate in per-loop IsolateCache LRU eviction and
//      transparently recompile on subsequent requests.
//   3. Python Durable Objects shard across worker loops with persisted localDisk storage.
//   4. Dynamic Python Workers (`workerLoader`) load concurrently across worker loops without
//      duplicating bundle fetches or racing on bundle registration.
//   5. Read-only `--python-load-snapshot` + `--python-snapshot-dir` works across worker loops.
//   6. Cluster deployments containing Python Workers serve across multithreaded worker loops.
//   7. `CompileStop` cleanly interrupts a Python Worker stuck in top-level startup on shutdown.

import assert from 'node:assert/strict';
import { execFile, spawn } from 'node:child_process';
import { createHash } from 'node:crypto';
import { EventEmitter, once } from 'node:events';
import { mkdtemp, rm, writeFile } from 'node:fs/promises';
import http from 'node:http';
import { tmpdir } from 'node:os';
import { basename, dirname, join } from 'node:path';
import { env, platform } from 'node:process';
import { createInterface } from 'node:readline';
import { describe, test as nodeTest } from 'node:test';
import { promisify } from 'node:util';

import { FakeS3Server } from '../cluster/fake-s3.mjs';

// Each case boots one or more Pyodide isolates (~30 s under TSan), so Bazel shards the cases
// (`shard_count`): each shard runs every SHARDS-th declared case starting at SHARD.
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

const binary = env.WORKERD_BINARY;
const bundleFile = env.PYODIDE_BUNDLE_FILE;
const snapshotFile = env.PYODIDE_SNAPSHOT_FILE;
const pyCompatFlag = env.PYODIDE_COMPAT_FLAG;

assert.ok(binary, 'WORKERD_BINARY must be set');
assert.ok(bundleFile, 'PYODIDE_BUNDLE_FILE must be set');
assert.ok(snapshotFile, 'PYODIDE_SNAPSHOT_FILE must be set');
assert.ok(pyCompatFlag, 'PYODIDE_COMPAT_FLAG must be set');

const bundleDir = dirname(bundleFile);
const snapshotDir = dirname(snapshotFile);
const snapshotName = basename(snapshotFile);
const execute = promisify(execFile);

const pyFlagsList = [
  'python_workers',
  pyCompatFlag,
  'disable_python_external_sdk',
];

function pythonService(
  name,
  source,
  options = '',
  { lazySource = null, extraFlags = [] } = {}
) {
  const modules = [
    `(name = "main.py", pythonModule = ${JSON.stringify(source)})`,
  ];
  if (lazySource !== null) {
    modules.push(
      `(name = "lazy-test.py", pythonModule = ${JSON.stringify(lazySource)})`
    );
  }
  const flags = [...pyFlagsList, ...extraFlags]
    .map((f) => JSON.stringify(f))
    .join(', ');
  return `(name = "${name}", worker = (
    modules = [${modules.join(',')}],
    compatibilityDate = "2026-01-01",
    compatibilityFlags = [${flags}],
    ${options}
  ))`;
}

function jsService(name, source, options = '') {
  return `(name = "${name}", worker = (
    modules = [(name = "main.js", esModule = ${JSON.stringify(source)})],
    compatibilityDate = "2026-01-01",
    ${options}
  ))`;
}

function makeConfig(services, socketService = 'main', extra = '') {
  return `using Workerd = import "/workerd/workerd.capnp";
    const config :Workerd.Config = (
      services = [${services.join(',')}],
      sockets = [(name = "http", address = "127.0.0.1:0", http = (), service = "${socketService}")],
      ${extra}
    );`;
}

const CLUSTER_CONFIG = (stopTimeoutMs = 10000) => `cluster = (
  bucket = "s3://wdtest/cluster",
  bucketOptions = [
    "aws_region=us-east-1",
    "aws_access_key_id=wdtest",
    "aws_secret_access_key=wdtest-secret",
  ],
  address = "127.0.0.1:0",
  key = "test-cluster-shared-secret-of-32-bytes",
  stopTimeoutMs = ${stopTimeoutMs},
  unsafeTimeDivisor = 4,
),`;

async function startServer(
  t,
  contents,
  { extraArgs = [], extraEnv = {} } = {}
) {
  const dir = await mkdtemp(join(tmpdir(), 'workerd-mt-py-'));
  t.after(() => rm(dir, { recursive: true, force: true }));
  const path = join(dir, 'config.capnp');
  await writeFile(path, contents.replaceAll('$DIR', dir.replaceAll('\\', '/')));

  const child = spawn(
    binary,
    [
      'serve',
      path,
      '--experimental',
      '--verbose',
      '--control-fd=3',
      '--multithreaded',
      '--loops=2',
      `--pyodide-bundle-disk-cache-dir=${bundleDir}`,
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

  async function until(predicate, timeoutMs = 60000) {
    const signal = AbortSignal.timeout(timeoutMs);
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
    dir,
    port,
    url: `http://127.0.0.1:${port}`,
    output: () => output,
    waitFor: (pattern, timeoutMs = 30000) =>
      until(() => pattern.test(output), timeoutMs),
    async stop(timeoutMs = 15000, { allowUncaught = false } = {}) {
      child.kill('SIGTERM');
      const watchdog = setTimeout(() => child.kill('SIGKILL'), timeoutMs);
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

function httpGet(url, agent, timeoutMs = 45_000) {
  return new Promise((resolve, reject) => {
    http
      .get(url, { agent, signal: AbortSignal.timeout(timeoutMs) }, (res) => {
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

// Holds `count` incoming HTTP requests until all arrive, forcing concurrent execution across
// worker loops.
async function startBarrier(t, count) {
  let arrived = [];
  const server = http.createServer((_req, res) => {
    arrived.push(res);
    if (arrived.length >= count) {
      for (const r of arrived.splice(0)) {
        r.writeHead(200);
        r.end('go');
      }
    }
  });
  await new Promise((resolve) => server.listen(0, '127.0.0.1', resolve));
  t.after(() => {
    server.closeAllConnections();
    server.close();
  });
  return `http://127.0.0.1:${server.address().port}/barrier`;
}

describe('Python Workers under --multithreaded', { concurrency: 3 }, () => {
  test('static Python Workers compile lazily across worker loops and leave idle workers uncompiled', async (t) => {
    const barrierUrl = await startBarrier(t, 2);
    const pyMain = `
import json
import sys
import uuid
from workers import Response, WorkerEntrypoint, fetch

print("evaluated py-main", flush=True)
ISOLATE_ID = None

class Default(WorkerEntrypoint):
    async def fetch(self, request):
        global ISOLATE_ID
        if ISOLATE_ID is None:
            ISOLATE_ID = str(uuid.uuid4())
        if "barrier=1" in request.url:
            await fetch(${JSON.stringify(barrierUrl)})
        return Response(
            json.dumps({
                "isolateId": ISOLATE_ID,
                "major": sys.version_info.major,
                "minor": sys.version_info.minor,
                "sum": 19 + 23,
            }),
            headers={"content-type": "application/json"},
        )
`;
    const pyIdle = `
from workers import Response, WorkerEntrypoint

print("evaluated py-idle", flush=True)

class Default(WorkerEntrypoint):
    async def fetch(self, request):
        return Response("idle")
`;

    const server = await startServer(
      t,
      makeConfig(
        [
          '(name = "internet", network = (allow = ["private"]))',
          pythonService('py-main', pyMain),
          pythonService('py-idle', pyIdle),
        ],
        'py-main'
      )
    );

    // Two concurrent requests synchronized via the barrier force both worker loops to compile
    // and serve `py-main`.
    const agents = [
      new http.Agent({ keepAlive: false }),
      new http.Agent({ keepAlive: false }),
    ];
    const [r1, r2] = await Promise.all(
      agents.map((agent) => httpGet(`${server.url}/?barrier=1`, agent))
    );
    assert.equal(r1.status, 200, server.output());
    assert.equal(r2.status, 200, server.output());
    const d1 = JSON.parse(r1.body);
    const d2 = JSON.parse(r2.body);
    assert.equal(d1.major, 3);
    assert.equal(d1.sum, 42);
    assert.equal(d2.sum, 42);
    assert.notEqual(
      d1.isolateId,
      d2.isolateId,
      'each worker loop should run its own Python isolate'
    );

    const output = await server.stop();
    const mainJobs = jobs(output, 'py-main');
    assert.equal(new Set(mainJobs).size, 2, output);
    assert.deepEqual(jobs(output, 'py-idle'), [], output);
    assert.equal(output.match(/evaluated py-idle/g)?.length, 1, output);
  });

  test('lazy Python Workers participate in IsolateCache LRU eviction and transparently recompile', async (t) => {
    const names = ['py0', 'py1', 'py2'];
    const bindings = names
      .map((n) => `(name = "${n}", service = "${n}")`)
      .join(',');
    const pyIdWorker = (name) =>
      pythonService(
        name,
        `
import uuid
from workers import Response, WorkerEntrypoint

ISOLATE_ID = None

class Default(WorkerEntrypoint):
    async def fetch(self, request):
        global ISOLATE_ID
        if ISOLATE_ID is None:
            ISOLATE_ID = str(uuid.uuid4())
        return Response(ISOLATE_ID)
`,
        '',
        { extraFlags: ['disable_python_dedicated_snapshot'] }
      );

    const server = await startServer(
      t,
      makeConfig([
        jsService(
          'main',
          `export default {
          async fetch(req, env) {
            const first = {};
            for (const name of ${JSON.stringify(names)}) {
              first[name] = await (await env[name].fetch(req.url)).text();
            }
            const py0Again = await (await env.py0.fetch(req.url)).text();
            const py2Again = await (await env.py2.fetch(req.url)).text();
            return Response.json({ first, py0Again, py2Again });
          }
        };`,
          `bindings = [${bindings}],`
        ),
        ...names.map(pyIdWorker),
      ]),
      // Cap of 3 per loop: main + 2 most recently used Python isolates.
      // Load the prebuilt baseline snapshot to keep Python isolate boots fast.
      {
        extraArgs: [
          `--python-snapshot-dir=${snapshotDir}`,
          `--python-load-snapshot=${snapshotName}`,
        ],
        extraEnv: { WORKERD_TEST_MAX_ISOLATES_PER_LOOP: '3' },
      }
    );

    const res = await httpGet(`${server.url}/`);
    assert.equal(res.status, 200, server.output());
    const data = JSON.parse(res.body);
    const output = await server.stop();

    assert.notEqual(
      data.py0Again,
      data.first.py0,
      'oldest idle Python isolate py0 should be evicted and recompiled'
    );
    assert.equal(
      data.py2Again,
      data.first.py2,
      'most recently used Python isolate py2 should stay resident'
    );
    const py0Jobs = jobs(output, 'py0');
    assert.equal(py0Jobs.length, 2, output);
    assert.equal(py0Jobs[0], py0Jobs[1], output);
    assert.equal(jobs(output, 'py2').length, 1, output);
  });

  test('Python Durable Objects persist state across concurrent requests from multiple loops', async (t) => {
    const pyDo = `
import json
import uuid
from workers import DurableObject, Response, WorkerEntrypoint

ISOLATE_ID = None

class Counter(DurableObject):
    def __init__(self, ctx, env):
        super().__init__(ctx, env)

    async def fetch(self, request):
        global ISOLATE_ID
        if ISOLATE_ID is None:
            ISOLATE_ID = str(uuid.uuid4())
        n = await self.ctx.storage.get("count")
        n = (n or 0) + 1
        await self.ctx.storage.put("count", n)
        return Response(
            json.dumps({"count": n, "doIsolateId": ISOLATE_ID}),
            headers={"content-type": "application/json"},
        )

class Default(WorkerEntrypoint):
    async def fetch(self, request):
        stub = self.env.COUNTER.get(self.env.COUNTER.idFromName("shared"))
        return await stub.fetch("http://do/inc")
`;

    const server = await startServer(
      t,
      makeConfig([
        pythonService(
          'main',
          pyDo,
          `durableObjectNamespaces = [(className = "Counter", uniqueKey = "py-mt-counter")],
         durableObjectStorage = (localDisk = "storage"),
         bindings = [(name = "COUNTER", durableObjectNamespace = "Counter")],`,
          { extraFlags: ['disable_python_dedicated_snapshot'] }
        ),
        '(name = "storage", disk = (path = "$DIR", writable = true))',
      ]),
      // Load the prebuilt baseline snapshot to keep Python isolate boots fast.
      {
        extraArgs: [
          `--python-snapshot-dir=${snapshotDir}`,
          `--python-load-snapshot=${snapshotName}`,
        ],
      }
    );

    const results = await Promise.all(
      Array.from({ length: 6 }, () =>
        httpGet(`${server.url}/`, new http.Agent({ keepAlive: false }))
      )
    );
    for (const r of results) {
      assert.equal(r.status, 200, server.output());
    }
    const payloads = results.map((r) => JSON.parse(r.body));
    assert.deepEqual(
      payloads.map((p) => p.count).sort((a, b) => a - b),
      [1, 2, 3, 4, 5, 6]
    );
    assert.equal(
      new Set(payloads.map((p) => p.doIsolateId)).size,
      1,
      'all requests for the same named Python DO should route to one owning isolate'
    );

    await server.stop();
  });

  test('dynamic Python Workers via workerLoader load concurrently across worker loops', async (t) => {
    const barrierUrl = await startBarrier(t, 2);
    const dynamicPy = `
import json
import uuid
from workers import Response, WorkerEntrypoint

ISOLATE_ID = None

class Default(WorkerEntrypoint):
    async def fetch(self, request):
        global ISOLATE_ID
        if ISOLATE_ID is None:
            ISOLATE_ID = str(uuid.uuid4())
        return Response(
            json.dumps({"from": "dynamic-py", "isolateId": ISOLATE_ID}),
            headers={"content-type": "application/json"},
        )
`;

    // Static config has NO Python Workers, so ProcessState's PyodideBundleManager starts empty.
    // Both worker loops hit the barrier and then load the dynamic Python Worker simultaneously
    // (unit tests in pyodide-test.rs cover SingleFlight HTTP dedup; this E2E covers concurrent
    // multi-loop dynamic Python Worker loading and shared PyodideBundleManager registration).
    const server = await startServer(
      t,
      makeConfig([
        '(name = "internet", network = (allow = ["private"]))',
        jsService(
          'main',
          `export default {
          async fetch(request, env) {
            await fetch(${JSON.stringify(barrierUrl)});
            const worker = env.LOADER.get("py-dyn", () => ({
              compatibilityDate: "2026-01-01",
              allowExperimental: true,
              compatibilityFlags: ${JSON.stringify(pyFlagsList)},
              mainModule: "main.py",
              modules: { "main.py": { py: ${JSON.stringify(dynamicPy)} } },
            }));
            return await worker.getEntrypoint().fetch(request);
          }
        };`,
          `compatibilityFlags = ["experimental"],
         bindings = [(name = "LOADER", workerLoader = ())],`
        ),
      ])
    );

    const [r1, r2] = await Promise.all([
      httpGet(`${server.url}/1`, new http.Agent({ keepAlive: false })),
      httpGet(`${server.url}/2`, new http.Agent({ keepAlive: false })),
    ]);
    assert.equal(r1.status, 200, server.output());
    assert.equal(r2.status, 200, server.output());
    const d1 = JSON.parse(r1.body);
    const d2 = JSON.parse(r2.body);
    assert.equal(d1.from, 'dynamic-py');
    assert.equal(d2.from, 'dynamic-py');
    assert.notEqual(d1.isolateId, d2.isolateId);

    await server.stop();
  });

  test('read-only --python-load-snapshot works under --multithreaded across worker loops', async (t) => {
    const barrierUrl = await startBarrier(t, 2);
    const pySnap = `
import json
import uuid
from _cf_internal_snapshot_info import loadedBaselineSnapshot, loadedSnapshot
from workers import Response, WorkerEntrypoint, fetch

ISOLATE_ID = None

class Default(WorkerEntrypoint):
    async def fetch(self, request):
        global ISOLATE_ID
        if ISOLATE_ID is None:
            ISOLATE_ID = str(uuid.uuid4())
        await fetch(${JSON.stringify(barrierUrl)})
        return Response(
            json.dumps({
                "isolateId": ISOLATE_ID,
                "loadedSnapshot": loadedSnapshot,
                "loadedBaselineSnapshot": loadedBaselineSnapshot,
            }),
            headers={"content-type": "application/json"},
        )
`;

    const snapConfig = makeConfig([
      '(name = "internet", network = (allow = ["private"]))',
      pythonService('main', pySnap, '', {
        extraFlags: ['disable_python_dedicated_snapshot'],
      }),
    ]);

    // First verify `--python-load-snapshot` is actually honored under `--multithreaded`: a missing
    // snapshot file must fail startup rather than silently falling back to cold Pyodide boot.
    const missingDir = await mkdtemp(join(tmpdir(), 'workerd-mt-py-nosnap-'));
    t.after(() => rm(missingDir, { recursive: true, force: true }));
    const missingConfigPath = join(missingDir, 'config.capnp');
    await writeFile(missingConfigPath, snapConfig);
    await assert.rejects(
      execute(binary, [
        'serve',
        missingConfigPath,
        '--experimental',
        '--multithreaded',
        '--loops=2',
        `--pyodide-bundle-disk-cache-dir=${bundleDir}`,
        `--python-snapshot-dir=${snapshotDir}`,
        '--python-load-snapshot=nonexistent-snapshot.bin',
      ]),
      (err) => {
        assert.notEqual(err.code, 0);
        const output = `${err.stdout ?? ''}\n${err.stderr ?? ''}`;
        assert.match(output, /nonexistent-snapshot\.bin|snapshot/i);
        return true;
      }
    );

    const server = await startServer(t, snapConfig, {
      extraArgs: [
        `--python-snapshot-dir=${snapshotDir}`,
        `--python-load-snapshot=${snapshotName}`,
      ],
    });

    const [r1, r2] = await Promise.all([
      httpGet(`${server.url}/a`, new http.Agent({ keepAlive: false })),
      httpGet(`${server.url}/b`, new http.Agent({ keepAlive: false })),
    ]);
    assert.equal(r1.status, 200, server.output());
    assert.equal(r2.status, 200, server.output());
    const d1 = JSON.parse(r1.body);
    const d2 = JSON.parse(r2.body);
    assert.equal(d1.loadedSnapshot, true);
    assert.equal(d1.loadedBaselineSnapshot, true);
    assert.equal(d2.loadedSnapshot, true);
    assert.equal(d2.loadedBaselineSnapshot, true);
    assert.notEqual(d1.isolateId, d2.isolateId);

    await server.stop();
  });

  test('multithreaded cluster node serves a deployed Python Worker', async (t) => {
    const dir = await mkdtemp(join(tmpdir(), 'workerd-mt-py-cluster-'));
    t.after(() => rm(dir, { recursive: true, force: true }));
    const s3 = new FakeS3Server({ dialect: 's3' });
    await s3.listen();
    t.after(() => s3.close());

    const deploymentCapnp = join(dir, 'py-deploy.capnp');
    await writeFile(
      deploymentCapnp,
      `using Workerd = import "/workerd/workerd.capnp";
    const deployment :Workerd.Config = (
      services = [${pythonService(
        'py-deploy',
        `
import json
import uuid
from workers import Response, WorkerEntrypoint

ISOLATE_ID = None

class Default(WorkerEntrypoint):
    async def fetch(self, request):
        global ISOLATE_ID
        if ISOLATE_ID is None:
            ISOLATE_ID = str(uuid.uuid4())
        return Response(
            json.dumps({"service": "py-deploy", "isolateId": ISOLATE_ID}),
            headers={"content-type": "application/json"},
        )
`
      )}],
    );`
    );
    const { stdout: compiled } = await execute(
      binary,
      ['compile', '--config-only', deploymentCapnp],
      { encoding: 'buffer' }
    );
    const version = createHash('sha256').update(compiled).digest('hex');
    const put = async (key, body) => {
      const res = await fetch(
        `http://127.0.0.1:${s3.port}/wdtest/cluster/v1/deploy/${key}`,
        { method: 'PUT', body }
      );
      assert.equal(res.status, 200);
    };
    await put(`py-deploy/${version}/config.bin`, compiled);
    await put(
      `py-deploy/${version}/manifest.json`,
      JSON.stringify({ format: 1, name: 'py-deploy', version, requires: [] })
    );
    await put(
      'catalog.json',
      JSON.stringify({
        format: 1,
        revision: 1,
        deployments: { 'py-deploy': { version } },
      })
    );

    const server = await startServer(
      t,
      makeConfig(
        [
          '(name = "internet", network = (allow = ["public", "private"]))',
          '(name = "local", disk = (path = "$DIR", writable = true))',
          jsService(
            'main',
            `export default {
            async fetch(request, env) {
              return await env.PY.fetch(request);
            }
          };`,
            'bindings = [(name = "PY", service = "py-deploy")],'
          ),
        ],
        'main',
        CLUSTER_CONFIG(10000)
      ),
      {
        extraEnv: { AWS_ENDPOINT_URL: `http://127.0.0.1:${s3.port}` },
      }
    );

    const res = await httpGet(`${server.url}/`);
    assert.equal(res.status, 200, server.output());
    const data = JSON.parse(res.body);
    assert.equal(data.service, 'py-deploy');
    assert.ok(data.isolateId);

    await server.stop();
  });

  test('CompileStop cleanly interrupts a Python Worker stuck in lazy startup on shutdown deadline', async (t) => {
    const s3 = new FakeS3Server({ dialect: 's3' });
    await s3.listen();
    t.after(() => s3.close());

    const validPy = `
from workers import Response, WorkerEntrypoint

class Default(WorkerEntrypoint):
    async def fetch(self, request):
        return Response("ok")
`;
    const spinningPy = `
print("py-spinner entered top level", flush=True)
while True:
    pass
`;

    const server = await startServer(
      t,
      makeConfig(
        [
          '(name = "internet", network = (allow = ["private"]))',
          pythonService('main', validPy, '', { lazySource: spinningPy }),
        ],
        'main',
        CLUSTER_CONFIG(1500)
      ),
      {
        extraEnv: { AWS_ENDPOINT_URL: `http://127.0.0.1:${s3.port}` },
      }
    );

    // Trigger lazy compilation on a worker thread, which enters the infinite loop in lazy-test.py.
    const inflight = httpGet(
      `${server.url}/`,
      new http.Agent({ keepAlive: false })
    ).catch(() => null);
    await server.waitFor(/py-spinner entered top level/);

    // SIGTERM starts the 1500ms cluster stopTimeoutMs deadline, after which ShutdownMode::Abort
    // triggers CompileStop to interrupt Pyodide startup and exit cleanly.
    await server.stop(15000, { allowUncaught: true });
    await inflight;
  });
});
