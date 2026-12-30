// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// The suite's plumbing: the Recorder, the module syntax collector, and the
// deliveries the tests inspect.
//
// Tail deliveries arrive after the traced request finishes, in requests of
// their own. The collectors leave what they recorded of each item in the
// Recorder, a Durable Object, under the item's key (keyOf() in
// describe.js). Each trigger lists the keys of the records its deliveries
// make, so a test waits only for the records of the trigger it runs. A
// record under a key that no trigger lists ends the wait too: a key the
// implementation names differently fails with the keys there are, rather
// than waiting forever.
// An actor's request can wait on a promise that another request settles,
// since the runtime doesn't cancel an actor's requests as hung, so the
// tests wait on the deliveries themselves rather than for a fixed time.

import { DurableObject, env } from 'cloudflare:workers';
import unsafe from 'workerd:unsafe';
import { describeItem, keyOf } from 'describe';

export class Recorder extends DurableObject {
  records = new Map();
  waiters = [];

  record(key, value) {
    if (!this.records.has(key)) this.records.set(key, value);
    for (const wake of this.waiters.splice(0)) wake();
  }

  // The record under `key`, once the Recorder holds a record under each of
  // `keys`, or one under a key that isn't in `known`.
  async find(keys, known, key) {
    const knownKeys = new Set(known);
    const unexpected = () =>
      [...this.records.keys()].filter((k) => !knownKeys.has(k));
    while (
      !keys.every((k) => this.records.has(k)) &&
      unexpected().length === 0
    ) {
      await new Promise((resolve) => this.waiters.push(resolve));
    }
    if (!this.records.has(key)) {
      throw new Error(
        `no delivery keyed ${JSON.stringify(key)}; unexpected ` +
          `${JSON.stringify(unexpected())}; got ` +
          JSON.stringify([...this.records.keys()])
      );
    }
    return this.records.get(key);
  }
}

export function recorder() {
  return env.RECORDER.getByName('recorder');
}

// The suite's Worker is also the module syntax tail Worker of the producer
// and the relays. Records each item it is given under `<prefix><key>`.
function collect(prefix, events, ctx, argumentCount) {
  const delivery = {
    isArray: Array.isArray(events),
    frozen: Object.isFrozen(events),
    length: events.length,
    // The handler's arguments: the items, env and ctx.
    argumentCount,
    waitUntil: typeof ctx.waitUntil,
  };
  return Promise.all(
    events.map((item) => {
      // Before describeItem(), which changes the item.
      const key = prefix + keyOf(item);
      let described;
      try {
        described = describeItem(item);
      } catch (error) {
        // Recorded, so that the test fails with it rather than waiting.
        described = { describeItemThrew: error.stack };
      }
      return recorder().record(key, { delivery, ...described });
    })
  );
}

// The tail of sw-relay-none.js, whose item's key is the same as
// sw-relay-throws.js's.
export const swRelayNoneCollector = {
  tail(events, env, ctx) {
    return collect('sw-relay-none ', events, ctx, arguments.length);
  },
};

export const collector = {
  tail(events, env, ctx) {
    return collect('', events, ctx, arguments.length);
  },
};

async function fetchText(binding, url, init) {
  return (await binding.fetch(url, init)).text();
}

// Opens a WebSocket to the producer's Actor named `name`, which accepts it
// as hibernatable, and returns the client end, accepted.
async function openWebSocket(name) {
  const response = await env.ACTOR.getByName(name).fetch(
    'http://actor/websocket',
    { headers: { Upgrade: 'websocket' } }
  );
  const ws = response.webSocket;
  ws.accept();
  return ws;
}

function nextEvent(target, type) {
  return new Promise((resolve) =>
    target.addEventListener(type, resolve, { once: true })
  );
}

