// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// What an invoked method or getter sees: its `this`, and the arguments, and
// which user code runs on the way.

import { deepStrictEqual, ok, strictEqual } from 'node:assert';
import { RpcStub } from 'cloudflare:workers';
import { outcomeOf, raw } from 'helpers';
import {
  Actor,
  Entry,
  Target,
  functional,
  madeByFactory,
  makeFunction,
  makePlain,
  takeSeen,
} from 'fixtures';
import { jsRpcFlag } from 'which-impl';

// The `what` of each record.
function whats(records) {
  return records.map((r) => r.what);
}

// Before the lookup, an entrypoint session gets its target, which constructs
// the class: a WorkerEntrypoint's for each call, a Durable Object's once per
// object. The constructor runs even when the call is then refused, by a
// reserved name, a missing one, or (without js_rpc) a Durable Object class
// that extends nothing.
export const userCodeAtTargetCreation = {
  async test(controller, env) {
    takeSeen();
    await env.ENTRY.method();
    await outcomeOf(() => env.ENTRY.missing());
    await outcomeOf(() => raw(env.ENTRY, 'fetch')());
    let records = takeSeen();
    deepStrictEqual(whats(records), [
      'constructor',
      'method',
      'constructor',
      'constructor',
    ]);
    ok(records[0].self instanceof Entry);
    strictEqual(records[1].self, records[0].self);

    const actor = env.ACTOR.get(env.ACTOR.idFromName('construction'));
    await outcomeOf(() => raw(actor, 'fetch')());
    await actor.method();
    deepStrictEqual(whats(takeSeen()), ['constructor', 'method']);

    const legacy = env.LEGACY.get(env.LEGACY.idFromName('construction'));
    await outcomeOf(() => legacy.method());
    deepStrictEqual(
      whats(takeSeen()),
      jsRpcFlag ? ['constructor', 'method'] : ['constructor']
    );
  },
};

export const thisOfAClassMethod = {
  async test(controller, env) {
    takeSeen();
    await env.ENTRY.method();
    let records = takeSeen();
    deepStrictEqual(whats(records), ['constructor', 'method']);
    ok(records[1].self instanceof Entry);
    ok(Object.hasOwn(records[1].self, 'env'));

    const actor = env.ACTOR.get(env.ACTOR.idFromName('this'));
    await actor.method();
    await actor.method();
    records = takeSeen();
    deepStrictEqual(whats(records), ['constructor', 'method', 'method']);
    ok(records[1].self instanceof Actor);
    strictEqual(records[1].self, records[0].self);
    strictEqual(records[2].self, records[0].self);

    const target = new Target();
    await new RpcStub(target).method();
    records = takeSeen();
    strictEqual(records[0].self, target);
  },
};

// A getter runs with the instance as `this`, once per lookup, even when its
// value is then refused. A setter never runs.
export const getters = {
  async test(controller, env) {
    const target = new Target();
    const stub = new RpcStub(target);
    takeSeen();

    await stub.getter;
    let records = takeSeen();
    deepStrictEqual(whats(records), ['getter']);
    strictEqual(records[0].self, target);

    // The function a getter gives is called with the instance as `this`.
    await stub.getterFn();
    records = takeSeen();
    deepStrictEqual(whats(records), ['getterFn', 'getterFn()']);
    strictEqual(records[0].self, target);
    strictEqual(records[1].self, target);

    await outcomeOf(() => stub.getterUndefined);
    records = takeSeen();
    deepStrictEqual(whats(records), ['getterUndefined']);
    strictEqual(records[0].self, target);

    await outcomeOf(() => stub.onlySetter);
    deepStrictEqual(takeSeen(), []);

    await env.ENTRY.getter;
    records = takeSeen();
    deepStrictEqual(whats(records), ['constructor', 'getter']);
    strictEqual(records[1].self, records[0].self);
    ok(records[1].self instanceof Entry);
  },
};

