// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Capability bindings captured at module scope and used while handling a request. Libraries and
// user code commonly do this (`const db = drizzle(env.DB)`), so a Worker started from a startup
// snapshot must see the bindings its top level captured: the zygote compiles the real bindings
// into `env` and they transfer with it. A case Worker captures something at the top level and
// reports at request time whether it is the binding `env` holds and whether it works. Negative
// cases capture what cannot transfer, or have a binding of a kind that keeps the Worker out of
// the pipeline, and must start as plain Workers. A wrapped binding is whatever its wrapper module
// returns for its inner bindings: it transfers when that object does. The runner asserts the
// reports. Under the
// startup-snapshot autogate every service here goes through the zygote; without it they are plain
// Workers and the same assertions hold with snapshotUsed false.

import { ok, strictEqual } from 'node:assert';
import { connect } from 'cloudflare:sockets';
import { DurableObject, WorkerEntrypoint, env } from 'cloudflare:workers';
// Whether a Worker was started from a startup snapshot is asked at request time: at module scope
// the answer would be the zygote's and be baked into the snapshot.
import unsafe from 'workerd:unsafe';

const MODE = env.MODE;

// What the case's top level captures.
let captured;
switch (MODE) {
  case 'runner':
  case 'connect-mock':
    break;
  case 'rpc':
    captured = env.RPC;
    break;
  case 'durable-object': {
    // The namespace and an ID minted from it: neither needs an IoContext.
    const ns = env.NS;
    captured = { ns, id: ns.idFromName('a') };
    break;
  }
  case 'worker-loader':
    captured = env.LOADER;
    break;
  case 'rpc-property':
    // A method taken off a stub is a JsRpcProperty holding the stub, which has no transfer.
    captured = env.RPC.ping;
    break;
  case 'wrapped':
    // A wrapped binding workerd ships.
    captured = env.AI;
    break;
  case 'wrapped-subclass':
  case 'wrapped-subclass-nmr':
  case 'wrapped-no-rpc-flag':
    captured = env.DOOR;
    break;
  case 'wrapped-plain':
    captured = env.PLAIN;
    break;
  case 'wrapped-inner-key':
    // An inner binding of a kind that does not transfer keeps the Worker out of the pipeline.
    captured = env.PLAIN;
    break;
  case 'wrapped-unclonable':
    // What the wrapper returned holds an object that has no transfer, which fails the zygote.
    captured = env.DECODER;
    break;
  case 'wrapped-virtual-host':
    // The wrapper registered a connect override and kept only its address, which fails the
    // zygote: the override is on the zygote's global scope.
    captured = env.VHOST;
    break;
  case 'wrapped-hyperdrive':
    // The Hyperdrive wrapper maps a virtual host when it is built, which would fail the zygote, so
    // its module keeps the Worker out of the pipeline. 'wrapped-virtual-host' covers the zygote
    // check.
    captured = { hd: env.HD, host: env.HD.host };
    break;
  case 'crypto-key':
    // A CryptoKey owns its key material in native objects; its kind keeps the Worker out of the
    // pipeline.
    captured = env.KEY;
    break;
  case 'analytics-engine':
    captured = env.AE;
    break;
  case 'queue':
    captured = env.QUEUE;
    break;
  case 'kv':
    // The TypeScript binding over a Rust KvHandle wherever the startup-snapshot autogate is on,
    // since TS_KV_NAMESPACE is on with it, and the C++ one elsewhere.
    captured = env.KV;
    break;
  default:
    throw new Error(`unknown MODE ${MODE}`);
}

export class Rpc extends WorkerEntrypoint {
  ping() {
    return 'pong';
  }

  // Uses a wrapped binding that arrived as an argument: it is rebuilt in this Worker from its
  // inner fetcher and the name of its wrapper module.
  pingThrough(door) {
    return door.ping();
  }
}

export class Counter extends DurableObject {
  ping() {
    return 'pong';
  }
}

// The first line the connect-mock service sends: the address the socket was opened against.
async function firstLine(socket) {
  await socket.opened;
  const reader = socket.readable.getReader();
  const decoder = new TextDecoder();
  let text = '';
  while (!text.includes('\n')) {
    const { value, done } = await reader.read();
    if (done) break;
    text += decoder.decode(value, { stream: true });
  }
  reader.releaseLock();
  await socket.close();
  return text.slice(0, text.indexOf('\n'));
}

