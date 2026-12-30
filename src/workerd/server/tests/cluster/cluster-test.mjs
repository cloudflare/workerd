// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0
//
// Integration test for cluster mode. The test serves a fake S3 (fake-s3.mjs)
// and starts several workerd instances whose cluster state lives in it, each
// with its SQLite files on a disk of its own, then exercises:
//   1. Consistent DO state across instances (single-writer correctness).
//   2. Transparent forwarding when a request arrives at the "wrong" instance.
//   3. Takeover after a node is killed.
//   4. Each running instance holds a lease record in the bucket, and keeps
//      it through a renewal whose write the bucket, S3 or Cloud Storage,
//      stalls.
//   5. Storing/loading a DO stub without calling it claims nothing.
//   6. A broken DO does not stay stuck while stubs still pin it: it can be
//      re-instantiated instead of hanging requests.
//   7. Persistent stubs to restored RpcTargets rooted at a DO on one node can be
//      stored and redeemed from a DO on another node; the restore runs on the
//      root DO's leader. This holds whether the stub arrives as a token or was
//      minted in-process and passed through props.
//   8. A stub that has resolved to a remote DO keeps failing once that DO
//      breaks, while a fresh stub reaches the re-instantiated DO. One whose
//      leader drains follows the DO to its next leader, also once that leader
//      exited, and a request that may have run on the drained leader is not
//      replayed there, while one that reached it as it stopped, not started,
//      is sent again.
//   9. Facets and their deletions survive a takeover.
//  10. Draining cancels a running onHibernate handler.
//  11. A fresh cluster serves its bucket's deployment, Durable Objects
//      included. A node serves its own services and usable deployments when
//      another deployment has a broken service or is skipped.
//      `workerd deploy` publishes a Cap'n Proto config or a wrangler project for
//      the nodes to start on, and refuses a deployment that holds more than
//      services or conflicts with another.
//  12. A node stopping under load hands its DOs to its peers, two at once
//      too: requests that arrive meanwhile wait for a DO's handoff and follow
//      it, JS RPC calls and other DOs' calls included, a draining node serves
//      requests sent to it for its DOs, and a peer's request that its caller
//      sends again for longer than a relay would have is answered moved, so it
//      follows the DO also where taking it over outlasts the stopping node;
//      any other is sent on, unless released late. The calls of a handoff's
//      work are not held, and a DO whose handoff outlasts its deadline moves
//      once the node left. A rolling restart of the cluster, paced by the
//      nodes' readiness, fails, loses and replays no request.
//  13. KV: a namespace is seen from every node, its large values are in the
//      bucket and cached on each node's disk, and it survives its leader.
//  13a. R2: a bucket is seen from every node, each object is an object in
//      the cluster's bucket, and a multipart upload may span nodes.
//  14. A cron trigger runs once a minute, through its schedule leader's death
//      (cluster-cron-test, whose config, cluster-cron.wd-test, has one), on
//      a test clock moved to each minute, and an occurrence does not run
//      again on a new leader whose clock lags the old one's.
//  15. A cluster on a Cloud Storage bucket (gs://, fake-s3.mjs in its GCS
//      dialect): requests are forwarded, a lease renewal refused by a
//      generation precondition renews over the new generation, KV keeps a
//      large value in the bucket, and tokens come from the metadata server,
//      replaced before they expire, or from a service account key's signed
//      JWT.
//  16. The Cache API is one cache across the nodes (services/cache-cluster.rs,
//      over `ClusterNode::peer_service`): a write is seen at once on the
//      other node, named caches are apart, a large value crosses, and a
//      killed node's entries miss at once.
//  17. Nodes can take the cluster key and bucket from the environment, a
//      binary from `workerd compile` too, and compiling embeds neither.
//  18. Nodes serving a wrangler project, which has no cluster section, join a
//      cluster with --cluster-addr and the key and bucket from the
//      environment, and forward Durable Object requests to each other. A
//      binary from `workerd compile` without a cluster section cannot join.
//      Its KV namespaces' large values are in the bucket, and each node
//      sends to queue shards it leads.
//
// A takeover waits out a dead leader's lease (`LEASE_MS`), so each one here
// costs that much: one test per mechanism. The simulations in ../../cluster
// (alarms-test.rs, capture-test.rs, leader-test.rs) search the cases.
// These run there, not here, so not through a real binary and SQLite
// (`git log -S'facet clones survive'` has the tests that did):
//   - facet clones, nested deletions and deleteAll() across a takeover:
//     leader-test.rs, capture-test.rs;
//   - System DO alarm placement, wake rotation, backoff, and SQLite epoch/seq
//     ordering: cluster/alarms-test.rs, server/alarm_system-test.rs.

import { execFileSync, spawn } from 'node:child_process';
import {
  mkdir,
  mkdtemp,
  open,
  readFile,
  readdir,
  rm,
  stat,
  writeFile,
} from 'node:fs/promises';
import { tmpdir } from 'node:os';
import { createServer } from 'node:http';
import { connect } from 'node:net';
import { gunzipSync } from 'node:zlib';
import {
  createHash,
  createHmac,
  generateKeyPairSync,
  randomBytes,
} from 'node:crypto';
import { dirname, join } from 'node:path';
import { env } from 'node:process';
import { test as nodeTest } from 'node:test';
import assert from 'node:assert';
import { setTimeout as sleep } from 'node:timers/promises';
import { FakeS3Thread } from './fake-s3.mjs';

assert(
  env.WORKERD_BINARY !== undefined,
  'You must set the WORKERD_BINARY environment variable.'
);
assert(
  env.WD_TEST_CONFIG !== undefined,
  'You must set the WD_TEST_CONFIG environment variable.'
);

// CLUSTER_TESTS, a regular expression, picks the tests a target runs, and
// Bazel shards those (`shard_count`), each shard about the same cost
// (`COSTS`). The end of this file runs the shard's tests (`runShard`).
const picked = new RegExp(env.CLUSTER_TESTS ?? '');
const SHARDS = Number(env.TEST_TOTAL_SHARDS ?? 1);
const SHARD = Number(env.TEST_SHARD_INDEX ?? 0);
if (env.TEST_SHARD_STATUS_FILE !== undefined) {
  await writeFile(env.TEST_SHARD_STATUS_FILE, '');
}
const declared = new Set();
const registered = [];
function test(name, ...rest) {
  declared.add(name);
  if (picked.test(name)) registered.push({ name, rest });
}

// About how many seconds each test that takes 3 s or more takes on a busy
// machine: those that wait out a lease, a drain or a delay. Every other test
// costs 1.
const COSTS = new Map([
  ['cluster: the nodes share one Cache API cache', 11],
  ['cluster: a directory holding files of its own is refused, not cleared', 10],
  ['cluster: a rolling restart under load loses and replays no request', 9],
  ['cluster: killing the leader allows another node to take over', 9],
  [
    'cluster: a node serves its DOs through its shutdown delay, then hands them off',
    8,
  ],
  [
    "cluster: a peer's request that waited for a handoff is sent on when its caller retries too briefly",
    8,
  ],
  ["cluster: a killed leader's alarm runs once on a survivor", 7],
  ['cluster: a node without a namespace does not adopt its alarms', 6],
  ['cluster: a node stopping under load hands its DOs to its peers', 7],
  ['cluster: a draining node serves the requests sent to it for its DOs', 7],
  ['cluster: a node whose event loop makes no progress fences', 7],
  ['cluster: a KV namespace survives its leader', 7],
  ['cluster: a KV namespace is an object, seen from every node', 7],
  [
    'cluster: a directory in use by a running node is refused until it exits',
    7,
  ],
  [
    "cluster: a stopping node's DOs finish calls to themselves and across nodes",
    7,
  ],
  [
    'cluster: a node keeps its lease through a turn of its event loop that outlasts the lease',
    6,
  ],
  [
    'cluster: a DO whose node drains while restoring it does not start there',
    6,
  ],
  [
    'cluster: facet delete and clone survive abort and takeover when commit is interrupted',
    6,
  ],
  ['cluster: a node opening many DOs at once keeps its lease', 6],
  [
    'cluster: a gs:// bucket holds the cluster, with tokens from the metadata server',
    5,
  ],
  [
    "cluster: a peer takes over a draining leader's DO before its lease ends",
    5,
  ],
  [
    "cluster: a peer's request a DO's late handoff releases is answered moved",
    5,
  ],
  [
    "cluster: a peer's request that waited for a handoff follows the DO to a slow new owner",
    5,
  ],
  ['cluster: a held stub follows its DO once the leader drains', 5],
  [
    "cluster: other DOs' calls to a DO of a stopping node wait for its handoff",
    5,
  ],
  [
    "cluster: a draining node's own JS RPC call that waits for a handoff follows the DO",
    5,
  ],
  ['cluster: an R2 bucket is an object, seen from every node', 5],
  [
    'cluster: deleteAllDurableObjects persists resets to the bucket across reads and takeover',
    5,
  ],
  ["cluster: an alarm runs once on its object's leader", 4],
  ['cluster: a node starts over the torn files of an earlier process', 4],
  [
    'cluster: a broken DO or corrupt dormant file discards dormancy and recovers from the bucket',
    4,
  ],
  ['cluster: under structured logging, a fenced node says why on stderr', 4],
  [
    'serve: a SIGTERM while the server starts drains it without the shutdown delay',
    4,
  ],
  [
    'cluster: a lease write the gcs bucket stalls is sent again, and the node serves on',
    4,
  ],
  [
    'cluster: a lease write the s3 bucket stalls is sent again, and the node serves on',
    4,
  ],
  [
    'cluster: calls a peer has on the way to a node that stops are sent again',
    4,
  ],
  ['cluster: a second SIGTERM cuts the shutdown delay short', 4],
  [
    'cluster: a DO whose handoff outlasts its deadline moves once its stopping node left',
    4,
  ],
  [
    'cluster: an instance bound to a wildcard advertises --cluster-advertise',
    3,
  ],
  ['cluster: a stopping node hands off a DO it evicted before', 3],
  [
    'cluster: two nodes stopping at once under load hand their DOs to the third',
    3,
  ],
  [
    'cluster: requests to a DO of a stopping node wait for its handoff and follow it',
    3,
  ],
  ['cluster: a request that reached a draining leader is not replayed', 3],
  ['cluster: a node serves beside deployments it cannot serve', 3],
]);

// Runs this shard's share of the tests, in the order they were declared.
// Costliest first, each test goes to the shard with the least cost so far.
async function runShard() {
  for (const name of COSTS.keys()) {
    assert(declared.has(name), `COSTS names no test ${name}`);
  }
  const cost = (t) => COSTS.get(t.name) ?? 1;
  const load = Array(SHARDS).fill(0);
  const mine = new Set();
  for (const t of [...registered].sort((a, b) => cost(b) - cost(a))) {
    const shard = load.indexOf(Math.min(...load));
    load[shard] += cost(t);
    if (shard === SHARD) mine.add(t);
  }
  const runs = registered
    .filter((t) => mine.has(t))
    .map((t) => nodeTest(t.name, ...t.rest));
  await Promise.all(runs);
  for (const server of fakeServers.values()) server.close();
}

const CONTROL_FD = 3;

// WORKERD_MULTITHREADED=1 (or `--multithreaded`) runs every cluster node with
// `workerd serve --multithreaded`.
const MULTITHREADED =
  env.WORKERD_MULTITHREADED === '1' || process.argv.includes('--multithreaded');
const MULTITHREADED_ARGS = MULTITHREADED ? ['--multithreaded'] : [];

// Node's SIGTERM is TerminateProcess on Windows, so a node cannot drain there.
const SIGTERM_DRAINS = {
  skip: process.platform === 'win32' && 'SIGTERM does not drain on Windows',
};
// What a stopping node logs as it answers moved to a peer's request that
// waited for a DO's handoff.
const MOVED_AFTER_HANDOFF =
  /a peer's request that waited for its handoff is answered moved/;

// cluster-test.wd-test divides the times that takeovers and stops wait out by
// this (`unsafeTimeDivisor`).
const TIME_DIVISOR = 4;
// How long a node's lease lasts: a dead leader's DOs wait this long.
const LEASE_MS = 20_000 / TIME_DIVISOR;
// How often a node renews its lease, and how long a renewal may take.
const RENEW_INTERVAL_MS = 3_000 / TIME_DIVISOR;
const RENEW_TIMEOUT_MS = 4_000 / TIME_DIVISOR;
// How long a stopping node accepts requests at least.
const GRACE_MS = 5_000 / TIME_DIVISOR;
// The same times in cluster-test.wd-test's `shortLease`, a tenth of the
// default, and how long a node's event loop may make no progress there
// before the node fences.
const SHORT_LEASE_MS = 20_000 / 10;
const SHORT_RENEW_INTERVAL_MS = 3_000 / 10;
const SHORT_LEASE_STALL_MS = 60_000 / 10;
// How long a node may take to listen once its process is spawned.
const START_TIMEOUT_MS = 30_000;

// A minimal harness specialized for the cluster test. Unlike server-harness.mjs
// it:
//   - allows overriding bindings via process environment (NODE_ID),
//   - points each instance at the fake S3 and at a disk of its own,
//   - supports SIGKILL in addition to SIGTERM for the takeover test.
class ClusterNode {
  #binary;
  #config;
  #localPath;
  #s3Port;
  #nodeId;
  #child = null;
  #httpPort = null;
  #clusterPort = null;
  #closed = null;
  #stdoutBuffer = '';
  #stderrBuffer = '';
  #stderrWaiters = new Set();
  #extraArgs;
  #disk;
  #configName;
  #env;
  #compiled;

  // `localPath` is the directory of the config's disk service `disk`, or with
  // a `disk` of null its `--data-dir`, as for a wrangler config. `env`
  // adds to the process's environment, or with `undefined` removes from it. A
  // `configName` of null names no constant, as for a wrangler config.
  constructor({
    binary,
    config,
    configName,
    localPath,
    disk = 'local',
    s3Port,
    nodeId,
    extraArgs = [],
    env = {},
    compiled = false,
  }) {
    this.#extraArgs = extraArgs;
    this.#env = env;
    this.#compiled = compiled;
    this.#disk = disk;
    this.#configName = configName;
    this.#binary = binary;
    this.#config = config;
    this.#localPath = localPath;
    this.#s3Port = s3Port;
    this.#nodeId = nodeId;
  }

  get localPath() {
    return this.#localPath;
  }

  get nodeId() {
    return this.#nodeId;
  }

