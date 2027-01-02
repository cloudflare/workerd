// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Pipelining on a result that is neither a plain object nor a stub: a
// primitive, or an object of another kind such as a Map, and a service
// binding. (A plain result is in plain-objects.js, an RpcTarget result in
// class-members.js.)

import { checkTable, notImplemented, reserved, value } from 'helpers';

const kRows = [
  [['foo'], 'call', notImplemented('foo')],
  [['foo'], 'get', notImplemented('foo')],
  [['toString'], 'call', notImplemented('toString')],
  [['size'], 'get', notImplemented('size')],
  [['constructor'], 'call', reserved('constructor')],
  [['dup'], 'call', reserved('dup')],
];

// The calls go to an empty plain object, which reserves the transient
// names. Pinned oddity 8 in AGENTS.md.
export const pipelinedNonPipelinable = {
  async test(controller, env) {
    await checkTable('pipelined number', () => env.FACTORY.number(), kRows);
    await checkTable('pipelined Map', () => env.FACTORY.map(), kRows);
  },
};

// A returned service binding is pipelined on with the prototype rule and the
// transient reserved names: a single name its wildcard property answers is
// forwarded to the bound entrypoint, which applies its own rules, and a name
// the binding defines itself is called on it here.
export const pipelinedServiceBinding = {
  async test(controller, env) {
    await checkTable('pipelined service binding', () => env.FACTORY.binding(), [
      [['method'], 'call', value('method')],
      // A path cannot continue past the RpcProperty a name gives, because
      // it was not reached through a stub or a binding on the path. Pinned
      // oddity 10 in AGENTS.md.
      [['nested', 'fn'], 'call', notImplemented('nested')],
      [['ownFn'], 'call', notImplemented('ownFn')],
      [['alarm'], 'call', reserved('alarm')],
      [['constructor'], 'call', reserved('constructor')],
      [['dup'], 'call', reserved('dup')],
      // Pinned oddity 9 (bug?) in AGENTS.md: the binding's own fetch()
      // sends an HTTP request that the Entry's fetch handler answers.
      [['fetch'], 'call', 'Response 200', ['http://x/']],
    ]);
  },
};
