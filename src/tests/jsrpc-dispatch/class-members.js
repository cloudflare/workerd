// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Lookup on an instance of a class: a WorkerEntrypoint, a DurableObject, an
// RpcTarget passed as a stub or returned, and (under js_rpc) a Durable Object
// class that extends nothing. Only prototype members are reachable; own
// properties are refused, and so is a name whose value is the same as
// Object.prototype's value of that name.

import { RpcStub } from 'cloudflare:workers';
import {
  checkTable,
  notAFunction,
  notImplemented,
  reserved,
  rowsFor,
  stub,
  value,
} from 'helpers';
import {
  SubTarget,
  Target,
  kEntrypointReserved,
  kTransientReserved,
} from 'fixtures';
import { jsRpcFlag } from 'which-impl';

// The rows every class instance shares, whatever reserves names.
const kMemberRows = [
  [['method'], 'call', value('method')],
  [['method'], 'get', stub],
  [['protoFn'], 'call', value('protoFn')],
  [['usesPrivate'], 'call', value('private field, private method')],

  // Own properties, including class fields, are refused even when they hold a
  // function. So are `env` and `ctx`, which the base classes set as own.
  [['ownFn'], 'call', notImplemented('ownFn')],
  [['ownFn'], 'get', notImplemented('ownFn')],
  [['ownData'], 'get', notImplemented('ownData')],
  [['field'], 'get', notImplemented('field')],
  [['fieldFn'], 'call', notImplemented('fieldFn')],
  [['env'], 'get', notImplemented('env')],
  [['ctx'], 'get', notImplemented('ctx')],

  // Static and private members are not properties of the instance.
  [['staticMethod'], 'call', notImplemented('staticMethod')],
  [['#secret'], 'get', notImplemented('#secret')],
  [['#privateMethod'], 'call', notImplemented('#privateMethod')],

  // Accessors run, and their value is what counts.
  [['getter'], 'get', value('getter value')],
  [['getter'], 'call', notAFunction('getter')],
  [['getterFn'], 'call', value('getterFn result')],
  [['getterNull'], 'get', value(null)],
  [['getterNull'], 'call', notAFunction('getterNull')],
  [['getterThrows'], 'get', 'RangeError: getter threw'],
  [['getterThrows'], 'call', 'RangeError: getter threw'],

  // A value equal to Object.prototype's value of the same name is refused.
  // `undefined` counts: a missing name, a getter returning undefined, a
  // setter without a getter, and a prototype property holding undefined.
  [['missing'], 'call', notImplemented('missing')],
  [['missing'], 'get', notImplemented('missing')],
  [['getterUndefined'], 'get', notImplemented('getterUndefined')],
  [['onlySetter'], 'get', notImplemented('onlySetter')],
  [['protoUndefined'], 'get', notImplemented('protoUndefined')],
  [['protoData'], 'get', value('prototype data')],
  [['protoData'], 'call', notAFunction('protoData')],
  [['protoNull'], 'get', value(null)],
  [['protoNull'], 'call', notAFunction('protoNull')],
  // The comparison is with Object.prototype's value of the same name, so
  // Object.prototype's function under another name is found. (It is called
  // with no argument, so hasOwnProperty(undefined) gives false.) Pinned
  // oddity 5 (bug?) in AGENTS.md.
  [['sameAsObjectPrototype'], 'call', value(false)],
  [['getterObjectPrototypeMethod'], 'call', value(false)],

  // Object.prototype's members are refused unless the class overrides them.
  [['toString'], 'call', value('overridden toString')],
  ...rowsFor(
    [
      'valueOf',
      'hasOwnProperty',
      'isPrototypeOf',
      'propertyIsEnumerable',
      'toLocaleString',
      '__defineGetter__',
      '__lookupGetter__',
    ],
    'call',
    notImplemented
  ),

  // Odd names travel as strings and are looked up like any other.
  [[''], 'call', value('empty name')],
  [['a.b'], 'call', value('dotted name')],
  [['-1'], 'call', value('non-index numeric name')],
  [['01'], 'call', notImplemented('01')],
];

function rowsReserving(reservedNames) {
  const allowed = kEntrypointReserved.filter(
    (name) => !reservedNames.includes(name) && name !== 'dup'
  );
  return [
    ...kMemberRows,
    ...rowsFor(reservedNames, 'call', reserved),
    ...rowsFor(reservedNames, 'get', reserved),
    ...allowed.map((name) => [[name], 'call', value(name)]),
  ];
}

export const kEntrypointRows = rowsReserving(kEntrypointReserved);
export const kTransientRows = rowsReserving(kTransientReserved);

export const workerEntrypointMembers = {
  async test(controller, env) {
    await checkTable('WorkerEntrypoint', () => env.ENTRY, kEntrypointRows);
  },
};

export const durableObjectMembers = {
  async test(controller, env) {
    const id = env.ACTOR.idFromName('members');
    await checkTable('DurableObject', () => env.ACTOR.get(id), kEntrypointRows);
  },
};

export const legacyDurableObjectMembers = {
  async test(controller, env) {
    if (!jsRpcFlag) return; // legacy.js checks it refuses everything.
    const id = env.LEGACY.idFromName('members');
    await checkTable(
      'Durable Object extending nothing',
      () => env.LEGACY.get(id),
      kEntrypointRows
    );
  },
};

export const rpcTargetStubMembers = {
  async test() {
    await checkTable(
      'new RpcStub(RpcTarget)',
      () => new RpcStub(new Target()),
      kTransientRows
    );
  },
};

export const rpcTargetSubclassMembers = {
  async test() {
    // Members inherited from further up the class chain are reachable too.
    await checkTable(
      'new RpcStub(subclass of RpcTarget)',
      () => new RpcStub(new SubTarget()),
      kTransientRows
    );
  },
};

export const returnedRpcTargetMembers = {
  async test(controller, env) {
    const returned = await env.FACTORY.target();
    try {
      await checkTable(
        'returned RpcTarget',
        () => returned.dup(),
        kTransientRows
      );
    } finally {
      returned[Symbol.dispose]();
    }
  },
};

export const pipelinedRpcTargetMembers = {
  async test(controller, env) {
    await checkTable(
      'pipelined RpcTarget',
      () => env.FACTORY.target(),
      kTransientRows
    );
  },
};
