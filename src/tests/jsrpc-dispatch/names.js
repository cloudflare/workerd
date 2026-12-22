// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Names that are not ordinary identifiers: `__proto__`, symbols, array
// indices and `then`. Reserved names and Object.prototype's names are rows of
// class-members.js and plain-objects.js.

import { deepStrictEqual, strictEqual } from 'node:assert';
import { RpcProperty, RpcStub } from 'cloudflare:workers';
import {
  checkTable,
  notAFunction,
  notImplemented,
  outcomeOf,
  raw,
  value,
} from 'helpers';
import { Target, kSymbolName, makePlain } from 'fixtures';
import { hasTestOnlyLookup, hasToStringTag } from 'which-impl';

// On a class instance, `__proto__` is not own, and its value (the prototype)
// differs from Object.prototype's (null), so it is found. The prototype is
// neither a plain object nor an RpcTarget instance, so a path cannot pass
// through it.
const kClassProtoRows = [
  [['__proto__'], 'call', notAFunction('__proto__')],
  [['__proto__', 'method'], 'call', notImplemented('__proto__')],
];

export const protoName = {
  async test(controller, env) {
    const id = env.ACTOR.idFromName('names');
    await checkTable('WorkerEntrypoint', () => env.ENTRY, kClassProtoRows);
    await checkTable('DurableObject', () => env.ACTOR.get(id), kClassProtoRows);
    await checkTable(
      'RpcTarget',
      () => new RpcStub(new Target()),
      kClassProtoRows
    );

    // A plain object's inherited __proto__ is refused; an own data property
    // of that name is a property like any other.
    const plainRows = [
      [['__proto__'], 'call', value('own __proto__')],
      [['nested', '__proto__'], 'get', notImplemented('__proto__')],
    ];
    await checkTable(
      'RpcStub(plain)',
      () => new RpcStub(makePlain()),
      plainRows
    );
    await checkTable('functional', () => env.FUNCTIONAL, [
      [['__proto__'], 'call', value('own __proto__'), ['arg']],
      [['nested', '__proto__'], 'get', notImplemented('__proto__')],
    ]);
  },
};

function cannotSerialize(type) {
  return (
    `DataCloneError: Could not serialize object of type "${type}". This ` +
    'type does not support serialization.'
  );
}

// What a getProperty of `__proto__` on a class instance returns: the
// prototype, which cannot be serialized. The error names the base class, by
// its C++ name under set_tostring_tag.
export const protoNameValue = {
  async test(controller, env) {
    const id = env.ACTOR.idFromName('names');
    const outcomes = [];
    for (const target of [
      env.ENTRY,
      env.ACTOR.get(id),
      new RpcStub(new Target()),
    ]) {
      outcomes.push(await outcomeOf(() => raw(target, '__proto__')));
      target[Symbol.dispose]?.();
    }
    deepStrictEqual(outcomes, [
      cannotSerialize('WorkerEntrypoint'),
      cannotSerialize(hasToStringTag ? 'DurableObjectBase' : 'DurableObject'),
      cannotSerialize(hasToStringTag ? 'JsRpcTarget' : 'RpcTarget'),
    ]);
  },
};

// The client cannot send a symbol, or a name that is an array index, through
// a property: the wildcard property answers neither. Cap'n Proto carries the
// path as a list of strings.
export const symbolAndIndexNames = {
  async test(controller, env) {
    const stub = new RpcStub(new Target());
    const property = raw(stub, 'nested');
    for (const [label, object] of [
      ['service binding', env.ENTRY],
      ['RpcStub', stub],
      ['RpcProperty', property],
    ]) {
      strictEqual(raw(object, kSymbolName), undefined, label);
      strictEqual(object[kSymbolName], undefined, label);
      strictEqual(raw(object, '0'), undefined, label);
      strictEqual(raw(object, 0), undefined, label);
      strictEqual(raw(object, '4294967294'), undefined, label);
      // The largest array index is 2 ** 32 - 2, so this is a name.
      strictEqual(
        raw(object, '4294967295') instanceof RpcProperty,
        true,
        label
      );
    }
    stub[Symbol.dispose]();
  },
};

// getRpcMethodForTestOnly() (only under `experimental`) sends any string as
// the first name. The server looks an index up as a string key.
export const indexNames = {
  async test(controller, env) {
    if (!hasTestOnlyLookup) {
      // Without it, the name is just another RPC method.
      strictEqual(
        env.ENTRY.getRpcMethodForTestOnly instanceof RpcProperty,
        true
      );
      return;
    }
    const id = env.ACTOR.idFromName('names');
    for (const [label, target, args] of [
      ['WorkerEntrypoint', env.ENTRY, []],
      ['DurableObject', env.ACTOR.get(id), []],
      ['functional', env.FUNCTIONAL, ['arg']],
    ]) {
      strictEqual(
        await outcomeOf(() => target.getRpcMethodForTestOnly('0')(...args)),
        value('index name'),
        label
      );
      strictEqual(
        await outcomeOf(() => target.getRpcMethodForTestOnly('1')(...args)),
        notImplemented('1'),
        label
      );
    }
  },
};

// The client refuses `then` as the first name of a service binding or a
// stub, so that they are not thenables, but sends it below that.
export const thenName = {
  async test(controller, env) {
    const stub = new RpcStub(new Target());
    strictEqual(raw(env.ENTRY, 'then'), undefined);
    strictEqual(raw(stub, 'then'), undefined);
    await checkTable('RpcTarget', () => stub.dup(), [
      [['nested', 'then'], 'call', notImplemented('then')],
    ]);
    stub[Symbol.dispose]();
  },
};
