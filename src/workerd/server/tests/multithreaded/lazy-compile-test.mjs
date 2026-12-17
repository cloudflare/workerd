// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

import assert from 'node:assert/strict';
import { execFile, spawn } from 'node:child_process';
import { createHash } from 'node:crypto';
import { createSocket } from 'node:dgram';
import { EventEmitter, once } from 'node:events';
import { mkdtemp, rm, writeFile } from 'node:fs/promises';
import http from 'node:http';
import { tmpdir } from 'node:os';
import { join } from 'node:path';
import { env, platform } from 'node:process';
import { createInterface } from 'node:readline';
import { test } from 'node:test';
import { promisify } from 'node:util';

import { FakeS3Server } from '../cluster/fake-s3.mjs';

const binary = env.WORKERD_BINARY;
const execute = promisify(execFile);
const ok = 'export default { fetch() { return new Response("ok"); } };';

// With the compiler test hook, lazy-test.js is the main module only on a worker
// thread. This lets validation succeed even for the shutdown and failure cases.
function service(name, source = ok, options = '', lazySource) {
  const modules = [
    `(name = "main.js", esModule = ${JSON.stringify(`console.log("evaluated ${name}");\n${source}`)})`,
  ];
  if (lazySource) {
    modules.push(
      `(name = "lazy-test.js", esModule = ${JSON.stringify(lazySource)})`
    );
  }
  return `(name = "${name}", worker = (
    modules = [${modules.join(',')}], compatibilityDate = "2026-01-01",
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

async function fixture(t, contents) {
  const dir = await mkdtemp(join(tmpdir(), 'lazy-compile-'));
  t.after(() => rm(dir, { recursive: true, force: true }));
  const path = join(dir, 'config.capnp');
  await writeFile(path, contents.replaceAll('$DIR', dir.replaceAll('\\', '/')));
  return path;
}

async function start(
  t,
  contents,
  extraEnv = {},
  multithreaded = true,
  extraArgs = []
) {
  const path = await fixture(t, contents);
  const child = spawn(
    binary,
    [
      'serve',
      path,
      '--experimental',
      '--verbose',
      '--control-fd=3',
      ...(multithreaded ? ['--multithreaded', '--loops=2'] : []),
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
    path,
    url: `http://127.0.0.1:${port}/`,
    output: () => output,
    waitFor: (pattern) => until(() => pattern.test(output)),
    sendSigterm: () => child.kill('SIGTERM'),
    async stop(
      timeout = 5000,
      { allowErrors = false, allowUncaught = false } = {}
    ) {
      child.kill('SIGTERM');
      const watchdog = setTimeout(() => child.kill('SIGKILL'), timeout);
      const status = await closed;
      clearTimeout(watchdog);
      done = true;
      if (platform !== 'win32' && !allowErrors)
        assert.deepEqual(status, [0, null], output);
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

function jobs(output, service) {
  return [...output.matchAll(/lazy job (\d+) ([\w-]+)/g)]
    .filter(([, , name]) => name === service)
    .map(([, thread]) => thread);
}

for (const multi of [true, false]) {
  test(`first dispatch and concurrent service calls (multithreaded=${multi})`, async (t) => {
    const server = await start(
      t,
      config([
        service('idle'),
        service(
          'main',
          `
        export default {
          async fetch(req, env) {
            const calls = Array.from({length: 12}, async (_, i) =>
              i % 2 ? env.RPC.answer() : Number(await (await env.API.fetch(req.url)).text()));
            const counter = env.DO.getByName("one");
            return Response.json(await Promise.all([...calls, counter.answer()]));
          }
        };
      `,
          `bindings = [
        (name = "API", service = "api"),
        (name = "RPC", service = (name = "api", entrypoint = "MathService")),
        (name = "DO", durableObjectNamespace = (serviceName = "objects", className = "Counter"))
      ], tails = ["tracer"],`
        ),
        service(
          'api',
          `
        import { WorkerEntrypoint } from "cloudflare:workers";
        export class MathService extends WorkerEntrypoint { answer() { return this.ctx.props.value ?? 42; } }
        export default { async fetch(req, env, ctx) {
          return new Response(String(await ctx.exports.MathService({props: {value: 42}}).answer()));
        } };
      `,
          'compatibilityFlags = ["enable_ctx_exports"],'
        ),
        service(
          'objects',
          `
        import { DurableObject } from "cloudflare:workers";
        export class Counter extends DurableObject { answer() { return 42; } }
      `,
          `durableObjectNamespaces = [(className = "Counter", uniqueKey = "lazy-counter")],
          durableObjectStorage = (localDisk = "disk"),`
        ),
        '(name = "disk", disk = (path = "$DIR", writable = true))',
        service(
          'tracer',
          'export default { tail() { console.log("tail delivered"); } };'
        ),
      ]),
      {},
      multi
    );
    const response = await fetch(server.url);
    assert.equal(response.status, 200, server.output());
    assert.deepEqual(await response.json(), Array(13).fill(42));
    await server.waitFor(/tail delivered/);
    const output = await server.stop();
    assert.equal(output.match(/evaluated idle/g)?.length, 1, output);
    assert.deepEqual(jobs(output, 'idle'), []);
    for (const name of ['main', 'api', 'objects', 'tracer']) {
      assert.equal(jobs(output, name).length, multi ? 1 : 0, output);
      assert.equal(
        output.split('evaluated ' + name).length - 1,
        multi ? 2 : 1,
        output
      );
    }
    assert.deepEqual(jobs(output, 'main'), jobs(output, 'api'));
  });
}

test('a burst of first requests starts one isolate per serving thread', async (t) => {
  const server = await start(
    t,
    config([
      service('idle'),
      service(
        'main',
        `
      let id;
      export default {
        fetch() { return new Response(id ??= crypto.randomUUID()); }
      };
    `
      ),
    ])
  );
  // Each connection can land on a different thread. Compare the actual number of
  // serving isolates with the jobs, independent of pool size and scheduling.
  function freshRequest() {
    return new Promise((resolve, reject) => {
      http
        .get(server.url, { agent: false }, (res) => {
          let body = '';
          res.setEncoding('utf8');
          res.on('data', (chunk) => {
            body += chunk;
          });
          res.on('error', reject);
          res.on('end', () => resolve(body));
        })
        .on('error', reject);
    });
  }
  const ids = await Promise.all(Array.from({ length: 20 }, freshRequest));
  const output = await server.stop();
  for (const id of ids) assert.match(id, /^[0-9a-f-]{36}$/);
  const threads = jobs(output, 'main');
  assert.equal(new Set(threads).size, threads.length, output);
  assert.equal(new Set(ids).size, threads.length, output);
  assert.equal(
    output.match(/evaluated main/g)?.length,
    threads.length + 1,
    output
  );
  assert.equal(output.match(/evaluated idle/g)?.length, 1, output);
  assert.deepEqual(jobs(output, 'idle'), []);
});

test('workers with module fallback stay eager on every loop', async (t) => {
  const server = await start(
    t,
    config([
      service('main', ok, 'moduleFallback = "127.0.0.1:1",'),
      service('idle'),
    ])
  );
  assert.equal(await (await fetch(server.url)).text(), 'ok');
  const output = await server.stop();
  assert.deepEqual(jobs(output, 'main'), []);
  // The coordinator and at least two serving loops each evaluate the module.
  assert.ok(output.match(/evaluated main/g)?.length >= 3, output);
  assert.equal(output.match(/evaluated idle/g)?.length, 1, output);
});

test('a lazy startup failure is shared and sticky on that loop', async (t) => {
  const server = await start(
    t,
    config([
      service(
        'main',
        `export default { async fetch(req, env) {
      async function call() {
        try { return (await env.BAD.fetch(req.url)).status; } catch (error) { return error.message; }
      }
      const first = await Promise.all([call(), call()]);
      return Response.json([...first, await call()]);
    } };`,
        'bindings = [(name = "BAD", service = "bad")],'
      ),
      service('bad', ok, '', 'throw new Error("lazy startup failed");'),
    ])
  );
  assert.deepEqual(
    await (await fetch(server.url)).json(),
    Array(3).fill('Worker failed to start.')
  );
  const output = await server.stop();
  assert.deepEqual(jobs(output, 'bad'), jobs(output, 'main'));
  assert.equal(jobs(output, 'bad').length, 1);
  assert.equal(
    output.match(/service bad: lazy compilation failed/g)?.length,
    1,
    output
  );
  assert.match(output, /lazy startup failed/);
});

test('graceful drain allows in-flight requests to lazily compile cold workers', async (t) => {
  if (platform === 'win32') return;
  const arrived = Promise.withResolvers();
  const release = Promise.withResolvers();
  const origin = http.createServer(async (_req, res) => {
    arrived.resolve();
    await release.promise;
    res.end('go');
  });
  origin.listen(0, '127.0.0.1');
  await once(origin, 'listening');
  t.after(() => {
    release.resolve();
    origin.closeAllConnections();
    origin.close();
  });
  const server = await start(
    t,
    config([
      '(name = "internet", network = (allow = ["private"]))',
      service(
        'main',
        `export default { async fetch(req, env) {
        await fetch("http://127.0.0.1:${origin.address().port}");
        return env.COLD.fetch(req.url);
      } };`,
        'bindings = [(name = "COLD", service = "cold")],'
      ),
      service('cold'),
    ])
  );
  const inFlight = fetch(server.url);
  await arrived.promise;
  await server.waitFor(/lazy job \d+ main\b/);
  const [workerId] = jobs(server.output(), 'main');
  assert.ok(workerId !== undefined, server.output());
  // Begin graceful drain while `cold` is still uncompiled on the serving worker thread, and wait
  // until that worker thread enters connection drain before triggering `cold`.
  server.sendSigterm();
  await server.waitFor(new RegExp(`lazy drain ${workerId}\\b`));
  release.resolve();
  const response = await inFlight;
  assert.equal(response.status, 200, server.output());
  assert.equal(await response.text(), 'ok');
  const output = await server.stop();
  assert.equal(jobs(output, 'cold').length, 1, output);
  assert.deepEqual(jobs(output, 'cold'), [workerId]);
});

for (const [name, spin] of [
  ['top level', 'console.log("spinning now"); for (;;) {}'],
  [
    'export prototype',
    `${ok}
    export const Trap = new Proxy(class {}, { getPrototypeOf() {
      console.log("spinning now"); for (;;) {}
    } });`,
  ],
]) {
  test(`shutdown deadline interrupts ${name} and cancels queued compilation`, async (t) => {
    const bucket = new FakeS3Server({ dialect: 's3' });
    await bucket.listen();
    t.after(() => bucket.close());
    const endpoint = `http://127.0.0.1:${bucket.port}`;
    // Release the second subrequest only when the first one has entered JS on the
    // compiler. Its enqueue proves the same serving loop can still process events.
    const gate = Promise.withResolvers();
    const origin = http.createServer(async (_req, res) => {
      await gate.promise;
      res.end('go');
    });
    origin.listen(0, '127.0.0.1');
    await once(origin, 'listening');
    t.after(() => {
      gate.resolve();
      origin.closeAllConnections();
      origin.close();
    });
    const server = await start(
      t,
      config(
        [
          '(name = "internet", network = (allow = ["private"]))',
          '(name = "do-storage", disk = (path = "$DIR", writable = true))',
          service(
            'main',
            `export default { async fetch(req, env) {
        const slow = env.SLOW.fetch(req.url);
        await fetch("http://127.0.0.1:${origin.address().port}");
        const results = await Promise.allSettled([slow, env.NEXT.fetch(req.url)]);
        return Response.json(results.map(r => r.status));
      } };`,
            'bindings = [(name = "SLOW", service = "slow"), (name = "NEXT", service = "queued")],'
          ),
          service('slow', ok, '', spin),
          service('queued'),
        ],
        `cluster = (
          bucket = "s3://wdtest/cluster",
          bucketOptions = ["aws_region=us-east-1", "aws_access_key_id=wdtest", "aws_secret_access_key=wdtest-secret"],
          unsafeTimeDivisor = 4,
          stopTimeoutMs = 1500,
          address = "127.0.0.1:0", key = "test-cluster-shared-secret-of-32-bytes",
        ),`
      ),
      { AWS_ENDPOINT_URL: endpoint }
    );
    const request = fetch(server.url).catch(() => null);
    await server.waitFor(/spinning now/);
    gate.resolve();
    await server.waitFor(/lazy job \d+ queued/);
    const output = await server.stop(15000);
    await request;
    assert.deepEqual(jobs(output, 'slow'), jobs(output, 'queued'));
    assert.equal(output.match(/evaluated queued/g)?.length, 1, output);
  });
}

test('validation reports errors across workers before listening', async (t) => {
  const path = await fixture(
    t,
    config([
      service(
        'main',
        ok,
        `bindings = [
      (name = "MISSING", service = "missing-service"),
      (name = "BAD", service = (name = "target", entrypoint = "MissingEntry"))
    ],`
      ),
      service('syntax', 'export default {;'),
      service('import', 'import "./missing-module.js";'),
      service('target'),
    ])
  );
  await assert.rejects(
    execute(binary, ['serve', path, '--multithreaded'], { timeout: 20000 }),
    (error) => {
      assert.equal(error.signal, null);
      for (const pattern of [
        /SyntaxError/,
        /missing-module/,
        /missing-service/,
        /MissingEntry/,
      ]) {
        assert.match(error.stderr, pattern);
      }
      return true;
    }
  );
});

test('a broken deployment is validated once and never dispatched', async (t) => {
  const bucket = new FakeS3Server({ dialect: 's3' });
  await bucket.listen();
  t.after(() => bucket.close());
  const endpoint = `http://127.0.0.1:${bucket.port}`;
  async function put(key, content) {
    const response = await fetch(
      `${endpoint}/wdtest/cluster/v1/deploy/${key}`,
      {
        method: 'PUT',
        body: content,
      }
    );
    assert.equal(response.status, 200);
  }
  const deployment = await fixture(
    t,
    `using Workerd = import "/workerd/workerd.capnp";
    const config :Workerd.Config = (services = [
      ${service('broken', 'throw new Error("deployment failed validation");')},
      ${service('badlink', ok, 'bindings = [(name = "UNDEFINED", service = "missing")],')},
      ${service('unlucky', ok, '', 'throw new Error("replica failed");')},
      ${service('healthy')}
    ]);`
  );
  const { stdout } = await execute(
    binary,
    ['compile', '--config-only', deployment],
    { encoding: 'buffer' }
  );
  const version = createHash('sha256').update(stdout).digest('hex');
  await put(`app/${version}/config.bin`, stdout);
  await put(
    `app/${version}/manifest.json`,
    JSON.stringify({ format: 1, name: 'app', version, requires: [] })
  );
  await put(
    'catalog.json',
    JSON.stringify({
      format: 1,
      revision: 1,
      deployments: { app: { version } },
    })
  );
  const names = ['broken', 'badlink', 'unlucky', 'healthy'];
  const server = await start(
    t,
    config(
      [
        '(name = "do-storage", disk = (path = "$DIR", writable = true))',
        service(
          'main',
          `export default { async fetch(req, env) {
      const results = await Promise.all(${JSON.stringify(names)}.map(async name => {
        try { return (await env[name].fetch(req.url)).status; } catch { return 500; }
      }));
      return Response.json(results);
    } };`,
          `bindings = [${names.map((name) => `(name = "${name}", service = "${name}")`).join(',')}],`
        ),
      ],
      `cluster = (
    bucket = "s3://wdtest/cluster",
    bucketOptions = ["aws_region=us-east-1", "aws_access_key_id=wdtest", "aws_secret_access_key=wdtest-secret"],
    unsafeTimeDivisor = 4,
    address = "127.0.0.1:0", key = "test-cluster-shared-secret-of-32-bytes",
  ),`
    ),
    { AWS_ENDPOINT_URL: endpoint }
  );
  const response = await fetch(server.url);
  assert.deepEqual(await response.json(), [500, 500, 500, 200]);
  const output = await server.stop(30000);
  assert.match(output, /deployment "app".*deployment failed validation/);
  assert.match(output, /deployment "app".*missing/);
  assert.match(
    output,
    /deployment "app": service unlucky: lazy compilation failed/
  );
  for (const name of ['broken', 'badlink']) {
    assert.deepEqual(jobs(output, name), []);
    assert.equal(output.split('evaluated ' + name).length - 1, 1, output);
  }
  assert.equal(jobs(output, 'healthy').length, 1);
});

test('the coordinator releases validation isolates and starts one for UDP', async (t) => {
  const server = await start(
    t,
    config([
      service(
        'main',
        `export default { async connect(socket) {
      const {value} = await socket.readable.getReader().read();
      await socket.writable.getWriter().write(value);
    } };`,
        'compatibilityFlags = ["udp_ingress"],'
      ),
    ]).replace('http = ()', 'udp = ()')
  );
  const client = createSocket('udp4');
  t.after(() => client.close());
  const reply = once(client, 'message', { signal: AbortSignal.timeout(10000) });
  client.send('ping', Number(new URL(server.url).port), '127.0.0.1');
  const [message] = await reply;
  assert.equal(message.toString(), 'ping');
  const output = await server.stop();
  assert.deepEqual(jobs(output, 'main'), []);
  assert.equal(output.match(/evaluated main/g)?.length, 2, output);
});

test(
  '--watch --multithreaded stays up with broken workers (lazy and moduleFallback)',
  { skip: platform === 'win32' },
  async (t) => {
    const server = await start(
      t,
      config([
        service('main'),
        service('broken-lazy', 'export default {;'),
        service(
          'broken-fallback',
          'throw new Error("fallback startup boom");',
          'moduleFallback = "127.0.0.1:1",'
        ),
      ]),
      {},
      true,
      ['--watch']
    );
    // Healthy sibling service still serves while watch mode tolerates the broken workers.
    const response = await fetch(server.url);
    assert.equal(response.status, 200, server.output());
    assert.equal(await response.text(), 'ok');
    const output = await server.stop(5000, { allowErrors: true });
    assert.match(output, /SyntaxError/);
    assert.match(output, /fallback startup boom/);
    assert.deepEqual(jobs(output, 'broken-lazy'), []);
    assert.deepEqual(jobs(output, 'broken-fallback'), []);
  }
);

test('lazy-compiled workers enforce limits.memoryMb and recycle on OOM', async (t) => {
  const server = await start(
    t,
    config([
      service(
        'main',
        `export default {
          fetch(req, env) {
            const stub = env.CAPPED.get(env.CAPPED.idFromName('same'));
            return stub.fetch(req);
          }
        };`,
        'bindings = [(name = "CAPPED", durableObjectNamespace = (serviceName = "capped", className = "Capped"))],'
      ),
      service(
        'capped',
        `let instance;
        let count = 0;
        export class Capped {
          fetch(req) {
            instance ??= crypto.randomUUID();
            if (new URL(req.url).pathname === '/oom') {
              const sink = [];
              for (let i = 0; i < 6144; ++i) sink.push(new Array(8192).fill(i));
              return new Response(String(sink.length));
            }
            count += 1;
            return Response.json({ instance, count });
          }
        }
        export default { fetch() { return new Response('ok'); } };`,
        `limits = (memoryMb = 128),
         durableObjectNamespaces = [(className = "Capped", uniqueKey = "capped-oom")],
         durableObjectStorage = (localDisk = "store"),`
      ),
      '(name = "store", disk = (path = "$DIR", writable = true))',
    ])
  );

  // Lazy worker has not compiled on any worker thread before first request.
  assert.deepEqual(jobs(server.output(), 'capped'), []);

  const first = await (await fetch(`${server.url}ping`)).json();
  assert.equal(first.count, 1);

  const oom = await fetch(`${server.url}oom`);
  assert.equal(oom.status, 500, server.output());

  const recovered = await (await fetch(`${server.url}ping`)).json();
  assert.equal(recovered.count, 1);
  assert.notEqual(
    recovered.instance,
    first.instance,
    'condemned lazy isolate should be recycled'
  );

  const output = await server.stop(5000, { allowUncaught: true });
  assert.equal(jobs(output, 'capped').length, 1, output);
  assert.match(
    output,
    /Terminating Worker isolate due to memory pressure/,
    output
  );
});