  get httpPort() {
    assert(this.#httpPort !== null, 'node not started');
    return this.#httpPort;
  }

  // The port the node's cluster peer port is bound to.
  get clusterPort() {
    assert(this.#clusterPort !== null, 'node has no cluster port');
    return this.#clusterPort;
  }

  // Returns the contents of the node's stdout observed so far: its log under
  // structured logging.
  get stdout() {
    return this.#stdoutBuffer;
  }

  // Returns the contents of the node's stderr observed so far.
  get stderr() {
    return this.#stderrBuffer;
  }

  // Resolves once the node's stderr satisfies `match` (a RegExp or predicate),
  // checked as it arrives.
  waitForStderr(match, ms, description = String(match)) {
    const test =
      typeof match === 'function' ? match : (stderr) => match.test(stderr);
    return new Promise((resolve, reject) => {
      const timer = setTimeout(() => {
        this.#stderrWaiters.delete(check);
        reject(new Error(`${this.#nodeId}: no ${description} within ${ms} ms`));
      }, ms).unref();
      const check = () => {
        if (!test(this.#stderrBuffer)) return;
        clearTimeout(timer);
        this.#stderrWaiters.delete(check);
        resolve();
      };
      this.#stderrWaiters.add(check);
      check();
    });
  }

  async start() {
    assert.strictEqual(this.#child, null);

    // A binary from `workerd compile` takes no command and no config.
    const config = [
      'serve',
      this.#config,
      ...(this.#configName == null ? [] : [this.#configName]),
    ];
    const args = [
      ...(this.#compiled ? [] : config),
      '--experimental',
      '--verbose',
      `--control-fd=${CONTROL_FD}`,
      `--socket-addr=http=127.0.0.1:0`,
    ];
    if (this.#localPath !== undefined) {
      args.push(
        this.#disk === null
          ? `--data-dir=${this.#localPath}`
          : `--directory-path=${this.#disk}=${this.#localPath}`
      );
    }
    args.push(...MULTITHREADED_ARGS, ...this.#extraArgs);

    const child = spawn(this.#binary, args, {
      stdio: ['ignore', 'pipe', 'pipe', 'pipe'],
      env: {
        ...env,
        // Drop the runtime on exit, joining its threads, which TSan reports
        // as leaked otherwise.
        KJ_CLEAN_SHUTDOWN: '1',
        NODE_ID: this.#nodeId,
        AWS_ENDPOINT_URL: `http://127.0.0.1:${this.#s3Port}`,
        ...this.#env,
      },
    });
    this.#child = child;

    child.stdout.on('data', (data) => {
      const chunk = data.toString('utf8');
      this.#stdoutBuffer += chunk;
      process.stdout.write(`[${this.#nodeId}] ${chunk}`);
    });

    child.stderr.on('data', (data) => {
      const chunk = data.toString('utf8');
      this.#stderrBuffer += chunk;
      for (const check of this.#stderrWaiters) check();
      // Mirror to our own stderr so test output remains useful.
      process.stderr.write(`[${this.#nodeId}] ${chunk}`);
    });

    // Watch the control fd for the assigned ports. The cluster port's event,
    // if any, comes before the sockets'.
    const portPromise = new Promise((resolve, reject) => {
      let buffer = '';
      const onData = (data) => {
        buffer += data.toString('utf8');
        let nl;
        while ((nl = buffer.indexOf('\n')) !== -1) {
          const line = buffer.slice(0, nl).trim();
          buffer = buffer.slice(nl + 1);
          if (!line) continue;
          try {
            const parsed = JSON.parse(line);
            if (parsed.event === 'listen-cluster') {
              this.#clusterPort = parsed.port;
            }
            if (parsed.event === 'listen' && parsed.socket === 'http') {
              child.stdio[CONTROL_FD].off('data', onData);
              resolve(parsed.port);
              return;
            }
          } catch (err) {
            reject(
              new Error(
                `Failed to parse control message from node ${this.#nodeId}: ${line}`
              )
            );
            return;
          }
        }
      };
      child.stdio[CONTROL_FD].on('data', onData);
      child.once('error', reject);
      child.once('exit', (code, signal) => {
        if (this.#httpPort === null) {
          reject(
            new Error(
              `Node ${this.#nodeId} exited before listening (code=${code}, signal=${signal})`
            )
          );
        }
      });
    });

    this.#closed = new Promise((resolve) => {
      child.once('exit', (code, signal) => resolve({ code, signal }));
      child.once('error', () => resolve({ code: null, signal: null }));
    });

    try {
      await new Promise((resolve, reject) => {
        child.once('spawn', resolve).once('error', reject);
      });
    } catch (err) {
      if (this.#child === child) this.#child = null;
      throw err;
    }

    let timer;
    const late = new Promise((_, reject) => {
      timer = setTimeout(() => {
        child.kill('SIGKILL');
        reject(
          new Error(
            `Node ${this.#nodeId} did not listen within ${START_TIMEOUT_MS} ms`
          )
        );
      }, START_TIMEOUT_MS);
    });
    try {
      this.#httpPort = await Promise.race([portPromise, late]);
    } finally {
      clearTimeout(timer);
    }
  }

  // How the node's process ends by itself, within `timeoutMs`. A node still
  // running then is killed, and this fails.
  async exited({ timeoutMs }) {
    let timer;
    const late = new Promise((resolve) => {
      timer = setTimeout(resolve, timeoutMs, null);
    });
    const result = await Promise.race([this.#closed, late]);
    clearTimeout(timer);
    if (result === null) {
      await this.stop({ signal: 'SIGKILL', timeoutMs: 2000 });
      assert.fail(`Node ${this.#nodeId} did not exit in ${timeoutMs} ms`);
    }
    this.#child = null;
    this.#httpPort = null;
    this.#clusterPort = null;
    return result;
  }

  // Sends the node `signal` without waiting for it to exit.
  signal(signal) {
    assert(this.#child !== null, 'node not started');
    this.#child.kill(signal);
  }

  async stop({ signal = 'SIGTERM', timeoutMs = 10_000 } = {}) {
    const child = this.#child;
    if (child === null) return null;
    try {
      child.kill(signal);
    } catch (_) {
      // process may already be gone.
    }

    const killTimer = setTimeout(() => {
      try {
        child.kill('SIGKILL');
      } catch (_) {
        // process may already be gone.
      }
    }, timeoutMs);

    try {
      return await this.#closed;
    } finally {
      clearTimeout(killTimer);
      if (this.#child === child) {
        this.#child = null;
        this.#httpPort = null;
        this.#clusterPort = null;
      }
    }
  }
}

// Waits until `node` (across all shards in --multithreaded mode) has logged
// that it began handing off at least `count` Durable Objects.
function waitForHandoff(node, count, ms = 10_000) {
  return node.waitForStderr(
    (stderr) => {
      let handingOff = 0;
      for (const m of stderr.matchAll(
        /cluster: stopping: handing off Durable Objects: (\d+)/g
      )) {
        handingOff += Number(m[1]);
      }
      return handingOff >= count;
    },
    ms,
    `handoff of ${count} Durable Objects`
  );
}

// Fetches `path` from the given node and parses the JSON response. When
// `timeoutMs` is given, a request that does not complete in time fails with a
// clear error instead of hanging the test (used where a bug would manifest as
// a request that never completes).
async function fetchJson(port, path, { timeoutMs, signal } = {}) {
  const url = `http://127.0.0.1:${port}${path}`;
  const signals = [];
  if (timeoutMs !== undefined) signals.push(AbortSignal.timeout(timeoutMs));
  if (signal !== undefined) signals.push(signal);
  let res;
  try {
    res = await fetch(url, {
      signal:
        signals.length === 0
          ? undefined
          : signals.length === 1
            ? signals[0]
            : AbortSignal.any(signals),
    });
  } catch (err) {
    if (err.name === 'TimeoutError') {
      throw new Error(
        `request to ${url} did not complete within ${timeoutMs}ms`
      );
    }
    throw err;
  }
  const text = await res.text();
  let body;
  try {
    body = JSON.parse(text);
  } catch (err) {
    throw new Error(
      `Non-JSON response from ${url} (status ${res.status}): ${text}`
    );
  }
  return { status: res.status, body };
}

// The fake S3 the cluster's state lives in (fake-s3.mjs), or in its "gcs"
// dialect the fake Cloud Storage, which the test's own requests reach without
// a token. The tests share one of each, emptied for each.
const fakeServers = new Map();

class FakeS3 {
  #server;
  #headers;

  // An empty bucket of `dialect`, "s3" or "gcs".
  static async fresh(dialect = 's3') {
    let server = fakeServers.get(dialect);
    if (server === undefined) {
      server = await FakeS3Thread.start(dialect);
      fakeServers.set(dialect, server);
    }
    await server.reset();
    return new FakeS3(server, dialect === 'gcs' ? { 'x-fake-admin': '1' } : {});
  }

  constructor(server, headers) {
    this.#server = server;
    this.#headers = headers;
  }

  // Where a node's bucket client and token requests go, for a fake Cloud
  // Storage.
  get gcsEnv() {
    const host = `127.0.0.1:${this.port}`;
    return {
      STORAGE_EMULATOR_HOST: host,
      GCE_METADATA_HOST: host,
      GOOGLE_APPLICATION_CREDENTIALS: undefined,
    };
  }

  get port() {
    return this.#server.port;
  }

  // The endpoint of a node whose requests faults armed with `via` match
  // (fake-s3.mjs).
  endpointVia(via) {
    return `http://127.0.0.1:${this.port}/_via/${via}`;
  }

  // The keys under `prefix` in the cluster's bucket, whose layout is under
  // `cluster/v1/`.
  async list(prefix) {
    const query = new URLSearchParams({
      'list-type': '2',
      prefix: `cluster/v1/${prefix}`,
    });
    const res = await fetch(`http://127.0.0.1:${this.port}/wdtest/?${query}`, {
      headers: this.#headers,
    });
    const xml = await res.text();
    return [...xml.matchAll(/<Key>([^<]*)<\/Key>/g)].map((m) =>
      m[1].slice('cluster/v1/'.length)
    );
  }

  async get(key) {
    const res = await fetch(
      `http://127.0.0.1:${this.port}/wdtest/cluster/v1/${key}`,
      { headers: this.#headers }
    );
    return res.status === 404 ? null : await res.text();
  }

  async bytes(key) {
    const res = await fetch(
      `http://127.0.0.1:${this.port}/wdtest/cluster/v1/${key}`,
      { headers: this.#headers }
    );
    return Buffer.from(await res.arrayBuffer());
  }

  async delete(key) {
    await fetch(`http://127.0.0.1:${this.port}/wdtest/cluster/v1/${key}`, {
      method: 'DELETE',
      headers: this.#headers,
    });
  }

  async put(key, body, headers = {}) {
    const res = await fetch(
      `http://127.0.0.1:${this.port}/wdtest/cluster/v1/${key}`,
      { method: 'PUT', body, headers: { ...this.#headers, ...headers } }
    );
    assert.strictEqual(res.status, 200, `PUT ${key} answered ${res.status}`);
  }

  // How many writes to `key` failed their precondition.
  async rejected(key) {
    const query = new URLSearchParams({ key: `cluster/v1/${key}` });
    return (
      await fetch(`http://127.0.0.1:${this.port}/_rejected?${query}`)
    ).json();
  }

  // A fake Cloud Storage's tokens: with `account`, sets their lifetime
  // (`expiresIn`) or the service account (`email`, `jwk`); answers how many
  // it issued and refused (fake-s3.mjs).
  async gcs(account) {
    const res = await fetch(`http://127.0.0.1:${this.port}/_gcs`, {
      method: account === undefined ? 'GET' : 'POST',
      body: account === undefined ? undefined : JSON.stringify(account),
    });
    return res.json();
  }

  // The key of the node that leads the Counter with this ID, or null when no
  // leader record exists.
  async leader(id) {
    const record = await this.get(`${objectPrefix(id)}/leader.json`);
    return record === null ? null : JSON.parse(record).node;
  }

  // Arms `faults` (fake-s3.mjs), each `prefix` a key in the cluster's layout,
  // replacing those armed before.
  async setFaults(faults) {
    const armed = faults.map((f) => ({
      ...f,
      prefix: `cluster/v1/${f.prefix}`,
    }));
    const res = await fetch(`http://127.0.0.1:${this.port}/_faults`, {
      method: 'POST',
      body: JSON.stringify(armed),
    });
    await res.arrayBuffer();
  }

  // How many requests each armed fault has matched.
  async faultHits() {
    const res = await fetch(`http://127.0.0.1:${this.port}/_faults`);
    return (await res.json()).map((f) => f.hits);
  }

  // Lets the requests that `held` faults hold go on (fake-s3.mjs).
  async openFaults() {
    const res = await fetch(`http://127.0.0.1:${this.port}/_faults/open`, {
      method: 'POST',
    });
    await res.arrayBuffer();
  }

  // How many requests each armed fault has delayed and then let go on.
  async faultsDelayed() {
    const res = await fetch(`http://127.0.0.1:${this.port}/_faults`);
    return (await res.json()).map((f) => f.delayed);
  }

  // How many GET, PUT, DELETE, and LIST (by prefix) requests the bucket served
  // for `key`, a key or prefix in the cluster's layout. The fake counts a key
  // without its first segment, the bucket's `cluster/`.
  async requests(key) {
    const query = new URLSearchParams({ key: `v1/${key}` });
    return (
      await fetch(`http://127.0.0.1:${this.port}/_requests?${query}`)
    ).json();
  }

  // How many body bytes GETs of `key`, a key in the cluster's layout, were
  // served.
  async served(key) {
    const query = new URLSearchParams({ key: `v1/${key}` });
    return (
      await fetch(`http://127.0.0.1:${this.port}/_served?${query}`)
    ).json();
  }

  // When the node `nodeKey` left the cluster: the `process.hrtime.bigint()`
  // at which the bucket stored the expired record it leaves, which peers
  // delete later. The fake's thread takes the time as it serves the write, so
  // the test's thread blocking on its log does not delay it.
  async left(nodeKey) {
    const query = new URLSearchParams({
      key: `cluster/v1/nodes/${nodeKey}.json`,
    });
    const res = await fetch(`http://127.0.0.1:${this.port}/_written?${query}`);
    const written = await res.json();
    assert(written !== null, `${nodeKey} wrote no record`);
    const record = JSON.parse(written.body);
    assert.strictEqual(record.expires_ms, 0, `${nodeKey} has not left`);
    return BigInt(written.hrtime);
  }

  // The keys of the nodes with a lease record.
  async nodes() {
    // Not the `.probe` a starting node writes and deletes.
    return (await this.list('nodes/'))
      .filter((key) => key.endsWith('.json'))
      .map((key) => key.slice('nodes/'.length, -'.json'.length));
  }
}

// Starts a fake S3 and `numNodes` workerd instances and runs `fn` with:
//   nodes      the ClusterNode instances, in start order
//   bucket     the FakeS3
//   nodeKeys   Map from nodeId to the node's key (32-char hex), which is also
//              what leader records name
// The nodes run the config constant `configName` of `config`, whose disk
// service `disk` (with null, the --data-dir) is a directory of each node's
// own, once `before` has prepared the bucket, of `dialect` ("s3" or "gcs",
// FakeS3.fresh). Node `i` gets the
// extra environment variables `nodeEnv(i, root, bucket)`, where `root` is the
// test's temporary directory, and runs the binary that `nodeBinary(i, root)`
// names (`compiled` when `workerd compile` built it). `prepare` fills a node's
// directory before it starts.
async function withCluster(
  numNodes,
  fn,
  {
    extraArgs = () => [],
    nodeEnv = async () => ({}),
    nodeBinary = async () => ({ binary: env.WORKERD_BINARY, compiled: false }),
    config = env.WD_TEST_CONFIG,
    configName = 'config',
    disk = 'local',
    before = async () => {},
    dialect = 's3',
    prepare = async () => {},
  } = {}
) {
  // Each test run gets its own bucket and disks, so state doesn't leak
  // between tests.
  const root = await mkdtemp(join(tmpdir(), 'workerd-cluster-'));
  const bucket = await FakeS3.fresh(dialect);
  const nodes = [];
  const nodeKeys = new Map();
  try {
    await before(bucket);
    for (let i = 0; i < numNodes; i++) {
      const localPath = join(root, `node${i}`);
      await mkdir(localPath);
      await prepare(localPath);
      nodes.push(
        new ClusterNode({
          ...(await nodeBinary(i, root)),
          config,
          configName,
          localPath,
          disk,
          s3Port: bucket.port,
          nodeId: `node${i}`,
          extraArgs: await extraArgs(i),
          env: await nodeEnv(i, root, bucket),
        })
      );
    }
    await Promise.all(nodes.map((node) => node.start()));

    // A node writes its lease record, with the address peers reach it at, as it
    // joins the cluster, before it listens.
    const deadline = Date.now() + 10_000;
    let keys = [];
    while (Date.now() < deadline) {
      keys = await bucket.nodes();
      if (keys.length >= numNodes) break;
      await sleep(50);
    }
    assert.strictEqual(
      keys.length,
      numNodes,
      `expected one lease record per node, got: [${keys.join(', ')}]`
    );
    for (const key of keys) {
      const { address } = JSON.parse(await bucket.get(`nodes/${key}.json`));
      const node = nodes.find((n) => address.endsWith(`:${n.clusterPort}`));
      assert(node !== undefined, `no node advertises ${address}`);
      assert(!nodeKeys.has(node.nodeId), `${node.nodeId} has two records`);
      nodeKeys.set(node.nodeId, key);
    }
    await fn({ nodes, bucket, nodeKeys });
  } finally {
    // Kill all nodes, some of which the test may have stopped already: a
    // drain, which keeps accepting requests for seconds, is for the tests
    // that check it to wait out.
    await Promise.all(
      nodes.map((node) =>
        node.stop({ signal: 'SIGKILL', timeoutMs: 5000 }).catch(() => {})
      )
    );
    await rm(root, { recursive: true, force: true });
  }
}

// Run `fn({ local, start })` with a fresh cluster bucket and one shared local
// directory. `start(nodeId)` creates a ClusterNode pointing at `local` and
// registers it for SIGKILL cleanup on exit.
async function withSharedLocalDir(fn, { configName = 'config' } = {}) {
  await withCluster(0, async ({ bucket }) => {
    const local = await mkdtemp(join(tmpdir(), 'workerd-cluster-'));
    const started = [];
    const start = (nodeId) => {
      const node = new ClusterNode({
        binary: env.WORKERD_BINARY,
        config: env.WD_TEST_CONFIG,
        configName,
        localPath: local,
        s3Port: bucket.port,
        nodeId,
      });
      started.push(node);
      return node;
    };
    try {
      await fn({ local, start });
    } finally {
      await Promise.all(
        started.map((node) =>
          node.stop({ signal: 'SIGKILL', timeoutMs: 5000 }).catch(() => {})
        )
      );
      await rm(local, { recursive: true, force: true });
    }
  });
}

// ---------------------------------------------------------------------------
// Tests

test('cluster: DO state is consistent across instances (single writer)', async () => {
  await withCluster(3, async ({ nodes }) => {
    // Send a series of /increment requests to a round-robin of nodes, all for
    // the same DO name. Track the maximum returned count -- it must be a
    // strictly-increasing sequence (1, 2, 3, ...) because only one instance is
    // the writer at any given time and the DO state is persistent.
    const totalRequests = 12;
    const expected = [];
    for (let i = 1; i <= totalRequests; i++) expected.push(i);

    const observed = [];
    const leaderIds = new Set();
    for (let i = 0; i < totalRequests; i++) {
      const node = nodes[i % nodes.length];
      const { status, body } = await fetchJson(
        node.httpPort,
        '/increment?name=consistency'
      );
      assert.strictEqual(
        status,
        200,
        `request to ${node.nodeId} failed: ${JSON.stringify(body)}`
      );
      observed.push(body.count);
      leaderIds.add(body.nodeId);
    }
    observed.sort((a, b) => a - b);
    assert.deepStrictEqual(
      observed,
      expected,
      `each /increment must be a unique strictly-increasing count`
    );

    // The DO is led by exactly one node at a time. Even though we directed
    // requests at all 3 nodes, every observed response should report the same
    // nodeId -- the actual leader -- because incoming requests are forwarded.
    assert.strictEqual(
      leaderIds.size,
      1,
      `expected exactly one DO leader across ${totalRequests} requests, got: ${[...leaderIds].join(', ')}`
    );
  });
});

test('cluster: requests to non-leader are transparently forwarded', async () => {
  await withCluster(2, async ({ nodes }) => {
    // Prime the DO by sending an increment to node 0. That node should claim
    // leadership and respond. Then send a /get to node 1. Node 1 should forward
    // to node 0 (the leader) and return the same state, and node 0 should be
    // identified as the responder.
    const first = await fetchJson(
      nodes[0].httpPort,
      '/increment?name=forwarding'
    );
    assert.strictEqual(first.status, 200);
    assert.strictEqual(first.body.count, 1);
    const leader = first.body.nodeId;

    const second = await fetchJson(nodes[1].httpPort, '/get?name=forwarding');
    assert.strictEqual(second.status, 200);
    assert.strictEqual(
      second.body.count,
      1,
      `forwarded /get must see prior increment`
    );
    assert.strictEqual(
      second.body.nodeId,
      leader,
      `forwarded request must be served by the original leader (${leader}), not the forwarding node (${nodes[1].nodeId})`
    );

    // Same id must be reported for both calls (sanity check for idFromName
    // determinism across instances).
    assert.strictEqual(first.body.id, second.body.id);
  });
});

test('cluster: a DO started by a forwarded request keeps its name', async () => {
  await withCluster(2, async ({ nodes }) => {
    // The name ends with a lone surrogate, whose bytes are not UTF-8: the
    // forwarded request carries them as they are.
    const started = await fetchJson(
      nodes[0].httpPort,
      '/identity?name=named&lone'
    );
    assert.strictEqual(started.body.nodeId, nodes[0].nodeId);
    assert(started.body.name.startsWith('named'), started.body.name);
    // Evicting it cleanly drops its container into dormancy on node 0, which still leads it.
    const evicted = await fetchJson(
      nodes[0].httpPort,
      '/evict?name=named&lone'
    );
    assert.strictEqual(evicted.status, 200, JSON.stringify(evicted.body));
    const forwarded = await fetchJson(
      nodes[1].httpPort,
      '/identity?name=named&lone'
    );
    // The forwarded request woke it on node 0.
    await nodes[0].waitForStderr(/epoch 1 resumes at \d+/, 5000);
    const local = await fetchJson(
      nodes[0].httpPort,
      '/identity?name=named&lone'
    );
    for (const { body } of [forwarded, local]) {
      assert.strictEqual(body.nodeId, nodes[0].nodeId);
      assert.strictEqual(body.name, started.body.name);
    }
  });
});

test('cluster: killing the leader allows another node to take over', async () => {
  await withCluster(2, async ({ nodes }) => {
    // Prime the DO on whichever node ends up leading it.
    const initial = await fetchJson(
      nodes[0].httpPort,
      '/increment?name=takeover'
    );
    assert.strictEqual(initial.status, 200);
    assert.strictEqual(initial.body.count, 1);
    const originalLeader = initial.body.nodeId;
    const leaderIndex = nodes.findIndex((n) => n.nodeId === originalLeader);
    assert.notStrictEqual(leaderIndex, -1);
    const survivorIndex = leaderIndex === 0 ? 1 : 0;
    const survivor = nodes[survivorIndex];

    // Facets and a deletion ride along: real SQLite, restored elsewhere.
    for (const path of ['a', 'a', 'a,b%2Fc', 'x', 'x,y']) {
      await facetAdd(nodes[0].httpPort, 'takeover', path);
    }
    // Nothing commits after the delete: it is durable once it returns.
    const del = await fetchJson(
      nodes[0].httpPort,
      '/facet-delete?name=takeover&path=x'
    );
    assert.strictEqual(del.status, 200, JSON.stringify(del.body));

    // Hard-kill the leader. SIGKILL leaves its lease record in place, so the
    // survivor takes over once that lease expires.
    await nodes[leaderIndex].stop({ signal: 'SIGKILL', timeoutMs: 2000 });

    // Hit the survivor repeatedly. Requests fail until the dead leader's lease
    // expires; then the survivor takes leadership. The persisted count must be
    // preserved. Each request is bounded: one that hung once held this test
    // for nine minutes. The probe only reads, as a request that timed out
    // here may still run on the new leader.
    let response = null;
    let lastErr = null;
    const deadline = Date.now() + 30_000;
    while (Date.now() < deadline) {
      try {
        response = await fetchJson(survivor.httpPort, '/get?name=takeover', {
          timeoutMs: 10_000,
        });
        if (response.status === 200) break;
      } catch (err) {
        lastErr = err;
      }
      await sleep(200);
    }
    assert(
      response !== null && response.status === 200,
      `survivor never succeeded; last error: ${lastErr}`
    );
    assert.strictEqual(
      response.body.nodeId,
      survivor.nodeId,
      `survivor (${survivor.nodeId}) must lead the DO after takeover, got ${response.body.nodeId}`
    );
    assert.strictEqual(
      response.body.count,
      1,
      `persisted state must be preserved across takeover`
    );

    // Requests to the survivor continue to work and increment.
    for (const count of [2, 3]) {
      const followup = await fetchJson(
        survivor.httpPort,
        '/increment?name=takeover'
      );
      assert.strictEqual(followup.status, 200);
      assert.strictEqual(followup.body.count, count);
      assert.strictEqual(followup.body.nodeId, survivor.nodeId);
    }

    const p = survivor.httpPort;
    assert.strictEqual(await facetAdd(p, 'takeover', 'a'), 3);
    assert.strictEqual(await facetAdd(p, 'takeover', 'a,b%2Fc'), 2);
    assert.strictEqual(await facetAdd(p, 'takeover', 'x'), 1);
    assert.strictEqual(await facetAdd(p, 'takeover', 'x,y'), 1);
  });
});

test(
  'cluster: draining node still routes in-flight requests to a remote leader',
  SIGTERM_DRAINS,
  async () => {
    await withCluster(2, async ({ nodes }) => {
      // Prime the DO so that exactly one node leads it.
      const initial = await fetchJson(
        nodes[0].httpPort,
        '/increment?name=drain'
      );
      assert.strictEqual(initial.status, 200);
      assert.strictEqual(initial.body.count, 1);
      const leader = nodes.find((n) => n.nodeId === initial.body.nodeId);
      const nonLeader = nodes.find((n) => n.nodeId !== initial.body.nodeId);
      assert(leader !== undefined && nonLeader !== undefined);

      // Put a request in flight on the non-leader whose stateless handler waits
      // before calling the DO, then SIGTERM the non-leader while it is waiting.
      // Draining lets in-flight requests finish, so this request must still be
      // able to route to the leader over cluster RPC after draining began.
      const requestPromise = fetchJson(
        nonLeader.httpPort,
        '/increment?name=drain&delay=1000',
        { timeoutMs: 10_000 }
      );
      await sleep(250);
      const exitPromise = nonLeader.stop({
        signal: 'SIGTERM',
        timeoutMs: 10_000,
      });

      const response = await requestPromise;
      assert.strictEqual(
        response.status,
        200,
        `in-flight request on draining node failed: ${JSON.stringify(response.body)}`
      );
      assert.strictEqual(response.body.nodeId, leader.nodeId);
      assert.strictEqual(response.body.count, 2);

      // The draining node must have exited cleanly once the request finished.
      const exit = await exitPromise;
      assert.deepStrictEqual(exit, { code: 0, signal: null });
    });
  }
);

test(
  'cluster: a draining node sends a request for a leaderless DO to a peer',
  SIGTERM_DRAINS,
  async () => {
    await withCluster(2, async ({ nodes, bucket, nodeKeys }) => {
      // Put a request in flight on node 0 for a DO that nobody leads yet, then
      // SIGTERM node 0 while its stateless handler is still waiting. By the time
      // the handler calls the DO, node 0 is draining: claiming the DO there
      // would only hand it off again, so its peer claims it instead.
      const requestPromise = fetchJson(
        nodes[0].httpPort,
        '/increment?name=lame-duck&delay=1000',
        { timeoutMs: 10_000 }
      );
      await sleep(250);
      const exitPromise = nodes[0].stop({
        signal: 'SIGTERM',
        timeoutMs: 10_000,
      });

      const response = await requestPromise;
      assert.strictEqual(response.status, 200, JSON.stringify(response.body));
      assert.strictEqual(response.body.count, 1);
      assert.strictEqual(response.body.nodeId, nodes[1].nodeId);

      const exit = await exitPromise;
      assert.deepStrictEqual(exit, { code: 0, signal: null });

      const survivor = await fetchJson(
        nodes[1].httpPort,
        '/increment?name=lame-duck'
      );
      assert.strictEqual(survivor.status, 200, JSON.stringify(survivor.body));
      assert.strictEqual(survivor.body.count, 2);
      assert.strictEqual(survivor.body.nodeId, nodes[1].nodeId);
      assert.strictEqual(
        await bucket.leader(survivor.body.id),
        nodeKeys.get(nodes[1].nodeId)
      );
    });
  }
);

test(
  "cluster: a peer takes over a draining leader's DO before its lease ends",
  SIGTERM_DRAINS,
  async () => {
    await withCluster(2, async ({ nodes }) => {
      const initial = await fetchJson(
        nodes[0].httpPort,
        '/increment?name=handoff'
      );
      assert.strictEqual(initial.status, 200);
      const leader = nodes.find((n) => n.nodeId === initial.body.nodeId);
      const peer = nodes.find((n) => n.nodeId !== initial.body.nodeId);

      // A slow request keeps the leader draining for longer than the peer has
      // to claim the DO in, half the leader's lease.
      const holding = fetchJson(
        leader.httpPort,
        `/increment?name=hold&delay=${LEASE_MS / 2 + 1_000}`,
        { timeoutMs: 20_000 }
      );
      await sleep(250);
      const drainedAt = Date.now();
      const exitPromise = leader.stop({ signal: 'SIGTERM', timeoutMs: 20_000 });

      // The leader hands the idle DO off as soon as it drains: the peer claims
      // it at once, not once the leader left.
      const response = await fetchJson(
        peer.httpPort,
        '/increment?name=handoff',
        { timeoutMs: 5_000 }
      );
      assert.strictEqual(response.status, 200, JSON.stringify(response.body));
      assert.strictEqual(response.body.nodeId, peer.nodeId);
      assert.strictEqual(response.body.count, 2);
      assert(Date.now() - drainedAt < LEASE_MS / 2);
      await holding.catch(() => {});
      assert.deepStrictEqual(await exitPromise, { code: 0, signal: null });
    });
  }
);

test(
  'cluster: draining cancels a running onHibernate handler',
  SIGTERM_DRAINS,
  async () => {
    await withCluster(1, async ({ nodes: [node], bucket, nodeKeys }) => {
      const url = (path) =>
        `http://127.0.0.1:${node.httpPort}/on-hibernate/${path}`;
      assert.strictEqual(await (await fetch(url('start'))).text(), 'running');

      // The eviction waits for the handler, which outlasts its 10 s budget.
      const eviction = fetch(url('evict'), {
        signal: AbortSignal.timeout(20_000),
      });
      eviction.catch(() => {});
      await node.waitForStderr(/onHibernate started/, 10_000);

      // Releasing the object's leadership cancels the handler, so the waiting
      // eviction fails at once and the drain doesn't wait out the budget. The
      // drain itself still keeps accepting requests for its grace period.
      const drainedAt = process.hrtime.bigint();
      const evicted = eviction.then((response) => ({
        status: response.status,
        ms: Number(process.hrtime.bigint() - drainedAt) / 1e6,
      }));
      const exit = await node.stop({ signal: 'SIGTERM', timeoutMs: 20_000 });
      assert.deepStrictEqual(exit, { code: 0, signal: null });
      // Not until the requests in flight are cancelled, 5 s in.
      const left = await bucket.left(nodeKeys.get(node.nodeId));
      const drainMs = Number(left - drainedAt) / 1e6;
      assert(left >= drainedAt, 'it left before it was stopped');
      assert(drainMs < 4_000, `the drain took ${drainMs} ms`);
      const { status, ms } = await evicted;
      assert.strictEqual(status, 500);
      assert(ms < 4_000, `the eviction failed after ${ms} ms`);
    });
  }
);

test(
  'cluster: a DO asked for in the turn that aborts it keeps what it writes next',
  SIGTERM_DRAINS,
  async () => {
    // Uses `workerd:unsafe`'s `abortAllDurableObjects()`, which is single-threaded only.
    await withCluster(
      2,
      async ({ nodes: [leader, peer] }) => {
        const count = async (node, path) => {
          const { status, body } = await fetchJson(
            node.httpPort,
            `/on-hibernate/${path}?name=successor`,
            { timeoutMs: 5_000 }
          );
          assert.strictEqual(status, 200, JSON.stringify(body));
          return body.count;
        };
        assert.strictEqual(await count(leader, 'increment'), 1);

        // The successor claims the object while its predecessor is still to be
        // aborted, whose leadership must not take the successor's with it.
        assert.strictEqual(await count(leader, 'abort-then-increment'), 2);
        assert.strictEqual(await count(leader, 'increment'), 3);

        // What the successor wrote reached the bucket, for the peer the object
        // is handed off to.
        const exit = await leader.stop({
          signal: 'SIGTERM',
          timeoutMs: 20_000,
        });
        assert.deepStrictEqual(exit, { code: 0, signal: null });
        assert.strictEqual(await count(peer, 'increment'), 4);
      },
      { extraArgs: () => ['--multithreaded=off'] }
    );
  }
);

test(
  'cluster: a DO whose node drains while restoring it does not start there',
  SIGTERM_DRAINS,
  async () => {
    await withCluster(3, async ({ nodes, bucket }) => {
      const first = await fetchJson(
        nodes[0].httpPort,
        '/increment?name=restoring'
      );
      assert.strictEqual(first.body.nodeId, nodes[0].nodeId);
      const exit0 = await nodes[0].stop({
        signal: 'SIGTERM',
        timeoutMs: 10_000,
      });
      assert.deepStrictEqual(exit0, { code: 0, signal: null });

      // Node 1 takes the DO over; its reads of the DO's log are held, so that
      // it is still restoring the DO when it drains, and once it let go of it.
      await bucket.setFaults([
        {
          prefix: `${objectPrefix(first.body.id)}/`,
          except: '/leader.json',
          method: 'GET',
          held: true,
        },
      ]);
      const requests = [];
      const increment = (node) => {
        const request = fetchJson(node.httpPort, '/increment?name=restoring', {
          timeoutMs: 20_000,
        });
        // Awaited below; if it fails before then, it is not unhandled.
        request.catch(() => {});
        requests.push(request);
      };
      increment(nodes[1]);
      let exit1;
      try {
        await until(
          async () => (await bucket.faultHits())[0] > 0,
          10_000,
          'node 1 never restored the DO'
        );
        // Through a peer too, which finds the DO on node 1: it has read the
        // leader record before node 1 drains.
        const record = `${objectPrefix(first.body.id)}/leader.json`;
        const reads = await bucket.requests(record);
        increment(nodes[2]);
        await until(
          async () => (await bucket.requests(record)) > reads,
          10_000,
          'node 2 never looked for the DO'
        );
        exit1 = nodes[1].stop({ signal: 'SIGTERM', timeoutMs: 20_000 });
        exit1.catch(() => {});
        await nodes[1].waitForStderr(
          /epoch 2 handed off/,
          10_000,
          'the handoff of the DO'
        );
      } finally {
        await bucket.setFaults([]);
        await bucket.openFaults();
      }
      // The restore now finds its epoch released. Node 1 started nothing, so
      // both requests go on to the node that claims the DO next.
      const responses = await Promise.all(requests);
      for (const { status, body } of responses) {
        assert.strictEqual(status, 200, JSON.stringify(body));
        assert.strictEqual(body.nodeId, nodes[2].nodeId);
      }
      assert.deepStrictEqual(
        responses.map(({ body }) => body.count).sort((a, b) => a - b),
        [2, 3]
      );
      assert.deepStrictEqual(await exit1, { code: 0, signal: null });
    });
  }
);

test('cluster: concurrent first requests to a DO read its leader record once per node', async () => {
  await withCluster(2, async ({ nodes, bucket }) => {
    // Without coalescing, each of these reads leader.json and the losers retry
    // their claims: the stampede that starved lease renewal on the fleet.
    // `/get` writes nothing, so no commit rereads leader.json: every request for
    // it comes from resolving the DO. Coalesced, each node reads it once and
    // the claim's loser once more, about 5 requests with the claims; one
    // resolution per request would be 64 or more.
    const results = await Promise.all(
      Array.from({ length: 64 }, (_, i) =>
        fetchJson(nodes[i % 2].httpPort, '/get?name=herd')
      )
    );
    for (const r of results)
      assert.strictEqual(r.status, 200, JSON.stringify(r.body));
    const served = new Set(results.map((r) => `${r.body.nodeId} ${r.body.id}`));
    assert.strictEqual(served.size, 1, [...served].join());
    const requests = await bucket.requests(
      `${objectPrefix(results[0].body.id)}/leader.json`
    );
    assert(requests < 16, `${requests} leader record requests for one cold DO`);
  });
});

test('cluster: a KV namespace is an object, seen from every node', async () => {
  await withCluster(2, async ({ nodes, bucket }) => {
    const [a, b] = nodes.map((n) => n.httpPort);
    const q = (params) => new URLSearchParams(params);
    for (const key of ['p/1', 'p/2', 'p/3', 'q']) {
      const put = await fetchJson(a, `/kv/put?${q({ key, value: key })}`);
      assert.strictEqual(put.status, 200, JSON.stringify(put.body));
    }
    const meta = { key: 'm', value: 'v', metadata: '{"n":1}', ttl: '3600' };
    await fetchJson(a, `/kv/put?${q(meta)}`);

    const got = await fetchJson(b, `/kv/get?${q({ key: 'm' })}`);
    assert.deepStrictEqual(got.body, {
      value: 'v',
      metadata: { n: 1 },
      cacheStatus: 'MISS',
    });

    const names = [];
    let page = { list_complete: false };
    while (!page.list_complete) {
      const query = { prefix: 'p/', limit: '2', cursor: page.cursor ?? '' };
      page = (await fetchJson(b, `/kv/list?${q(query)}`)).body;
      names.push(...page.keys.map((k) => k.name));
    }
    assert.deepStrictEqual(names, ['p/1', 'p/2', 'p/3']);
    const listed = (await fetchJson(b, `/kv/list?${q({ prefix: 'm' })}`)).body;
    assert.deepStrictEqual(listed.keys[0].metadata, { n: 1 });
    assert.ok(listed.keys[0].expiration > Date.now() / 1000 + 3500);

    await fetchJson(b, `/kv/delete?${q({ key: 'q' })}`);
    const gone = await fetchJson(b, `/kv/get?${q({ key: 'q' })}`);
    assert.strictEqual(gone.body.value, null);
    // Small values are inline in the object: none is in the bucket.
    assert.deepStrictEqual(await bucket.list('services/kv/'), []);

    // A large value is a blob, and a listing does not read it.
    for (const size of ['65536', '65537']) {
      const big = { key: `big/${size}`, size, metadata: '{"b":1}' };
      await fetchJson(a, `/kv/put?${q(big)}`);
    }
    const blobs = await bucket.list('services/kv/');
    assert.strictEqual(blobs.length, 1, blobs.join());
    const served = () => bucket.served(blobs[0]);
    const before = await served();
    const bigListed = (await fetchJson(b, `/kv/list?${q({ prefix: 'big' })}`))
      .body;
    assert.deepStrictEqual(
      bigListed.keys.map((k) => k.name),
      ['big/65536', 'big/65537']
    );
    assert.strictEqual(await served(), before);
    const value = await fetchJson(b, `/kv/get?${q({ key: 'big/65537' })}`);
    assert.strictEqual(value.body.value.length, 65537);
    assert.strictEqual(await served(), before + 65537);
  });
});

test('cluster: an R2 bucket is an object, seen from every node', async () => {
  await withCluster(2, r2Bucket);
});

// R2 on two nodes: each object is the bucket's object of the same name, and
// a multipart upload spans the nodes. `gcs` for a Cloud Storage bucket.
async function r2Bucket({ nodes, bucket }, gcs = false) {
  const [a, b] = nodes.map((n) => n.httpPort);
  const q = (params) => new URLSearchParams(params);
  const r2 = async (port, path, params) => {
    const r = await fetchJson(port, `/r2/${path}?${q(params)}`);
    assert.strictEqual(r.status, 200, JSON.stringify(r.body));
    return r.body;
  };
  // Each R2 object is the bucket's object of the same name.
  const stored = () => bucket.list('services/r2/');
  await r2(a, 'put', { key: 'small', size: '1000' });
  const small = await r2(b, 'get', { key: 'small' });
  assert.deepStrictEqual(small, { size: 1000, length: 1000, right: true });
  assert.deepStrictEqual(await stored(), ['services/r2/cluster-r2/small']);

  // S3 keeps 2 KB of user metadata, R2 8 KB: a put over S3's is R2's
  // MetadataTooLarge.
  if (!gcs) {
    await r2(a, 'put', { key: 'meta', size: '1', meta: '1500' });
    const tooLarge = q({ key: 'meta', size: '1', meta: '3000' });
    const refused = await fetchJson(a, `/r2/put?${tooLarge}`);
    assert.strictEqual(refused.status, 400);
    assert.match(refused.body.error, /\(10012\)/);
    await r2(a, 'delete', { key: 'meta' });
  }

  await r2(a, 'put', { key: 'big', size: '100000' });
  assert.strictEqual((await stored()).length, 2);
  const big = await r2(b, 'get', { key: 'big' });
  assert.deepStrictEqual(big, { size: 100000, length: 100000, right: true });
  const range = { key: 'big', offset: '16000', length: '40000' };
  const part = await r2(b, 'get', range);
  assert.deepStrictEqual(part, { size: 100000, length: 40000, right: true });

  // A multipart upload begun on one node, its parts, of the store's
  // minimum size, from both.
  const { upload } = await r2(a, 'create', { key: 'multi' });
  const parts = [];
  for (const [n, port] of [
    [1, b],
    [2, a],
    [3, b],
  ]) {
    parts.push(
      await r2(port, 'part', { key: 'multi', upload, n, size: '5242880' })
    );
  }
  const done = await r2(b, 'complete', {
    key: 'multi',
    upload,
    parts: JSON.stringify(parts),
  });
  assert.strictEqual(done.size, 15728640);
  assert.match(done.etag, /-3$/);
  const multi = await r2(a, 'get', { key: 'multi' });
  assert.deepStrictEqual(multi, {
    size: 15728640,
    length: 15728640,
    right: true,
  });
  assert.deepStrictEqual(await r2(b, 'list', { prefix: '' }), [
    'big',
    'multi',
    'small',
  ]);

  for (const key of ['small', 'big', 'multi']) {
    await r2(b, 'delete', { key });
  }
  assert.strictEqual(await r2(a, 'get', { key: 'big' }), null);
  assert.deepStrictEqual(await stored(), []);
}

// A node keeps the KV blobs it writes and reads on its disk, so it
// downloads a value once.
test('cluster: a node caches KV blobs on its disk', async () => {
  // Run single-threaded so node A's overwrite and read share one KV isolate row cache.
  await withCluster(
    2,
    async ({ nodes, bucket }) => {
      const [a, b] = nodes.map((n) => n.httpPort);
      const q = (params) => new URLSearchParams(params);
      const MiB = 1024 * 1024;
      const put = (port, key, size) =>
        fetchJson(port, `/kv/put?${q({ key, size: String(size) })}`);
      const get = async (port, key) =>
        (await fetchJson(port, `/kv/get?${q({ key })}`)).body.value.length;
      // Bytes the bucket served of every blob it has held.
      const seen = new Set();
      const served = async () => {
        for (const key of await bucket.list('services/kv/')) seen.add(key);
        let n = 0;
        for (const key of seen) n += await bucket.served(key);
        return n;
      };

      await put(a, 'k1', 1.5 * MiB);
      const before = await served();
      // The writer wrote it through; another node downloads it once.
      assert.strictEqual(await get(a, 'k1'), 1.5 * MiB);
      assert.strictEqual(await served(), before);
      for (let i = 0; i < 2; i++) {
        assert.strictEqual(await get(b, 'k1'), 1.5 * MiB);
        assert.strictEqual(await served(), before + 1.5 * MiB);
      }

      // An overwrite is a new blob.
      await put(a, 'k1', 1.25 * MiB);
      assert.strictEqual(await get(a, 'k1'), 1.25 * MiB);
      assert.strictEqual(await served(), before + 1.5 * MiB);
    },
    { extraArgs: () => ['--multithreaded=off'] }
  );
});

// A read whose reply arrives after a newer write from the same isolate does
// not replace the write's entry in the isolate's row cache.
test('cluster: a KV read racing a write keeps the write cached', async () => {
  // Run single-threaded so the concurrent read and write share one KV isolate row cache.
  await withCluster(
    1,
    async ({ nodes }) => {
      const [a] = nodes.map((n) => n.httpPort);
      const q = (params) => new URLSearchParams(params);
      const size = String(2 * 1024 * 1024);
      await fetchJson(a, `/kv/put?${q({ key: 'race', size })}`);
      await Promise.all([
        fetchJson(a, `/kv/get?${q({ key: 'race' })}`),
        fetchJson(a, `/kv/put?${q({ key: 'race', value: 'new' })}`),
      ]);
      const now = (await fetchJson(a, `/kv/get?${q({ key: 'race' })}`)).body;
      assert.deepStrictEqual([now.value, now.cacheStatus], ['new', 'HIT']);
    },
    { extraArgs: () => ['--multithreaded=off'] }
  );
});

// A node's cache keeps what it read for the read's cacheTtl; another
// node's write does not reach it sooner.
test('cluster: KV reads are stale for at most cacheTtl', async () => {
  // Run single-threaded so node A's reads hit the same worker thread's KV row cache.
  await withCluster(
    2,
    async ({ nodes }) => {
      const [a, b] = nodes.map((n) => n.httpPort);
      const q = (params) => new URLSearchParams(params);
      const read = async (port) =>
        (await fetchJson(port, `/kv/get?${q({ key: 's', cacheTtl: '30' })}`))
          .body;
      await fetchJson(b, `/kv/put?${q({ key: 's', value: 'old' })}`);
      assert.strictEqual((await read(a)).value, 'old');
      await fetchJson(b, `/kv/put?${q({ key: 's', value: 'new' })}`);
      assert.strictEqual((await read(b)).value, 'new');
      const stale = await read(a);
      assert.deepStrictEqual([stale.value, stale.cacheStatus], ['old', 'HIT']);
      await fetchJson(a, `/kv/clock?${q({ advance: '31000' })}`);
      assert.strictEqual((await read(a)).value, 'new');
    },
    { extraArgs: () => ['--multithreaded=off'] }
  );
});

// KV fails over as any object does: once a namespace's leader dies, the
// survivor reads its large values from the bucket, expires its keys, and
// collects the blobs it replaces.
test('cluster: a KV namespace survives its leader', async () => {
  await withCluster(2, async ({ nodes, bucket, nodeKeys }) => {
    const kv = (node, op, params) =>
      fetchJson(node.httpPort, `/kv/${op}?${new URLSearchParams(params)}`, {
        timeoutMs: 10_000,
      });
    await kv(nodes[0], 'put', { key: 'big', size: '100000' });
    await kv(nodes[0], 'put', { key: 'ttl', value: 'v', ttl: '60' });
    const records = await bucket.list(objectPrefix('', 'kv'));
    const own = records.find((key) => key.endsWith('/leader.json'));
    const leaderKey = JSON.parse(await bucket.get(own)).node;
    const leader = nodes.find((n) => nodeKeys.get(n.nodeId) === leaderKey);
    const survivor = nodes.find((n) => n !== leader);
    await leader.stop({ signal: 'SIGKILL', timeoutMs: 2000 });

    // Requests fail until the dead leader's lease expires.
    let got = null;
    const deadline = Date.now() + 30_000;
    while (Date.now() < deadline) {
      got = await kv(survivor, 'get', { key: 'big' }).catch(() => null);
      if (got?.status === 200) break;
      await sleep(200);
    }
    assert.strictEqual(got?.status, 200, JSON.stringify(got?.body));
    assert.strictEqual(got.body.value.length, 100000);

    assert.strictEqual(
      (await kv(survivor, 'get', { key: 'ttl' })).body.value,
      'v'
    );
    await kv(survivor, 'clock', { advance: '61000' });
    assert.strictEqual(
      (await kv(survivor, 'get', { key: 'ttl' })).body.value,
      null
    );
    const listed = await kv(survivor, 'list', { prefix: '' });
    assert.deepStrictEqual(
      listed.body.keys.map((k) => k.name),
      ['big']
    );

    assert.strictEqual((await bucket.list('services/kv/')).length, 1);
    await kv(survivor, 'put', { key: 'big', value: 'small' });
    assert.strictEqual((await kv(survivor, 'gc', {})).status, 200);
    assert.deepStrictEqual(await bucket.list('services/kv/'), []);
  });
});

// A namespace's hash in bucket keys and node records (`cluster::namespace_hash`).
function namespaceHash(uniqueKey = 'counter-test-namespace') {
  const hash = createHash('sha256');
  for (const part of ['workerd cluster namespace v1', '', uniqueKey]) {
    const length = Buffer.alloc(8);
    length.writeBigUInt64BE(BigInt(Buffer.byteLength(part)));
    hash.update(length).update(part);
  }
  return hash.digest().subarray(0, 16).toString('base64url');
}

// Where a Durable Object's records are in the bucket: a hash of its
// namespace's uniqueKey, then its ID.
function objectPrefix(id, uniqueKey = 'counter-test-namespace') {
  return `do/${namespaceHash(uniqueKey)}/${id}`;
}

test('cluster: an instance bound to a wildcard advertises --cluster-advertise', async () => {
  // Port 0 for both: the advertised address takes the port the kernel chose.
  const extraArgs = () => [
    '--cluster-addr=0.0.0.0:0',
    '--cluster-advertise=127.0.0.1:0',
  ];
  await withCluster(
    2,
    async ({ nodes, bucket, nodeKeys }) => {
      for (const node of nodes) {
        const record = JSON.parse(
          await bucket.get(`nodes/${nodeKeys.get(node.nodeId)}.json`)
        );
        assert.notStrictEqual(node.clusterPort, 0);
        assert.strictEqual(record.address, `127.0.0.1:${node.clusterPort}`);
      }
      // Peers reach each other at the advertised addresses.
      const first = await fetchJson(
        nodes[0].httpPort,
        '/increment?name=advertised'
      );
      const second = await fetchJson(
        nodes[1].httpPort,
        '/increment?name=advertised'
      );
      assert.strictEqual(first.status, 200, JSON.stringify(first.body));
      assert.strictEqual(second.status, 200, JSON.stringify(second.body));
      assert.strictEqual(second.body.count, 2);
    },
    { extraArgs }
  );
});

// The status line a CONNECT to the cluster port at `port` gets, with `auth`
// as its cf-cluster-auth header, if any.
async function clusterConnect(port, auth) {
  const socket = connect(port, '127.0.0.1');
  await new Promise((resolve) => socket.once('connect', resolve));
  const header = auth === undefined ? '' : `cf-cluster-auth: ${auth}\r\n`;
  socket.write(
    `CONNECT cluster:1 HTTP/1.1\r\nhost: cluster:1\r\n${header}\r\n`
  );
  const [data] = await Promise.race([
    new Promise((resolve) => socket.once('data', (d) => resolve([d]))),
    sleep(5000).then(() => [Buffer.from('timeout')]),
  ]);
  socket.destroy();
  return data.toString().split('\r\n')[0];
}

// A cf-cluster-auth header for a CONNECT to instance `node` at `target`, as
// an instance with the test config's key makes it.
function clusterAuth(node, target, ms = Date.now(), nonce = randomBytes(16)) {
  const n = nonce.toString('hex');
  const mac = createHmac('sha256', 'test-cluster-shared-secret-of-32-bytes')
    .update(`workerd cluster connect v2\n${node}\n${target}\n${ms}\n${n}`)
    .digest('hex');
  return `${node}.${ms}.${n}.${mac}`;
}

// A CONNECT for another instance is refused too: one to a dead leader's
// address reaches whatever took its port since, which may be an instance of
// another cluster with the same key but a bucket of its own.
test('cluster: a CONNECT is refused when replayed, stale, misdirected or unsigned', async () => {
  await withCluster(1, async ({ nodes, nodeKeys }) => {
    const port = nodes[0].clusterPort;
    const target = `127.0.0.1:${port}`;
    const node = nodeKeys.get(nodes[0].nodeId);
    const auth = clusterAuth(node, target);
    assert.match(await clusterConnect(port, auth), / 200 /);
    assert.match(await clusterConnect(port, auth), / 403 /, 'replayed');
    const stale = clusterAuth(node, target, Date.now() - 60_000);
    assert.match(await clusterConnect(port, stale), / 403 /, 'stale');
    const elsewhere = clusterAuth(node, `127.0.0.1:${port + 1}`);
    assert.match(await clusterConnect(port, elsewhere), / 403 /, 'target');
    const other = clusterAuth('0'.repeat(32), target);
    assert.match(await clusterConnect(port, other), / 403 /, 'instance');
    assert.match(await clusterConnect(port), / 403 /, 'unsigned');
  });
});

// The Cache API through the Worker of cluster-test.wd-test's `cache` on
// `node`: `method` on the entry of `key`, in the cache named `ns` if given,
// for `ttl` seconds if given.
async function cacheCall(node, method, key, { body, ns, ttl } = {}) {
  const query = new URLSearchParams({ ...(ns && { ns }), ...(ttl && { ttl }) });
  const res = await fetch(`http://127.0.0.1:${node.httpPort}/${key}?${query}`, {
    method,
    body,
    signal: AbortSignal.timeout(10_000),
  });
  const data = Buffer.from(await res.arrayBuffer());
  return res.status === 404 ? null : data;
}
const cachePut = (node, key, value, ns) =>
  cacheCall(node, 'PUT', key, { body: value, ns });
const cacheMatch = async (node, key, ns) =>
  (await cacheCall(node, 'GET', key, { ns }))?.toString() ?? null;
const cacheDelete = async (node, key) =>
  JSON.parse(await cacheCall(node, 'DELETE', key));

test('cluster: the nodes share one Cache API cache', async () => {
  await withCluster(
    2,
    async ({ nodes }) => {
      const [a, b] = nodes;
      // Sixteen keys, so that each node is almost surely home to some.
      const keys = Array.from({ length: 16 }, (_, i) => `k${i}`);
      const each = (f) => Promise.all(keys.map(f));
      // A node serves once it has been registered for `join_ms`.
      await until(
        async () => {
          await each((key) => cachePut(a, key, `a-${key}`));
          const got = await each((key) => cacheMatch(b, key));
          return got.every((value, i) => value === `a-${keys[i]}`);
        },
        20_000,
        "b never saw a's puts"
      );
      // The keys side by side, as each write waits out the leases granted
      // on its key.
      await each(async (key) => {
        // A copy a just read is gone once b's overwrite is done.
        assert.strictEqual(await cacheMatch(a, key), `a-${key}`);
        await cachePut(b, key, `b-${key}`);
        assert.strictEqual(await cacheMatch(a, key), `b-${key}`);
        // And once a's delete is done.
        assert.strictEqual(await cacheMatch(b, key), `b-${key}`);
        assert.strictEqual(await cacheDelete(a, key), true);
        assert.strictEqual(await cacheMatch(b, key), null);
        assert.strictEqual(await cacheDelete(b, key), false);
      });

      // An expired entry is none, at its home too: deleting it finds nothing.
      await each((key) => cacheCall(a, 'PUT', key, { body: 'e', ttl: 1 }));
      await sleep(1_500);
      assert.deepStrictEqual(
        await each((key) => cacheDelete(b, key)),
        keys.map(() => false)
      );

      await cachePut(a, 'named', 'one', 'one');
      assert.strictEqual(await cacheMatch(b, 'named'), null);
      assert.strictEqual(await cacheMatch(b, 'named', 'two'), null);
      assert.strictEqual(await cacheMatch(b, 'named', 'one'), 'one');

      const big = randomBytes(10 << 20);
      await cachePut(a, 'big', big);
      for (const node of [b, a]) {
        const got = await cacheCall(node, 'GET', 'big');
        assert(got?.equals(big), `${node.nodeId} got ${got?.length} bytes`);
      }
      // Dropped, its files leave both nodes' disks.
      assert.strictEqual(await cacheDelete(a, 'big'), true);
      for (const node of [a, b]) {
        assert.strictEqual(await cacheMatch(node, 'big'), null);
        const [dir] = (await readdir(node.localPath)).filter((name) =>
          name.startsWith('cluster-')
        );
        const sizes = await Promise.all(
          (await readdir(join(node.localPath, dir))).map(
            async (name) => (await stat(join(node.localPath, dir, name))).size
          )
        );
        assert(
          sizes.every((size) => size < 1 << 20),
          `${sizes}`
        );
      }

      // Killed, b's record stays live for its lease, but its entries miss at
      // once on a: the session to it is refused. Windows retries a refused
      // connect for 2 s, so there a match's 2 s answer deadline bounds it.
      await each((key) => cachePut(a, key, `c-${key}`));
      await b.stop({ signal: 'SIGKILL' });
      await sleep(200);
      const bound = process.platform === 'win32' ? 4_000 : 1_000;
      const got = await each(async (key) => {
        const start = Date.now();
        const value = await cacheMatch(a, key);
        assert(Date.now() - start < bound, `${Date.now() - start} ms`);
        return value;
      });
      const hits = got.filter((value, i) => value === `c-${keys[i]}`);
      assert.strictEqual(
        hits.length + got.filter((v) => v === null).length,
        16
      );
      assert(0 < hits.length && hits.length < 16, `${hits.length} hits`);
    },
    { configName: 'cache', disk: 'cache' }
  );
});

test('cluster: the key and bucket can come from the environment', async () => {
  // Node 0 reads the key from WORKERD_CLUSTER_KEY, node 1 from a file named by
  // WORKERD_CLUSTER_KEY_FILE, ending in a newline as secret files often do.
  const key = 'test-cluster-shared-secret-of-32-bytes';
  const nodeEnv = async (i, root) => {
    const env = { WORKERD_CLUSTER_BUCKET: 's3://wdtest/cluster' };
    if (i === 0) return { ...env, WORKERD_CLUSTER_KEY: key };
    const file = join(root, 'cluster-key');
    await writeFile(file, `${key}\n`);
    return { ...env, WORKERD_CLUSTER_KEY_FILE: file };
  };
  await withCluster(
    2,
    async ({ nodes, nodeKeys }) => {
      // Node 1 forwards to node 0, so both hold the same key.
      const first = await fetchJson(nodes[0].httpPort, '/increment?name=env');
      const second = await fetchJson(nodes[1].httpPort, '/increment?name=env');
      assert.strictEqual(first.status, 200, JSON.stringify(first.body));
      assert.strictEqual(second.status, 200, JSON.stringify(second.body));
      assert.strictEqual(second.body.count, 2);
      assert.strictEqual(second.body.nodeId, first.body.nodeId);
      // And that key is the one given.
      const port = nodes[1].clusterPort;
      const node = nodeKeys.get(nodes[1].nodeId);
      const auth = clusterAuth(node, `127.0.0.1:${port}`);
      assert.match(await clusterConnect(port, auth), / 200 /);
    },
    { configName: 'fromEnvironment', nodeEnv }
  );
});

// LD_LIBRARY_PATH for a copy of `binary` elsewhere: on Linux, some builds
// (TSan) link shared libraries found relative to the binary's own directory,
// which a copy does not have. Empty where `ldd` does not apply.
function sharedLibraryPath(binary) {
  if (process.platform !== 'linux') return {};
  const libraries = execFileSync('ldd', [binary], { encoding: 'utf8' });
  // The loader searches the system directories anyway, and listing one here
  // would let its files shadow the build's own, such as a libc++.so that is a
  // linker script.
  const dirs = [...libraries.matchAll(/=> (\/\S+)/g)]
    .map((m) => dirname(m[1]))
    .filter((dir) => !/^\/(usr\/)?lib(32|64)?(\/|$)/.test(dir));
  return { LD_LIBRARY_PATH: [...new Set(dirs)].join(':') };
}

test('cluster: a binary from workerd compile takes the key and bucket from the environment', async () => {
  const key = 'test-cluster-shared-secret-of-32-bytes';
  // `workerd compile`, run with the variables set, writes the config as it is.
  const compile = async (args, file) => {
    const out = await open(file, 'w', 0o755);
    try {
      const child = spawn(
        env.WORKERD_BINARY,
        ['compile', ...args, env.WD_TEST_CONFIG, 'fromEnvironment'],
        {
          stdio: ['ignore', out.fd, 'inherit'],
          env: {
            ...env,
            WORKERD_CLUSTER_KEY: key,
            WORKERD_CLUSTER_BUCKET: 's3://wdtest/cluster',
          },
        }
      );
      const code = await new Promise((resolve, reject) => {
        child.once('error', reject).once('exit', resolve);
      });
      assert.strictEqual(code, 0, `workerd compile ${args.join(' ')} failed`);
    } finally {
      await out.close();
    }
  };
  const nodeBinary = async (i, root) => {
    if (i === 0) return { binary: env.WORKERD_BINARY, compiled: false };
    const configOnly = join(root, 'config.bin');
    await compile(['--config-only'], configOnly);
    const bytes = await readFile(configOnly);
    assert(!bytes.includes(key), 'the compiled config holds the key');
    assert(!bytes.includes('s3://wdtest/cluster'), 'it holds the bucket');
    const exe = process.platform === 'win32' ? '.exe' : '';
    const binary = join(root, `compiled-workerd${exe}`);
    await compile([], binary);
    return { binary, compiled: true };
  };
  const nodeEnv = async (i) => ({
    WORKERD_CLUSTER_KEY: key,
    WORKERD_CLUSTER_BUCKET: 's3://wdtest/cluster',
    ...(i === 1 ? sharedLibraryPath(env.WORKERD_BINARY) : {}),
  });
  await withCluster(
    2,
    async ({ nodes }) => {
      // The compiled node forwards to the other, so it joined with the key.
      const first = await fetchJson(nodes[0].httpPort, '/increment?name=bin');
      const second = await fetchJson(nodes[1].httpPort, '/increment?name=bin');
      assert.strictEqual(first.status, 200, JSON.stringify(first.body));
      assert.strictEqual(second.status, 200, JSON.stringify(second.body));
      assert.strictEqual(second.body.count, 2);
      assert.strictEqual(second.body.nodeId, first.body.nodeId);
    },
    { configName: 'fromEnvironment', nodeEnv, nodeBinary }
  );
});

test('cluster: a public cluster address is refused', async () => {
  const local = await mkdtemp(join(tmpdir(), 'workerd-cluster-'));
  // The unreachable bucket proves that address validation runs before
  // bucket access.
  for (const flag of ['--cluster-addr', '--cluster-advertise']) {
    const child = spawn(
      env.WORKERD_BINARY,
      [
        'serve',
        env.WD_TEST_CONFIG,
        'config',
        '--experimental',
        '--socket-addr=http=127.0.0.1:0',
        `${flag}=8.8.8.8:7000`,
        `--directory-path=local=${local}`,
      ],
      {
        stdio: ['ignore', 'ignore', 'pipe'],
        env: { ...env, AWS_ENDPOINT_URL: 'http://127.0.0.1:1' },
      }
    );
    let stderr = '';
    child.stderr.on('data', (d) => (stderr += d));
    const code = await new Promise((resolve) => child.once('exit', resolve));
    assert.notStrictEqual(code, 0, flag);
    assert.match(stderr, /8\.8\.8\.8 is public/, flag);
    assert.doesNotMatch(stderr, /could not load deployments/, flag);
  }
  await rm(local, { recursive: true });
});

test('cluster: Durable Objects from before cluster mode are refused', async () => {
  await withCluster(1, async ({ bucket }) => {
    const local = await mkdtemp(join(tmpdir(), 'workerd-cluster-'));
    await mkdir(join(local, 'counter-test-namespace'));
    await writeFile(join(local, 'counter-test-namespace', 'a.sqlite'), '');
    const node = new ClusterNode({
      binary: env.WORKERD_BINARY,
      config: env.WD_TEST_CONFIG,
      configName: 'config',
      localPath: local,
      s3Port: bucket.port,
      nodeId: 'old',
    });
    await assert.rejects(node.start(), /exited before listening/);
    assert.match(node.stderr, /from before cluster mode/);
    await rm(local, { recursive: true });
  });
});

test('cluster: WORKERD_OTEL=1 writes spans and logs to the bucket', async () => {
  await withCluster(
    1,
    async ({ nodes, bucket }) => {
      const { status, body } = await fetchJson(
        nodes[0].httpPort,
        '/log?name=telemetry'
      );
      assert.strictEqual(status, 200, JSON.stringify(body));
      // Each POST of an exporter is a file, and the spans of the object's
      // invocation and those of the request that called it may come in
      // different files, at different times. Read until the log line and both
      // spans are in.
      const prefix = 'services/telemetry/';
      const read = new Set();
      const rows = { traces: [], logs: [] };
      let log;
      let span;
      let caller;
      await until(
        async () => {
          for (const key of await bucket.list(prefix)) {
            if (read.has(key)) continue;
            read.add(key);
            assert.match(
              key,
              /^services\/telemetry\/(traces|logs)\/\d{4}\/\d\d\/\d\d\/\d\d\/\d+-[0-9a-f]{8}\.ndjson\.gz$/
            );
            const text = gunzipSync(await bucket.bytes(key)).toString();
            for (const line of text.trimEnd().split('\n')) {
              rows[key.split('/')[2]].push(JSON.parse(line));
            }
          }
          log = rows.logs.find((l) => l.body === `log from ${body.id}`);
          span = rows.traces.find((s) => s.span_id === log?.span_id);
          caller = rows.traces.find((s) => s.span_id === span?.parent_span_id);
          return caller !== undefined;
        },
        10_000,
        "no log line whose span and that span's parent are in the bucket"
      );
      assert.strictEqual(log.severity_text, 'INFO');
      assert.strictEqual(log.durable_object_id, body.id);
      // The object's invocation continues the trace of the request that
      // called it.
      assert.strictEqual(span.trace_id, log.trace_id);
      assert.strictEqual(span.durable_object_id, body.id);
      assert(span.ok, JSON.stringify(span));
      assert.strictEqual(caller.trace_id, log.trace_id);
      assert.strictEqual(caller.durable_object_id, null);
      // Every row names the node, by its cluster id.
      const node = log.node;
      assert.match(node, /^[0-9a-f]{32}$/);
      for (const row of [...rows.traces, ...rows.logs]) {
        assert.strictEqual(row.node, node);
      }
    },
    { nodeEnv: () => ({ WORKERD_OTEL: '1' }) }
  );
});

test('cluster: OTEL_EXPORTER_OTLP_ENDPOINT posts spans and logs to the collector', async () => {
  const posts = [];
  const collector = createServer((req, res) => {
    const chunks = [];
    req.on('data', (chunk) => chunks.push(chunk));
    req.on('end', () => {
      posts.push({
        path: req.url,
        type: req.headers['content-type'],
        auth: req.headers.authorization,
        body: Buffer.concat(chunks),
      });
      res.end();
    });
  });
  await new Promise((resolve) => collector.listen(0, '127.0.0.1', resolve));
  try {
    const { port } = collector.address();
    await withCluster(
      2,
      async ({ nodes }) => {
        // Claim the object on node 0, then forward both fetch and JS RPC from node 1.
        const claim = await fetchJson(
          nodes[0].httpPort,
          '/identity?name=collector'
        );
        assert.strictEqual(claim.status, 200, JSON.stringify(claim.body));
        assert.strictEqual(claim.body.nodeId, nodes[0].nodeId);
        const { status, body } = await fetchJson(
          nodes[1].httpPort,
          '/log?name=collector'
        );
        assert.strictEqual(status, 200, JSON.stringify(body));
        const rpc = await fetchJson(
          nodes[1].httpPort,
          '/rpc-identity?name=collector'
        );
        assert.strictEqual(rpc.status, 200, JSON.stringify(rpc.body));
        assert.strictEqual(rpc.body.nodeId, nodes[0].nodeId);

        const spans = () =>
          posts
            .filter((p) => p.path === '/base/v1/traces')
            .flatMap((p) => JSON.parse(p.body).resourceSpans)
            .flatMap((r) => r.scopeSpans.flatMap((s) => s.spans));
        const hasParent = (name, expectedParent) => {
          const all = spans();
          return all.some(
            (child) =>
              child.name === name &&
              child.parentSpanId &&
              all.some(
                (parent) =>
                  parent.spanId === child.parentSpanId &&
                  parent.traceId === child.traceId &&
                  parent.name === expectedParent
              )
          );
        };
        const logged = () =>
          posts
            .filter((p) => p.path === '/base/v1/logs')
            .flatMap((p) => JSON.parse(p.body).resourceLogs)
            .flatMap((r) => r.scopeLogs.flatMap((s) => s.logRecords))
            .some(
              (r) =>
                r.body.arrayValue?.values[0].stringValue ===
                `log from ${body.id}`
            );
        await until(
          () =>
            hasParent('GET', 'fetch') &&
            hasParent('jsrpc', 'jsRpcCall') &&
            logged(),
          10_000,
          'forwarded fetch/jsrpc spans or log line not posted'
        );
        for (const post of posts) {
          assert.strictEqual(post.type, 'application/json', post.path);
          assert.strictEqual(post.auth, 'Bearer t', post.path);
        }
      },
      {
        nodeEnv: (i) => ({
          // The owner only samples if it receives the caller's sampling decision.
          OTEL_TRACES_SAMPLER_ARG: i === 0 ? '0' : '1',
          OTEL_EXPORTER_OTLP_ENDPOINT: `http://127.0.0.1:${port}/base/`,
          OTEL_EXPORTER_OTLP_HEADERS: 'authorization=Bearer%20t',
          OTEL_EXPORTER_OTLP_PROTOCOL: 'http/json',
        }),
      }
    );
  } finally {
    collector.close();
  }
});

test('cluster: a directory holding files of its own is refused, not cleared', async () => {
  await withSharedLocalDir(async ({ local, start }) => {
    const dir = join(local, 'counter-test-namespace');
    await mkdir(dir);
    await writeFile(join(dir, 'notes.txt'), 'keep me');
    await writeFile(join(dir, 'metadata.sqlite'), '');
    const refused = start('foreign');
    await assert.rejects(refused.start(), /exited before listening/);
    // Its stderr may arrive after its exit.
    await refused.waitForStderr(
      /holds files that are not a cluster's.*notes\.txt/,
      5000
    );
    assert.deepStrictEqual((await readdir(dir)).sort(), [
      'metadata.sqlite',
      'notes.txt',
    ]);
    // Nor a directory of the scheduler database's name, which would go with
    // what it holds.
    await rm(join(dir, 'notes.txt'));
    await rm(join(dir, 'metadata.sqlite'));
    await mkdir(join(dir, 'metadata.sqlite'));
    await writeFile(join(dir, 'metadata.sqlite', 'notes.txt'), 'keep me');
    const nested = start('nested');
    await assert.rejects(nested.start(), /exited before listening/);
    await nested.waitForStderr(
      /holds files that are not a cluster's.*metadata\.sqlite/,
      5000
    );
    assert.deepStrictEqual(await readdir(join(dir, 'metadata.sqlite')), [
      'notes.txt',
    ]);
    // What workerd leaves in a namespace with no objects, it claims.
    await rm(join(dir, 'metadata.sqlite'), { recursive: true });
    await writeFile(join(dir, 'metadata.sqlite'), '');
    const claimed = start('claimed');
    await claimed.start();
    await claimed.stop({ signal: 'SIGKILL', timeoutMs: 5000 });
    assert((await readdir(dir)).includes('.cluster'));
    // Marked, it is emptied at each start, but never of another namespace's
    // directory nested in it: the node refuses before it removes anything,
    // a torn file of its own included.
    await mkdir(join(dir, 'other-ns'));
    await writeFile(join(dir, 'other-ns', 'foo.sqlite'), 'keep me');
    await writeFile(join(dir, 'torn.sqlite'), 'torn');
    const marked = start('marked');
    await assert.rejects(marked.start(), /exited before listening/);
    await marked.waitForStderr(
      /holds files that are not a cluster's.*other-ns/,
      5000
    );
    assert.deepStrictEqual(await readdir(join(dir, 'other-ns')), [
      'foo.sqlite',
    ]);
    assert((await readdir(dir)).includes('torn.sqlite'));
    await rm(join(dir, 'other-ns'), { recursive: true });

    // A foreign directory whose name ends with `.sqlite.log` (not a 64-char
    // hex id) is also refused before anything is deleted.
    await mkdir(join(dir, 'foo.sqlite.log'));
    await writeFile(join(dir, 'foo.sqlite.log', 'bar.sqlite'), 'keep me');
    const foreignSuffix = start('foreign-suffix');
    await assert.rejects(foreignSuffix.start(), /exited before listening/);
    await foreignSuffix.waitForStderr(
      /holds files that are not a cluster's.*foo\.sqlite\.log/,
      5000
    );
    assert.deepStrictEqual(await readdir(join(dir, 'foo.sqlite.log')), [
      'bar.sqlite',
    ]);
    assert((await readdir(dir)).includes('torn.sqlite'));
    await rm(join(dir, 'foo.sqlite.log'), { recursive: true });

    // Even a 64-char hex `.sqlite.log` directory holding a non-`e<N>` entry
    // is refused before anything is deleted.
    const hexLog = `${'a'.repeat(64)}.sqlite.log`;
    await mkdir(join(dir, hexLog, 'other-ns'), { recursive: true });
    await writeFile(join(dir, hexLog, 'other-ns', 'bar.sqlite'), 'keep me');
    const foreignInside = start('foreign-inside');
    await assert.rejects(foreignInside.start(), /exited before listening/);
    await foreignInside.waitForStderr(
      new RegExp(`holds files that are not a cluster's.*${hexLog}`),
      5000
    );
    assert.deepStrictEqual(await readdir(join(dir, hexLog, 'other-ns')), [
      'bar.sqlite',
    ]);
    assert((await readdir(dir)).includes('torn.sqlite'));
    await rm(join(dir, hexLog), { recursive: true });
  });
});

test('cluster: a directory in use by a running node is refused until it exits', async () => {
  await withSharedLocalDir(
    async ({ local, start }) => {
      const dir = join(local, 'counter-test-namespace');
      // Starting a second node against the same do-storage directory while a
      // node is running fails cleanly via the `.cluster` lock without deleting
      // the running node's files; once the first node exits, a new node starts
      // cleanly over the same directory.
      const owner = start('lock-owner');
      await owner.start();
      const firstInc = await fetchJson(
        owner.httpPort,
        '/increment?name=locked'
      );
      assert.strictEqual(firstInc.status, 200, JSON.stringify(firstInc.body));
      const lockedDb = `${firstInc.body.id}.sqlite`;
      assert((await readdir(dir)).includes(lockedDb));

      const contender = start('lock-contender');
      await assert.rejects(contender.start(), /exited before listening/);
      await contender.waitForStderr(
        /directory is in use by another cluster node/,
        5000
      );
      const entriesWhileRunning = await readdir(dir);
      assert(entriesWhileRunning.includes(lockedDb));
      assert(entriesWhileRunning.includes('metadata.sqlite'));

      const secondInc = await fetchJson(
        owner.httpPort,
        '/increment?name=locked'
      );
      assert.strictEqual(secondInc.status, 200, JSON.stringify(secondInc.body));
      assert.strictEqual(secondInc.body.count, 2);

      await owner.stop({ signal: 'SIGKILL', timeoutMs: 5000 });
      const successor = start('lock-successor');
      await successor.start();
      let afterRestart;
      await until(
        async () => {
          afterRestart = await fetchJson(
            successor.httpPort,
            '/get?name=locked',
            { timeoutMs: 10_000 }
          ).catch(() => ({ status: 0 }));
          return afterRestart.status === 200;
        },
        20_000,
        'successor never took over locked DO after owner SIGKILL'
      );
      assert.strictEqual(afterRestart.body.count, 2);
      await successor.stop({ signal: 'SIGKILL', timeoutMs: 5000 });
    },
    { configName: 'shortLease' }
  );
});

test('cluster: each running instance holds a lease record', async () => {
  await withCluster(2, async ({ nodes, bucket, nodeKeys }) => {
    const records = await bucket.nodes();
    assert.deepStrictEqual(
      records.sort(),
      [...nodeKeys.values()].sort(),
      `expected one lease record per instance`
    );
    for (const key of records) {
      const record = JSON.parse(await bucket.get(`nodes/${key}.json`));
      assert(record.expires_ms > Date.now(), `lease of ${key} has expired`);
    }
  });
});

// Under `shortLease`, so that the turn is short too.
test('cluster: a node keeps its lease through a turn of its event loop that outlasts the lease', async () => {
  await withCluster(
    1,
    async ({ nodes, bucket, nodeKeys }) => {
      const [node] = nodes;
      const record = async () =>
        JSON.parse(await bucket.get(`nodes/${nodeKeys.get(node.nodeId)}.json`));
      // One request that runs `n` million iterations of JavaScript: how long
      // the node's loop spent in it by the node's own clock, and how many times
      // the node wrote its lease record meanwhile. A turn that does not end
      // fails the request rather than hang the test.
      const spin = async (n) => {
        const before = await record();
        const { status, body } = await fetchJson(
          node.httpPort,
          `/spin?n=${n}`,
          {
            timeoutMs: 10 * SHORT_LEASE_MS,
          }
        );
        assert.strictEqual(status, 200, JSON.stringify(body));
        return {
          took: body.took,
          writes: (await record()).write - before.write,
        };
      };
      // How many iterations take long enough to tell this machine's speed.
      let n = 50;
      let { took } = await spin(n);
      while (took < 200) {
        n *= 4;
        ({ took } = await spin(n));
      }
      // Aim at a turn of one and a half leases: one of three (`stall_ms`)
      // would fence the node, whose loop makes no progress meanwhile.
      const aim = (n, took) =>
        Math.min(
          Math.ceil((n * 1.5 * SHORT_LEASE_MS) / Math.max(took, 1)),
          4 * n
        );
      n = aim(n, took);
      const armed = node.stderr.length;
      // Optimized code may run faster than the measurement did.
      let writes;
      ({ took, writes } = await spin(n));
      for (let tries = 0; took <= SHORT_LEASE_MS && tries < 3; tries++) {
        n = aim(n, took);
        ({ took, writes } = await spin(n));
      }
      assert(took > SHORT_LEASE_MS, `a turn of ${took} ms outlasts no lease`);
      // The lease held as the turn began expired during it, so the node renewed
      // while its loop ran nothing else, once a round (`interval_ms`) or nearly.
      const rounds = Math.floor(took / SHORT_RENEW_INTERVAL_MS);
      assert(
        writes >= rounds / 2,
        `${writes} renewals in a turn of ${took} ms, which spans ${rounds} rounds`
      );
      assert.doesNotMatch(
        node.stderr.slice(armed),
        /leaving the cluster|renewing the cluster lease failed/
      );
      const { status, body } = await fetchJson(
        node.httpPort,
        '/increment?name=long-turn',
        { timeoutMs: 10_000 }
      );
      assert.strictEqual(status, 200, JSON.stringify(body));
    },
    { configName: 'shortLease' }
  );
});

// A loop that stands still keeps a lease, which is kept on a thread of its
// own, but not its objects: it fences while the lease holds, and peers may
// take its objects over once the lease lapses.
test('cluster: a node whose event loop makes no progress fences', async () => {
  await withCluster(
    1,
    async ({ nodes }) => {
      const [node] = nodes;
      const armed = node.stderr.length;
      const start = Date.now();
      // The node exits rather than answer.
      const wedged = fetchJson(node.httpPort, '/wedge').catch(() => {});
      const { code } = await node.exited({
        timeoutMs: 3 * SHORT_LEASE_STALL_MS,
      });
      const took = Date.now() - start;
      assert.strictEqual(code, 1);
      const stderr = node.stderr.slice(armed);
      const stalled =
        /leaving the cluster: its event loop made no progress for (\d+) ms/;
      assert.match(stderr, stalled);
      const still = Number(stderr.match(stalled)[1]);
      assert(still >= SHORT_LEASE_STALL_MS, `stood still for ${still} ms`);
      assert(took >= SHORT_LEASE_STALL_MS, `fenced after ${took} ms`);
      await wedged;
    },
    { configName: 'shortLease' }
  );
});

test("cluster: under structured logging, the lease thread's lines are JSON", async () => {
  await withCluster(
    1,
    async ({ nodes, bucket, nodeKeys }) => {
      const [node] = nodes;
      // A renewal the bucket fails, which the lease thread logs and retries.
      await bucket.setFaults([
        {
          method: 'PUT',
          prefix: `nodes/${nodeKeys.get(node.nodeId)}.json`,
          delayMs: 0,
          status: 500,
          times: 1,
        },
      ]);
      const failed = /renewing the cluster lease failed/;
      await until(
        async () => failed.test(node.stdout),
        5 * LEASE_MS,
        'no renewal failed'
      );
      const line = node.stdout.split('\n').find((line) => failed.test(line));
      const entry = JSON.parse(line);
      assert.strictEqual(entry.level, 'warn', line);
      assert.match(entry.message, failed);
      assert.doesNotMatch(node.stderr, failed);
    },
    { configName: 'structuredLogging' }
  );
});

test('cluster: under structured logging, a fenced node says why on stderr', async () => {
  await withCluster(
    1,
    async ({ nodes, bucket, nodeKeys }) => {
      const [node] = nodes;
      // Every renewal fails from here on: the node fences while its lease
      // holds, and exits.
      await bucket.setFaults([
        {
          method: 'PUT',
          prefix: `nodes/${nodeKeys.get(node.nodeId)}.json`,
          delayMs: 0,
          status: 500,
          times: 1_000_000,
        },
      ]);
      const leaving = /leaving the cluster: its lease cannot be kept/;
      await node.waitForStderr(leaving, 3 * LEASE_MS);
      const line = node.stderr.split('\n').find((line) => leaving.test(line));
      assert.strictEqual(JSON.parse(line).level, 'error', line);
      const { code } = await node.exited({ timeoutMs: LEASE_MS });
      assert.strictEqual(code, 1);
    },
    { configName: 'structuredLogging' }
  );
});

// On S3 and on Cloud Storage, whose writes are guarded by another header.
for (const dialect of ['s3', 'gcs']) {
  test(`cluster: a lease write the ${dialect} bucket stalls is sent again, and the node serves on`, async () => {
    // As `GCS`, with tokens from the fake metadata server.
    const options =
      dialect === 'gcs'
        ? {
            configName: 'gcs',
            dialect,
            nodeEnv: (_i, _root, bucket) => bucket.gcsEnv,
          }
        : {};
    await withCluster(
      1,
      async ({ nodes, bucket, nodeKeys }) => {
        const [node] = nodes;
        const key = nodeKeys.get(node.nodeId);
        const resent =
          /PUT \S*nodes\/\S+\.json had no answer in \d+ ms; sending it again/;
        const record = async () =>
          JSON.parse(await bucket.get(`nodes/${key}.json`));
        // What the node logs from here on.
        const armed = node.stderr.length;
        // Longer than a renewal round may take: unanswered, it would time the
        // round out.
        await bucket.setFaults([
          {
            method: 'PUT',
            prefix: `nodes/${key}.json`,
            delayMs: 1.5 * RENEW_TIMEOUT_MS,
            times: 1,
          },
        ]);
        await node.waitForStderr(resent, 5000);
        // Until the stalled write has been answered, and two rounds past it.
        await until(
          async () => (await bucket.faultsDelayed())[0] === 1,
          5000,
          'the stalled write was never answered'
        );
        const answered = (await record()).write;
        await until(
          async () => (await record()).write >= answered + 2,
          4 * RENEW_INTERVAL_MS + 2000,
          'the node renewed no more after the stalled write'
        );
        assert.deepStrictEqual(await bucket.faultHits(), [1]);
        const since = node.stderr.slice(armed);
        assert.match(since, resent);
        assert.doesNotMatch(since, /renewing the cluster lease failed/);
        const { expires_ms } = await record();
        assert(expires_ms > Date.now(), `lease of ${key} has expired`);
        const { status, body } = await fetchJson(
          node.httpPort,
          '/increment?name=stalled-lease'
        );
        assert.strictEqual(status, 200, JSON.stringify(body));
      },
      options
    );
  });
}

test("cluster: an alarm runs once on its object's leader", async () => {
  await withCluster(2, async ({ nodes }) => {
    const set = await fetchJson(
      nodes[0].httpPort,
      '/set-alarm?name=alarm&ms=500'
    );
    assert.strictEqual(set.status, 200, JSON.stringify(set.body));
    await sleep(3000);
    const res = await fetchJson(nodes[1].httpPort, '/alarms?name=alarm');
    assert.deepStrictEqual(res.body.fired, [set.body.nodeId]);
  });
});

test('cluster: a node starts over the torn files of an earlier process', async () => {
  // A cluster writes its files with no syncs, so a crash of the machine can
  // leave any of them torn: the next process starts without them. First the
  // name of the object's files, its id.
  let id;
  await withCluster(1, async ({ nodes: [node] }) => {
    ({ id } = (
      await fetchJson(node.httpPort, '/alarms?name=over-garbage')
    ).body);
  });
  const garbage = Buffer.concat([
    Buffer.from('SQLite format 3\0'),
    Buffer.alloc(8192, 0xa5),
  ]);
  const prepare = async (localPath) => {
    for (const ns of ['counter-test-namespace', 'kv']) {
      const dir = join(localPath, ns);
      await mkdir(dir);
      await writeFile(join(dir, '.cluster'), '');
      await writeFile(join(dir, 'metadata.sqlite'), garbage);
      await writeFile(join(dir, 'metadata.sqlite-wal'), 'not a WAL');
    }
    // The object's: a facet index a takeover cannot read, a facet's database
    // it would not name, the copies of an epoch, and a leftover restore spool.
    const dir = join(localPath, 'counter-test-namespace');
    await writeFile(join(dir, `${id}.sqlite`), garbage);
    await writeFile(join(dir, `${id}.facets`), Buffer.alloc(100, 0xa5));
    await writeFile(join(dir, `${id}.3.sqlite`), garbage);
    await mkdir(join(dir, `${id}.sqlite.log`, 'e7'), { recursive: true });
    await writeFile(join(dir, `${id}.sqlite.log`, 'e7', '1'), garbage);
    await mkdir(join(dir, `${id}.sqlite.restore`, '4', 'files'), {
      recursive: true,
    });
    await writeFile(
      join(dir, `${id}.sqlite.restore`, '4', 'files', '0'),
      garbage
    );
    await mkdir(join(dir, `${id}.sqlite.restore`, '4', 'lanes'), {
      recursive: true,
    });
    await writeFile(
      join(dir, `${id}.sqlite.restore`, '4', 'lanes', '0'),
      garbage
    );
  };
  await withCluster(
    1,
    async ({ nodes: [node] }) => {
      // Only the marker is left, and the scheduler's new database.
      for (const ns of ['counter-test-namespace', 'kv']) {
        const entries = await readdir(join(node.localPath, ns));
        const left = entries.filter(
          (name) => name !== '.cluster' && !name.startsWith('metadata.sqlite')
        );
        assert.deepStrictEqual(left, [], ns);
      }
      const set = await fetchJson(
        node.httpPort,
        '/set-alarm?name=over-garbage&ms=200'
      );
      assert.strictEqual(set.status, 200, JSON.stringify(set.body));
      assert.strictEqual(set.body.id, id);
      assert.strictEqual(await facetAdd(node.httpPort, 'over-garbage', 'a'), 1);
      // The scheduler's new database holds the alarm, which runs.
      let res;
      await until(
        async () => {
          res = await fetchJson(node.httpPort, '/alarms?name=over-garbage');
          return res.body.fired?.length > 0;
        },
        10_000,
        'the alarm never ran'
      );
      assert.deepStrictEqual(res.body.fired, [node.nodeId]);
    },
    { prepare }
  );
});

test("cluster: a killed leader's alarm runs once on a survivor", async () => {
  await withCluster(2, async ({ nodes, bucket, nodeKeys }) => {
    // The object's name ends with a lone surrogate, whose bytes are not UTF-8:
    // the index keeps them, for the survivor's `ctx.id.name`.
    const set = await fetchJson(
      nodes[0].httpPort,
      '/set-alarm?name=orphan&lone&ms=5000'
    );
    assert.strictEqual(set.status, 200, JSON.stringify(set.body));
    const leaderIndex = nodes.findIndex((n) => n.nodeId === set.body.nodeId);
    const survivor = nodes[1 - leaderIndex];
    const named = await fetchJson(
      nodes[leaderIndex].httpPort,
      '/identity?name=orphan&lone'
    );
    assert.strictEqual(named.body.nodeId, set.body.nodeId);
    await nodes[leaderIndex].stop({ signal: 'SIGKILL', timeoutMs: 2000 });
    // No request touches the object: the survivor finds the alarm in the
    // dead leader's index once its lease lapses, and claims the object when
    // the alarm fires. Watch the bucket for that claim, then the alarm.
    const deadline = Date.now() + 30_000;
    let res;
    for (;;) {
      if (
        (await bucket.leader(set.body.id)) === nodeKeys.get(survivor.nodeId)
      ) {
        res = await fetchJson(survivor.httpPort, '/alarms?name=orphan&lone', {
          timeoutMs: 10_000,
        });
        if (res.body.fired.length > 0) break;
      }
      assert(Date.now() < deadline, `${survivor.nodeId} never ran the alarm`);
      await sleep(200);
    }
    assert.strictEqual(res.body.nodeId, survivor.nodeId);
    assert.deepStrictEqual(res.body.fired, [survivor.nodeId]);
    const identity = await fetchJson(
      survivor.httpPort,
      '/identity?name=orphan&lone'
    );
    assert.strictEqual(identity.body.name, named.body.name);
  });
});

test('cluster: a node without a namespace does not adopt its alarms', async () => {
  const dirs = await mkdtemp(join(tmpdir(), 'workerd-alarm-ns-'));
  try {
    await withCluster(0, async ({ nodes, bucket }) => {
      const counterHash = namespaceHash('counter-test-namespace');
      const seenKeys = new Set();
      const startNode = async (
        nodeId,
        configName,
        disk,
        expectedNamespaces
      ) => {
        const localPath = join(dirs, nodeId);
        await mkdir(localPath);
        const node = new ClusterNode({
          binary: env.WORKERD_BINARY,
          config: env.WD_TEST_CONFIG,
          configName,
          localPath,
          disk,
          s3Port: bucket.port,
          nodeId,
        });
        nodes.push(node);
        await node.start();
        let key;
        await until(
          async () => {
            for (const candidate of await bucket.nodes()) {
              if (seenKeys.has(candidate)) continue;
              const raw = await bucket.get(`nodes/${candidate}.json`);
              if (raw === null) continue;
              const record = JSON.parse(raw);
              if (!record.address.endsWith(`:${node.clusterPort}`)) continue;
              if (
                expectedNamespaces !== undefined &&
                !(
                  Array.isArray(record.namespaces) &&
                  expectedNamespaces.every((ns) =>
                    record.namespaces.includes(ns)
                  )
                )
              ) {
                continue;
              }
              key = candidate;
              return true;
            }
            return false;
          },
          10_000,
          `${nodeId} never published its node record`
        );
        seenKeys.add(key);
        return { node, key };
      };

      // nodeA runs a config with no Durable Object namespaces (`cache`);
      // nodeB runs `config`, which serves `counter-test-namespace`.
      const [{ node: nodeA, key: keyA }, { node: nodeB, key: keyB }] =
        await Promise.all([
          startNode('nodeA', 'cache', 'cache', []),
          startNode('nodeB', 'config', 'local', [counterHash]),
        ]);

      const recA = JSON.parse(await bucket.get(`nodes/${keyA}.json`));
      const recB = JSON.parse(await bucket.get(`nodes/${keyB}.json`));
      assert.deepStrictEqual(recA.namespaces, []);
      assert(
        Array.isArray(recB.namespaces) && recB.namespaces.includes(counterHash),
        `nodeB record missing counter namespace: ${JSON.stringify(recB)}`
      );

      // Arm alarms on several objects on nodeB (far enough out that nodeB
      // finishes stopping before they come due, and due by the time nodeC
      // joins) so that under global rendezvous hashing some would hash to
      // nodeA over nodeC.
      const count = 6;
      const alarmDelayMs = 5000;
      const dueAt = Date.now() + alarmDelayMs;
      const armed = await Promise.all(
        Array.from({ length: count }, (_, i) =>
          fetchJson(
            nodeB.httpPort,
            `/set-alarm?name=rolling-${i}&ms=${alarmDelayMs}`
          )
        )
      );
      for (const res of armed) {
        assert.strictEqual(res.status, 200, JSON.stringify(res.body));
        assert.strictEqual(res.body.nodeId, 'nodeB');
      }
      // Alarms are indexed in the System DO (`system/alarms/`), not under `alarms/`.
      assert.deepStrictEqual(await bucket.list('alarms/'), []);
      assert(
        (await bucket.get('system/alarms/leader.json')) !== null,
        'expected system/alarms/leader.json to exist'
      );

      // Stop nodeB while only nodeA (which has no Counter namespace) is live.
      const stopSignal = process.platform === 'win32' ? 'SIGKILL' : 'SIGTERM';
      await nodeB.stop({ signal: stopSignal, timeoutMs: 10_000 });

      // Wait until nodeA holds the System DO leader and alarms are past due
      // while no Counter-serving node is present.
      await until(
        async () => {
          const raw = await bucket.get('system/alarms/leader.json');
          if (raw === null) return false;
          const rec = JSON.parse(raw);
          return rec.node === keyA && rec.from === rec.epoch;
        },
        15_000,
        'nodeA never finished restoring the System DO alarm index'
      );
      const waitPastDue = dueAt + 500 - Date.now();
      if (waitPastDue > 0) {
        await sleep(waitPastDue);
      }

      // With zero serving nodes for Counter, nodeA must not hot-loop, write
      // WAL frames, or wake/claim any Counter DOs across multiple listing rounds.
      const leaderReqsBefore = await bucket.requests(
        'system/alarms/leader.json'
      );
      const logListBefore = (await bucket.list('system/alarms/log/')).length;
      const nodeListsBefore = await bucket.requests('nodes/');
      await until(
        async () => (await bucket.requests('nodes/')) >= nodeListsBefore + 2,
        15_000,
        'nodeA never completed two membership listing rounds'
      );
      assert.strictEqual(
        await bucket.requests('system/alarms/leader.json'),
        leaderReqsBefore,
        'idle System DO leader should not touch leader.json'
      );
      assert.strictEqual(
        (await bucket.list('system/alarms/log/')).length,
        logListBefore,
        'unserved due alarms must not write WAL frames'
      );
      assert.deepStrictEqual(await bucket.list('alarms/'), []);
      assert.strictEqual(await readiness(nodeA.clusterPort), 200);

      // Now bring up nodeC (which serves Counter) while nodeA stays alive.
      // nodeA's System DO must exclude nodeA and wake nodeC for every alarm.
      const { node: nodeC, key: keyC } = await startNode(
        'nodeC',
        'config',
        'local',
        [counterHash]
      );
      const recC = JSON.parse(await bucket.get(`nodes/${keyC}.json`));
      assert(
        Array.isArray(recC.namespaces) && recC.namespaces.includes(counterHash),
        `nodeC record missing counter namespace: ${JSON.stringify(recC)}`
      );

      for (let i = 0; i < count; i++) {
        await until(
          async () => {
            if ((await bucket.leader(armed[i].body.id)) !== keyC) return false;
            const res = await fetchJson(
              nodeC.httpPort,
              `/alarms?name=rolling-${i}`,
              { timeoutMs: 10_000 }
            );
            return (
              res.status === 200 &&
              res.body.fired.length === 1 &&
              res.body.fired[0] === 'nodeC'
            );
          },
          20_000,
          `nodeC never fired alarm for rolling-${i}`
        );
      }

      // nodeA stayed alive throughout and never created any per-node alarm files.
      assert.deepStrictEqual(await bucket.list('alarms/'), []);
      assert.strictEqual(await readiness(nodeA.clusterPort), 200);
    });
  } finally {
    await rm(dirs, { recursive: true, force: true, maxRetries: 5 });
  }
});

test('cluster: System DO alarm index survives graceful drain and abrupt crash', async () => {
  const dirs = await mkdtemp(join(tmpdir(), 'workerd-sys-do-crash-'));
  try {
    await withCluster(2, async ({ nodes, bucket, nodeKeys }) => {
      const readSystemLeader = async () => {
        const raw = await bucket.get('system/alarms/leader.json');
        return raw === null ? null : JSON.parse(raw);
      };

      // Wait for a node to claim the System DO alarm index.
      let initial;
      await until(
        async () => {
          initial = await readSystemLeader();
          return initial !== null && initial.node !== '';
        },
        10_000,
        'System DO alarm index never claimed'
      );
      const sysLeaderIdx = nodes.findIndex(
        (n) => nodeKeys.get(n.nodeId) === initial.node
      );
      assert(sysLeaderIdx >= 0, `unknown System DO leader ${initial.node}`);
      const survivor = nodes[1 - sysLeaderIdx];
      const survivorKey = nodeKeys.get(survivor.nodeId);

      // Arm an alarm via the non-System-DO node (exercises remote mutate RPC).
      const set = await fetchJson(
        survivor.httpPort,
        '/set-alarm?name=sys-failover-1&ms=3000'
      );
      assert.strictEqual(set.status, 200, JSON.stringify(set.body));
      assert.deepStrictEqual(await bucket.list('alarms/'), []);

      // Graceful drain (on Unix) or abrupt kill (on Windows) of the System DO leader.
      const stopSignal = process.platform === 'win32' ? 'SIGKILL' : 'SIGTERM';
      await nodes[sysLeaderIdx].stop({ signal: stopSignal, timeoutMs: 10_000 });

      // Survivor must take over the System DO at epoch >= 2 and fire the alarm.
      await until(
        async () => {
          const rec = await readSystemLeader();
          return rec !== null && rec.node === survivorKey && rec.epoch >= 2;
        },
        15_000,
        'survivor never took over the System DO after leader stop'
      );
      await until(
        async () => {
          const res = await fetchJson(
            survivor.httpPort,
            '/alarms?name=sys-failover-1'
          );
          return res.status === 200 && res.body.fired.length === 1;
        },
        15_000,
        'alarm never fired after System DO failover'
      );

      // Now test abrupt SIGKILL of the System DO leader: start a fresh peer,
      // arm a new alarm, SIGKILL the current System DO leader, and confirm the
      // survivor both fires the armed alarm and accepts a new setAlarm().
      const peer = new ClusterNode({
        binary: env.WORKERD_BINARY,
        config: env.WD_TEST_CONFIG,
        configName: 'config',
        localPath: dirs,
        disk: 'local',
        s3Port: bucket.port,
        nodeId: 'node2',
      });
      nodes.push(peer);
      await peer.start();

      // Wait until peer registers in the bucket.
      let peerKey;
      await until(
        async () => {
          for (const key of await bucket.nodes()) {
            if (key === survivorKey || key === initial.node) continue;
            const raw = await bucket.get(`nodes/${key}.json`);
            if (raw === null) continue;
            const rec = JSON.parse(raw);
            if (rec.address.endsWith(`:${peer.clusterPort}`)) {
              peerKey = key;
              return true;
            }
          }
          return false;
        },
        10_000,
        'node2 never registered'
      );

      // Arm `sys-crash-2` on `survivor` (the node we are about to SIGKILL) so
      // `peer` has never opened this DO and holds no local alarm for it.
      const armed2 = await fetchJson(
        survivor.httpPort,
        '/set-alarm?name=sys-crash-2&ms=4000'
      );
      assert.strictEqual(armed2.status, 200, JSON.stringify(armed2.body));
      const crash2LeaderPath = `${objectPrefix(armed2.body.id)}/leader.json`;

      // SIGKILL the current System DO leader (survivor).
      await survivor.stop({ signal: 'SIGKILL', timeoutMs: 2000 });

      // A setAlarm() on node2 during/after SIGKILL failover must retry until
      // node2 takes over the System DO and succeed cleanly.
      const armed3 = await fetchJson(
        peer.httpPort,
        '/set-alarm?name=sys-crash-3&ms=500',
        { timeoutMs: 20_000 }
      );
      assert.strictEqual(armed3.status, 200, JSON.stringify(armed3.body));

      const afterCrash = await readSystemLeader();
      assert.strictEqual(afterCrash.node, peerKey);
      assert(afterCrash.epoch >= 3, JSON.stringify(afterCrash));

      // Wait until the restored System DO wakes the cold `sys-crash-2` actor
      // on `peer` by itself (without `/alarms` opening it first).
      await until(
        async () => {
          const raw = await bucket.get(crash2LeaderPath);
          if (raw === null) return false;
          return JSON.parse(raw).node === peerKey;
        },
        20_000,
        'restored System DO never woke cold sys-crash-2 actor on node2'
      );

      for (const name of ['sys-crash-2', 'sys-crash-3']) {
        await until(
          async () => {
            const res = await fetchJson(peer.httpPort, `/alarms?name=${name}`);
            return (
              res.status === 200 &&
              res.body.fired.length === 1 &&
              res.body.fired[0] === 'node2'
            );
          },
          20_000,
          `${name} never fired on node2 after System DO SIGKILL`
        );
      }
      assert.deepStrictEqual(await bucket.list('alarms/'), []);
    });
  } finally {
    await rm(dirs, { recursive: true, force: true, maxRetries: 5 });
  }
});

test('cluster: re-entrant setAlarm inside alarm() succeeds and idle System DO does zero bucket ops', async () => {
  await withCluster(2, async ({ nodes, bucket }) => {
    // Re-entrant alarm chain: fires 3 times total (initial + 2 re-arms).
    const chain = await fetchJson(
      nodes[0].httpPort,
      '/set-alarm?name=reentrant&ms=200&rearmMs=200&rearmCount=2'
    );
    assert.strictEqual(chain.status, 200, JSON.stringify(chain.body));

    // A slow alarm handler on a live owner (longer than the divided wake retry
    // interval, within the healthy-owner lease grace) runs once cleanly.
    const slow = await fetchJson(
      nodes[1].httpPort,
      '/set-alarm?name=slow-healthy&ms=200&workMs=1500'
    );
    assert.strictEqual(slow.status, 200, JSON.stringify(slow.body));

    // Also verify deleteAlarm cancels an armed alarm before it fires.
    const cancelDelayMs = 3000;
    const cancelledDueAt = Date.now() + cancelDelayMs;
    const toDelete = await fetchJson(
      nodes[1].httpPort,
      `/set-alarm?name=cancelled&ms=${cancelDelayMs}`
    );
    assert.strictEqual(toDelete.status, 200, JSON.stringify(toDelete.body));
    const deleted = await fetchJson(
      nodes[0].httpPort,
      '/delete-alarm?name=cancelled'
    );
    assert.strictEqual(deleted.status, 200, JSON.stringify(deleted.body));

    let res;
    await until(
      async () => {
        res = await fetchJson(nodes[1].httpPort, '/alarms?name=reentrant');
        return res.status === 200 && res.body.fired.length === 3;
      },
      15_000,
      're-entrant alarm chain never completed 3 firings'
    );

    await until(
      async () => {
        const slowRes = await fetchJson(
          nodes[0].httpPort,
          '/alarms?name=slow-healthy'
        );
        return slowRes.status === 200 && slowRes.body.fired.length === 1;
      },
      15_000,
      'slow healthy-owner alarm never completed'
    );

    // Wait past the cancelled alarm's original due time and verify it never ran.
    const waitCancelled = cancelledDueAt + 500 - Date.now();
    if (waitCancelled > 0) {
      await sleep(waitCancelled);
    }
    const cancelledRes = await fetchJson(
      nodes[0].httpPort,
      '/alarms?name=cancelled'
    );
    assert.deepStrictEqual(cancelledRes.body.fired, []);
    assert.deepStrictEqual(await bucket.list('alarms/'), []);

    // Once idle, neither the System DO leader nor the follower should touch
    // `system/alarms/leader.json` or write new `system/alarms/log/` frames
    // across multiple membership listing rounds.
    const leaderReqs = await bucket.requests('system/alarms/leader.json');
    const logCount = (await bucket.list('system/alarms/log/')).length;
    const nodeLists = await bucket.requests('nodes/');
    await until(
      async () => (await bucket.requests('nodes/')) >= nodeLists + 4,
      15_000,
      'idle cluster never completed membership listing rounds'
    );
    assert.strictEqual(
      await bucket.requests('system/alarms/leader.json'),
      leaderReqs,
      'idle cluster should perform zero system/alarms/leader.json ops'
    );
    assert.strictEqual(
      (await bucket.list('system/alarms/log/')).length,
      logCount,
      'idle cluster should write zero system/alarms/log/ frames'
    );
  });
});

async function facetGet(port, name, path) {
  const r = await fetchJson(port, `/facet-get?name=${name}&path=${path}`);
  assert.strictEqual(r.status, 200, JSON.stringify(r.body));
  return r.body.count;
}

async function facetAdd(port, name, path) {
  const r = await fetchJson(port, `/facet-add?name=${name}&path=${path}`);
  assert.strictEqual(r.status, 200, JSON.stringify(r.body));
  return r.body.count;
}

test('cluster: a DO reopened where it was closed resumes its epoch', async () => {
  await withCluster(1, async ({ nodes, bucket }) => {
    const [node] = nodes;
    await fetchJson(node.httpPort, '/increment?name=dormant');
    const before = await fetchJson(node.httpPort, '/increment?name=dormant');
    assert.strictEqual(before.body.count, 2, JSON.stringify(before.body));
    const id = before.body.id;
    // Evicting it cleanly drops its container, as expiry does: the database
    // closes, and the bucket gets what it lacks.
    const evicted = await fetchJson(node.httpPort, '/evict?name=dormant');
    assert.strictEqual(evicted.status, 200, JSON.stringify(evicted.body));
    const after = await fetchJson(node.httpPort, '/increment?name=dormant');
    assert.strictEqual(after.body.count, 3, JSON.stringify(after.body));
    const prefix = objectPrefix(id);
    const record = JSON.parse(await bucket.get(`${prefix}/leader.json`));
    assert.strictEqual(record.epoch, 1, JSON.stringify(record));
    // No session 2, whose name is `zd`.
    assert.deepStrictEqual(await bucket.list(`${prefix}/snapshot/zd/`), []);
    assert.match(node.stderr, /epoch 1 resumes at \d+/);
  });
});

test('cluster: a broken DO or corrupt dormant file discards dormancy and recovers from the bucket', async () => {
  await withCluster(1, async ({ nodes: [node], bucket }) => {
    // 1. A broken DO (/break) must not enter dormancy: the next request
    //    advances to epoch 2 and restores cleanly from the bucket.
    await fetchJson(node.httpPort, '/increment?name=broken-discard');
    const beforeBreak = await fetchJson(
      node.httpPort,
      '/increment?name=broken-discard'
    );
    assert.strictEqual(
      beforeBreak.body.count,
      2,
      JSON.stringify(beforeBreak.body)
    );
    const brokenId = beforeBreak.body.id;
    const brk = await fetchJson(node.httpPort, '/break?name=broken-discard');
    assert.strictEqual(brk.status, 500, JSON.stringify(brk.body));

    const afterBreak = await fetchJson(
      node.httpPort,
      '/increment?name=broken-discard'
    );
    assert.strictEqual(afterBreak.status, 200, JSON.stringify(afterBreak.body));
    assert.strictEqual(afterBreak.body.count, 3);
    const brokenRecord = JSON.parse(
      await bucket.get(`${objectPrefix(brokenId)}/leader.json`)
    );
    assert.strictEqual(brokenRecord.epoch, 2, JSON.stringify(brokenRecord));

    // 2. A cleanly evicted dormant DO whose local .sqlite file becomes corrupt
    //    fails to open on wake, discards dormancy, and recovers cleanly from
    //    the bucket on the next request at epoch 2.
    await fetchJson(node.httpPort, '/increment?name=corrupt-dormant');
    const beforeCorrupt = await fetchJson(
      node.httpPort,
      '/increment?name=corrupt-dormant'
    );
    assert.strictEqual(
      beforeCorrupt.body.count,
      2,
      JSON.stringify(beforeCorrupt.body)
    );
    const corruptId = beforeCorrupt.body.id;
    const evicted = await fetchJson(
      node.httpPort,
      '/evict?name=corrupt-dormant'
    );
    assert.strictEqual(evicted.status, 200, JSON.stringify(evicted.body));
    await node.waitForStderr(
      new RegExp(`/${corruptId} epoch 1 dormant at \\d+`),
      5_000
    );

    const dbPath = join(
      node.localPath,
      'counter-test-namespace',
      `${corruptId}.sqlite`
    );
    await writeFile(dbPath, Buffer.alloc(8192, 0xba));
    const failedWake = await fetchJson(
      node.httpPort,
      '/increment?name=corrupt-dormant'
    );
    assert.strictEqual(failedWake.status, 500, JSON.stringify(failedWake.body));

    const recovered = await fetchJson(
      node.httpPort,
      '/increment?name=corrupt-dormant'
    );
    assert.strictEqual(recovered.status, 200, JSON.stringify(recovered.body));
    assert.strictEqual(recovered.body.count, 3);
    const corruptRecord = JSON.parse(
      await bucket.get(`${objectPrefix(corruptId)}/leader.json`)
    );
    assert.strictEqual(corruptRecord.epoch, 2, JSON.stringify(corruptRecord));

    // 3. A cleanly evicted dormant DO whose facet `.sqlite` file becomes
    //    corrupt fails to open the facet on wake, aborts and discards
    //    dormancy on the root, and recovers both root and facet from the
    //    bucket on the next request at epoch 2.
    const facetInit = await fetchJson(
      node.httpPort,
      '/increment?name=corrupt-facet'
    );
    assert.strictEqual(facetInit.status, 200, JSON.stringify(facetInit.body));
    const facetRootId = facetInit.body.id;
    assert.strictEqual(await facetAdd(node.httpPort, 'corrupt-facet', 'a'), 1);
    assert.strictEqual(await facetAdd(node.httpPort, 'corrupt-facet', 'a'), 2);
    const evictedFacet = await fetchJson(
      node.httpPort,
      '/evict?name=corrupt-facet'
    );
    assert.strictEqual(
      evictedFacet.status,
      200,
      JSON.stringify(evictedFacet.body)
    );
    await node.waitForStderr(
      new RegExp(`/${facetRootId} epoch 1 dormant at \\d+`),
      5_000
    );

    const facetDbPath = join(
      node.localPath,
      'counter-test-namespace',
      `${facetRootId}.1.sqlite`
    );
    await writeFile(facetDbPath, Buffer.alloc(8192, 0xba));
    const failedFacetWake = await fetchJson(
      node.httpPort,
      '/facet-add?name=corrupt-facet&path=a'
    );
    assert.strictEqual(
      failedFacetWake.status,
      500,
      JSON.stringify(failedFacetWake.body)
    );

    assert.strictEqual(await facetAdd(node.httpPort, 'corrupt-facet', 'a'), 3);
    const facetRecord = JSON.parse(
      await bucket.get(`${objectPrefix(facetRootId)}/leader.json`)
    );
    assert.strictEqual(facetRecord.epoch, 2, JSON.stringify(facetRecord));
  });
});

test('cluster: caught invalid facet name error does not abort the root DO', async () => {
  await withCluster(1, async ({ nodes: [node], bucket }) => {
    const before = await fetchJson(
      node.httpPort,
      '/nonce?name=facet-invalid-do'
    );
    assert.strictEqual(before.status, 200, JSON.stringify(before.body));
    const failed = await fetchJson(
      node.httpPort,
      '/facet-invalid?name=facet-invalid-do'
    );
    assert.strictEqual(failed.status, 200, JSON.stringify(failed.body));
    assert(
      typeof failed.body.error === 'string' && failed.body.error.length > 0,
      JSON.stringify(failed.body)
    );
    assert.strictEqual(failed.body.nonce, before.body.nonce);

    // Follow-up request must still hit the same root DO instance (not aborted
    // or discarded to a new epoch).
    const after = await fetchJson(
      node.httpPort,
      '/nonce?name=facet-invalid-do'
    );
    assert.strictEqual(after.status, 200, JSON.stringify(after.body));
    assert.strictEqual(after.body.nonce, before.body.nonce);
    const record = JSON.parse(
      await bucket.get(`${objectPrefix(before.body.id)}/leader.json`)
    );
    assert.strictEqual(record.epoch, 1, JSON.stringify(record));
  });
});

test('cluster: deleteAllDurableObjects persists resets to the bucket across reads and takeover', async () => {
  // Uses `workerd:unsafe`'s `deleteAllDurableObjects()`, which is single-threaded only.
  await withCluster(
    2,
    async ({ nodes, bucket }) => {
      const ids = {};
      for (const name of ['deleted-do', 'deleted-do-cold']) {
        await fetchJson(nodes[0].httpPort, `/increment?name=${name}`);
        const before = await fetchJson(
          nodes[0].httpPort,
          `/increment?name=${name}`
        );
        assert.strictEqual(before.body.count, 2, JSON.stringify(before.body));
        ids[name] = before.body.id;
        assert.strictEqual(await facetAdd(nodes[0].httpPort, name, 'a'), 1);
      }

      const coldLogPrefix = `${objectPrefix(ids['deleted-do-cold'])}/log/`;
      const coldLogsBefore = new Set(await bucket.list(coldLogPrefix));

      const deleted = await fetchJson(nodes[0].httpPort, '/delete-all');
      assert.strictEqual(deleted.status, 200, JSON.stringify(deleted.body));

      // Immediate read on the same node must see empty state, not stale bucket data:
      // `resolve` waits for this actor's pending reset flush to finish first.
      const afterSame = await fetchJson(
        nodes[0].httpPort,
        '/get?name=deleted-do'
      );
      assert.strictEqual(afterSame.status, 200, JSON.stringify(afterSame.body));
      assert.strictEqual(
        afterSame.body.count,
        0,
        JSON.stringify(afterSame.body)
      );

      // `deleted-do-cold` is never reopened on node 0; wait until its background
      // reset flush uploads a new batch to the bucket before killing node 0.
      await until(
        async () =>
          (await bucket.list(coldLogPrefix)).some(
            (key) => !coldLogsBefore.has(key)
          ),
        5000,
        'deleted-do-cold reset flush never reached the bucket'
      );

      // After node 0 exits and node 1 takes over from the bucket once node 0's
      // lease expires, deleted state (root and facet) must stay gone for both DOs.
      await nodes[0].stop({ signal: 'SIGKILL', timeoutMs: 5000 });
      for (const name of ['deleted-do', 'deleted-do-cold']) {
        let afterTakeover;
        await until(
          async () => {
            afterTakeover = await fetchJson(
              nodes[1].httpPort,
              `/get?name=${name}`,
              { timeoutMs: 10_000 }
            ).catch(() => ({ status: 0 }));
            return afterTakeover.status === 200;
          },
          20_000,
          `node 1 never took over ${name}`
        );
        assert.strictEqual(afterTakeover.body.nodeId, nodes[1].nodeId);
        assert.strictEqual(
          afterTakeover.body.count,
          0,
          JSON.stringify(afterTakeover.body)
        );
        assert.strictEqual(await facetAdd(nodes[1].httpPort, name, 'a'), 1);
      }
    },
    { configName: 'shortLease', extraArgs: () => ['--multithreaded=off'] }
  );
});

test('cluster: facet delete and clone survive abort and takeover when commit is interrupted', async () => {
  await withCluster(
    2,
    async ({ nodes, bucket }) => {
      // 1. Delete a facet while its commit PUT is held in flight, then abort
      //    the DO via /break before the commit reaches the bucket. Both an
      //    immediate read on the same node and a takeover on node 1 must see
      //    the facet stay deleted rather than resurrecting from the bucket.
      const delInit = await fetchJson(
        nodes[0].httpPort,
        '/identity?name=facet-abort-del'
      );
      assert.strictEqual(delInit.status, 200, JSON.stringify(delInit.body));
      assert.strictEqual(
        await facetAdd(nodes[0].httpPort, 'facet-abort-del', 'a'),
        1
      );
      assert.strictEqual(
        await facetAdd(nodes[0].httpPort, 'facet-abort-del', 'a'),
        2
      );
      assert.strictEqual(
        await facetAdd(nodes[0].httpPort, 'facet-abort-del', 'keep'),
        1
      );
      await bucket.setFaults([
        {
          method: 'PUT',
          prefix: `${objectPrefix(delInit.body.id)}/log/`,
          held: true,
          status: 500,
          times: 1,
        },
      ]);
      const del = fetchJson(
        nodes[0].httpPort,
        '/facet-delete?name=facet-abort-del&path=a'
      );
      try {
        await until(
          async () => (await bucket.faultHits())[0] === 1,
          5000,
          'facet-delete commit never reached the bucket'
        );
        const brkDel = await fetchJson(
          nodes[0].httpPort,
          '/break?name=facet-abort-del'
        );
        assert.strictEqual(brkDel.status, 500, JSON.stringify(brkDel.body));
      } finally {
        await bucket.openFaults();
        await bucket.setFaults([]);
      }
      assert.strictEqual((await del).status, 500);
      assert.strictEqual(
        await facetGet(nodes[0].httpPort, 'facet-abort-del', 'a'),
        0
      );
      assert.strictEqual(
        await facetGet(nodes[0].httpPort, 'facet-abort-del', 'keep'),
        1
      );

      // 2. Clone a facet when a transient bucket 500 breaks the commit and
      //    aborts the DO. The queued CloneLane record must be flushed before
      //    discarding dormancy so both an immediate read and takeover see it.
      const cloneInit = await fetchJson(
        nodes[0].httpPort,
        '/identity?name=facet-abort-clone'
      );
      assert.strictEqual(cloneInit.status, 200, JSON.stringify(cloneInit.body));
      assert.strictEqual(
        await facetAdd(nodes[0].httpPort, 'facet-abort-clone', 'src'),
        1
      );
      assert.strictEqual(
        await facetAdd(nodes[0].httpPort, 'facet-abort-clone', 'src'),
        2
      );
      await bucket.setFaults([
        {
          method: 'PUT',
          prefix: `${objectPrefix(cloneInit.body.id)}/log/`,
          status: 500,
          times: 1,
        },
      ]);
      const cloned = await fetchJson(
        nodes[0].httpPort,
        '/facet-clone?name=facet-abort-clone&src=src&dst=dst'
      );
      assert.strictEqual(cloned.status, 500, JSON.stringify(cloned.body));
      await bucket.setFaults([]);
      assert.strictEqual(
        await facetGet(nodes[0].httpPort, 'facet-abort-clone', 'dst'),
        2
      );
      assert.strictEqual(
        await facetGet(nodes[0].httpPort, 'facet-abort-clone', 'src'),
        2
      );

      // 3. Delete a facet on a DO whose commit fails with 500 and is never
      //    reopened on node 0 before failover: its pending DeleteLane record
      //    still flushes to the bucket and survives takeover by node 1.
      const coldInit = await fetchJson(
        nodes[0].httpPort,
        '/increment?name=facet-abort-cold'
      );
      assert.strictEqual(coldInit.status, 200, JSON.stringify(coldInit.body));
      assert.strictEqual(
        await facetAdd(nodes[0].httpPort, 'facet-abort-cold', 'gone'),
        1
      );
      assert.strictEqual(
        await facetAdd(nodes[0].httpPort, 'facet-abort-cold', 'gone'),
        2
      );
      const coldLogPrefix = `${objectPrefix(coldInit.body.id)}/log/`;
      const coldLogsBefore = new Set(await bucket.list(coldLogPrefix));
      await bucket.setFaults([
        {
          method: 'PUT',
          prefix: coldLogPrefix,
          status: 500,
          times: 1,
        },
      ]);
      const coldDel = await fetchJson(
        nodes[0].httpPort,
        '/facet-delete?name=facet-abort-cold&path=gone'
      );
      assert.strictEqual(coldDel.status, 500, JSON.stringify(coldDel.body));
      await until(
        async () =>
          (await bucket.list(coldLogPrefix)).some(
            (key) => !coldLogsBefore.has(key)
          ),
        5000,
        'facet-abort-cold flush never reached the bucket'
      );
      await bucket.setFaults([]);

      await nodes[0].stop({ signal: 'SIGKILL', timeoutMs: 5000 });
      for (const name of [
        'facet-abort-del',
        'facet-abort-clone',
        'facet-abort-cold',
      ]) {
        await until(
          async () => {
            const res = await fetchJson(
              nodes[1].httpPort,
              `/identity?name=${name}`,
              { timeoutMs: 10_000 }
            ).catch(() => ({ status: 0 }));
            return res.status === 200 && res.body.nodeId === nodes[1].nodeId;
          },
          20_000,
          `node 1 never took over ${name}`
        );
      }

      assert.strictEqual(
        await facetGet(nodes[1].httpPort, 'facet-abort-del', 'a'),
        0
      );
      assert.strictEqual(
        await facetGet(nodes[1].httpPort, 'facet-abort-del', 'keep'),
        1
      );
      assert.strictEqual(
        await facetGet(nodes[1].httpPort, 'facet-abort-clone', 'dst'),
        2
      );
      assert.strictEqual(
        await facetGet(nodes[1].httpPort, 'facet-abort-clone', 'src'),
        2
      );
      assert.strictEqual(
        await facetGet(nodes[1].httpPort, 'facet-abort-cold', 'gone'),
        0
      );
    },
    { configName: 'shortLease' }
  );
});

test('cluster: storing and loading a stub claims nothing', async () => {
  await withCluster(2, async ({ nodes, bucket }) => {
    // DO "holder" (on whichever node claims it) stores a stub to DO "lazy" and
    // reads it back. Serializing and deserializing the stub must not claim
    // "lazy": no leader record, and no storage for it.
    const stored = await fetchJson(
      nodes[1].httpPort,
      '/store-stub?name=holder&target=lazy'
    );
    assert.strictEqual(stored.status, 200, JSON.stringify(stored.body));
    assert.strictEqual(stored.body.hasStub, true);
    const holderId = stored.body.id;
    const targetId = stored.body.targetId;
    assert.notStrictEqual(holderId, targetId);
    assert.notStrictEqual(
      await bucket.leader(holderId),
      null,
      `the holder DO itself must be claimed`
    );
    assert.strictEqual(
      await bucket.leader(targetId),
      null,
      `storing/loading a stub must not claim its target`
    );
    for (const node of nodes) {
      let entries = [];
      try {
        entries = await readdir(join(node.localPath, 'counter-test-namespace'));
      } catch (_) {
        // No storage at all on this node.
      }
      assert(
        !entries.some((name) => name.startsWith(targetId)),
        `storing/loading a stub must not create actor storage; found: ${entries.join(', ')}`
      );
    }

    // Calling the loaded stub claims it.
    const called = await fetchJson(
      nodes[1].httpPort,
      '/call-stored-stub?name=holder'
    );
    assert.strictEqual(called.status, 200, JSON.stringify(called.body));
    assert.strictEqual(called.body.target.id, targetId);
    assert.strictEqual(called.body.target.count, 0);
    assert.notStrictEqual(
      await bucket.leader(targetId),
      null,
      `calling the stub must claim its target`
    );
  });
});

// Requests that would hang forever if a broken actor kept its leadership lock
// are bounded by this timeout so the failure is a clear error.
const HANG_TIMEOUT_MS = 5000;

test('cluster: a broken DO pinned by a stub does not keep its leadership lock', async () => {
  await withCluster(2, async ({ nodes, bucket, nodeKeys }) => {
    // Node 0 claims "pinned". DO "holder", served by node 1, then obtains a
    // stub to it, uses it, and keeps it for as long as "holder" lives. Through
    // node 0's bootstrap for that stub, node 0's container for "pinned" stays
    // referenced for the rest of the test.
    const first = await fetchJson(nodes[0].httpPort, '/increment?name=pinned');
    assert.strictEqual(first.status, 200, JSON.stringify(first.body));
    assert.strictEqual(first.body.count, 1);
    const leader = first.body.nodeId;
    const objectId = first.body.id;
    assert.strictEqual(await bucket.leader(objectId), nodeKeys.get(leader));

    const held = await fetchJson(
      nodes[1].httpPort,
      '/hold-stub?name=holder&target=pinned'
    );
    assert.strictEqual(held.status, 200, JSON.stringify(held.body));
    assert.strictEqual(held.body.target.nodeId, leader);

    // Break the DO. Its container leaves the leader's map but lives on, pinned
    // by the parked stub.
    const broken = await fetchJson(nodes[1].httpPort, '/break?name=pinned');
    assert.strictEqual(broken.status, 500, JSON.stringify(broken.body));

    // The lock must have been released along with the map entry. Otherwise a
    // request from the non-leader routes to the leader, which finds no container
    // and routes to itself, forever.
    const other = nodes.find((n) => n.nodeId !== leader);
    const after = await fetchJson(other.httpPort, '/increment?name=pinned', {
      timeoutMs: HANG_TIMEOUT_MS,
    });
    assert.strictEqual(after.status, 200, JSON.stringify(after.body));
    assert.strictEqual(after.body.count, 2, 'state must survive the break');
    assert.strictEqual(
      await bucket.leader(objectId),
      nodeKeys.get(after.body.nodeId),
      'the lock file must name the node that re-instantiated the DO'
    );
  });
});

test('cluster: a DO whose constructor fails releases its leadership lock', async () => {
  await withCluster(2, async ({ nodes, bucket, nodeKeys }) => {
    const first = await fetchJson(nodes[0].httpPort, '/increment?name=ctor');
    assert.strictEqual(first.status, 200, JSON.stringify(first.body));
    const objectId = first.body.id;

    // Arm the one-shot constructor failure and abort the running instance so
    // the next request has to construct a new one.
    const armed = await fetchJson(
      nodes[1].httpPort,
      '/arm-constructor-failure?name=ctor'
    );
    assert.strictEqual(armed.status, 500, JSON.stringify(armed.body));

    // Re-instantiate through a stub kept by DO "holder". The constructor
    // throws, which breaks the new instance; the kept stub pins its hollowed
    // container on whichever node claimed the DO.
    const held = await fetchJson(
      nodes[1].httpPort,
      '/hold-stub?name=holder&target=ctor',
      { timeoutMs: HANG_TIMEOUT_MS }
    );
    assert.strictEqual(held.status, 500, JSON.stringify(held.body));
    assert.match(held.body.error, /constructor failed on purpose/);

    // A fresh request from the other node must not hang. The failed constructor
    // committed the cleared flag before throwing, so this instantiation
    // succeeds and sees the earlier increment.
    const after = await fetchJson(nodes[0].httpPort, '/increment?name=ctor', {
      timeoutMs: HANG_TIMEOUT_MS,
    });
    assert.strictEqual(after.status, 200, JSON.stringify(after.body));
    assert.strictEqual(after.body.count, 2);
    assert.strictEqual(
      await bucket.leader(objectId),
      nodeKeys.get(after.body.nodeId),
      'the lock file must name the node that re-instantiated the DO'
    );
  });
});

test('cluster: aborting a DO with a request in flight lets it be re-instantiated immediately', async () => {
  await withCluster(2, async ({ nodes, bucket, nodeKeys }) => {
    const first = await fetchJson(
      nodes[0].httpPort,
      '/increment?name=inflight'
    );
    assert.strictEqual(first.status, 200, JSON.stringify(first.body));
    const leader = first.body.nodeId;
    const objectId = first.body.id;

    // Start a request the DO holds open, give it time to reach the DO, then
    // abort the DO underneath it. The in-flight request keeps a reference to
    // the old Worker::Actor until it unwinds, but the storage must be closed
    // and the lock released as soon as the actor breaks, not when that
    // reference goes away.
    const holding = fetchJson(nodes[0].httpPort, '/hold?name=inflight', {
      timeoutMs: HANG_TIMEOUT_MS,
    });
    await sleep(250);
    const broken = await fetchJson(nodes[0].httpPort, '/break?name=inflight');
    assert.strictEqual(broken.status, 500, JSON.stringify(broken.body));

    const other = nodes.find((n) => n.nodeId !== leader);
    const after = await fetchJson(other.httpPort, '/increment?name=inflight', {
      timeoutMs: HANG_TIMEOUT_MS,
    });
    assert.strictEqual(after.status, 200, JSON.stringify(after.body));
    assert.strictEqual(
      after.body.count,
      2,
      'the new instance must see the state committed before the abort'
    );
    assert.strictEqual(
      await bucket.leader(objectId),
      nodeKeys.get(after.body.nodeId),
      'the lock file must name the node that re-instantiated the DO'
    );

    const held = await holding;
    assert.strictEqual(held.status, 500, JSON.stringify(held.body));
  });
});

// Sets up the cross-node persistent-stub scenario of the test below: DO "root"
// is claimed by node 0, then DO "holder", served through node 1 (and therefore
// claimed by node 1), asks "root" to vend a persistent stub of the given kind
// and stores it. Returns root's node ID.
async function vendAcrossNodes(nodes, kind) {
  const first = await fetchJson(nodes[0].httpPort, '/increment?name=root');
  assert.strictEqual(first.status, 200, JSON.stringify(first.body));
  const rootLeader = first.body.nodeId;

  const vended = await fetchJson(
    nodes[1].httpPort,
    `/vend-stub?name=holder&kind=${kind}&target=root`,
    { timeoutMs: HANG_TIMEOUT_MS }
  );
  assert.strictEqual(vended.status, 200, JSON.stringify(vended.body));
  assert.strictEqual(vended.body.hasStub, true);
  assert.notStrictEqual(
    vended.body.nodeId,
    rootLeader,
    'the test requires root and holder to live on different nodes'
  );

  // Vending ran [restore]() live. Storing and loading the stub must not have
  // replayed it.
  const state = await fetchJson(nodes[1].httpPort, '/get?name=root');
  assert.strictEqual(state.status, 200, JSON.stringify(state.body));
  assert.strictEqual(state.body.restores, 1);

  return rootLeader;
}

// TODO(cluster): the token-carrying peer call (bucket-mvp's getChannelFromToken).
test(
  'cluster: a restored RpcTarget stub is redeemed on the root DO leader',
  { todo: true },
  async () => {
    await withCluster(2, async ({ nodes }) => {
      const rootLeader = await vendAcrossNodes(nodes, 'rpc');

      // The RpcTarget mutates root's own storage, so it must run in root's
      // context on root's leader.
      const used = await fetchJson(
        nodes[1].httpPort,
        '/use-stub?name=holder&kind=rpc&amount=10',
        { timeoutMs: HANG_TIMEOUT_MS }
      );
      assert.strictEqual(used.status, 200, JSON.stringify(used.body));
      assert.deepStrictEqual(used.body.result, {
        count: 11,
        nodeId: rootLeader,
      });

      const state = await fetchJson(nodes[0].httpPort, '/get?name=root');
      assert.strictEqual(state.body.count, 11);
      assert.strictEqual(state.body.restores, 2);
    });
  }
);

test('cluster: a stub resolved to a remote DO keeps failing after that DO breaks', async () => {
  await withCluster(2, async ({ nodes }) => {
    const first = await fetchJson(nodes[0].httpPort, '/increment?name=sticky');
    assert.strictEqual(first.status, 200, JSON.stringify(first.body));
    const leader = first.body.nodeId;

    // DO "holder" on node 1 obtains a stub to "sticky", uses it once (resolving
    // it to node 0's instance), and keeps it.
    const held = await fetchJson(
      nodes[1].httpPort,
      '/hold-stub?name=holder&target=sticky'
    );
    assert.strictEqual(held.status, 200, JSON.stringify(held.body));
    assert.strictEqual(held.body.target.nodeId, leader);
    assert.notStrictEqual(held.body.nodeId, leader);

    const broken = await fetchJson(nodes[1].httpPort, '/break?name=sticky');
    assert.strictEqual(broken.status, 500, JSON.stringify(broken.body));

    // The held stub points at the broken instance and must keep failing, even
    // after a fresh stub has re-instantiated the DO.
    const heldAfter = await fetchJson(
      nodes[1].httpPort,
      '/call-held-stub?name=holder&target=sticky',
      { timeoutMs: HANG_TIMEOUT_MS }
    );
    assert.strictEqual(heldAfter.status, 500, JSON.stringify(heldAfter.body));
    assert.match(heldAfter.body.error, /broken on purpose/);

    const fresh = await fetchJson(nodes[1].httpPort, '/increment?name=sticky', {
      timeoutMs: HANG_TIMEOUT_MS,
    });
    assert.strictEqual(fresh.status, 200, JSON.stringify(fresh.body));
    assert.strictEqual(fresh.body.count, 2);

    const heldAgain = await fetchJson(
      nodes[1].httpPort,
      '/call-held-stub?name=holder&target=sticky',
      { timeoutMs: HANG_TIMEOUT_MS }
    );
    assert.strictEqual(heldAgain.status, 500, JSON.stringify(heldAgain.body));
    assert.match(heldAgain.body.error, /broken on purpose/);
  });
});

// Node 0 claims each of `targets`, and DO "holder", served by node 1, holds a
// stub to each, resolved to node 0. Then node 0 drains, kept draining by a
// slow request that it routes to node 1 in the end, and is gone from the
// bucket's listing when this returns.
async function holdThenDrain(nodes, bucket, nodeKeys, targets) {
  for (const target of targets) {
    const first = await fetchJson(
      nodes[0].httpPort,
      `/increment?name=${target}`
    );
    assert.strictEqual(first.body.nodeId, nodes[0].nodeId);
    const held = await fetchJson(
      nodes[1].httpPort,
      `/hold-stub?name=holder&target=${target}`
    );
    assert.strictEqual(held.status, 200, JSON.stringify(held.body));
    assert.strictEqual(held.body.nodeId, nodes[1].nodeId);
    assert.strictEqual(held.body.target.nodeId, nodes[0].nodeId);
  }
  const holding = fetchJson(
    nodes[0].httpPort,
    '/increment?name=holder&delay=4000',
    { timeoutMs: 10_000 }
  ).catch(() => {});
  await sleep(250);
  const exit = nodes[0].stop({ signal: 'SIGTERM', timeoutMs: 10_000 });
  const deadline = Date.now() + 5000;
  while ((await bucket.nodes()).includes(nodeKeys.get(nodes[0].nodeId))) {
    assert(Date.now() < deadline, 'the draining node never left');
    await sleep(50);
  }
  return { holding, exit };
}

test(
  'cluster: a held stub follows its DO once the leader drains',
  SIGTERM_DRAINS,
  async () => {
    await withCluster(2, async ({ nodes, bucket, nodeKeys }) => {
      const { holding, exit } = await holdThenDrain(nodes, bucket, nodeKeys, [
        'follow',
        'follow-rpc',
      ]);

      // The drained leader sends the fetch on to the node that claims the DO
      // now, or answers that the DO moved, before anything ran, so that it is
      // sent there again.
      const fetched = await fetchJson(
        nodes[1].httpPort,
        '/call-held-stub?name=holder&target=follow&path=/increment',
        { timeoutMs: HANG_TIMEOUT_MS }
      );
      assert.strictEqual(fetched.status, 200, JSON.stringify(fetched.body));
      assert.strictEqual(fetched.body.target.nodeId, nodes[1].nodeId);
      assert.strictEqual(fetched.body.target.count, 2);

      // A JS RPC call is not sent again. One that reaches the drained leader
      // while the DO is handed off waits and is sent on; one that arrives once
      // it was released fails as retryable, and the stub's next call finds the
      // DO's new leader.
      const call = () =>
        fetchJson(
          nodes[1].httpPort,
          '/call-held-stub?name=holder&target=follow-rpc&rpc',
          { timeoutMs: HANG_TIMEOUT_MS }
        );
      let called = await call();
      if (called.status === 500) {
        assert.strictEqual(called.body.retryable, true);
        called = await call();
      }
      assert.strictEqual(called.status, 200, JSON.stringify(called.body));
      assert.strictEqual(called.body.target.nodeId, nodes[1].nodeId);

      await holding;
      assert.deepStrictEqual(await exit, { code: 0, signal: null });
    });
  }
);

test(
  'cluster: a request that reached a draining leader is not replayed',
  SIGTERM_DRAINS,
  async () => {
    await withCluster(2, async ({ nodes }) => {
      const first = await fetchJson(nodes[0].httpPort, '/increment?name=once');
      assert.strictEqual(first.body.nodeId, nodes[0].nodeId);
      const held = await fetchJson(
        nodes[1].httpPort,
        '/hold-stub?name=holder&target=once'
      );
      assert.strictEqual(held.body.nodeId, nodes[1].nodeId);
      assert.strictEqual(held.body.target.nodeId, nodes[0].nodeId);

      // The request waits in the DO on node 0 as node 0 drains. The handoff
      // lets it finish there, and the DO moves with its write; it does not run
      // again on the node that takes the DO over.
      const inFlight = fetchJson(
        nodes[1].httpPort,
        '/call-held-stub?name=holder&target=once&path=/hold-increment%3Fms%3D1500',
        { timeoutMs: 10_000 }
      );
      await sleep(500);
      const exit = await nodes[0].stop({
        signal: 'SIGTERM',
        timeoutMs: 10_000,
      });
      assert.deepStrictEqual(exit, { code: 0, signal: null });
      const response = await inFlight;
      assert.strictEqual(response.status, 200, JSON.stringify(response.body));
      assert.strictEqual(response.body.target.nodeId, nodes[0].nodeId);
      assert.strictEqual(response.body.target.count, 2);

      const state = await fetchJson(nodes[1].httpPort, '/get?name=once', {
        timeoutMs: HANG_TIMEOUT_MS,
      });
      assert.strictEqual(state.status, 200, JSON.stringify(state.body));
      assert.strictEqual(state.body.nodeId, nodes[1].nodeId);
      assert.strictEqual(state.body.count, 2);

      // The held stub lost its connection, not its DO: its next call finds
      // the DO's new leader.
      const next = await fetchJson(
        nodes[1].httpPort,
        '/call-held-stub?name=holder&target=once&path=/increment',
        { timeoutMs: 15_000 }
      );
      assert.strictEqual(next.status, 200, JSON.stringify(next.body));
      assert.strictEqual(next.body.target.nodeId, nodes[1].nodeId);
      assert.strictEqual(next.body.target.count, 3);
    });
  }
);

test(
  'cluster: a held stub follows its DO once the drained leader exited',
  SIGTERM_DRAINS,
  async () => {
    await withCluster(2, async ({ nodes }) => {
      const first = await fetchJson(nodes[0].httpPort, '/increment?name=gone');
      assert.strictEqual(first.body.nodeId, nodes[0].nodeId);
      const held = await fetchJson(
        nodes[1].httpPort,
        '/hold-stub?name=holder&target=gone'
      );
      assert.strictEqual(held.body.nodeId, nodes[1].nodeId);
      assert.strictEqual(held.body.target.nodeId, nodes[0].nodeId);
      const exit = await nodes[0].stop({
        signal: 'SIGTERM',
        timeoutMs: 10_000,
      });
      assert.deepStrictEqual(exit, { code: 0, signal: null });

      // The stub's session to node 0 is gone with it: the call is never sent
      // there, and resolves the DO again.
      const called = await fetchJson(
        nodes[1].httpPort,
        '/call-held-stub?name=holder&target=gone&path=/increment',
        { timeoutMs: 15_000 }
      );
      assert.strictEqual(called.status, 200, JSON.stringify(called.body));
      assert.strictEqual(called.body.target.nodeId, nodes[1].nodeId);
      assert.strictEqual(called.body.target.count, 2);
    });
  }
);

test(
  'cluster: calls a peer has on the way to a node that stops are sent again',
  SIGTERM_DRAINS,
  async () => {
    await withCluster(2, async ({ nodes, nodeKeys }) => {
      const first = await fetchJson(nodes[0].httpPort, '/increment?name=late');
      assert.strictEqual(first.body.nodeId, nodes[0].nodeId);
      assert.strictEqual(first.body.count, 1);
      const n = 256;
      const held = await fetchJson(
        nodes[1].httpPort,
        `/hold-stubs?name=holder&target=late&n=${n}`
      );
      assert.strictEqual(held.status, 200, JSON.stringify(held.body));
      assert.strictEqual(held.body.nodeId, nodes[1].nodeId);
      assert.deepStrictEqual(held.body.reached, Array(n).fill(nodes[0].nodeId));

      // A session node 0 holds nothing of: a peer's CONNECT that sends
      // nothing. As node 0 closes it, it still tells the peer why, and waits
      // for the peer to close its side.
      const idle = connect(nodes[0].clusterPort, '127.0.0.1');
      await new Promise((resolve) => idle.once('connect', resolve));
      const auth = clusterAuth(
        nodeKeys.get(nodes[0].nodeId),
        `127.0.0.1:${nodes[0].clusterPort}`
      );
      idle.write(
        `CONNECT cluster:1 HTTP/1.1\r\nhost: cluster:1\r\ncf-cluster-auth: ${auth}\r\n\r\n`
      );
      let told = '';
      let answered;
      const answer = new Promise((resolve) => (answered = resolve));
      const closed = new Promise((resolve) => {
        idle.on('data', (data) => {
          told += data.toString('latin1');
          if (told.includes('\r\n\r\n')) answered();
          if (told.includes('this instance stopped')) idle.end();
        });
        idle.on('end', () => idle.end());
        idle.on('close', resolve);
        idle.on('error', resolve);
      }).finally(() => answered());
      await answer;
      assert.match(told, /^HTTP\/1\.1 200 /);

      // From shortly before node 0's grace period ends until it has exited,
      // two lanes of increments, a call at a time in each, each on a stub that
      // reached node 0, so that each goes to node 0 whatever node 0 is doing.
      // Node 0 stops once no call is in flight there, and the next call lands
      // as it stops. Node 0 finishes the calls it started, and each it did not
      // is sent again, and finds the DO on node 1: each call applies once.
      let exited = false;
      const exit = nodes[0]
        .stop({ signal: 'SIGTERM', timeoutMs: 10_000 })
        .finally(() => (exited = true));
      await sleep(GRACE_MS - 250);
      const call = (i) =>
        fetchJson(
          nodes[1].httpPort,
          `/call-stub-n?name=holder&i=${i}&path=/increment`,
          { timeoutMs: HANG_TIMEOUT_MS }
        );
      const lanes = [[], []];
      let next = 0;
      const lane = async (calls) => {
        // Until it made two calls since node 0 exited.
        for (let since = 0; next < n && since < 2;) {
          if (exited) since++;
          calls.push(await call(next++));
        }
      };
      await Promise.all([lane(lanes[0]), sleep(5).then(() => lane(lanes[1]))]);
      assert(exited, `node 0 still ran after ${n} calls`);
      assert.deepStrictEqual(await exit, { code: 0, signal: null });
      await closed;
      assert(told.includes('this instance stopped'), JSON.stringify(told));

      const counts = [];
      for (const calls of lanes) {
        for (const { status, body } of calls) {
          assert.strictEqual(status, 200, JSON.stringify(body));
          counts.push(body.target.count);
        }
        const own = calls.map(({ body }) => body.target.count);
        assert.deepStrictEqual(
          own,
          [...own].sort((x, y) => x - y)
        );
      }
      const all = counts.length;
      assert.deepStrictEqual(
        [...counts].sort((x, y) => x - y),
        Array.from({ length: all }, (_, i) => i + 2)
      );
      const state = await fetchJson(nodes[1].httpPort, '/get?name=late', {
        timeoutMs: HANG_TIMEOUT_MS,
      });
      assert.strictEqual(state.body.count, all + 1);
    });
  }
);

// Load on the DOs `names`: for each, one `/increment` at a time, each sent to
// the next of the nodes `serving()` lists (indices into `nodes`), until
// `finish()`. It resolves to the counts each DO's responses carried, in order,
// and to the requests that failed.
//
// `finish.sent(i)` is how many requests node `i` was sent so far, and
// `finish.until(done)` resolves once `done(state)` holds, checked as each
// response arrives, within 10 s: `state.inFlight(i)` is how many of node `i`'s
// requests are in flight, and `state.answered(i)` is the highest number, in
// the order they were sent, of node `i`'s requests answered with status 200;
// one that failed does not count. A request goes to a node in the same turn as
// it is picked, so none goes to a node once `serving()` leaves it out.
function load(nodes, names, serving) {
  let finished = false;
  const controller = new AbortController();
  const counts = new Map(names.map((name) => [name, []]));
  const failures = [];
  const sent = nodes.map(() => 0);
  const inFlight = nodes.map(() => 0);
  const answered = nodes.map(() => 0);
  const waiters = new Set();
  const loops = names.map(async (name, i) => {
    for (let n = i; !finished; n++) {
      const up = serving();
      const index = up[n % up.length];
      const node = nodes[index];
      const number = ++sent[index];
      inFlight[index]++;
      let response;
      try {
        response = await fetchJson(node.httpPort, `/increment?name=${name}`, {
          timeoutMs: 20_000,
          signal: controller.signal,
        });
      } catch (e) {
        response = { status: 0, body: { error: String(e) } };
      }
      inFlight[index]--;
      if (response.status === 200) {
        answered[index] = Math.max(answered[index], number);
        counts.get(name).push(response.body.count);
      } else {
        failures.push({ name, node: node.nodeId, ...response });
      }
      for (const waiter of waiters) waiter();
    }
  });
  const state = {
    inFlight: (i) => inFlight[i],
    answered: (i) => answered[i],
  };
  const finish = async ({ abort = false } = {}) => {
    if (abort && !finished) controller.abort();
    finished = true;
    await Promise.all(loops);
    return { counts, failures };
  };
  finish.sent = (i) => sent[i];
  finish.until = (done) =>
    new Promise((resolve, reject) => {
      const timer = setTimeout(() => {
        waiters.delete(check);
        reject(new Error(`the load did not get to ${done}`));
      }, 10_000);
      const check = () => {
        if (!done(state)) return;
        clearTimeout(timer);
        waiters.delete(check);
        resolve();
      };
      waiters.add(check);
      check();
    });
  return finish;
}

// What a node's drain promises the requests of `load`: none fails, none is
// lost (each DO's count goes up by one per response, and the bucket's copy
// ends where the responses did), and none runs twice.
async function assertLoadServed({ counts, failures }, nodes, first = 0) {
  assert.deepStrictEqual(failures, []);
  for (const [name, seen] of counts) {
    assert(seen.length > 0, `no request for ${name} completed`);
    const expected = seen.map((_, i) => first + i + 1);
    assert.deepStrictEqual(seen, expected, `the counts of ${name}`);
    const state = await fetchJson(nodes[0].httpPort, `/get?name=${name}`, {
      timeoutMs: HANG_TIMEOUT_MS,
    });
    assert.strictEqual(state.body.count, seen.at(-1), `the count of ${name}`);
  }
}

test(
  'cluster: a node stopping under load hands its DOs to its peers',
  SIGTERM_DRAINS,
  async () => {
    await withCluster(
      3,
      async ({ nodes, bucket, nodeKeys }) => {
        // Node 0 leads every DO the load is on, and the peers send it their
        // requests for them.
        const names = Array.from({ length: 8 }, (_, i) => `loaded-${i}`);
        for (const name of names) {
          const first = await fetchJson(
            nodes[0].httpPort,
            `/increment?name=${name}`,
            { timeoutMs: HANG_TIMEOUT_MS }
          );
          assert.strictEqual(first.body.nodeId, nodes[0].nodeId);
        }
        await fetchJson(nodes[0].httpPort, '/get?name=slow', {
          timeoutMs: HANG_TIMEOUT_MS,
        });
        const finish = load(nodes, names, () => [1, 2]);
        let result;
        let slow;
        try {
          // A request still running on its DO when the handoff's time for
          // requests in flight runs out is cancelled, and not sent again.
          slow = fetchJson(
            nodes[1].httpPort,
            '/hold-increment?name=slow&ms=15000',
            { timeoutMs: 30_000 }
          );
          slow.catch(() => {});
          await until(
            async () => {
              const { body } = await fetchJson(
                nodes[0].httpPort,
                '/holding?name=slow',
                { timeoutMs: HANG_TIMEOUT_MS }
              );
              return body.nodeId === nodes[0].nodeId && body.holding === 1;
            },
            10_000,
            'the slow request never ran on node 0'
          );
          await finish.until(
            (state) => state.answered(1) > 0 && state.answered(2) > 0
          );

          const stoppedAt = process.hrtime.bigint();
          const exit = await nodes[0].stop({
            signal: 'SIGTERM',
            timeoutMs: 30_000,
          });
          assert.deepStrictEqual(exit, { code: 0, signal: null });
          // It leaves within the stop timeout of 4 s (plus headroom for TSan
          // and loaded runners). Its exit is not timed: the teardown after
          // the drain closes its databases, at the disk's pace.
          const left = await bucket.left(nodeKeys.get(nodes[0].nodeId));
          const leftMs = Number(left - stoppedAt) / 1e6;
          assert(left >= stoppedAt, 'it left before it was stopped');
          assert(leftMs < 5_500, `the drain took ${leftMs} ms`);
          const after1 = finish.sent(1);
          const after2 = finish.sent(2);
          await finish.until(
            (state) => state.answered(1) > after1 && state.answered(2) > after2
          );

          result = await finish();
        } finally {
          await finish({ abort: true });
        }
        await assertLoadServed(result, nodes.slice(1), 1);
        const gone = nodeKeys.get(nodes[0].nodeId);
        for (const name of names) {
          const { body } = await fetchJson(
            nodes[1].httpPort,
            `/get?name=${name}`,
            { timeoutMs: HANG_TIMEOUT_MS }
          );
          assert.notStrictEqual(await bucket.leader(body.id), gone);
        }
        const cut = await slow;
        assert.strictEqual(cut.status, 500, JSON.stringify(cut.body));
        const state = await fetchJson(nodes[1].httpPort, '/get?name=slow', {
          timeoutMs: HANG_TIMEOUT_MS,
        });
        assert.strictEqual(state.body.count, 0);
      },
      { configName: 'shortStop' }
    );
  }
);

test('cluster: a node opening many DOs at once keeps its lease', async () => {
  await withCluster(1, async ({ nodes: [node], bucket, nodeKeys }) => {
    const record = async () =>
      JSON.parse(await bucket.get(`nodes/${nodeKeys.get(node.nodeId)}.json`));
    // Opening this many at once keeps the node's event loop busy for seconds
    // in a slow build: its lease is renewed meanwhile.
    const names = Array.from({ length: 64 }, (_, i) => `many-${i}`);
    const responses = await Promise.all(
      names.map((name) =>
        fetchJson(node.httpPort, `/increment?name=${name}`, {
          timeoutMs: 20_000,
        }).catch((e) => ({ status: 0, body: { error: String(e) } }))
      )
    );
    for (const response of responses) {
      assert.strictEqual(response.status, 200, JSON.stringify(response));
    }
    // A renewal past the burst: the lease thread, which fences a node whose
    // loop stood still too long, has run a round since.
    const { write } = await record();
    await until(
      async () => (await record()).write > write,
      10 * RENEW_INTERVAL_MS,
      'the node renewed its lease no more after the burst'
    );
    assert.doesNotMatch(
      node.stderr,
      /leaving the cluster|renewing the cluster lease failed/
    );
    // And it still leads what it opened.
    const again = await fetchJson(node.httpPort, '/increment?name=many-0');
    assert.strictEqual(again.status, 200, JSON.stringify(again.body));
    assert.strictEqual(again.body.nodeId, node.nodeId);
  });
});

test(
  'cluster: requests to a DO of a stopping node wait for its handoff and follow it',
  SIGTERM_DRAINS,
  async (t) => {
    await withCluster(2, async ({ nodes }) => {
      const init = await fetchJson(nodes[0].httpPort, '/increment?name=waited');
      assert.strictEqual(init.body.nodeId, nodes[0].nodeId);
      // Node 1 learns the route and opens its peer session before the hold starts.
      const routed = await fetchJson(
        nodes[1].httpPort,
        '/increment?name=waited'
      );
      assert.strictEqual(routed.body.nodeId, nodes[0].nodeId);
      // Held some 3 s into the 10 s stop, before its handoff's time for
      // requests in flight runs out, 5 s in.
      const held = fetchJson(
        nodes[0].httpPort,
        '/hold-increment?name=waited&ms=3000',
        { timeoutMs: 20_000 }
      );
      await until(
        async () => {
          const { body } = await fetchJson(
            nodes[0].httpPort,
            '/holding?name=waited'
          );
          return body.holding === 1;
        },
        10_000,
        'the held request never ran on node 0'
      );
      const exit = nodes[0].stop({ signal: 'SIGTERM', timeoutMs: 20_000 });
      await waitForHandoff(nodes[0], 1);
      // One from a client of the stopping node, four through its peer: each
      // waits for the request in flight, longer than a retry would, and then
      // runs where the DO went. The stopping node sends its client's on there.
      // It answers the peer's moved, which the peer's stub sends again there,
      // but for those the stub does not send again, or not for as long as a
      // relay has until the node exits, 9 s in: one with a streamed body, one
      // with retries off, and one whose retry timeout ends some 2.5 s after
      // the wait, 6 s before the node exits. It sends those on too.
      const responses = await Promise.all(
        [
          [0, ''],
          [1, '&retryTimeoutMs=20000'],
          [1, '&stream&retryTimeoutMs=20000'],
          [1, '&maxRetries=0&retryTimeoutMs=20000'],
          [1, '&retryTimeoutMs=6000'],
        ].map(([i, query]) =>
          fetchJson(nodes[i].httpPort, `/increment?name=waited${query}`, {
            timeoutMs: 20_000,
          })
        )
      );
      const first = await held;
      assert.strictEqual(first.status, 200, JSON.stringify(first.body));
      assert.deepStrictEqual(
        [first.body.nodeId, first.body.count],
        [nodes[0].nodeId, 3]
      );
      for (const response of responses) {
        assert.strictEqual(response.status, 200, JSON.stringify(response.body));
        assert.strictEqual(response.body.nodeId, nodes[1].nodeId);
      }
      assert.deepStrictEqual(
        responses.map(({ body }) => body.count).sort((a, b) => a - b),
        [4, 5, 6, 7, 8]
      );
      const moved =
        nodes[0].stderr.match(new RegExp(MOVED_AFTER_HANDOFF, 'g'))?.length ??
        0;
      assert.ok(moved <= 1, nodes[0].stderr);
      if (moved === 0) {
        t.diagnostic(
          'the retried peer request reached node 0 after the handoff ended'
        );
      }
      assert.deepStrictEqual(await exit, { code: 0, signal: null });
    });
  }
);

test(
  "cluster: a peer's request a DO's late handoff releases is answered moved",
  SIGTERM_DRAINS,
  async (t) => {
    await withCluster(
      2,
      async ({ nodes }) => {
        await fetchJson(nodes[0].httpPort, '/increment?name=late');
        // Through the peer, and cancelled when the handoff's time for
        // requests in flight runs out, 2 s into the 4 s stop.
        const held = fetchJson(
          nodes[1].httpPort,
          '/hold-increment?name=late&ms=15000',
          { timeoutMs: 30_000 }
        );
        // Awaited last: a failure before then is the case's, not this one's.
        held.catch(() => {});
        await until(
          async () => {
            const { body } = await fetchJson(
              nodes[0].httpPort,
              '/holding?name=late'
            );
            return body.nodeId === nodes[0].nodeId && body.holding === 1;
          },
          10_000,
          'the held request never ran on node 0'
        );
        const stoppedAt = Date.now();
        const exit = nodes[0].stop({ signal: 'SIGTERM', timeoutMs: 30_000 });
        // Logged once node 0 marks its objects as being handed off: from then
        // on a request for one waits for its handoff.
        await waitForHandoff(nodes[0], 1);
        // Through the peer too: it waits for the handoff, which ends past that.
        // Sent on from there, it would still run when the stopping node's
        // connections deadline cuts it off; answered moved, the peer runs it
        // where the DO went.
        const sentAfter = Date.now() - stoppedAt;
        const peer = await fetchJson(
          nodes[1].httpPort,
          '/hold-increment?name=late&ms=2000',
          { timeoutMs: 30_000 }
        );
        // It went to node 0, waited there, and was answered moved, which node
        // 0 logs. One that reaches node 0 past the time for requests in
        // flight, 2 s into the stop, finds the DO handed off already and is
        // answered moved without waiting or logging, as when the machine
        // stalls; either way it runs on node 1, which the assertions below
        // check.
        if (!MOVED_AFTER_HANDOFF.test(nodes[0].stderr)) {
          t.diagnostic(
            `the peer's request, sent ${sentAfter} ms into the stop, did not ` +
              'wait on node 0 for its handoff'
          );
        }
        assert.strictEqual(peer.status, 200, JSON.stringify(peer.body));
        assert.deepStrictEqual(
          [peer.body.nodeId, peer.body.count],
          [nodes[1].nodeId, 2]
        );
        const cut = await held;
        assert.strictEqual(cut.status, 500, JSON.stringify(cut.body));
        assert.deepStrictEqual(await exit, { code: 0, signal: null });
      },
      { configName: 'shortStop' }
    );
  }
);

// Runs a 2-node cluster where `name` lives on node 0, node 1 has learned the
// route to it, an in-flight request holds `name` on node 0 for `holdMs`, node
// 1's log read during takeover is delayed by `delayMs`, and node 0 is draining.
// Calls `runPeer` once node 0 begins handing off, then checks that the held
// request finished on node 0, node 0 exited cleanly, and node 1 hit the delay.
async function withSlowTakeoverHandoff(
  { name, holdMs, delayMs, configName },
  runPeer
) {
  await withCluster(
    2,
    async ({ nodes, bucket }) => {
      const first = await fetchJson(
        nodes[0].httpPort,
        `/increment?name=${name}`
      );
      assert.strictEqual(first.body.nodeId, nodes[0].nodeId);
      // Node 1 learns the route to node 0.
      const routed = await fetchJson(
        nodes[1].httpPort,
        `/increment?name=${name}`
      );
      assert.strictEqual(routed.body.nodeId, nodes[0].nodeId);
      const held = fetchJson(
        nodes[0].httpPort,
        `/hold-increment?name=${name}&ms=${holdMs}`,
        { timeoutMs: 20_000 }
      );
      let heldAt;
      held.then(
        () => (heldAt = performance.now()),
        () => {}
      );
      await until(
        async () => {
          const { body } = await fetchJson(
            nodes[0].httpPort,
            `/holding?name=${name}`
          );
          return body.holding === 1;
        },
        10_000,
        'the held request never ran on node 0'
      );
      // Only node 1's reads are slow: node 0 may read the log too, to compact
      // it, and its handoff waits for that.
      await bucket.setFaults([
        {
          method: 'GET',
          via: 'node1',
          prefix: `${objectPrefix(first.body.id)}/`,
          except: '/leader.json',
          delayMs,
          times: 1,
        },
      ]);
      const exit = nodes[0].stop({ signal: 'SIGTERM', timeoutMs: 30_000 });
      await waitForHandoff(nodes[0], 1);
      await runPeer({ nodes, heldAt: () => heldAt });
      const done = await held;
      assert.strictEqual(done.status, 200, JSON.stringify(done.body));
      assert.deepStrictEqual(
        [done.body.nodeId, done.body.count],
        [nodes[0].nodeId, 3]
      );
      assert.deepStrictEqual(await exit, { code: 0, signal: null });
      assert.deepStrictEqual(
        await bucket.faultHits(),
        [1],
        'node 1 read nothing of the DO back'
      );
    },
    {
      ...(configName !== undefined ? { configName } : {}),
      nodeEnv: (i, _root, bucket) =>
        i === 1 ? { AWS_ENDPOINT_URL: bucket.endpointVia('node1') } : {},
    }
  );
}

test(
  "cluster: a peer's request that waited for a handoff follows the DO to a slow new owner",
  SIGTERM_DRAINS,
  async (t) => {
    // Node 1's 3 s log read takes longer than node 0 has from the DO's handoff
    // (1.5 s into the 4 s stop) to its exit (3.6 s in). Sent on to node 1 then,
    // a relayed request would still be in flight when node 0 exits, so node 0
    // answers it moved, and node 1's stub sends it again there.
    await withSlowTakeoverHandoff(
      {
        name: 'slow-takeover',
        holdMs: 1500,
        delayMs: 3000,
        configName: 'shortStop',
      },
      async ({ nodes }) => {
        const peer = await fetchJson(
          nodes[1].httpPort,
          '/increment?name=slow-takeover',
          { timeoutMs: 30_000 }
        );
        assert.strictEqual(peer.status, 200, JSON.stringify(peer.body));
        assert.deepStrictEqual(
          [peer.body.nodeId, peer.body.count],
          [nodes[1].nodeId, 4]
        );
        if (!MOVED_AFTER_HANDOFF.test(nodes[0].stderr)) {
          t.diagnostic('the request reached node 0 after the handoff ended');
        }
      }
    );
  }
);

test(
  "cluster: a peer's request that waited for a handoff is sent on when its caller retries too briefly",
  SIGTERM_DRAINS,
  async (t) => {
    // Node 1's 4 s log read starts 3 s into the 10 s stop (2 s before the
    // in-flight deadline, done 2 s before node 0 exits at 9 s). With a 6.5 s
    // retry timeout, the caller retries for ~3 s after waiting for the handoff,
    // which the takeover outlasts while node 0 still has 6 s left; so node 0
    // relays it instead of answering moved.
    await withSlowTakeoverHandoff(
      { name: 'brief-retry', holdMs: 3000, delayMs: 4000 },
      async ({ nodes, heldAt }) => {
        const sentAt = performance.now();
        const peer = await fetchJson(
          nodes[1].httpPort,
          '/increment?name=brief-retry&retryTimeoutMs=6500',
          { timeoutMs: 30_000 }
        );
        assert.strictEqual(peer.status, 200, JSON.stringify(peer.body));
        assert.deepStrictEqual(
          [peer.body.nodeId, peer.body.count],
          [nodes[1].nodeId, 4]
        );
        if (heldAt() !== undefined && heldAt() < sentAt) {
          t.diagnostic('the request was sent after the handoff ended');
        } else {
          assert.doesNotMatch(nodes[0].stderr, MOVED_AFTER_HANDOFF);
        }
      }
    );
  }
);

test(
  "cluster: a stopping node's DOs finish calls to themselves and across nodes",
  SIGTERM_DRAINS,
  async () => {
    await withCluster(2, async ({ nodes }) => {
      for (const [name, i] of [
        ['self', 0],
        ['cycle-a', 0],
        ['cycle-b', 1],
        ['early-a', 0],
        ['early-b', 1],
        ['gate', 1],
      ]) {
        const first = await fetchJson(
          nodes[i].httpPort,
          `/increment?name=${name}`,
          { timeoutMs: HANG_TIMEOUT_MS }
        );
        assert.strictEqual(first.body.nodeId, nodes[i].nodeId);
      }
      // Each call pauses at the gate DO on node 1 until node 0 has begun
      // handing off all three of its DOs, then comes back to a DO of node 0:
      // one from the DO itself, one from a DO on node 1 that the first called,
      // and one from a DO on node 1 that the first called before node 0
      // drained.
      let opened = false;
      const openGate = async () => {
        if (opened) return;
        const res = await fetchJson(nodes[1].httpPort, '/gate-open?name=gate', {
          timeoutMs: HANG_TIMEOUT_MS,
        });
        assert.strictEqual(res.status, 200, JSON.stringify(res.body));
        opened = true;
      };
      try {
        const calls = [
          'self&targets=self&wait=self&gate=gate',
          'cycle-a&targets=cycle-b,cycle-a&wait=cycle-a&gate=gate',
          'early-a&targets=early-b:wait,early-a&gate=gate',
        ].map((query) =>
          fetchJson(nodes[0].httpPort, `/chain?name=${query}`, {
            timeoutMs: 20_000,
          })
        );
        for (const call of calls) call.catch(() => {});
        await until(
          async () => {
            const { body } = await fetchJson(
              nodes[1].httpPort,
              '/gate-status?name=gate',
              { timeoutMs: HANG_TIMEOUT_MS }
            );
            return (
              body.nodeId === nodes[1].nodeId &&
              ['self', 'cycle-a', 'early-b'].every((tag) =>
                body.arrived.includes(tag)
              )
            );
          },
          10_000,
          'not every chain reached the gate'
        );
        const exit = nodes[0].stop({ signal: 'SIGTERM', timeoutMs: 20_000 });
        // Wait until node 0 (across all shards in --multithreaded mode) has
        // marked all three of its DOs as handing off before releasing the
        // chains.
        await waitForHandoff(nodes[0], 3);
        await openGate();
        // Each is answered from node 0. Were the call that comes back to a DO
        // of node 0 held for the DO's handoff, it would wait on the handoff as
        // the handoff waits on the request that made the call, until the
        // requests in flight are cancelled: that request would then fail, or
        // be sent again and be answered from node 1.
        for (const response of await Promise.all(calls)) {
          assert.strictEqual(
            response.status,
            200,
            JSON.stringify(response.body)
          );
          assert.strictEqual(response.body.nodeId, nodes[0].nodeId);
        }
        assert.deepStrictEqual(await exit, { code: 0, signal: null });
      } finally {
        await openGate().catch(() => {});
      }
      for (const [name, count] of [
        ['self', 3],
        ['cycle-a', 3],
        ['cycle-b', 2],
        ['early-a', 3],
        ['early-b', 2],
      ]) {
        const { body } = await fetchJson(
          nodes[1].httpPort,
          `/get?name=${name}`,
          { timeoutMs: HANG_TIMEOUT_MS }
        );
        assert.strictEqual(body.count, count, name);
      }
    });
  }
);

test(
  "cluster: other DOs' calls to a DO of a stopping node wait for its handoff",
  SIGTERM_DRAINS,
  async () => {
    await withCluster(2, async ({ nodes }) => {
      for (const [name, i] of [
        ['poked', 0],
        ['poker', 1],
      ]) {
        const first = await fetchJson(
          nodes[i].httpPort,
          `/increment?name=${name}`
        );
        assert.strictEqual(first.body.nodeId, nodes[i].nodeId);
      }
      const held = fetchJson(
        nodes[0].httpPort,
        '/hold-increment?name=poked&ms=2000',
        { timeoutMs: 20_000 }
      );
      await sleep(300);
      const exit = nodes[0].stop({ signal: 'SIGTERM', timeoutMs: 20_000 });
      await sleep(200);
      // A DO on node 1 keeps calling the DO, several calls at once, while its
      // handoff waits for the request in flight. No handoff's work made the
      // calls: each waits for the DO and runs where it went, rather than
      // keeping it busy on node 0.
      const poke = await fetchJson(
        nodes[1].httpPort,
        '/poke?name=poker&target=poked&ms=4000&parallel=4',
        { timeoutMs: 20_000 }
      );
      assert.strictEqual(poke.status, 200, JSON.stringify(poke.body));
      const { calls } = poke.body;
      assert(calls.length > 0, 'no call ran');
      for (const call of calls) {
        assert.strictEqual(call.status, 200, JSON.stringify(call));
        assert.strictEqual(call.nodeId, nodes[1].nodeId, JSON.stringify(call));
      }
      const first = await held;
      assert.strictEqual(first.status, 200, JSON.stringify(first.body));
      assert.deepStrictEqual(
        [first.body.nodeId, first.body.count],
        [nodes[0].nodeId, 2]
      );
      assert.deepStrictEqual(await exit, { code: 0, signal: null });
      const { body } = await fetchJson(nodes[1].httpPort, '/get?name=poked');
      assert.strictEqual(body.count, 2 + calls.length);
    });
  }
);

test(
  'cluster: a JS RPC call that waits for a handoff follows the DO',
  SIGTERM_DRAINS,
  async () => {
    await withCluster(2, async ({ nodes }) => {
      await fetchJson(nodes[0].httpPort, '/increment?name=rpc-waited');
      // Node 1 finds the DO on node 0 and keeps the route there.
      const before = await fetchJson(
        nodes[1].httpPort,
        '/rpc-identity?name=rpc-waited'
      );
      assert.strictEqual(before.body.nodeId, nodes[0].nodeId);
      const held = fetchJson(
        nodes[0].httpPort,
        '/hold-increment?name=rpc-waited&ms=1500',
        { timeoutMs: 20_000 }
      );
      await sleep(300);
      const exit = nodes[0].stop({ signal: 'SIGTERM', timeoutMs: 20_000 });
      await sleep(200);
      // The call waits on node 0 for the request in flight, and node 0 sends
      // it on to node 1, which does not route it back on its route from
      // before the handoff.
      const called = await fetchJson(
        nodes[1].httpPort,
        '/rpc-identity?name=rpc-waited',
        { timeoutMs: 20_000 }
      );
      assert.strictEqual(called.status, 200, JSON.stringify(called.body));
      assert.strictEqual(called.body.nodeId, nodes[1].nodeId);
      assert.strictEqual((await held).status, 200);
      assert.deepStrictEqual(await exit, { code: 0, signal: null });
    });
  }
);

test(
  "cluster: a draining node's own JS RPC call that waits for a handoff follows the DO",
  SIGTERM_DRAINS,
  async () => {
    await withCluster(2, async ({ nodes }) => {
      await fetchJson(nodes[0].httpPort, '/increment?name=rpc-own');
      // Node 1 finds the DO on node 0 and keeps the route there.
      const before = await fetchJson(
        nodes[1].httpPort,
        '/rpc-identity?name=rpc-own'
      );
      assert.strictEqual(before.body.nodeId, nodes[0].nodeId);
      const held = fetchJson(
        nodes[0].httpPort,
        '/hold-increment?name=rpc-own&ms=1500',
        { timeoutMs: 20_000 }
      );
      await sleep(300);
      const exit = nodes[0].stop({ signal: 'SIGTERM', timeoutMs: 20_000 });
      await sleep(200);
      // A call made on node 0 itself waits there for the request in flight,
      // then goes to node 1, which does not route it back on its route from
      // before the handoff.
      const called = await fetchJson(
        nodes[0].httpPort,
        '/rpc-identity?name=rpc-own',
        { timeoutMs: 20_000 }
      );
      assert.strictEqual(called.status, 200, JSON.stringify(called.body));
      assert.strictEqual(called.body.nodeId, nodes[1].nodeId);
      assert.strictEqual((await held).status, 200);
      assert.deepStrictEqual(await exit, { code: 0, signal: null });
    });
  }
);

test(
  'cluster: two nodes stopping at once under load hand their DOs to the third',
  SIGTERM_DRAINS,
  async () => {
    await withCluster(
      3,
      async ({ nodes, bucket, nodeKeys }) => {
        const names = Array.from({ length: 8 }, (_, i) => `paired-${i}`);
        for (const [i, name] of names.entries()) {
          const first = await fetchJson(
            nodes[i % 2].httpPort,
            `/increment?name=${name}`,
            { timeoutMs: HANG_TIMEOUT_MS }
          );
          assert.strictEqual(first.body.nodeId, nodes[i % 2].nodeId);
        }
        let serving = [0, 1, 2];
        const finish = load(nodes, names, () => serving);
        let result;
        try {
          const stopping = [0, 1];
          // The first SIGTERM starts the shutdown delay, which lasts until the
          // second: the nodes are not ready, and serve the requests they still
          // get.
          for (const i of stopping) {
            const joined = finish.sent(i);
            await finish.until((load) => load.answered(i) > joined);
            nodes[i].signal('SIGTERM');
          }
          for (const i of stopping) {
            assert.strictEqual(await untilNotReady(nodes[i].clusterPort), 503);
            const notReady = finish.sent(i);
            await finish.until((load) => load.answered(i) > notReady);
          }
          // As a load balancer would, the load moves off them, and once none of
          // its requests is in flight there, they drain at once.
          serving = [2];
          await finish.until((load) =>
            stopping.every((i) => load.inFlight(i) === 0)
          );
          const exits = stopping.map((i) =>
            nodes[i].stop({ signal: 'SIGTERM', timeoutMs: 20_000 })
          );
          for (const exit of exits) {
            assert.deepStrictEqual(await exit, { code: 0, signal: null });
          }
          result = await finish();
        } finally {
          await finish({ abort: true });
        }
        await assertLoadServed(result, nodes.slice(2), 1);
        const third = nodeKeys.get(nodes[2].nodeId);
        for (const name of names) {
          const { body } = await fetchJson(
            nodes[2].httpPort,
            `/get?name=${name}`,
            { timeoutMs: HANG_TIMEOUT_MS }
          );
          assert.strictEqual(await bucket.leader(body.id), third, name);
        }
      },
      { nodeEnv: () => ({ WORKERD_SHUTDOWN_DELAY_MS: '600000' }) }
    );
  }
);

test(
  'cluster: a draining node serves the requests sent to it for its DOs',
  SIGTERM_DRAINS,
  async () => {
    await withCluster(2, async ({ nodes, bucket, nodeKeys }) => {
      const names = Array.from({ length: 8 }, (_, i) => `direct-${i}`);
      for (const name of [...names, 'pinned']) {
        const first = await fetchJson(
          nodes[0].httpPort,
          `/increment?name=${name}`,
          { timeoutMs: HANG_TIMEOUT_MS }
        );
        assert.strictEqual(first.body.nodeId, nodes[0].nodeId);
      }
      // While this request, sent through the peer, runs on node 0, node 0's
      // handoff cannot end, and so node 0 accepts requests, past its grace
      // period, until the requests in flight are cancelled 5 s into the stop.
      const pinned = fetchJson(
        nodes[1].httpPort,
        '/hold-increment?name=pinned&ms=30000',
        { timeoutMs: 30_000 }
      );
      pinned.catch(() => {});
      await until(
        async () => {
          const { body } = await fetchJson(
            nodes[0].httpPort,
            '/holding?name=pinned',
            { timeoutMs: HANG_TIMEOUT_MS }
          );
          return body.nodeId === nodes[0].nodeId && body.holding === 1;
        },
        10_000,
        'the pinned request never ran on node 0'
      );
      const exit = nodes[0].stop({ signal: 'SIGTERM', timeoutMs: 20_000 });
      // Logged once node 0 (across all shards in --multithreaded mode) has
      // marked all of its DOs as handing off.
      await waitForHandoff(nodes[0], names.length + 1);
      // Two requests for each DO, one after the other, sent to node 0 as it
      // hands the DOs off: each is answered, and applies once.
      const answered = await Promise.all(
        names.map(async (name) => {
          const counts = [];
          for (let i = 0; i < 2; i++) {
            const response = await fetchJson(
              nodes[0].httpPort,
              `/increment?name=${name}`,
              { timeoutMs: 20_000 }
            );
            assert.strictEqual(
              response.status,
              200,
              JSON.stringify(response.body)
            );
            counts.push(response.body.count);
          }
          return counts;
        })
      );
      for (const counts of answered) assert.deepStrictEqual(counts, [2, 3]);
      const cut = await pinned;
      assert.strictEqual(cut.status, 500, JSON.stringify(cut.body));
      assert.deepStrictEqual(await exit, { code: 0, signal: null });
      const peer = nodeKeys.get(nodes[1].nodeId);
      for (const name of names) {
        const { body } = await fetchJson(
          nodes[1].httpPort,
          `/get?name=${name}`,
          { timeoutMs: HANG_TIMEOUT_MS }
        );
        assert.strictEqual(body.count, 3, name);
        assert.strictEqual(await bucket.leader(body.id), peer, name);
      }
    });
  }
);

test(
  'cluster: a stopping node hands off a DO it evicted before',
  SIGTERM_DRAINS,
  async () => {
    await withCluster(2, async ({ nodes }) => {
      const initial = await fetchJson(
        nodes[0].httpPort,
        '/increment?name=evicted'
      );
      assert.strictEqual(initial.status, 200, JSON.stringify(initial.body));
      // Evicting it cleanly drops its container into dormancy on node 0, which still leads it.
      const evicted = await fetchJson(nodes[0].httpPort, '/evict?name=evicted');
      assert.strictEqual(evicted.status, 200, JSON.stringify(evicted.body));
      await nodes[0].waitForStderr(
        new RegExp(`/${initial.body.id} epoch 1 dormant at \\d+`),
        5_000
      );
      const exit = nodes[0].stop({ signal: 'SIGTERM', timeoutMs: 20_000 });
      await nodes[0].waitForStderr(
        /cluster: stopping: handing off Durable Objects:/,
        10_000
      );
      // Node 0 still accepts requests, and sends this one where the DO goes.
      const response = await fetchJson(
        nodes[0].httpPort,
        '/increment?name=evicted',
        { timeoutMs: 20_000 }
      );
      assert.strictEqual(response.status, 200, JSON.stringify(response.body));
      assert.strictEqual(response.body.nodeId, nodes[1].nodeId);
      assert.strictEqual(response.body.count, 2);
      assert.deepStrictEqual(await exit, { code: 0, signal: null });
    });
  }
);

test(
  'cluster: a DO whose handoff outlasts its deadline moves once its stopping node left',
  SIGTERM_DRAINS,
  async () => {
    await withCluster(
      2,
      async ({ nodes, bucket, nodeKeys }) => {
        const first = await fetchJson(
          nodes[0].httpPort,
          '/increment?name=stuck'
        );
        assert.strictEqual(first.body.nodeId, nodes[0].nodeId);
        // Every write that would release the DO, its record naming no node,
        // is held until the test opens them, or the next test's `reset`
        // answers them. Node 1's claim is not.
        await bucket.setFaults([
          {
            method: 'PUT',
            prefix: `${objectPrefix(first.body.id)}/leader.json`,
            body: '"node":""',
            held: true,
          },
        ]);
        const stoppedAt = process.hrtime.bigint();
        const stopping = nodes[0].stop({
          signal: 'SIGTERM',
          timeoutMs: 20_000,
        });
        let exit;
        try {
          await until(
            async () => (await bucket.faultHits())[0] > 0,
            5000,
            'the release was never written'
          );
        } finally {
          // Node 0 is gone before the test goes on, or fails.
          exit = await stopping;
        }
        // It leaves within the stop timeout of 4 s (plus headroom for TSan and
        // loaded runners), and exits, its release still held. Its exit is not
        // timed: the teardown after the drain closes its databases, at the
        // disk's pace.
        assert.deepStrictEqual(exit, { code: 0, signal: null });
        const left = await bucket.left(nodeKeys.get(nodes[0].nodeId));
        const leftMs = Number(left - stoppedAt) / 1e6;
        assert(left >= stoppedAt, 'it left before it was stopped');
        assert(leftMs < 5_500, `the drain took ${leftMs} ms`);
        assert.strictEqual(
          await bucket.leader(first.body.id),
          nodeKeys.get(nodes[0].nodeId)
        );
        const after = await fetchJson(
          nodes[1].httpPort,
          '/increment?name=stuck',
          { timeoutMs: 20_000 }
        );
        assert.strictEqual(after.status, 200, JSON.stringify(after.body));
        assert.strictEqual(after.body.nodeId, nodes[1].nodeId);
        assert.strictEqual(after.body.count, 2);
        // Node 1 took the DO over from the record node 0 never released.
        assert.deepStrictEqual(await bucket.faultsDelayed(), [0]);
      },
      { configName: 'shortStop' }
    );
  }
);

test('cluster: a request a forwarding peer could not route is retried', async () => {
  await withCluster(2, async ({ nodes, bucket }) => {
    const first = await fetchJson(nodes[1].httpPort, '/increment?name=relay');
    assert.strictEqual(first.body.nodeId, nodes[1].nodeId);
    // Node 0 learns the route to node 1.
    const routed = await fetchJson(nodes[0].httpPort, '/increment?name=relay');
    assert.strictEqual(routed.body.nodeId, nodes[1].nodeId);
    // Node 1 drops its instance, so the next request there reads the DO's
    // leader record, which fails once.
    const broken = await fetchJson(nodes[1].httpPort, '/break?name=relay');
    assert.strictEqual(broken.status, 500, JSON.stringify(broken.body));
    await bucket.setFaults([
      {
        prefix: `${objectPrefix(first.body.id)}/leader.json`,
        method: 'GET',
        status: 500,
        times: 1,
      },
    ]);

    // Node 1 fails the request before it reaches the DO, so node 0 sends it
    // again.
    const response = await fetchJson(
      nodes[0].httpPort,
      '/increment?name=relay',
      { timeoutMs: HANG_TIMEOUT_MS }
    );
    assert.deepStrictEqual(await bucket.faultHits(), [1]);
    assert.strictEqual(response.status, 200, JSON.stringify(response.body));
    assert.strictEqual(response.body.nodeId, nodes[1].nodeId);
    assert.strictEqual(response.body.count, 3);
  });
});

test(
  'cluster: a rolling restart under load loses and replays no request',
  SIGTERM_DRAINS,
  async () => {
    await withCluster(
      3,
      async ({ nodes }) => {
        const names = Array.from({ length: 6 }, (_, i) => `rolled-${i}`);
        let serving = [0, 1, 2];
        const finish = load(nodes, names, () => serving);
        let result;
        try {
          for (const [i, node] of nodes.entries()) {
            // The load reaches it.
            const joined = finish.sent(i);
            await finish.until((load) => load.answered(i) > joined);
            const port = node.clusterPort;
            assert.strictEqual(await readiness(port), 200);
            // The first SIGTERM starts the shutdown delay, which lasts until
            // the second: the node is not ready, and serves the requests it
            // still gets.
            node.signal('SIGTERM');
            assert.strictEqual(await untilNotReady(port), 503);
            const notReady = finish.sent(i);
            await finish.until((load) => load.answered(i) > notReady);
            // As a load balancer would, the load moves off it, and once none
            // of its requests is in flight there, the node drains.
            serving = serving.filter((n) => n !== i);
            await finish.until((load) => load.inFlight(i) === 0);
            const exit = await node.stop({
              signal: 'SIGTERM',
              timeoutMs: 20_000,
            });
            assert.deepStrictEqual(exit, { code: 0, signal: null });
            await node.start();
            const deadline = Date.now() + 10_000;
            while ((await readiness(node.clusterPort)) !== 200) {
              assert(Date.now() < deadline, `${node.nodeId} never got ready`);
              await sleep(50);
            }
            // The load reaches it again before the next node stops, or the
            // load ends.
            serving = [...serving, i].sort();
            const rejoined = finish.sent(i);
            await finish.until((load) => load.answered(i) > rejoined);
          }
          result = await finish();
        } finally {
          await finish({ abort: true });
        }
        await assertLoadServed(result, nodes);
      },
      // Until the second SIGTERM.
      { nodeEnv: () => ({ WORKERD_SHUTDOWN_DELAY_MS: '600000' }) }
    );
  }
);

// The status of `GET /ready` on a cluster port, or undefined once nothing
// answers within a second.
async function readiness(port) {
  const signal = AbortSignal.timeout(1000);
  return (
    await fetch(`http://127.0.0.1:${port}/ready`, { signal }).catch(() => null)
  )?.status;
}

// The first status other than 200 that `GET /ready` on a cluster port
// answers, within `ms`. A probe that gets no answer within its second is sent
// again.
async function untilNotReady(port, ms = 5000) {
  const deadline = Date.now() + ms;
  for (;;) {
    const status = await readiness(port);
    if (status !== 200 && status !== undefined) return status;
    assert(
      Date.now() < deadline,
      `port ${port} answered no status but 200 in ${ms} ms`
    );
    await sleep(20);
  }
}

// The shutdown delay, in seconds, of the nodes in the tests below, which
// WORKERD_SHUTDOWN_DELAY_MS sets.
const SHUTDOWN_DELAY_S = 6;

test(
  'cluster: a node serves its DOs through its shutdown delay, then hands them off',
  SIGTERM_DRAINS,
  async () => {
    // Only the first node is sent SIGTERM; the peer is killed at the end.
    const nodeEnv = () => ({
      WORKERD_SHUTDOWN_DELAY_MS: `${SHUTDOWN_DELAY_S * 1000}`,
    });
    await withCluster(
      2,
      async ({ nodes: [stopping, peer], bucket, nodeKeys }) => {
        const key = nodeKeys.get(stopping.nodeId);
        const first = await fetchJson(
          stopping.httpPort,
          '/increment?name=delayed'
        );
        assert.strictEqual(first.body.nodeId, stopping.nodeId);
        assert.strictEqual(await readiness(stopping.clusterPort), 200);

        const stoppedAt = Date.now();
        const exit = stopping.stop({ signal: 'SIGTERM', timeoutMs: 30_000 });
        // Not ready from the signal on, so what routes by readiness stops
        // sending requests here.
        assert.strictEqual(await untilNotReady(stopping.clusterPort), 503);

        // Until the delay ends, the node serves what it still gets, and its
        // DO, which it still leads, runs here whichever node it is asked on.
        // The node stays a member of the cluster. The requests stop 2 s
        // before the delay does, so that none lands in the handoff; what
        // slow CI answers only after the delay may have met the handoff, so
        // only what is answered within it shows where the DO runs.
        const delayEnd = stoppedAt + SHUTDOWN_DELAY_S * 1000;
        let count = first.body.count;
        let served = 0;
        while (Date.now() < delayEnd - 2000) {
          for (const node of [stopping, peer]) {
            const response = await fetchJson(
              node.httpPort,
              '/increment?name=delayed',
              { timeoutMs: 10_000 }
            );
            assert.strictEqual(
              response.status,
              200,
              JSON.stringify(response.body)
            );
            assert.strictEqual(response.body.count, ++count);
            const leader = await bucket.leader(response.body.id);
            if (Date.now() < delayEnd) {
              assert.strictEqual(response.body.nodeId, stopping.nodeId);
              assert.strictEqual(leader, key);
              served++;
            }
          }
          const members = await bucket.nodes();
          if (Date.now() < delayEnd) assert(members.includes(key));
          await sleep(200);
        }
        assert(served > 0, 'no request was answered within the delay');
        assert.notStrictEqual(await readiness(stopping.clusterPort), 200);

        // Then it drains as it would at once without the delay: it hands
        // the DO off and leaves.
        assert.deepStrictEqual(await exit, { code: 0, signal: null });
        const stopMs = Date.now() - stoppedAt;
        assert(stopMs >= SHUTDOWN_DELAY_S * 1000, `stopped in ${stopMs} ms`);
        // It left before it exited: its record is expired. The peer's next
        // listing deletes it, which may come after the exit.
        const record = await bucket.get(`nodes/${key}.json`);
        assert(
          record === null || JSON.parse(record).expires_ms <= Date.now(),
          `the stopped node's record is live: ${record}`
        );
        const moved = await fetchJson(peer.httpPort, '/increment?name=delayed');
        assert.strictEqual(moved.status, 200, JSON.stringify(moved.body));
        assert.strictEqual(moved.body.nodeId, peer.nodeId);
        assert.strictEqual(moved.body.count, count + 1);
      },
      { nodeEnv }
    );
  }
);

test(
  'cluster: a second SIGTERM cuts the shutdown delay short',
  SIGTERM_DRAINS,
  async () => {
    const nodeEnv = () => ({ WORKERD_SHUTDOWN_DELAY_MS: '600000' });
    await withCluster(
      1,
      async ({ nodes: [node], bucket, nodeKeys }) => {
        await fetchJson(node.httpPort, '/increment?name=cut-short');
        node.signal('SIGTERM');
        assert.strictEqual(await untilNotReady(node.clusterPort), 503);
        // In the delay, not draining: the node is still a member well after
        // a drain would have handed its one DO off and left.
        await sleep(2000);
        assert((await bucket.nodes()).includes(nodeKeys.get(node.nodeId)));
        const response = await fetchJson(
          node.httpPort,
          '/increment?name=cut-short'
        );
        assert.strictEqual(response.status, 200, JSON.stringify(response.body));

        const stoppedAt = Date.now();
        const exit = await node.stop({ signal: 'SIGTERM', timeoutMs: 30_000 });
        assert.deepStrictEqual(exit, { code: 0, signal: null });
        const stopMs = Date.now() - stoppedAt;
        // Within the stop timeout of 10 s, with time to exit.
        assert(stopMs < 11_500, `stopped in ${stopMs} ms`);
      },
      { nodeEnv }
    );
  }
);

test(
  'serve: a SIGTERM while the server starts drains it without the shutdown delay',
  SIGTERM_DRAINS,
  async () => {
    // A worker whose evaluation keeps the server starting, synchronously,
    // for a second or two after it logs.
    const dir = await mkdtemp(join(tmpdir(), 'workerd-starting-'));
    try {
      await writeFile(
        join(dir, 'worker.js'),
        `console.log('evaluating');
let x = 0;
for (let j = 0; j < 3; j++) for (let i = 0; i < 1e8; i++) x = (x + i) | 0;
export default { fetch: () => new Response(String(x)) };
`
      );
      const config = join(dir, 'config.capnp');
      await writeFile(
        config,
        `using Workerd = import "/workerd/workerd.capnp";
const config :Workerd.Config = (
  services = [(name = "main", worker = (
    compatibilityDate = "2024-01-01",
    modules = [(name = "worker.js", esModule = embed "worker.js")],
  ))],
  sockets = [(name = "http", address = "127.0.0.1:0", http = (), service = "main")],
);
`
      );
      const child = spawn(env.WORKERD_BINARY, ['serve', config], {
        stdio: ['ignore', 'pipe', 'inherit'],
        env: { ...env, WORKERD_SHUTDOWN_DELAY_MS: '600000' },
      });
      const closed = new Promise((resolve) =>
        child.once('close', (code, signal) => resolve({ code, signal }))
      );
      const killTimer = setTimeout(() => child.kill('SIGKILL'), 60_000);
      try {
        // The signal handler is installed before the server starts.
        let stdout = '';
        await new Promise((resolve, reject) => {
          child.stdout.on('data', (chunk) => {
            stdout += chunk;
            if (stdout.includes('evaluating')) resolve();
          });
          closed.then(() => reject(new Error(`exited early: ${stdout}`)));
        });
        child.kill('SIGTERM');
        // The server was never ready, so it drains as soon as it is up,
        // rather than serve for the delay.
        assert.deepStrictEqual(await closed, { code: 0, signal: null });
      } finally {
        clearTimeout(killTimer);
        child.kill('SIGKILL');
      }
    } finally {
      await rm(dir, { recursive: true, force: true });
    }
  }
);

test('cluster: a freshly minted RpcTarget stub passed via props reaches its DO after it breaks', async () => {
  await withCluster(2, async ({ nodes }) => {
    const first = await fetchJson(nodes[0].httpPort, '/increment?name=root');
    assert.strictEqual(first.status, 200, JSON.stringify(first.body));
    const originalLeader = first.body.nodeId;

    // Root mints an RpcTarget stub and hands it to a Consumer entrypoint on the
    // same node via props. The Consumer holds the stub's channel only -- the
    // very channel object ctx.restore() created, not a decoded token -- and
    // waits for the go signal before using it.
    const vended = await fetchJson(
      nodes[0].httpPort,
      '/vend-to-consumer?name=root'
    );
    assert.strictEqual(vended.status, 200, JSON.stringify(vended.body));

    // Break root, then re-instantiate it through the other node. A broken DO
    // keeps its leader, which re-instantiates it.
    const broken = await fetchJson(nodes[1].httpPort, '/break?name=root');
    assert.strictEqual(broken.status, 500, JSON.stringify(broken.body));
    const moved = await fetchJson(nodes[1].httpPort, '/increment?name=root', {
      timeoutMs: HANG_TIMEOUT_MS,
    });
    assert.strictEqual(moved.status, 200, JSON.stringify(moved.body));
    assert.strictEqual(moved.body.count, 2);
    assert.strictEqual(moved.body.nodeId, originalLeader);

    // Now let the Consumer use its stub: it reaches the re-instantiated DO.
    const go = await fetchJson(nodes[0].httpPort, '/set-go?name=sink');
    assert.strictEqual(go.status, 200, JSON.stringify(go.body));

    const deadline = Date.now() + HANG_TIMEOUT_MS;
    let recorded;
    while (recorded === undefined) {
      assert(Date.now() < deadline, 'Consumer never recorded a result');
      await sleep(50);
      const sink = await fetchJson(nodes[0].httpPort, '/get?name=sink');
      recorded = sink.body.recorded;
    }
    assert.deepStrictEqual(recorded, { count: 3, nodeId: moved.body.nodeId });

    const state = await fetchJson(nodes[1].httpPort, '/get?name=root');
    assert.strictEqual(state.body.restores, 2);
  });
});

// The config of a node that serves the deployments in its bucket, and its disk,
// on which a deployment's Durable Objects are stored (`workerd deploy --help`).
const DEPLOYMENT_NODE = { config: env.NODE_CONFIG, disk: 'do-storage' };

// The encoded message `workerd compile --config-only` writes for the config
// at `path`, constant `constName` if given.
async function compileConfig(path, constName) {
  const args = ['compile', '--config-only', path];
  if (constName !== undefined) args.push(constName);
  const child = spawn(env.WORKERD_BINARY, args, {
    stdio: ['ignore', 'pipe', 'inherit'],
  });
  const chunks = [];
  child.stdout.on('data', (chunk) => chunks.push(chunk));
  const code = await new Promise((resolve, reject) => {
    child.once('error', reject).once('close', resolve);
  });
  assert.strictEqual(code, 0, `compiling ${path} failed`);
  return Buffer.concat(chunks);
}

// Publishes `deployments`, encoded Configs by deployment name, the way any
// tool may, by writing the bucket's layout (src/workerd/server/cluster/deploy.rs):
// each version's objects, then the catalog, created conditionally.
async function deploy(bucket, deployments) {
  const catalog = { format: 1, revision: 1, deployments: {} };
  for (const [name, config] of Object.entries(deployments)) {
    const version = createHash('sha256').update(config).digest('hex');
    const prefix = `deploy/${name}/${version}`;
    await bucket.put(`${prefix}/config.bin`, config);
    const manifest = { format: 1, name, version, requires: [] };
    await bucket.put(`${prefix}/manifest.json`, JSON.stringify(manifest));
    catalog.deployments[name] = { version };
  }
  await bucket.put('deploy/catalog.json', JSON.stringify(catalog), {
    'if-none-match': '*',
  });
}

test('cluster: a fresh cluster serves the deployment in its bucket', async () => {
  const deployment = await compileConfig(env.DEPLOYMENT_CONFIG, 'deployment');
  await withCluster(
    2,
    async ({ nodes, bucket, nodeKeys }) => {
      // The deployment provides "main" and its Durable Object namespace because
      // the node configs define no workers.
      const counts = [];
      let id;
      for (let i = 0; i < 4; i++) {
        const node = nodes[i % nodes.length];
        const { status, body } = await fetchJson(
          node.httpPort,
          '/increment?name=deployed'
        );
        assert.strictEqual(status, 200, JSON.stringify(body));
        counts.push(body.count);
        id = body.id;
      }
      assert.deepStrictEqual(counts, [1, 2, 3, 4]);

      // The bucket stores the clustered object's leader record under the
      // deployment's namespace. The record names one of the nodes.
      const record = await bucket.get(
        `${objectPrefix(id, 'deployed-counter-namespace')}/leader.json`
      );
      assert.notStrictEqual(record, null);
      assert([...nodeKeys.values()].includes(JSON.parse(record).node), record);
    },
    {
      ...DEPLOYMENT_NODE,
      before: (bucket) => deploy(bucket, { app: deployment }),
    }
  );
});

test('cluster: a node serves beside deployments it cannot serve', async () => {
  const deployments = {
    app: await compileConfig(env.DEPLOYMENT_CONFIG, 'deployment'),
    // Its service is broken because its worker throws while loading.
    throws: await compileConfig(env.BROKEN_DEPLOYMENTS_CONFIG, 'throws'),
    // It is skipped because it defines "router", as the node does.
    clash: await compileConfig(env.BROKEN_DEPLOYMENTS_CONFIG, 'clash'),
    // It is skipped because it is a node config, with sockets and a cluster.
    extra: await compileConfig(env.NODE_CONFIG),
    // The node skips it because its manifest requires an unsupported feature.
    future: await compileConfig(env.BROKEN_DEPLOYMENTS_CONFIG, 'throws'),
    // The node skips it because its name is not a deployment name.
    '-dash': await compileConfig(env.BROKEN_DEPLOYMENTS_CONFIG, 'throws'),
    // Its service is broken, and so is its Durable Object namespace.
    'broken-do': await compileConfig(env.BROKEN_DEPLOYMENTS_CONFIG, 'brokenDo'),
    // It is skipped because it holds text that is not UTF-8.
    utf8: notUtf8(
      await compileConfig(env.BROKEN_DEPLOYMENTS_CONFIG, 'notUtf8')
    ),
    // It is skipped because its uniqueKey names a directory outside the disk.
    escape: await compileConfig(env.BROKEN_DEPLOYMENTS_CONFIG, 'escape'),
  };
  await withCluster(
    1,
    async ({ nodes: [node], bucket }) => {
      // The node's worker and the accepted deployment keep serving, without
      // the tails and the access binding that cannot run.
      let { status, body } = await fetchJson(node.httpPort, '/own');
      assert.strictEqual(status, 200, JSON.stringify(body));
      ({ status, body } = await fetchJson(
        node.httpPort,
        '/MAIN/increment?name=beside'
      ));
      assert.strictEqual(status, 200, JSON.stringify(body));
      assert.strictEqual(body.count, 1);

      // The broken service, the skipped-service reference, and the reference
      // to a service nothing defines fail requests.
      for (const binding of ['THROWS', 'SKIPPED', 'UNKNOWN']) {
        ({ status, body } = await fetchJson(node.httpPort, `/${binding}/`));
        assert.strictEqual(status, 500, binding);
        assert.match(
          body.error,
          /Service cannot handle requests because its config is invalid/,
          binding
        );
      }

      // A request to the broken namespace's object fails before the node
      // claims the object, so the bucket has no leader record for it.
      ({ status, body } = await fetchJson(node.httpPort, '/BROKEN_DO/x'));
      assert.strictEqual(status, 500, JSON.stringify(body));
      assert.match(
        body.error,
        /Service cannot handle requests because its config is invalid/
      );
      assert.deepStrictEqual(
        await bucket.list(objectPrefix(body.id, 'broken-do-namespace')),
        []
      );

      // The log names each served, skipped, or broken deployment.
      const log = node.stderr;
      assert.match(log, /cluster: serving deployment "app" at version /);
      assert.match(
        log,
        /cluster: skipping a deployment at version \w+: deployment "clash" .*"router"/
      );
      assert.match(
        log,
        /cluster: skipping a deployment at version \w+: deployment "extra" sets `sockets`, `cluster`\. A deployment may contain only `services`/
      );
      assert.match(
        log,
        /cluster: skipping a deployment at version \w+: deploy\/future\/\w+\/manifest\.json requires features this workerd does not support: teleportation/
      );
      assert.match(
        log,
        /cluster: skipping a deployment at version \w+: "-dash" is not a valid deployment name\./
      );
      assert.match(
        log,
        /cluster: skipping a deployment at version \w+: deployment "utf8" has text that is not valid UTF-8 at Config\.services\[0\]\.worker\.modules\[0\]\.esModule\./
      );
      assert.match(
        log,
        /cluster: skipping a deployment at version \w+: service "escapes" in deployment "escape" has Durable Object namespace uniqueKey "\.\.\/\.\.\/cluster-test-escape"\./
      );
      assert.match(
        log,
        /deployment "broken-do": service "broken-do" cannot handle requests because of the errors above\./
      );
      assert.match(
        log,
        /cluster: Worker "router"'s binding "UNKNOWN" refers to a service "nowhere", but no such service is defined\. Neither the instance's config nor a deployment that was read defines "nowhere"\. It may belong to a deployment that could not be read: "-dash", "future"\./
      );
      assert.match(
        log,
        /deployment "app": Worker "router"'s accessBindingService refers to service "main" with a named entrypoint "Nope", but "main" has no such named entrypoint\. "main" is defined by this deployment\./
      );
      assert.match(
        log,
        /deployment "clash": .*"clashing" is defined by this deployment, which was skipped\./
      );
      assert.match(log, /deployment "throws": .*this deployment fails to load/);
      assert.match(
        log,
        /deployment "throws": service "throws" cannot handle requests because of the errors above\./
      );
    },
    {
      config: env.BROKEN_NODE_CONFIG,
      disk: DEPLOYMENT_NODE.disk,
      before: async (bucket) => {
        await deploy(bucket, deployments);
        // Rewrite "future"'s manifest to require a feature.
        const version = createHash('sha256')
          .update(deployments.future)
          .digest('hex');
        const manifest = {
          format: 1,
          name: 'future',
          version,
          requires: ['teleportation'],
        };
        await bucket.put(
          `deploy/future/${version}/manifest.json`,
          JSON.stringify(manifest)
        );
      },
    }
  );
});

// `config` with the first byte of its text "PLACEHOLDER" replaced by one that
// is not valid UTF-8.
function notUtf8(config) {
  const patched = Buffer.from(config);
  const at = patched.indexOf('PLACEHOLDER');
  assert.notStrictEqual(at, -1);
  patched[at] = 0xff;
  return patched;
}

test("cluster: the command line's overrides are for the node's own services", async () => {
  const external = await compileConfig(
    env.BROKEN_DEPLOYMENTS_CONFIG,
    'external'
  );
  await withCluster(
    0,
    async ({ bucket }) => {
      // A deployment defines "ext", but an override names only a service of
      // the node's config, so this one matches nothing.
      const local = await mkdtemp(join(tmpdir(), 'workerd-cluster-'));
      const node = new ClusterNode({
        binary: env.WORKERD_BINARY,
        config: DEPLOYMENT_NODE.config,
        localPath: local,
        disk: DEPLOYMENT_NODE.disk,
        s3Port: bucket.port,
        nodeId: 'overrides',
        extraArgs: ['--external-addr=ext=127.0.0.1:1'],
      });
      await assert.rejects(node.start(), /exited before listening/);
      assert.match(
        node.stderr,
        /Config did not define any external service named "ext" to match the override provided on the command line\./
      );
      await rm(local, { recursive: true });
    },
    { before: (bucket) => deploy(bucket, { external }) }
  );
});

// Runs `workerd deploy --experimental` with `args` against `bucket`, named by
// flags, with the credentials the nodes' config gives in the environment.
// Answers the exit code and what it wrote.
async function workerdDeploy(bucket, args) {
  const child = spawn(
    env.WORKERD_BINARY,
    [
      'deploy',
      '--experimental',
      ...args,
      '--bucket=s3://wdtest/cluster',
      `--endpoint=http://127.0.0.1:${bucket.port}`,
      '--region=us-east-1',
    ],
    {
      stdio: ['ignore', 'pipe', 'pipe'],
      env: {
        ...env,
        AWS_ENDPOINT_URL: undefined,
        AWS_ACCESS_KEY_ID: 'wdtest',
        AWS_SECRET_ACCESS_KEY: 'wdtest-secret',
      },
    }
  );
  let stdout = '';
  let stderr = '';
  child.stdout.on('data', (chunk) => (stdout += chunk));
  child.stderr.on('data', (chunk) => {
    stderr += chunk;
    process.stderr.write(`[deploy] ${chunk}`);
  });
  const code = await new Promise((resolve, reject) => {
    child.once('error', reject).once('close', resolve);
  });
  return { code, stdout, stderr };
}

test("cluster: `workerd deploy` publishes a Cap'n Proto config, and refuses one that conflicts", async () => {
  const args = [env.DEPLOYMENT_CONFIG, 'deployment'];
  await withCluster(
    1,
    async ({ nodes, bucket }) => {
      const { status, body } = await fetchJson(
        nodes[0].httpPort,
        '/increment?name=deployed'
      );
      assert.strictEqual(status, 200, JSON.stringify(body));
      assert.strictEqual(body.count, 1);

      // Publishing the current version again changes nothing.
      const again = await workerdDeploy(bucket, [...args, '--name=app']);
      assert.strictEqual(again.code, 0, again.stderr);
      assert.match(
        again.stdout,
        /catalog revision 1 selects deployment "app" version [0-9a-f]{64}\b/
      );

      // Under another name its service and Durable Object namespace are
      // defined twice: refused before anything is uploaded.
      const other = await workerdDeploy(bucket, [...args, '--name=other']);
      assert.strictEqual(other.code, 1, other.stderr);
      assert.match(
        other.stderr,
        /deployment "other" defines service "main"\. The same service is already defined by deployment "app"/
      );
      assert.strictEqual(
        JSON.parse(await bucket.get('deploy/catalog.json')).revision,
        1
      );
      assert.deepStrictEqual(await bucket.list('deploy/other/'), []);
    },
    {
      ...DEPLOYMENT_NODE,
      // Published before any node runs: the node starts on it.
      before: async (bucket) => {
        const deployed = await workerdDeploy(bucket, [...args, '--name=app']);
        assert.strictEqual(deployed.code, 0, deployed.stderr);
        assert.match(
          deployed.stdout,
          /catalog revision 1 selects deployment "app" version [0-9a-f]{64}\b/
        );
      },
    }
  );
});

test('cluster: `workerd deploy` refuses a deployment that holds more than services', async () => {
  const v1 = await compileConfig(env.DEPLOYMENT_CONFIG, 'deployment');
  await withCluster(
    1,
    async ({ bucket }) => {
      const deployed = await workerdDeploy(bucket, [
        env.NODE_CONFIG,
        '--name=app',
      ]);
      assert.strictEqual(deployed.code, 1, deployed.stderr);
      assert.match(deployed.stderr, /A deployment may contain only `services`/);
      assert.strictEqual(
        JSON.parse(await bucket.get('deploy/catalog.json')).revision,
        1
      );
    },
    {
      ...DEPLOYMENT_NODE,
      before: (bucket) => deploy(bucket, { app: v1 }),
    }
  );
});

// A wrangler project's worker: a Counter Durable Object that `/increment`
// reaches, `/count` reads, and each queue message increments; `/version`, its
// VERSION var; `/kv`, the length of a KV value that PUT sets; `/send`, a send
// to its queue.
const WRANGLER_WORKER = `
export class Counter {
  constructor(state) {
    this.state = state;
  }
  async fetch(request) {
    let count = (await this.state.storage.get('count')) ?? 0;
    if (new URL(request.url).pathname !== '/count') {
      await this.state.storage.put('count', ++count);
    }
    return Response.json({ count, id: this.state.id.toString() });
  }
}
const counter = (env) => env.COUNTER.get(env.COUNTER.idFromName('wrangler'));
export default {
  async fetch(request, env) {
    const path = new URL(request.url).pathname;
    if (path === '/version') {
      return Response.json({ version: env.VERSION });
    }
    if (path === '/kv' && request.method === 'PUT') {
      await env.KV.put('big', await request.text());
    }
    if (path === '/kv') {
      return Response.json({ length: (await env.KV.get('big'))?.length });
    }
    if (path === '/send') {
      await env.QUEUE.send(1);
      return Response.json({});
    }
    return counter(env).fetch(request);
  },
  async queue(batch, env) {
    for (const message of batch.messages) {
      await counter(env).fetch('http://counter/increment');
      message.ack();
    }
  },
};
`;

// Writes a wrangler project of WRANGLER_WORKER to `dir`, a no_bundle one with
// the Counter class and `fields`.
async function writeWranglerProject(dir, fields) {
  await writeFile(join(dir, 'index.js'), WRANGLER_WORKER);
  await writeFile(
    join(dir, 'wrangler.jsonc'),
    JSON.stringify({
      main: 'index.js',
      compatibility_date: '2026-01-01',
      no_bundle: true,
      durable_objects: {
        bindings: [{ name: 'COUNTER', class_name: 'Counter' }],
      },
      migrations: [{ tag: 'v1', new_sqlite_classes: ['Counter'] }],
      ...fields,
    })
  );
}

test('cluster: `workerd deploy` publishes a wrangler project', async () => {
  const project = await mkdtemp(join(tmpdir(), 'workerd-wrangler-'));
  // Named "main", the service the nodes' socket serves.
  const configure = (version) =>
    writeWranglerProject(project, { name: 'main', vars: { VERSION: version } });
  try {
    await configure('1');
    await withCluster(
      2,
      async ({ nodes, bucket, nodeKeys }) => {
        // Translated as a deployment: no socket, and no disk of its own.
        assert.deepStrictEqual((await readdir(project)).sort(), [
          'index.js',
          'wrangler.jsonc',
        ]);
        const counts = [];
        let id;
        for (const node of nodes) {
          assert.strictEqual(
            (await fetchJson(node.httpPort, '/version')).body.version,
            '1'
          );
          const { status, body } = await fetchJson(node.httpPort, '/increment');
          assert.strictEqual(status, 200, JSON.stringify(body));
          counts.push(body.count);
          id = body.id;
        }
        assert.deepStrictEqual(counts, [1, 2]);
        // The object is clustered, under the storage key the deployment's name
        // gives its class.
        const record = await bucket.get(
          `${objectPrefix(id, 'main-Counter')}/leader.json`
        );
        assert.notStrictEqual(record, null);
        assert(
          [...nodeKeys.values()].includes(JSON.parse(record).node),
          record
        );
      },
      {
        ...DEPLOYMENT_NODE,
        // Published before any node runs: the nodes start on it.
        before: async (bucket) => {
          const deployed = await workerdDeploy(bucket, [project]);
          assert.strictEqual(deployed.code, 0, deployed.stderr);
          assert.match(
            deployed.stdout,
            /catalog revision 1 selects deployment "main" version [0-9a-f]{64}\b/
          );
        },
      }
    );
  } finally {
    await rm(project, { recursive: true, force: true });
  }
});

// A cluster on the fake Cloud Storage, whose state is in the config constant
// `gcs`.
const GCS = {
  configName: 'gcs',
  dialect: 'gcs',
};

// Polls `check` until it answers true, for at most `ms`.
async function until(check, ms, message) {
  const deadline = Date.now() + ms;
  while (Date.now() < deadline) {
    if (await check()) return;
    await sleep(200);
  }
  assert.fail(message);
}

test('cluster: a leader record write answered 503 after it landed counts as written', async () => {
  for (const options of [
    {},
    { ...GCS, nodeEnv: (_i, _root, bucket) => bucket.gcsEnv },
  ]) {
    await withCluster(
      1,
      async ({ nodes, bucket, nodeKeys }) => {
        const [node] = nodes;
        // A new object's first write is the leader record that opens epoch
        // 1. It lands, the bucket answers 503, and the client's retry fails
        // its precondition against it.
        await bucket.setFaults([
          { method: 'PUT', prefix: 'do/', status: 503, after: true, times: 1 },
        ]);
        const r = await fetchJson(node.httpPort, '/increment?name=landed');
        assert.strictEqual(r.status, 200, JSON.stringify(r.body));
        assert.strictEqual(r.body.count, 1);
        assert.deepStrictEqual(await bucket.faultHits(), [1]);
        const key = `${objectPrefix(r.body.id)}/leader.json`;
        assert.strictEqual(await bucket.rejected(key), 1);
        const record = JSON.parse(await bucket.get(key));
        assert.deepStrictEqual(record, {
          node: nodeKeys.get(node.nodeId),
          epoch: 1,
          from: 1,
        });
        assert.match(node.stderr, /epoch 1 opens new/);
      },
      options
    );
  }
});

test('cluster: a gs:// bucket holds the cluster, with tokens from the metadata server', async () => {
  await withCluster(
    2,
    async ({ nodes, bucket, nodeKeys }) => {
      // Each of a node's bucket clients (its deployments', its cluster's and
      // its lease thread's) takes a token of its own before the node listens.
      const startup = await bucket.gcs();
      const first = await fetchJson(nodes[0].httpPort, '/increment?name=gcs');
      assert.strictEqual(first.status, 200, JSON.stringify(first.body));
      assert.strictEqual(first.body.count, 1);
      const leader = first.body.nodeId;
      const record = await bucket.get(
        `${objectPrefix(first.body.id)}/leader.json`
      );
      assert.strictEqual(JSON.parse(record).node, nodeKeys.get(leader));
      const other = nodes.find((n) => n.nodeId !== leader);
      const second = await fetchJson(other.httpPort, '/increment?name=gcs');
      assert.strictEqual(second.status, 200, JSON.stringify(second.body));
      assert.strictEqual(second.body.count, 2);
      assert.strictEqual(second.body.nodeId, leader, 'forwarded to the leader');

      // Another writer rewrites a node's lease record as it was: the node's
      // next renewal fails its generation precondition, rereads the record,
      // finds its own, and renews over the new generation. The record goes
      // back byte for byte: its instance is a u64, which a JS number would
      // round, and a record of another instance fences the node.
      const key = `nodes/${nodeKeys.get(other.nodeId)}.json`;
      const text = await bucket.get(key);
      await bucket.put(key, text);
      const lease = JSON.parse(text);
      await until(
        async () =>
          (await bucket.rejected(key)) > 0 &&
          JSON.parse(await bucket.get(key)).expires_ms > lease.expires_ms,
        15_000,
        `${other.nodeId} did not renew over its rewritten lease record`
      );
      const third = await fetchJson(other.httpPort, '/increment?name=gcs');
      assert.strictEqual(third.status, 200, JSON.stringify(third.body));
      assert.strictEqual(third.body.count, 3);

      // KV keeps a large value in the bucket (`ClusterBucket`), through the
      // same client.
      const kv = (node, op, params) =>
        fetchJson(node.httpPort, `/kv/${op}?${new URLSearchParams(params)}`, {
          timeoutMs: 10_000,
        });
      const put = await kv(nodes[0], 'put', { key: 'big', size: '100000' });
      assert.strictEqual(put.status, 200, JSON.stringify(put.body));
      assert.strictEqual((await bucket.list('services/kv/')).length, 1);
      const big = await kv(nodes[1], 'get', { key: 'big' });
      assert.strictEqual(big.status, 200, JSON.stringify(big.body));
      assert.strictEqual(big.body.value.length, 100000);

      // R2 objects, ranges and multipart, in Cloud Storage's dialect.
      await r2Bucket({ nodes, bucket }, true);

      // A token taken after startup replaces one halfway through its
      // lifetime, before the bucket would refuse it.
      await until(
        async () => (await bucket.gcs()).metadata > startup.metadata,
        15_000,
        'no token was replaced'
      );
      const issued = await bucket.gcs();
      assert.strictEqual(issued.jwt, 0, JSON.stringify(issued));
      assert.strictEqual(issued.refused, 0, JSON.stringify(issued));
    },
    {
      ...GCS,
      before: (bucket) => bucket.gcs({ expiresIn: 8 }),
      nodeEnv: (_i, _root, bucket) => bucket.gcsEnv,
    }
  );
});

test('cluster: a gs:// bucket takes a service account key', async () => {
  const { privateKey, publicKey } = generateKeyPairSync('rsa', {
    modulusLength: 2048,
  });
  const email = 'workerd@test.iam.gserviceaccount.com';
  const dir = await mkdtemp(join(tmpdir(), 'workerd-cluster-key-'));
  const keyFile = join(dir, 'key.json');
  try {
    await withCluster(
      1,
      async ({ nodes, bucket }) => {
        const res = await fetchJson(nodes[0].httpPort, '/increment?name=key');
        assert.strictEqual(res.status, 200, JSON.stringify(res.body));
        const issued = await bucket.gcs();
        assert(issued.jwt >= 1, JSON.stringify(issued));
        assert.strictEqual(issued.metadata, 0, JSON.stringify(issued));
        assert.strictEqual(issued.refused, 0, JSON.stringify(issued));
      },
      {
        ...GCS,
        before: async (bucket) => {
          await bucket.gcs({ email, jwk: publicKey.export({ format: 'jwk' }) });
          const key = {
            type: 'service_account',
            client_email: email,
            private_key: privateKey.export({ type: 'pkcs8', format: 'pem' }),
            private_key_id: 'test',
            token_uri: `http://127.0.0.1:${bucket.port}/token`,
          };
          await writeFile(keyFile, JSON.stringify(key));
        },
        nodeEnv: (_i, _root, bucket) => ({
          ...bucket.gcsEnv,
          GCE_METADATA_HOST: undefined,
          GOOGLE_APPLICATION_CREDENTIALS: keyFile,
        }),
      }
    );
  } finally {
    await rm(dir, { recursive: true, force: true });
  }
});

test('cluster: a cron trigger runs once a minute, and survives its leader', async () => {
  await withCluster(3, async ({ nodes }) => {
    // Once each node's cron Worker has armed, moves each node's cron clock
    // alike; resolves to the last one's time, once each node's schedule is
    // re-armed and any run has finished.
    await Promise.all(
      nodes.map((n) => n.waitForStderr(/cron "cron" armed/, 40_000))
    );
    const clock = async (ms) => {
      let now;
      for (const n of nodes) {
        now = (await fetchJson(n.httpPort, `/cron-clock?advance=${ms}`)).body
          .now;
      }
      return now;
    };
    // Moves the clocks forward to `t`, unless they are past it already.
    const to = async (t) => clock(Math.max(0, t - (await clock(0))));
    // The node that runs minute `t`: a real minute may run first.
    const ran = (ns, t, ms) =>
      Promise.any(
        ns.map((n) =>
          n.waitForStderr(new RegExp(`TICK ${t}`), ms).then(() => n)
        )
      );

    const now = await clock(0);
    const at = now - (now % 60_000) + 60_000;
    await to(at - 1000);
    const leader = await ran(nodes, at, 10_000);

    // Killed 5 s before the next minute, which a survivor runs once the
    // System DO alarm index wakes it after the leader's lease runs out.
    await to(at + 55_000);
    await leader.stop({ signal: 'SIGKILL', timeoutMs: 2000 });
    const survivors = nodes.filter((n) => n !== leader);
    await ran(survivors, at + 60_000, 60_000);
    const seen = nodes
      .flatMap((n) => [...n.stderr.matchAll(/TICK (\d+)/g)])
      .map((m) => Number(m[1]))
      .filter((t) => t >= at);
    assert.deepStrictEqual(seen.sort(), [at, at + 60_000]);
  });
});

test('cluster: a cron occurrence does not run again on a leader whose clock lags', async () => {
  // How far the new leader's clock lags the old one's: it is still before the
  // occurrence once it has taken the schedule over, however slow that is.
  const LAG_MS = 45_000;
  await withCluster(2, async ({ nodes }) => {
    await Promise.all(
      nodes.map((n) => n.waitForStderr(/cron "cron" armed/, 40_000))
    );
    // Moves one node's cron clock by `ms`, once its schedule is re-armed: its
    // time, and when the schedule's alarm is planned for, on its leader's.
    const clock = async (n, ms) =>
      (await fetchJson(n.httpPort, `/cron-clock?advance=${ms}`)).body;
    const { now } = await clock(nodes[0], 0);
    let at = now - (now % 60_000) + 60_000;
    // Within 2 s of a real minute, its alarm is about to fire: let that
    // occurrence run, then use the next minute. Moving the clocks to the next
    // minute first would race it: a leader whose clock moves within a second
    // before the real minute keeps that alarm, and when it fires it plans
    // from the moved clock. If that is more than a second after the move,
    // the moved clock is past `at`, and `at` never runs.
    if (at - now < 2000) {
      await Promise.any(
        nodes.map((n) => n.waitForStderr(new RegExp(`TICK ${at}`), 10_000))
      );
      at += 60_000;
    }
    for (const n of nodes) {
      await clock(n, at - 1000 - (await clock(n, 0)).now);
    }
    const leader = await Promise.any(
      nodes.map((n) =>
        n.waitForStderr(new RegExp(`TICK ${at}`), 10_000).then(() => n)
      )
    );
    const survivor = nodes.find((n) => n !== leader);
    // The leader has stored its next alarm once an arm returns. The survivor's
    // clock then falls behind, as it takes the schedule over.
    assert.strictEqual((await clock(leader, 0)).at.main, at + 60_000);
    await clock(survivor, -LAG_MS);
    await leader.stop({ signal: 'SIGKILL', timeoutMs: 2000 });
    // Its arm fails until it has taken the schedule over, then plans on its
    // own clock.
    let armed;
    for (const deadline = Date.now() + 40_000; armed === undefined;) {
      try {
        armed = await clock(survivor, 0);
      } catch (e) {
        if (Date.now() > deadline) throw e;
        await sleep(250);
      }
    }
    assert(armed.now < at, `the survivor's clock is not behind: ${armed.now}`);
    // A schedule runs only what its alarm is planned for: the next minute, so
    // `at` does not run again.
    assert.strictEqual(armed.at.main, at + 60_000);
    const runs = [leader, survivor].flatMap(
      (n) => n.stderr.match(new RegExp(`TICK ${at}`, 'g')) ?? []
    );
    assert.strictEqual(runs.length, 1);
  });
});

test('cluster: nodes serving a wrangler project join a cluster with --cluster-addr', async () => {
  const project = await mkdtemp(join(tmpdir(), 'workerd-wrangler-'));
  try {
    await writeWranglerProject(project, {
      name: 'counter',
      kv_namespaces: [{ binding: 'KV' }],
      queues: {
        producers: [{ binding: 'QUEUE', queue: 'jobs' }],
        consumers: [{ queue: 'jobs', max_batch_size: 1 }],
      },
    });
    await withCluster(
      2,
      async ({ nodes, bucket, nodeKeys }) => {
        const counts = [];
        let id;
        for (const node of nodes) {
          const { status, body } = await fetchJson(node.httpPort, '/increment');
          assert.strictEqual(status, 200, JSON.stringify(body));
          counts.push(body.count);
          id = body.id;
        }
        // One object, so one node forwarded its request to the other.
        assert.deepStrictEqual(counts, [1, 2]);
        const record = await bucket.get(
          `${objectPrefix(id, 'counter-Counter')}/leader.json`
        );
        assert.notStrictEqual(record, null);
        const leader = nodes.find(
          (node) => nodeKeys.get(node.nodeId) === JSON.parse(record).node
        );
        assert(leader !== undefined, record);
        // The object is stored in `do/` where --data-dir points, and nothing
        // is stored in the project.
        assert(
          (await readdir(join(leader.localPath, 'do'))).includes(
            'counter-Counter'
          )
        );
        assert.deepStrictEqual((await readdir(project)).sort(), [
          'index.js',
          'wrangler.jsonc',
        ]);

        // Over 64 KiB, a KV value is a blob: a writes it to the bucket, and b
        // reads it from there once, then from its cache.
        const [a, b] = nodes.map((node) => node.httpPort);
        const big = 'x'.repeat(100_000);
        const put = await fetch(`http://127.0.0.1:${a}/kv`, {
          method: 'PUT',
          body: big,
        });
        assert.strictEqual(put.status, 200, await put.text());
        const blobs = await bucket.list('services/kv/');
        assert.strictEqual(blobs.length, 1, blobs.join());
        const served = await bucket.served(blobs[0]);
        for (let i = 0; i < 2; i++) {
          const { body } = await fetchJson(b, '/kv');
          assert.strictEqual(body.length, big.length);
        }
        assert.strictEqual(await bucket.served(blobs[0]), served + big.length);
        // Each node sends to a shard it leads (`CLUSTERED`); without it, both
        // pick the same one. Two sends each, as a node whose first pick
        // another leads moves on to its own.
        for (const port of [a, b, a, b]) {
          assert.strictEqual((await fetchJson(port, '/send')).status, 200);
        }
        await until(
          async () => (await fetchJson(a, '/count')).body.count === 6,
          20_000,
          'the consumer did not get every message'
        );
        const shards = (
          await bucket.list(objectPrefix('', 'QueueShard'))
        ).filter((key) => key.endsWith('/leader.json'));
        const leaders = await Promise.all(
          shards.map(async (key) => JSON.parse(await bucket.get(key)).node)
        );
        assert.strictEqual(new Set(leaders).size, 2, leaders.join());
      },
      {
        // The project directory, as the container image serves `/app`.
        config: project,
        configName: null,
        disk: null,
        extraArgs: () => ['--cluster-addr=127.0.0.1:0'],
        nodeEnv: async () => ({
          WORKERD_CLUSTER_KEY: 'test-cluster-shared-secret-of-32-bytes',
          WORKERD_CLUSTER_BUCKET: 's3://wdtest/cluster',
          AWS_ACCESS_KEY_ID: 'wdtest',
          AWS_SECRET_ACCESS_KEY: 'wdtest-secret',
        }),
      }
    );
  } finally {
    await rm(project, { recursive: true, force: true });
  }
});

test('cluster: --cluster-addr and --data-dir are refused where they cannot apply', async () => {
  const project = await mkdtemp(join(tmpdir(), 'workerd-wrangler-'));
  // Spawns `binary` with `args`, and resolves to its exit code and stderr. A
  // process still running after 30 s is killed, so its code is null.
  const run = async (binary, args, stdout, extraEnv = {}) => {
    const child = spawn(binary, args, {
      stdio: ['ignore', stdout, 'pipe'],
      env: { ...env, ...extraEnv },
      timeout: 30_000,
    });
    let stderr = '';
    child.stderr.on('data', (d) => (stderr += d));
    const code = await new Promise((resolve, reject) => {
      child.once('error', reject).once('exit', resolve);
    });
    return { code, stderr };
  };
  try {
    await writeWranglerProject(project, { name: 'counter' });
    const exe = process.platform === 'win32' ? '.exe' : '';
    const binary = join(project, `compiled-workerd${exe}`);
    const out = await open(binary, 'w', 0o755);
    try {
      const compile = await run(
        env.WORKERD_BINARY,
        ['compile', join(project, 'wrangler.jsonc')],
        out.fd
      );
      assert.strictEqual(compile.code, 0, compile.stderr);
    } finally {
      await out.close();
    }
    const { code, stderr } = await run(
      binary,
      [
        '--experimental',
        '--socket-addr=http=127.0.0.1:0',
        '--cluster-addr=127.0.0.1:0',
      ],
      'ignore',
      {
        ...sharedLibraryPath(env.WORKERD_BINARY),
        WORKERD_CLUSTER_KEY: 'test-cluster-shared-secret-of-32-bytes',
        WORKERD_CLUSTER_BUCKET: 's3://wdtest/cluster',
        AWS_ENDPOINT_URL: 'http://127.0.0.1:1',
      }
    );
    assert.notStrictEqual(code, 0);
    assert.match(
      stderr.replace(/\s+/g, ' '),
      /the config compiled into this executable has no cluster, so it cannot join one/
    );

    // A refusal ends the process with an error that says why.
    const refused = async (binary, args, message) => {
      const { code, stderr } = await run(binary, args, 'ignore', {
        ...sharedLibraryPath(env.WORKERD_BINARY),
      });
      assert(code !== 0 && code !== null, `${args.join(' ')}: ${code}`);
      assert.match(stderr.replace(/\s+/g, ' '), message);
    };
    const data = join(project, 'data');
    // The compiled binary's paths were fixed when it was compiled.
    await refused(
      binary,
      ['--experimental', `--data-dir=${data}`],
      /--data-dir: the config compiled into this executable fixed its directories/
    );
    // A Cap'n Proto config names its own directories.
    await refused(
      env.WORKERD_BINARY,
      ['serve', env.WD_TEST_CONFIG, 'config', `--data-dir=${data}`],
      /--data-dir requires a project/
    );
    // A config without the disk service `do-storage`, here the wrangler
    // config translated for a server that joins no cluster, cannot join one:
    // the cluster's deployments keep their Durable Objects on it.
    const configOnly = join(project, 'config.bin');
    await writeFile(
      configOnly,
      await compileConfig(join(project, 'wrangler.jsonc'))
    );
    await refused(
      env.WORKERD_BINARY,
      [
        'serve',
        '--experimental',
        '--binary',
        configOnly,
        '--socket-addr=http=127.0.0.1:0',
        '--cluster-addr=127.0.0.1:0',
      ],
      /--cluster-addr: the config has no writable disk service named `do-storage`/
    );
    // Joining a cluster needs --experimental, as a config's cluster does.
    await refused(
      env.WORKERD_BINARY,
      [
        'serve',
        join(project, 'wrangler.jsonc'),
        '--socket-addr=http=127.0.0.1:0',
        '--cluster-addr=127.0.0.1:0',
      ],
      /Cluster mode is experimental; it requires --experimental/
    );
  } finally {
    await rm(project, { recursive: true, force: true });
  }
});

await runShard();
