// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// The shapes of a call: reading a property, calling it, a path of names,
// calls pipelined on a pending result, calling a result, and the limit on a
// path's length.

import { RpcStub } from 'cloudflare:workers';
import {
  awaitAtEnd,
  checkOutcomes,
  checkRows,
  checkSyncOutcomes,
  describeValue,
  kTooDeep,
  notAFunction,
  notImplemented,
} from 'helpers';

export const callShapes = {
  async test(controller, env) {
    const counter = await env.ENTRY.counter(1);
    await checkOutcomes('callShapes', [
      ['stub.x()', () => env.ENTRY.add(1, 2), '3'],
      ['stub.x() returning nothing', () => env.ENTRY.nothing(), 'undefined'],
      ['await stub.x', () => env.ENTRY.prop, '"prop"'],
      ['stub.x.y.z()', () => env.ENTRY.nested.deep.triple(2), '6'],
      ['await stub.x.y', () => env.ENTRY.nested.value, '"nested"'],
      ['stub.x().y()', () => env.ENTRY.counter(1).increment(2), '3'],
      [
        '(await stub.x()).y()',
        async () => (await env.ENTRY.counter(1)).increment(2),
        '3',
      ],
      ['stub.x().y.z()', () => env.ENTRY.holder(1).counter.increment(), '2'],
      [
        'stub.x().y.z.w()',
        () => env.ENTRY.holder(1).nested.deep.triple(3),
        '9',
      ],
      ['await stub.x().y', () => env.ENTRY.holder(1).value, '1'],
      ['stub.x()() (a function)', () => env.ENTRY.fn()(2), '6'],
      ['await stub.x().y (a function)', () => env.ENTRY.fn().extra, '"extra"'],
      [
        'stub.x()() (a number)',
        () => env.ENTRY.number()(),
        notAFunction('(this)'),
      ],
      [
        'stub.x()() (a plain object)',
        () => env.ENTRY.data()(),
        notAFunction('(this)'),
      ],
      [
        'stub.x()() (an RpcTarget)',
        () => env.ENTRY.counter(1)(),
        notAFunction('(this)'),
      ],
      [
        'RpcStub of a function, called',
        async () => (await env.ENTRY.fn())(2),
        '6',
      ],
      [
        'RpcStub of an RpcTarget, called',
        () => counter(),
        notAFunction('(this)'),
      ],
      [
        'a property torn off its stub',
        () => {
          const increment = counter.increment;
          return increment(10);
        },
        '11',
      ],
      [
        'Reflect.apply on a property',
        () => Reflect.apply(counter.increment, null, [10]),
        '21',
      ],
      // `call`, `apply` and `bind` are names like any other, sent over RPC.
      [
        'property.call(null, 1)',
        () => counter.increment.call(null, 1),
        notImplemented('call'),
      ],
      [
        'property.bind(null)',
        () => counter.increment.bind(null),
        notImplemented('bind'),
      ],
      ['new property()', () => new counter.increment(1), '22'],
    ]);
    counter[Symbol.dispose]();
  },
};

// A service binding and a Durable Object stub are not callable.
export const notCallable = {
  async test(controller, env) {
    const binding = env.ENTRY;
    const actor = env.ACTOR.get(env.ACTOR.idFromName('calls'));
    checkSyncOutcomes('notCallable', [
      [
        'binding()',
        () => binding(),
        'throws TypeError: binding is not a function',
      ],
      ['actor()', () => actor(), 'throws TypeError: actor is not a function'],
    ]);
  },
};

// How the arguments a caller passes arrive, as the callee sees them.
export const argumentsArrive = {
  async test(controller, env) {
    await checkOutcomes('argumentsArrive', [
      ['no arguments', () => env.ENTRY.echo(), '[]'],
      ['undefined', () => env.ENTRY.echo(undefined), '[undefined]'],
      ['holes', () => env.ENTRY.echo(1, undefined, 3), '[1, undefined, 3]'],
      [
        'through a property path',
        () => env.ENTRY.counter(1).echo(1, 2),
        '[1, 2]',
      ],
      ['called promise', () => env.ENTRY.fn()(1, 2), '3'],
    ]);
  },
};

function chain(start, length) {
  let current = start;
  for (let i = 0; i < length; i++) current = current[`p${i}`];
  return current;
}

// A property's depth counts the names below a stub, a binding or a promise.
// Reading a name below the 64th throws, as does `in`, which also asks the
// wildcard property. A promise starts a new count.
export const pathDepth = {
  async test(controller, env) {
    const counter = await env.ENTRY.counter(1);
    const deepest = chain(counter, 65);
    const promise = env.ENTRY.counter(1);
    checkSyncOutcomes('pathDepth', [
      ['65 names below a stub', () => chain(counter, 65), 'RpcProperty'],
      ['66 names below a stub', () => chain(counter, 66), `throws ${kTooDeep}`],
      ['65 names below a binding', () => chain(env.ENTRY, 65), 'RpcProperty'],
      [
        '66 names below a binding',
        () => chain(env.ENTRY, 66),
        `throws ${kTooDeep}`,
      ],
      [
        '66 names below a promise',
        () => chain(promise, 66),
        `throws ${kTooDeep}`,
      ],
      [
        '65 names below a promise below 65 names',
        () => {
          const call = chain(counter, 65)();
          awaitAtEnd(call);
          return chain(call, 65);
        },
        'RpcProperty',
      ],
      ["'x' in the 65th name", () => 'x' in deepest, `throws ${kTooDeep}`],
      ["'then' in the 65th name", () => 'then' in deepest, 'true'],
      ['the 65th name.then', () => typeof deepest.then, '"function"'],
    ]);
    await checkOutcomes('pathDepth calls', [
      ['calling 65 names', () => chain(counter, 65)(), notImplemented('p0')],
      ['reading 65 names', () => chain(counter, 65), notImplemented('p0')],
    ]);
    counter[Symbol.dispose]();
    (await promise)[Symbol.dispose]();
  },
};

// A local RpcStub (`new RpcStub(object)`) goes through the same client, so
// the shapes hold for it as for a remote one.
export const localStub = {
  async test() {
    const stub = new RpcStub({
      value: 1,
      nested: { fn: (x) => x + 1 },
      make: () => ({ inner: { fn: () => 'inner' } }),
    });
    await checkOutcomes('localStub', [
      ['await stub.x', () => stub.value, '1'],
      ['stub.x.y()', () => stub.nested.fn(1), '2'],
      ['stub.x().y.z()', () => stub.make().inner.fn(), '"inner"'],
      ['stub.missing()', () => stub.missing(), notImplemented('missing')],
    ]);
    const copy = stub.dup();
    checkRows('localStub sync', [
      ['typeof', typeof stub, 'function'],
      ['describe', describeValue(stub), 'RpcStub'],
      ['dup', describeValue(copy), 'RpcStub'],
    ]);
    copy[Symbol.dispose]();
    stub[Symbol.dispose]();
  },
};