// The URL of the fetch whose request the redaction tests read: a 32-digit
// hex ID, a base64-like ID, a card number, a short mixed-case segment, a
// UUID, and a query with a token and a plain value.
export const kRedactedUrl =
  'http://producer/basic/0123456789abcdef0123456789abcdef/' +
  'aB1cD2eF3gH4iJ5kL6mN7oP8/4111111111111111/short-Ab12/' +
  '01234567-89ab-cdef-0123-456789abcdef?token=xY9zW8vU7tS6rQ5pO4nM3&plain=value';

// The keys of the records of the producer's traces `keys`: the suite's
// and sw-collector.js's.
const producerKeys = (...keys) => keys.flatMap((key) => [key, `sw ${key}`]);

// The key of the producer's fetch to `route`.
export const producerKey = (route) => `default http://producer/${route}`;

// The named entrypoints of relays.js that tail the chain Worker
// (tail-modules.capnp).
export const kRelayEntrypoints = [
  'TailOnly',
  'TraceOnly',
  'TailAndTrace',
  'ClassTail',
  'LogsItem',
  'NoHandler',
  'NoHandlerToo',
  'Throws',
  'Rejects',
  'Awaits',
  'WaitUntilRejects',
];

// What makes each trace, and the keys of the records its deliveries leave
// in the Recorder. Each response's body is read: a buffered trace records
// the response's status only once the caller has read the body.

// The producer's fetches to `routes`, in order. A route whose handler
// throws fails its fetch, which `failing` says to expect.
function producerRoutes(routes, { failing = false } = {}) {
  return {
    keys: producerKeys(...routes.map(producerKey)),
    routes,
    async run() {
      for (const route of routes) {
        const done = fetchText(env.PRODUCER, `http://producer/${route}`);
        await (failing ? done.catch(() => {}) : done);
      }
    },
  };
}

