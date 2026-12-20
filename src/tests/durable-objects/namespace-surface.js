// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// The shape of a namespace binding and its class: identity, own properties,
// prototype chain, method names, attributes, lengths and source text, the
// constructor, toString tag, util.inspect output, and receiver checks.

import { strictEqual } from 'node:assert';
import { inspect } from 'node:util';
import { env } from 'cloudflare:workers';
import {
  NS,
  chain,
  describeProperty,
  isConstructor,
  pinner,
  settle,
} from 'harness';

const METHODS = [
  'newUniqueId',
  'idFromName',
  'idFromString',
  'get',
  'getByName',
  'getExisting',
  'jurisdiction',
];

export const namespaceIdentity = {
  test(ctrl, handlerEnv) {
    // The handler's env and the importable env hold the same object.
    strictEqual(handlerEnv.NS, env.NS);
    strictEqual(env.NS, env.NS);
  },
};

export const namespaceShape = {
  test() {
    const pin = pinner(EXPECTED, 'namespaceShape');
    const proto = Object.getPrototypeOf(NS);
    pin('typeof', typeof NS);
    pin('own keys', Reflect.ownKeys(NS).map(String));
    pin('extensible', Object.isExtensible(NS));
    pin('chain', chain(NS));
    pin('prototype keys', Reflect.ownKeys(proto).map(String));
    // Symbol.toStringTag is described even where it is absent, so that the
    // legacy cell's overlay can say so.
    for (const key of new Set([
      ...Reflect.ownKeys(proto),
      Symbol.toStringTag,
    ])) {
      pin(`prototype ${String(key)}`, describeProperty(proto, key));
    }
    for (const name of METHODS) {
      const fn = proto[name];
      if (typeof fn !== 'function') continue;
      pin(`${name} source`, Function.prototype.toString.call(fn));
      pin(`${name} has prototype`, Object.hasOwn(fn, 'prototype'));
      pin(`${name} is a constructor`, isConstructor(fn));
    }
    pin('Object.prototype.toString', Object.prototype.toString.call(NS));
    pin('inspect', inspect(NS));
    pin.done();
  },
};

function newOutcome(fn) {
  try {
    new fn();
    return 'constructed';
  } catch (e) {
    return `${e.name}: ${e.message}`;
  }
}

export const namespaceConstructor = {
  test() {
    const pin = pinner(EXPECTED, 'namespaceConstructor');
    const ctor = Object.getPrototypeOf(NS).constructor;
    pin('name', ctor.name);
    pin('length', ctor.length);
    pin('prototype', describeProperty(ctor, 'prototype'));
    pin('own keys', Reflect.ownKeys(ctor).map(String));
    pin('new', newOutcome(ctor));
    let called;
    try {
      ctor();
      called = 'returned';
    } catch (e) {
      called = `${e.name}: ${e.message}`;
    }
    pin('call', called);
    pin('is a global', Object.hasOwn(globalThis, ctor.name));
    pin.done();
  },
};

// Every method on every kind of wrong receiver, as KV's wrongReceivers.
// Each method gets arguments it would accept on the binding.
export const namespaceReceivers = {
  async test(ctrl, handlerEnv, ctx) {
    const pin = pinner(EXPECTED, 'namespaceReceivers');
    const proto = Object.getPrototypeOf(NS);
    const id = NS.idFromName('a');
    const receivers = {
      undefined: undefined,
      null: null,
      number: 42,
      'plain object': {},
      prototype: proto,
      'object with the prototype': Object.create(proto),
      id,
      stub: NS.get(id),
      'Proxy of the binding': new Proxy(NS, {}),
      'object inheriting from the binding': Object.create(NS),
      'loopback class': ctx.exports.Child,
      'specialized class': ctx.exports.Child({}),
    };
    const methodArgs = {
      newUniqueId: [],
      idFromName: ['a'],
      idFromString: [id.toString()],
      get: [id],
      getByName: ['a'],
      getExisting: [id],
      jurisdiction: [],
    };
    for (const [method, args] of Object.entries(methodArgs)) {
      for (const [label, receiver] of Object.entries(receivers)) {
        pin(
          `${method} on ${label}`,
          await settle(() => proto[method].apply(receiver, args))
        );
      }
    }
    pin.done();
  },
};

