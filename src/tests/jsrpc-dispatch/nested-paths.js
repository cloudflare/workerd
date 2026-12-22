// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Paths of more than one name, through the `nested` getter (fixtures.js'
// makeNested()). Each name but the last must give a plain object, an
// RpcTarget (or a Proxy whose prototype chain has RpcTarget), a function, a
// stub, a service binding, or an RpcProperty reached through a stub or a
// binding; the next name is looked up on it by that kind's rules. A refusal
// names the step that failed; "is not a function" names the whole path.

import { RpcStub } from 'cloudflare:workers';
import {
  checkTable,
  notAFunction,
  notImplemented,
  reserved,
  stub,
  value,
} from 'helpers';
import { Target } from 'fixtures';

// The rows that do not depend on which names the target reserves.
const kNestedRows = [
  // Through a plain object: own properties only.
  [['nested', 'fn'], 'call', value('nested.fn')],
  [['nested', 'data'], 'get', value('nested data')],
  [['nested', 'data'], 'call', notAFunction('nested.data')],
  [['nested', 'toString'], 'call', notImplemented('toString')],
  [['nested', 'missing'], 'call', notImplemented('missing')],
  [['nested', 'missing', 'x'], 'call', notImplemented('missing')],
  [['nested', 'inner', 'deep'], 'call', value('deep')],
  [['nested', 'constructor'], 'call', reserved('constructor')],
  [['nested', 'dup'], 'call', reserved('dup')],
  [['nested', 'array'], 'get', value([1, 2])],

  // Not through a primitive, an array, a Map, an object with a null
  // prototype, or an instance of a class that does not extend RpcTarget.
  [['nested', 'text', 'length'], 'get', notImplemented('text')],
  [['nested', 'number', 'x'], 'call', notImplemented('number')],
  [['nested', 'array', 'length'], 'get', notImplemented('array')],
  [['nested', 'map', 'size'], 'get', notImplemented('map')],
  [['nested', 'nullPrototype', 'fn'], 'call', notImplemented('nullPrototype')],
  [['nested', 'instance', 'foo'], 'call', notImplemented('instance')],
  [
    ['nested', 'instance'],
    'get',
    'DataCloneError: Could not serialize object of type "PlainClass". This type does not support serialization.',
  ],

  // Through an RpcTarget: prototype members only.
  [['nested', 'target', 'method'], 'call', value('method')],
  [['nested', 'target', 'ownFn'], 'call', notImplemented('ownFn')],
  [['nested', 'target', 'toString'], 'call', value('overridden toString')],
  [['nested', 'target', 'valueOf'], 'call', notImplemented('valueOf')],
  [['nested', 'target', 'nested', 'fn'], 'call', value('nested.fn')],
  [['nested', 'target', 'method'], 'get', stub],

  // Through a function: its own properties, including `name` and `length`,
  // but not Function.prototype's.
  [['nested', 'fnWithProps'], 'call', value('fnWithProps')],
  [['nested', 'fnWithProps', 'extra'], 'call', value('extra')],
  [['nested', 'fnWithProps', 'data'], 'get', value('function data')],
  [['nested', 'fnWithProps', 'name'], 'get', value('fnWithProps')],
  [['nested', 'fnWithProps', 'length'], 'get', value(2)],
  [['nested', 'fnWithProps', 'prototype'], 'get', value({})],
  [['nested', 'fnWithProps', 'call'], 'call', notImplemented('call')],
  [['nested', 'fnWithProps', 'bind'], 'call', notImplemented('bind')],

  // Through a Proxy: as the kind its prototype chain says.
  [['nested', 'proxyOfPlain', 'fn'], 'call', value('proxyOfPlain.fn')],
  [['nested', 'proxyOfTarget', 'method'], 'call', value('method')],
  [['nested', 'proxyOfTarget', 'ownFn'], 'call', notImplemented('ownFn')],

  // Through a stub or a service binding: the rest of the path is forwarded
  // to its target.
  [['nested', 'stub', 'method'], 'call', value('method')],
  [['nested', 'stub', 'ownFn'], 'call', notImplemented('ownFn')],
  [['nested', 'binding', 'method'], 'call', value('method')],
  [['nested', 'binding', 'ownFn'], 'call', notImplemented('ownFn')],

  // Past a stub or a binding, each name gives an RpcProperty, which a path
  // passes through. An RpcProperty that was not reached through one stops
  // the path, but as the last name it is called like any function.
  [['nested', 'stub', 'nested', 'fn'], 'call', value('nested.fn')],
  [['nested', 'binding', 'nested', 'fn'], 'call', value('nested.fn')],
  [['nested', 'property'], 'call', value('method')],
  [['nested', 'property', 'x'], 'call', notImplemented('property')],
];

export const nestedPathsFromEntrypoint = {
  async test(controller, env) {
    const id = env.ACTOR.idFromName('nested');
    // The entrypoint's reserved names apply at every step, including on an
    // RpcTarget or a stub reached through it, which reserve fewer names when
    // called directly. Pinned oddity 2 (bug?) in AGENTS.md.
    const rows = [
      ...kNestedRows,
      [['nested', 'fetch'], 'call', reserved('fetch')],
      [['nested', 'target', 'fetch'], 'call', reserved('fetch')],
      [['nested', 'target', 'alarm'], 'call', reserved('alarm')],
      [['nested', 'stub', 'fetch'], 'call', reserved('fetch')],
      [['nested', 'binding', 'fetch'], 'call', reserved('fetch')],
    ];
    await checkTable('WorkerEntrypoint', () => env.ENTRY, rows);
    await checkTable('DurableObject', () => env.ACTOR.get(id), rows);
  },
};

export const nestedPathsFromRpcTarget = {
  async test() {
    await checkTable('RpcTarget', () => new RpcStub(new Target()), [
      ...kNestedRows,
      [['nested', 'fetch'], 'call', value('nested.fetch')],
      [['nested', 'target', 'fetch'], 'call', value('fetch')],
      [['nested', 'target', 'alarm'], 'call', value('alarm')],
      [['nested', 'stub', 'fetch'], 'call', value('fetch')],
      // A service binding's own methods, such as fetch(), are prototype
      // properties, so they are called on the binding itself, in this
      // Worker: this fetch() sends an HTTP request that the Entry's fetch
      // handler answers, rather than an RPC call. Pinned oddity 9 (bug?) in
      // AGENTS.md.
      [['nested', 'binding', 'fetch'], 'call', 'Response 200', ['http://x/']],
    ]);
  },
};