// A nested method is called on the object that holds it, which the getter
// made for this call.
export const thisOfANestedMethod = {
  async test(controller, env) {
    takeSeen();
    await env.ENTRY.nested.fn();
    let records = takeSeen();
    deepStrictEqual(whats(records), [
      'constructor',
      'nested getter',
      'nested.fn',
    ]);
    strictEqual(records[2].self, records[1].self);

    await env.ENTRY.nested.inner.deep();
    records = takeSeen();
    deepStrictEqual(whats(records), [
      'constructor',
      'nested getter',
      'nested.inner.deep',
    ]);
    strictEqual(records[2].self, records[1].self.inner);

    // A function's own function property is called on the function.
    await env.ENTRY.nested.fnWithProps.extra();
    records = takeSeen();
    deepStrictEqual(whats(records), [
      'constructor',
      'nested getter',
      'fnWithProps.extra',
    ]);
    strictEqual(records[2].self, records[1].self.fnWithProps);
  },
};

// A method read as a property comes back as a stub of the function alone:
// calling it sends an empty path, so `this` is the function, not the
// instance.
export const methodReadAsAProperty = {
  async test() {
    const target = new Target();
    const method = await new RpcStub(target).method;
    takeSeen();
    await method();
    const [record] = takeSeen();
    strictEqual(record.self, Target.prototype.method);
    method[Symbol.dispose]();
  },
};

export const thisOfOtherTargets = {
  async test(controller, env) {
    takeSeen();
    const plain = makePlain();
    await new RpcStub(plain).method();
    let [record] = takeSeen();
    strictEqual(record.self, plain);

    const fn = makeFunction();
    const fnStub = new RpcStub(fn);
    await fnStub(1);
    await fnStub.extra();
    const records = takeSeen();
    strictEqual(records[0].self, fn);
    strictEqual(records[1].self, fn);

    // A pipelined call runs on the returned object itself, not a copy.
    await env.FACTORY.plain().method();
    [record] = takeSeen();
    strictEqual(record.self, madeByFactory.plain);

    await env.FUNCTIONAL.method('arg');
    [record] = takeSeen();
    strictEqual(record.self, functional);
  },
};

// The arguments are the caller's, deserialized, as many as it sent.
export const argumentsArrive = {
  async test() {
    const stub = new RpcStub(new Target());
    takeSeen();
    await stub.method(1, 'two', { three: 3 }, [4]);
    await stub.method();
    await stub.method(1, undefined);
    await stub.method(undefined);
    deepStrictEqual(
      takeSeen().map((r) => r.args),
      [[1, 'two', { three: 3 }, [4]], [], [1, undefined], [undefined]]
    );
  },
};

// A functional entrypoint's method gets the one argument, then `env` and
// `ctx`, also when it declares fewer parameters. So does a method nested
// under it (pinned oddity 3 in AGENTS.md).
export const functionalArguments = {
  async test(controller, env) {
    takeSeen();
    await env.FUNCTIONAL.method('arg');
    await env.FUNCTIONAL.nested.fn('arg');
    await env.FUNCTIONAL.noParams('arg');
    const records = takeSeen();
    deepStrictEqual(whats(records), ['method', 'nested.fn', 'noParams']);
    for (const record of records) {
      strictEqual(record.args.length, 3);
      strictEqual(record.args[0], 'arg');
      ok('FUNCTIONAL' in record.args[1]);
      strictEqual(typeof record.args[2].waitUntil, 'function');
    }
    strictEqual(records[1].self, functional.nested);

    const wrongCount = (name) =>
      `TypeError: Attempted to call RPC function "${name}" with the wrong number of arguments. ` +
      'When calling a top-level handler function that is not declared as part of a class, you ' +
      'must always send exactly one argument. In order to support variable numbers of ' +
      'arguments, the server must use class-based syntax (extending WorkerEntrypoint) ' +
      'instead.';
    strictEqual(
      await outcomeOf(() => env.FUNCTIONAL.method()),
      wrongCount('method')
    );
    strictEqual(
      await outcomeOf(() => env.FUNCTIONAL.nested.fn(1, 2)),
      wrongCount('nested.fn')
    );
  },
};