const ILLEGAL_INVOCATION =
  'TypeError: Illegal invocation: function called with incorrect `this` reference. See https://developers.cloudflare.com/workers/observability/errors/#illegal-invocation-errors for details.';

const EXPECTED = {
  namespaceConstructor: {
    name: 'DurableObjectNamespace',
    length: 0,
    prototype: {
      writable: true,
      enumerable: false,
      configurable: false,
      value: 'object',
    },
    'own keys': ['length', 'name', 'prototype'],
    new: 'TypeError: Illegal constructor',
    call: 'TypeError: Illegal constructor',
    'is a global': false,
  },
  namespaceReceivers: {
    'newUniqueId on undefined': { threw: ILLEGAL_INVOCATION },
    'newUniqueId on null': { threw: ILLEGAL_INVOCATION },
    'newUniqueId on number': { threw: ILLEGAL_INVOCATION },
    'newUniqueId on plain object': { threw: ILLEGAL_INVOCATION },
    'newUniqueId on prototype': { threw: ILLEGAL_INVOCATION },
    'newUniqueId on object with the prototype': { threw: ILLEGAL_INVOCATION },
    'newUniqueId on id': { threw: ILLEGAL_INVOCATION },
    'newUniqueId on stub': { threw: ILLEGAL_INVOCATION },
    'newUniqueId on Proxy of the binding': { threw: ILLEGAL_INVOCATION },
    'newUniqueId on object inheriting from the binding': {
      threw: ILLEGAL_INVOCATION,
    },
    'newUniqueId on loopback class': { threw: ILLEGAL_INVOCATION },
    'newUniqueId on specialized class': { threw: ILLEGAL_INVOCATION },
    'idFromName on undefined': { threw: ILLEGAL_INVOCATION },
    'idFromName on null': { threw: ILLEGAL_INVOCATION },
    'idFromName on number': { threw: ILLEGAL_INVOCATION },
    'idFromName on plain object': { threw: ILLEGAL_INVOCATION },
    'idFromName on prototype': { threw: ILLEGAL_INVOCATION },
    'idFromName on object with the prototype': { threw: ILLEGAL_INVOCATION },
    'idFromName on id': { threw: ILLEGAL_INVOCATION },
    'idFromName on stub': { threw: ILLEGAL_INVOCATION },
    'idFromName on Proxy of the binding': { threw: ILLEGAL_INVOCATION },
    'idFromName on object inheriting from the binding': {
      threw: ILLEGAL_INVOCATION,
    },
    'idFromName on loopback class': { threw: ILLEGAL_INVOCATION },
    'idFromName on specialized class': { threw: ILLEGAL_INVOCATION },
    'idFromString on undefined': { threw: ILLEGAL_INVOCATION },
    'idFromString on null': { threw: ILLEGAL_INVOCATION },
    'idFromString on number': { threw: ILLEGAL_INVOCATION },
    'idFromString on plain object': { threw: ILLEGAL_INVOCATION },
    'idFromString on prototype': { threw: ILLEGAL_INVOCATION },
    'idFromString on object with the prototype': { threw: ILLEGAL_INVOCATION },
    'idFromString on id': { threw: ILLEGAL_INVOCATION },
    'idFromString on stub': { threw: ILLEGAL_INVOCATION },
    'idFromString on Proxy of the binding': { threw: ILLEGAL_INVOCATION },
    'idFromString on object inheriting from the binding': {
      threw: ILLEGAL_INVOCATION,
    },
    'idFromString on loopback class': { threw: ILLEGAL_INVOCATION },
    'idFromString on specialized class': { threw: ILLEGAL_INVOCATION },
    'get on undefined': { threw: ILLEGAL_INVOCATION },
    'get on null': { threw: ILLEGAL_INVOCATION },
    'get on number': { threw: ILLEGAL_INVOCATION },
    'get on plain object': { threw: ILLEGAL_INVOCATION },
    'get on prototype': { threw: ILLEGAL_INVOCATION },
    'get on object with the prototype': { threw: ILLEGAL_INVOCATION },
    'get on id': { threw: ILLEGAL_INVOCATION },
    'get on stub': { threw: ILLEGAL_INVOCATION },
    'get on Proxy of the binding': { threw: ILLEGAL_INVOCATION },
    'get on object inheriting from the binding': { threw: ILLEGAL_INVOCATION },
    'get on loopback class': { threw: ILLEGAL_INVOCATION },
    'get on specialized class': { threw: ILLEGAL_INVOCATION },
    'getByName on undefined': { threw: ILLEGAL_INVOCATION },
    'getByName on null': { threw: ILLEGAL_INVOCATION },
    'getByName on number': { threw: ILLEGAL_INVOCATION },
    'getByName on plain object': { threw: ILLEGAL_INVOCATION },
    'getByName on prototype': { threw: ILLEGAL_INVOCATION },
    'getByName on object with the prototype': { threw: ILLEGAL_INVOCATION },
    'getByName on id': { threw: ILLEGAL_INVOCATION },
    'getByName on stub': { threw: ILLEGAL_INVOCATION },
    'getByName on Proxy of the binding': { threw: ILLEGAL_INVOCATION },
    'getByName on object inheriting from the binding': {
      threw: ILLEGAL_INVOCATION,
    },
    'getByName on loopback class': { threw: ILLEGAL_INVOCATION },
    'getByName on specialized class': { threw: ILLEGAL_INVOCATION },
    'getExisting on undefined': { threw: ILLEGAL_INVOCATION },
    'getExisting on null': { threw: ILLEGAL_INVOCATION },
    'getExisting on number': { threw: ILLEGAL_INVOCATION },
    'getExisting on plain object': { threw: ILLEGAL_INVOCATION },
    'getExisting on prototype': { threw: ILLEGAL_INVOCATION },
    'getExisting on object with the prototype': { threw: ILLEGAL_INVOCATION },
    'getExisting on id': { threw: ILLEGAL_INVOCATION },
    'getExisting on stub': { threw: ILLEGAL_INVOCATION },
    'getExisting on Proxy of the binding': { threw: ILLEGAL_INVOCATION },
    'getExisting on object inheriting from the binding': {
      threw: ILLEGAL_INVOCATION,
    },
    'getExisting on loopback class': { threw: ILLEGAL_INVOCATION },
    'getExisting on specialized class': { threw: ILLEGAL_INVOCATION },
    'jurisdiction on undefined': { threw: ILLEGAL_INVOCATION },
    'jurisdiction on null': { threw: ILLEGAL_INVOCATION },
    'jurisdiction on number': { threw: ILLEGAL_INVOCATION },
    'jurisdiction on plain object': { threw: ILLEGAL_INVOCATION },
    'jurisdiction on prototype': { threw: ILLEGAL_INVOCATION },
    'jurisdiction on object with the prototype': { threw: ILLEGAL_INVOCATION },
    'jurisdiction on id': { threw: ILLEGAL_INVOCATION },
    'jurisdiction on stub': { threw: ILLEGAL_INVOCATION },
    'jurisdiction on Proxy of the binding': { threw: ILLEGAL_INVOCATION },
    'jurisdiction on object inheriting from the binding': {
      threw: ILLEGAL_INVOCATION,
    },
    'jurisdiction on loopback class': { threw: ILLEGAL_INVOCATION },
    'jurisdiction on specialized class': { threw: ILLEGAL_INVOCATION },
  },
  namespaceShape: {
    typeof: 'object',
    'own keys': [],
    extensible: true,
    chain: ['DurableObjectNamespace', 'Object'],
    'prototype keys': [
      'newUniqueId',
      'idFromName',
      'idFromString',
      'get',
      'getByName',
      'getExisting',
      'jurisdiction',
      'constructor',
      'Symbol(Symbol.toStringTag)',
      'Symbol(cloudflare:internal-class)',
      'Symbol(kResourceTypeInspect)',
    ],
    'prototype newUniqueId': {
      writable: true,
      enumerable: true,
      configurable: true,
      value: 'function newUniqueId/0',
    },
    'prototype idFromName': {
      writable: true,
      enumerable: true,
      configurable: true,
      value: 'function idFromName/1',
    },
    'prototype idFromString': {
      writable: true,
      enumerable: true,
      configurable: true,
      value: 'function idFromString/1',
    },
    'prototype get': {
      writable: true,
      enumerable: true,
      configurable: true,
      value: 'function get/1',
    },
    'prototype getByName': {
      writable: true,
      enumerable: true,
      configurable: true,
      value: 'function getByName/1',
    },
    'prototype getExisting': {
      writable: true,
      enumerable: true,
      configurable: true,
      value: 'function getExisting/1',
    },
    'prototype jurisdiction': {
      writable: true,
      enumerable: true,
      configurable: true,
      value: 'function jurisdiction/0',
    },
    'prototype constructor': {
      writable: true,
      enumerable: false,
      configurable: true,
      value: 'function DurableObjectNamespace/0',
    },
    'prototype Symbol(Symbol.toStringTag)': {
      writable: true,
      enumerable: false,
      configurable: true,
      value: 'DurableObjectNamespace',
    },
    'prototype Symbol(cloudflare:internal-class)': {
      writable: false,
      enumerable: false,
      configurable: false,
      value: 'symbol',
    },
    'prototype Symbol(kResourceTypeInspect)': {
      writable: false,
      enumerable: false,
      configurable: true,
      value: 'object',
    },
    'newUniqueId source': 'function newUniqueId() { [native code] }',
    'newUniqueId has prototype': false,
    'newUniqueId is a constructor': false,
    'idFromName source': 'function idFromName() { [native code] }',
    'idFromName has prototype': false,
    'idFromName is a constructor': false,
    'idFromString source': 'function idFromString() { [native code] }',
    'idFromString has prototype': false,
    'idFromString is a constructor': false,
    'get source': 'function get() { [native code] }',
    'get has prototype': false,
    'get is a constructor': false,
    'getByName source': 'function getByName() { [native code] }',
    'getByName has prototype': false,
    'getByName is a constructor': false,
    'getExisting source': 'function getExisting() { [native code] }',
    'getExisting has prototype': false,
    'getExisting is a constructor': false,
    'jurisdiction source': 'function jurisdiction() { [native code] }',
    'jurisdiction has prototype': false,
    'jurisdiction is a constructor': false,
    'Object.prototype.toString': '[object DurableObjectNamespace]',
    inspect: 'DurableObjectNamespace {}',
  },
  'namespaceShape:legacy': {
    'prototype keys': [
      'newUniqueId',
      'idFromName',
      'idFromString',
      'get',
      'getByName',
      'getExisting',
      'jurisdiction',
      'constructor',
      'Symbol(cloudflare:internal-class)',
      'Symbol(kResourceTypeInspect)',
    ],
    'prototype idFromName': {
      writable: true,
      enumerable: true,
      configurable: true,
      value: 'function idFromName/0',
    },
    'prototype idFromString': {
      writable: true,
      enumerable: true,
      configurable: true,
      value: 'function idFromString/0',
    },
    'prototype get': {
      writable: true,
      enumerable: true,
      configurable: true,
      value: 'function get/0',
    },
    'prototype getByName': {
      writable: true,
      enumerable: true,
      configurable: true,
      value: 'function getByName/0',
    },
    'prototype getExisting': {
      writable: true,
      enumerable: true,
      configurable: true,
      value: 'function getExisting/0',
    },
    'prototype Symbol(Symbol.toStringTag)': '<absent>',
    'Object.prototype.toString': '[object Object]',
  },
};
