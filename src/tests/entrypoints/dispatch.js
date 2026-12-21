// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// The classes the runtime recognizes by the base class they extend, and the
// Durable Object through which the suite checks DurableObject with a real
// DurableObjectState. main.js exports the classes, so the runtime sees them
// as the Worker's.

import { strictEqual } from 'node:assert';
import {
  DurableObject,
  RpcTarget,
  WorkerEntrypoint,
  WorkflowEntrypoint,
} from 'cloudflare:workers';
import { find } from 'helpers';

// A stateless entrypoint, reached through a service binding naming it.
export class Greeter extends WorkerEntrypoint {
  greet(name) {
    return `hello ${name} from ${this.env.SERVICE_NAME}`;
  }
  hasExecutionContext() {
    return typeof this.ctx.waitUntil === 'function';
  }
  fetch() {
    return new Response('greeter fetch');
  }
}

// Recognized through a longer prototype chain.
export class IndirectGreeter extends Greeter {
  greet(name) {
    return `indirect ${super.greet(name)}`;
  }
}

// A Workflow class, reached through a service binding naming it. The
// Workflows engine calls run(event, step) over RPC the same way, with its own
// step.
export class Flow extends WorkflowEntrypoint {
  async run(event, step) {
    const greeting = await step.do('greet', () => `hello ${event.payload}`);
    return `${greeting} from ${this.env.SERVICE_NAME}, waitUntil: ${typeof this.ctx.waitUntil}`;
  }
}

// A stand-in for the engine's step: runs each callback once.
class Step extends RpcTarget {
  do(name, callback) {
    return callback();
  }
}

// A Durable Object class extending nothing, which the runtime takes as one
// for historical reasons.
export class Legacy {
  fetch() {
    return new Response('legacy fetch');
  }
}

// Runs a check (see main.js) against DurableObject, with this object's
// DurableObjectState as `ctx`, named by the request's path. Also an RPC
// target for the dispatch checks.
export class Checks extends DurableObject {
  static checks = {};

  async fetch(request) {
    const name = new URL(request.url).pathname.slice(1);
    const check = Checks.checks[name];
    if (check === undefined)
      return new Response(`no check ${name}`, { status: 404 });
    try {
      await check(find('DurableObject'), this.ctx);
    } catch (error) {
      return new Response(error.stack, { status: 500 });
    }
    return new Response('ok');
  }

  whoAmI() {
    return this.ctx.id.name;
  }
}

// Runs the check named `name` against DurableObject, in a Checks instance.
export async function checkDurableObject(env, name) {
  const stub = env.CHECKS.get(env.CHECKS.idFromName(name));
  const response = await stub.fetch(`http://checks/${name}`);
  const text = await response.text();
  if (response.status !== 200) throw new Error(`DurableObject: ${text}`);
}

// A service binding naming a WorkerEntrypoint subclass reaches an instance
// of it, over RPC and fetch(), however long the prototype chain.
export async function statelessEntrypoints(env) {
  strictEqual(await env.GREETER.greet('a'), `hello a from ${env.SERVICE_NAME}`);
  strictEqual(await env.GREETER.hasExecutionContext(), true);
  strictEqual(
    await (await env.GREETER.fetch('http://x/')).text(),
    'greeter fetch'
  );
  strictEqual(
    await env.INDIRECT_GREETER.greet('b'),
    `indirect hello b from ${env.SERVICE_NAME}`
  );
}

// A service binding naming a WorkflowEntrypoint subclass reaches an instance
// of it, with its ctx and env, as the Workflows engine does.
export async function workflowEntrypoints(env) {
  strictEqual(
    await env.FLOW.run({ payload: 'c' }, new Step()),
    `hello c from ${env.SERVICE_NAME}, waitUntil: function`
  );
}

// A Durable Object class extending DurableObject is reached over RPC, and one
// extending nothing still over fetch().
export async function durableObjects(env) {
  const stub = env.CHECKS.get(env.CHECKS.idFromName('who'));
  strictEqual(await stub.whoAmI(), 'who');
  const legacy = env.LEGACY.get(env.LEGACY.idFromName('legacy'));
  strictEqual(await (await legacy.fetch('http://x/')).text(), 'legacy fetch');
}