// The Door the test wrapper built: the same object, built once, with the shape its constructor
// gave it, and its private fetcher still works.
async function doorChecks() {
  const ping = Object.getOwnPropertyDescriptor(captured, 'ping');
  return {
    sameBinding: captured === env.DOOR,
    builtOnce: captured.doorsBuilt === 1,
    self: captured.self === captured,
    label: captured.label === 'door',
    accessor:
      typeof Object.getOwnPropertyDescriptor(captured, 'label').get ===
      'function',
    fixedMethod: ping.writable === false && ping.configurable === false,
    works: (await captured.ping()) === 'pong',
  };
}

// What the captured binding looks like at request time. Every value must be true.
async function checks() {
  switch (MODE) {
    case 'rpc':
      return {
        sameBinding: captured === env.RPC,
        works: (await captured.ping()) === 'pong',
      };
    case 'durable-object':
      return {
        sameBinding: captured.ns === env.NS,
        sameId: captured.id.equals(env.NS.idFromName('a')),
        sameIdString:
          captured.id.toString() === env.NS.idFromName('a').toString(),
        // An ID minted from a name keeps it across the snapshot.
        sameIdName: captured.id.name === 'a',
        sameIdOwnKeys:
          JSON.stringify(Reflect.ownKeys(captured.id)) ===
          '["jurisdiction","name"]',
        sameIdClass: captured.id.constructor.name === 'DurableObjectId',
        works: (await captured.ns.get(captured.id).ping()) === 'pong',
      };
    case 'worker-loader': {
      const code = (compatibilityDate) => ({
        compatibilityDate,
        mainModule: 'main.js',
        modules: {
          'main.js': 'export default { echo(value) { return value; } }',
        },
      });
      // workerd's loaders accept compatibility dates up to the code version only.
      let futureDateRejected = false;
      try {
        await captured.load(code('2999-12-31')).getEntrypoint().echo('');
      } catch (e) {
        futureDateRejected = /compatibility date/.test(e.message);
      }
      return {
        sameBinding: captured === env.LOADER,
        works:
          (await captured
            .load(code('2025-01-01'))
            .getEntrypoint()
            .echo('pong')) === 'pong',
        futureDateRejected,
      };
    }
    case 'rpc-property':
      return { works: (await captured()) === 'pong' };
    case 'wrapped':
      return {
        sameBinding: captured === env.AI,
        isBinding: typeof captured.run === 'function',
      };
    case 'wrapped-subclass':
    case 'wrapped-subclass-nmr':
      return {
        ...(await doorChecks()),
        survivesRpc: (await env.RPC.pingThrough(captured)) === 'pong',
      };
    case 'wrapped-no-rpc-flag':
      return {
        ...(await doorChecks()),
        // An ordinary service binding has no RPC in this Worker, so `works` above shows that the
        // wrapper's private fetcher still bypasses the gate.
        ordinaryRpcGated: typeof env.RPC.ping === 'undefined',
      };
    case 'wrapped-plain':
      return {
        sameBinding: captured === env.PLAIN,
        label: captured.label() === 'plain-label',
      };
    case 'wrapped-inner-key':
      return {
        sameBinding: captured === env.PLAIN,
        isKey: captured.key.type === 'secret',
      };
    case 'wrapped-unclonable':
      return {
        sameBinding: captured === env.DECODER,
        decodes: captured.decoder.decode(new Uint8Array([0xa9])) === '\u00e9',
      };
    case 'wrapped-virtual-host':
      return {
        sameBinding: captured === env.VHOST,
        connects:
          (await firstLine(connect(captured.authority))) === captured.authority,
      };
    case 'wrapped-hyperdrive': {
      const address = `${captured.host}:5432`;
      return {
        sameBinding: captured.hd === env.HD,
        sameHost: captured.host === env.HD.host,
        // Through the binding's own fetcher, then through the connect override that maps its
        // host for cloudflare:sockets.
        connects: (await firstLine(captured.hd.connect())) === address,
        socketsConnect: (await firstLine(connect(address))) === address,
      };
    }
    case 'crypto-key':
      return {
        sameBinding: captured === env.KEY,
        isKey: captured.type === 'secret' && captured.algorithm.name === 'HMAC',
      };
    case 'analytics-engine': {
      // The binding writes the data point to this Worker's fetch handler, which delivers it.
      const arrived = new Promise((resolve) => {
        deliverDataPoint = resolve;
      });
      captured.writeDataPoint({ blobs: ['b'] });
      const point = await arrived;
      const text = (bytes) => String.fromCharCode(...bytes);
      return {
        sameBinding: captured === env.AE,
        dataset: text(point.dataset) === 'analytics-engine',
        blob: text(point.blob1) === 'b',
      };
    }
    case 'queue': {
      // The binding sends the message to this Worker's fetch handler.
      const arrived = new Promise((resolve) => {
        deliverMessage = resolve;
      });
      await captured.send('m', { contentType: 'text' });
      return {
        sameBinding: captured === env.QUEUE,
        works: (await arrived) === 'm',
      };
    }
    case 'kv':
      // The binding reads the key from this Worker's fetch handler.
      return {
        sameBinding: captured === env.KV,
        works: (await captured.get('k')) === 'v',
      };
  }
}

