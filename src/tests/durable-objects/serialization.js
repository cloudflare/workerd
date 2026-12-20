// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// RPC calls are wrapped in Promise.resolve(), since settle() recognizes a
// promise by its prototype's `then`, which an RpcPromise lacks.
//
// What structuredClone() and RPC do with a namespace, its prototype, an ID,
// a stub and the loopback bindings: either a value comes back, described, or
// the DataCloneError message is pinned in full.

import {
  NS,
  chain,
  className,
  describe,
  describeId,
  pinner,
  settle,
} from 'harness';

function describeClone(value) {
  if (
    value === null ||
    (typeof value !== 'object' && typeof value !== 'function')
  ) {
    return describe(value);
  }
  if (className(value) === 'DurableObjectId') {
    return { DurableObjectId: describeId(value) };
  }
  return { class: className(value), typeof: typeof value, chain: chain(value) };
}

function values(ctx) {
  return {
    namespace: NS,
    'namespace prototype': Object.getPrototypeOf(NS),
    id: NS.idFromName('a'),
    'ID prototype': Object.getPrototypeOf(NS.idFromName('a')),
    stub: NS.getByName('a'),
    'loopback namespace': ctx.exports.Counter,
    'loopback class': ctx.exports.Child,
    'specialized class': ctx.exports.Child({ props: { a: 1 } }),
  };
}

export const serialization = {
  async test(ctrl, env, ctx) {
    const pin = pinner(EXPECTED, 'serialization');
    const echo = NS.getByName('serialization');
    for (const [label, value] of Object.entries(values(ctx))) {
      pin(
        `structuredClone ${label}`,
        await settle(() => structuredClone(value), describeClone)
      );
      pin(
        `structuredClone nested ${label}`,
        await settle(() => structuredClone({ a: [value] }).a[0], describeClone)
      );
      pin(
        `RPC ${label}`,
        await settle(() => Promise.resolve(echo.echo(value)), describeClone)
      );
    }
    pin.done();
  },
};

const EXPECTED = {
  serialization: {
    'structuredClone namespace': {
      threw:
        'DOMException DataCloneError: Could not serialize object of type "DurableObjectNamespace". This type does not support serialization.',
    },
    'structuredClone nested namespace': {
      threw:
        'DOMException DataCloneError: Could not serialize object of type "DurableObjectNamespace". This type does not support serialization.',
    },
    'RPC namespace': {
      rejected:
        'DOMException DataCloneError: Could not serialize object of type "DurableObjectNamespace". This type does not support serialization.',
    },
    'structuredClone namespace prototype': {
      threw:
        'DOMException DataCloneError: function newUniqueId() { [native code] } could not be cloned.',
    },
    'structuredClone nested namespace prototype': {
      threw:
        'DOMException DataCloneError: function newUniqueId() { [native code] } could not be cloned.',
    },
    'RPC namespace prototype': {
      resolved: { class: 'Object', typeof: 'object', chain: ['Object'] },
    },
    'structuredClone id': {
      threw:
        'DOMException DataCloneError: Could not serialize object of type "DurableObjectId". This type does not support serialization.',
    },
    'structuredClone nested id': {
      threw:
        'DOMException DataCloneError: Could not serialize object of type "DurableObjectId". This type does not support serialization.',
    },
    'RPC id': {
      rejected:
        'DOMException DataCloneError: Could not serialize object of type "DurableObjectId". This type does not support serialization.',
    },
    'structuredClone ID prototype': {
      threw:
        'DOMException DataCloneError: function toString() { [native code] } could not be cloned.',
    },
    'structuredClone nested ID prototype': {
      threw:
        'DOMException DataCloneError: function toString() { [native code] } could not be cloned.',
    },
    'RPC ID prototype': {
      resolved: { class: 'Object', typeof: 'object', chain: ['Object'] },
    },
    'structuredClone stub': {
      threw:
        'DOMException DataCloneError: ServiceStub cannot be serialized in this context.',
    },
    'structuredClone nested stub': {
      threw:
        'DOMException DataCloneError: ServiceStub cannot be serialized in this context.',
    },
    'RPC stub': {
      resolved: {
        class: 'ServiceStub',
        typeof: 'object',
        chain: ['ServiceStub', 'Object'],
      },
    },
    'structuredClone loopback namespace': {
      threw:
        'DOMException DataCloneError: #<LoopbackDurableObjectNamespace> could not be cloned.',
    },
    'structuredClone nested loopback namespace': {
      threw:
        'DOMException DataCloneError: #<LoopbackDurableObjectNamespace> could not be cloned.',
    },
    'RPC loopback namespace': {
      rejected:
        'DOMException DataCloneError: Could not serialize object of type "LoopbackDurableObjectNamespace". This type does not support serialization.',
    },
    'structuredClone loopback class': {
      threw:
        'DOMException DataCloneError: #<LoopbackDurableObjectClass> could not be cloned.',
    },
    'structuredClone nested loopback class': {
      threw:
        'DOMException DataCloneError: #<LoopbackDurableObjectClass> could not be cloned.',
    },
    'RPC loopback class': {
      rejected:
        'DOMException DataCloneError: Could not serialize object of type "LoopbackDurableObjectClass". This type does not support serialization.',
    },
    'structuredClone specialized class': {
      threw:
        'DOMException DataCloneError: DurableObjectClass cannot be serialized in this context.',
    },
    'structuredClone nested specialized class': {
      threw:
        'DOMException DataCloneError: DurableObjectClass cannot be serialized in this context.',
    },
    'RPC specialized class': {
      resolved: {
        class: 'DurableObjectClass',
        typeof: 'object',
        chain: ['DurableObjectClass', 'Object'],
      },
    },
  },
};
