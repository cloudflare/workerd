// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// The classes the runtime recognizes by the base class they extend, and the
// Durable Object through which the suite checks DurableObject with a real
// DurableObjectState. main.js exports the classes, so the runtime sees them
// as the Worker's.

import { deepStrictEqual, ok, strictEqual } from 'node:assert';
import { usingTsImpl } from 'which-impl';
import {
  DurableObject,
  RpcTarget,
  WorkerEntrypoint,
  WorkflowEntrypoint,
} from 'cloudflare:workers';
import { cloneErrorMessage, find } from 'helpers';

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

// The exports below are reached through the bindings that the wd-test files
// name after them.

// An entrypoint whose methods hand instances to the RPC serializer.
export class InstanceReturner extends WorkerEntrypoint {
  returnsThis() {
    return this;
  }
  returnsInstance(which) {
    return new (find(which).ctor)(this.ctx, {});
  }
  returnsPlainPrototypeInstance() {
    const instance = new WorkerEntrypoint({}, { A: 1 });
    Object.setPrototypeOf(instance, Object.prototype);
    return instance;
  }
  echo(value) {
    return value;
  }
}

// A class extending null whose prototype chains are then made those of a
// WorkerEntrypoint subclass. The runtime finds the base class in the chain.
export class RewiredGreeter extends null {
  greet() {
    return `rewired ${this.env.SERVICE_NAME} ${typeof this.ctx.waitUntil}`;
  }
}
Object.setPrototypeOf(RewiredGreeter, WorkerEntrypoint);
Object.setPrototypeOf(RewiredGreeter.prototype, WorkerEntrypoint.prototype);

// The base classes themselves, as exports.
export {
  WorkerEntrypoint as BaseWorkerEntrypoint,
  WorkflowEntrypoint as BaseWorkflowEntrypoint,
  DurableObject as BaseDurableObject,
};

// What `fn` rejects with, or undefined.
async function rejection(fn) {
  try {
    await fn();
  } catch (error) {
    return error;
  }
  return undefined;
}

// An instance is not serializable over RPC either, as a result or as an
// argument, except as ledger row 2 says. Its own `ctx` and `env` cannot be
// reached over RPC; a method added to WorkerEntrypoint.prototype can.
export async function instancesOverRpc(env, ctx) {
  const target = env.INSTANCE_RETURNER;
  for (const [fn, name] of [
    [() => target.returnsThis(), 'InstanceReturner'],
    [() => target.returnsInstance('WorkerEntrypoint'), 'WorkerEntrypoint'],
    [() => target.returnsInstance('WorkflowEntrypoint'), 'WorkflowEntrypoint'],
    [() => target.echo(new WorkerEntrypoint({}, {})), 'WorkerEntrypoint'],
    [() => target.echo(new WorkflowEntrypoint(ctx, {})), 'WorkflowEntrypoint'],
  ]) {
    const error = await rejection(fn);
    strictEqual(error?.name, 'DataCloneError', String(error));
    strictEqual(error.message, cloneErrorMessage(name));
  }
  if (usingTsImpl) {
    deepStrictEqual(await target.returnsPlainPrototypeInstance(), {
      ctx: {},
      env: { A: 1 },
    });
  } else {
    const error = await rejection(() => target.returnsPlainPrototypeInstance());
    strictEqual(error?.name, 'DataCloneError', String(error));
    strictEqual(error.message, cloneErrorMessage('WorkerEntrypoint'));
  }

  for (const name of ['ctx', 'env']) {
    const error = await rejection(() => target[name]());
    ok(error instanceof TypeError, String(error));
    strictEqual(
      error.message,
      `The RPC receiver does not implement the method "${name}".`
    );
  }

  WorkerEntrypoint.prototype.added = function () {
    return `added ${this.env.SERVICE_NAME}`;
  };
  try {
    strictEqual(await target.added(), `added ${env.SERVICE_NAME}`);
  } finally {
    delete WorkerEntrypoint.prototype.added;
  }
}

// Exports the runtime recognizes oddly: a class whose prototype chain was
// rewired after it was defined, an instance (a handler object), and the base
// classes themselves, which are entrypoints without methods.
export async function unusualExports(env) {
  strictEqual(
    await env.REWIRED_GREETER.greet(),
    `rewired ${env.SERVICE_NAME} function`
  );
  strictEqual(
    await (await env.INSTANCE_HANDLER.fetch('http://x/')).text(),
    'instance fetch'
  );

  const noMethod = (name) =>
    `The RPC receiver does not implement the method "${name}".`;
  const noFetch = 'Handler does not export a fetch() function.';
  strictEqual(
    (await rejection(() => env.BASE_WORKER_ENTRYPOINT.anything()))?.message,
    noMethod('anything')
  );
  strictEqual(
    (await rejection(() => env.BASE_WORKER_ENTRYPOINT.fetch('http://x/')))
      ?.message,
    noFetch
  );
  strictEqual(
    (await rejection(() => env.BASE_WORKFLOW_ENTRYPOINT.run({}, {})))?.message,
    noMethod('run')
  );
  const stub = env.BASE_DURABLE_OBJECT.get(
    env.BASE_DURABLE_OBJECT.idFromName('base')
  );
  strictEqual(
    (await rejection(() => stub.fetch('http://x/')))?.message,
    noFetch
  );
  strictEqual(
    (await rejection(() => stub.anything()))?.message,
    noMethod('anything')
  );
}