// Set while the analytics-engine case waits for its data point.
let deliverDataPoint;

// The service the virtual hosts are mapped to: answers with the address the socket was opened
// against.
async function connectMock(socket) {
  const { localAddress } = await socket.opened;
  const writer = socket.writable.getWriter();
  await writer.write(new TextEncoder().encode(`${localAddress}\n`));
  for await (const chunk of socket.readable) {
    await writer.write(chunk);
  }
  await writer.close();
}

// Set while the queue case waits for its message.
let deliverMessage;

async function fetch(request) {
  if (MODE === 'analytics-engine' && request.method === 'POST') {
    deliverDataPoint(await request.json());
    return new Response('');
  }
  if (MODE === 'queue' && new URL(request.url).pathname === '/message') {
    deliverMessage(await request.text());
    return Response.json({
      metadata: {
        metrics: {
          backlogCount: 0,
          backlogBytes: 0,
          oldestMessageTimestamp: 0,
        },
      },
    });
  }
  if (MODE === 'kv' && new URL(request.url).pathname === '/k') {
    return new Response('v');
  }
  return Response.json({
    mode: MODE,
    snapshotUsed: unsafe.startedFromStartupSnapshot(),
    checks: await checks(),
  });
}

async function test(ctrl, env) {
  // The runner went through the same pipeline as the cases: whether it was started from a
  // snapshot says whether the pipeline is on in this variant.
  const pipelineOn = unsafe.startedFromStartupSnapshot();
  // A config that turns the startup-snapshot autogate on itself requires the pipeline in every
  // variant.
  if (env.SNAPSHOT_REQUIRED) {
    strictEqual(pipelineOn, true, 'runner: snapshotUsed');
  }

  // Cases whose top level the zygote can carry: started from the snapshot when the pipeline is
  // on.
  const transferable = [
    'rpc',
    'durable-object',
    'analytics-engine',
    'wrapped',
    'wrapped-subclass',
    'wrapped-subclass-nmr',
    'wrapped-no-rpc-flag',
    'wrapped-plain',
    'queue',
    'kv',
    'worker-loader',
  ];
  // Cases that fail the zygote, or whose bindings keep them out of the pipeline: always plain
  // Workers.
  const fallback = [
    'rpc-property',
    'crypto-key',
    'wrapped-inner-key',
    'wrapped-unclonable',
    'wrapped-virtual-host',
    'wrapped-hyperdrive',
  ];

  // A config runs every known case, or only those it lists in CASES. Each must be bound, so a
  // case a config loses or renames fails instead of being skipped.
  const cases = env.CASES ?? [...transferable, ...fallback];
  ok(Array.isArray(cases) && cases.length > 0, 'CASES: a non-empty array');
  for (const name of cases) {
    ok(
      transferable.includes(name) || fallback.includes(name),
      `${name}: unknown case`
    );
    ok(name in env, `${name}: listed in CASES but not bound`);
  }
  const run = async (name, expectedSnapshotUsed) => {
    if (!cases.includes(name)) return;
    const response = await env[name].fetch('http://case/');
    const r = await response.json();
    strictEqual(r.mode, name);
    strictEqual(r.snapshotUsed, expectedSnapshotUsed, `${name}: snapshotUsed`);
    for (const [check, value] of Object.entries(r.checks)) {
      strictEqual(value, true, `${name}: ${check}`);
    }
  };
  for (const name of transferable) {
    await run(name, pipelineOn);
  }
  for (const name of fallback) {
    await run(name, false);
  }
}

// Only the runner has a test handler: workerd test runs test() of every service that exports one.
const handlers = {
  runner: { test },
  'connect-mock': { connect: connectMock },
};
export default handlers[MODE] ?? { fetch };