const triggers = {
  basic: {
    keys: producerKeys(`default ${kRedactedUrl}`),
    async run() {
      await fetchText(env.PRODUCER, kRedactedUrl, {
        method: 'POST',
        body: 'body',
        headers: {
          Authorization: 'Bearer secret',
          Cookie: 'a=b',
          'Set-Cookie': 'c=d',
          'X-Api-Key': 'k',
          'X-JWT-Assertion': 'j',
          'X-Client-Secret': 's',
          'X-Csrf-Token': 't',
          'X-Oauth': 'o',
          'X-Keyboard': 'contains key',
          'X-Plain': 'kept',
          'X-Value-Is-Secret': 'secret token key',
        },
        cf: { colo: 'TST', nested: { list: [1, 'two'] } },
      });
    },
  },
  throws: producerRoutes(
    [
      'throw-error',
      'throw-string',
      'throw-object',
      'throw-custom-name',
      'reject-in-wait-until',
    ],
    { failing: true }
  ),
  logs: producerRoutes(['logs']),
  diagnostics: producerRoutes(['diagnostics']),
  limits: producerRoutes([
    'logs-over-limit',
    'diagnostics-over-limit',
    'exceptions-over-limit',
  ]),
  named: {
    keys: producerKeys('Named http://producer/named', 'Named rpc method'),
    async run() {
      await fetchText(env.NAMED, 'http://producer/named');
      await env.NAMED.method();
    },
  },
  scheduled: {
    keys: producerKeys(
      'default scheduled */5 * * * *',
      'default scheduled throw'
    ),
    async run() {
      await env.PRODUCER.scheduled({
        cron: '*/5 * * * *',
        scheduledTime: new Date(1000),
      });
      await env.PRODUCER.scheduled({
        cron: 'throw',
        scheduledTime: new Date(2000),
      });
    },
  },
  queue: {
    keys: producerKeys('default queue tail-queue'),
    async run() {
      const timestamp = new Date(0);
      await env.PRODUCER.queue('tail-queue', [
        { id: 'm1', timestamp, body: 'one', attempts: 1 },
        { id: 'm2', timestamp, body: 'two', attempts: 1 },
      ]);
    },
  },
  // The fetch that sets the alarm, and the alarm. Returns the time the
  // alarm was set for.
  alarm: {
    keys: producerKeys('Actor http://actor/alarm', 'Actor alarm'),
    async run() {
      return Number(
        await fetchText(env.ACTOR.getByName('alarm'), 'http://actor/alarm')
      );
    },
  },
  // The upgrade, a message and a close.
  websocket: {
    keys: producerKeys(
      'Actor http://actor/websocket',
      'Actor websocket message',
      'Actor websocket close'
    ),
    async run() {
      const ws = await openWebSocket('websocket');
      const echoed = nextEvent(ws, 'message');
      ws.send('hello');
      await echoed;
      const closed = nextEvent(ws, 'close');
      ws.close(1000, 'bye');
      await closed;
    },
  },
  // A fetch, and the onHibernate handler that evicting the instance runs.
  onHibernate: {
    keys: producerKeys(
      'Hibernator http://hibernator/',
      'Hibernator onHibernate'
    ),
    async run() {
      const stub = env.HIBERNATOR.getByName('hibernate');
      await fetchText(stub, 'http://hibernator/');
      await unsafe.evict(stub);
    },
  },
  connect: {
    keys: producerKeys('default other'),
    async run() {
      const socket = env.PRODUCER.connect('example.com:80');
      await socket.opened;
      await socket.close();
    },
  },
  // The chain Worker's trace goes to each relay (tail-modules.capnp), and
  // the trace of each relay's invocation to the suite.
  chain: {
    keys: [
      ...kRelayEntrypoints.map((name) => `${name} tail`),
      'default tail',
      'sw-relay-none default tail',
    ],
    async run() {
      await fetchText(env.CHAIN, 'http://chain/');
    },
  },
  // workerd test runs the producer's `custom` test entrypoint, whose trace
  // has custom event info, before the suite's tests. A run that leaves it
  // out (a filter) fails here, rather than waiting for its trace. Asking
  // makes a trace of its own.
  custom: {
    keys: producerKeys('custom other', 'Named rpc customTestRan'),
    async run() {
      if (!(await env.NAMED.customTestRan())) {
        throw new Error(
          "workerd test didn't run the producer's custom entrypoint, " +
            'whose trace this test reads'
        );
      }
    },
  },
  // A dynamic Worker whose tail is relays.js's TailActor, a Durable Object;
  // the trace of TailActor's invocation goes to the suite.
  loader: {
    keys: ['TailActor tail'],
    async run() {
      const worker = env.LOADER.get('tailed', () => ({
        compatibilityDate: '2025-01-01',
        mainModule: 'tailed.js',
        modules: {
          'tailed.js':
            'export default { fetch() { return new Response("ok"); } };',
        },
        tails: [env.TAIL_ACTOR.getByName('tail')],
      }));
      await (await worker.getEntrypoint().fetch('http://tailed/')).text();
    },
  },
};

// Every key a trigger lists. A record under another key ends every wait.
const kKnownKeys = Object.values(triggers).flatMap(({ keys }) => keys);
const triggered = new Map();

// The routes of the producer's fetches that the trigger `name` makes.
export function routesOf(name) {
  return triggers[name].routes;
}

// Runs the trigger `name`, once, and returns what it returned.
export function run(name) {
  if (!triggered.has(name)) {
    triggered.set(name, triggers[name].run());
  }
  return triggered.get(name);
}

// What the module syntax collector recorded of the item `key` (see keyOf()
// in describe.js), once the trigger `name` has made it.
export async function item(name, key) {
  await run(name);
  const record = await recorder().find(triggers[name].keys, kKnownKeys, key);
  if (record.describeItemThrew) {
    throw new Error(
      `describeItem() threw for ${key}: ${record.describeItemThrew}`
    );
  }
  return { key, ...record };
}

// What the Service Workers syntax collector recorded of the same delivery.
export async function sw(name, key) {
  await item(name, key);
  return recorder().find(triggers[name].keys, kKnownKeys, `sw ${key}`);
}
