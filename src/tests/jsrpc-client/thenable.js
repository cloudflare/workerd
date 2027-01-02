// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// RpcPromise and RpcProperty as thenables: what then(), catch() and
// finally() accept and return, how many calls awaiting sends, which value
// each await gives, and how many microtasks it takes.

import { RpcPromise } from 'cloudflare:workers';
import {
  checkRows,
  checkSyncOutcomes,
  describeError,
  describeValue,
  ticksToSettle,
} from 'helpers';
import { takeSeen } from 'fixtures';

const noop = () => {};

// then(), catch() and finally() return a native Promise, and require their
// handlers to be functions, unlike a native Promise's.
export const thenArguments = {
  async test(controller, env) {
    const counter = await env.ENTRY.counter(1);
    const promise = counter.increment();
    const property = counter.value;
    const rows = [];
    for (const [kind, cppName, thenable] of [
      ['promise', 'JsRpcPromise', () => promise],
      ['property', 'JsRpcProperty', () => property],
    ]) {
      // The message names the C++ class.
      const notAFunction = (method, n) =>
        `throws TypeError: Failed to execute '${method}' on '${cppName}': ` +
        `parameter ${n} is not of type 'Function'.`;
      rows.push(
        [`${kind}.then(f)`, () => thenable().then(noop), 'Promise'],
        [`${kind}.then(f, g)`, () => thenable().then(noop, noop), 'Promise'],
        [
          `${kind}.then(f, undefined)`,
          () => thenable().then(noop, undefined),
          'Promise',
        ],
        [`${kind}.then()`, () => thenable().then(), notAFunction('then', 1)],
        [
          `${kind}.then(undefined, g)`,
          () => thenable().then(undefined, noop),
          notAFunction('then', 1),
        ],
        [
          `${kind}.then(null)`,
          () => thenable().then(null),
          notAFunction('then', 1),
        ],
        [
          `${kind}.then(f, null)`,
          () => thenable().then(noop, null),
          notAFunction('then', 2),
        ],
        [`${kind}.then(1)`, () => thenable().then(1), notAFunction('then', 1)],
        [`${kind}.catch(g)`, () => thenable().catch(noop), 'Promise'],
        [`${kind}.catch()`, () => thenable().catch(), notAFunction('catch', 1)],
        [`${kind}.finally(f)`, () => thenable().finally(noop), 'Promise'],
        [
          `${kind}.finally()`,
          () => thenable().finally(),
          notAFunction('finally', 1),
        ]
      );
    }
    checkSyncOutcomes('thenArguments', rows);
    await promise;
    takeSeen();
    counter[Symbol.dispose]();
  },
};

// An RpcPromise sends its call once, however often it is awaited, and gives
// the same value each time. An RpcProperty sends a property read each time
// then(), catch() or finally() is called on it, so each await gives a new
// value.
export const awaitingTwice = {
  async test(controller, env) {
    const counter = await env.ENTRY.counter(1);
    takeSeen();

    const promise = counter.increment();
    const first = await promise;
    const second = await promise;
    await promise.then(noop);
    await promise.catch(noop);
    await promise.finally(noop);
    const promiseSeen = takeSeen().join(', ');

    const property = counter.value;
    await property;
    await property;
    await property.then(noop);
    await property.catch(noop);
    await property.finally(noop);
    const propertySeen = takeSeen().join(', ');

    const dataPromise = env.ENTRY.data();
    const dataProperty = env.ENTRY.nested;

    checkRows('awaitingTwice', [
      ['promise values', `${first}, ${second}`, '2, 2'],
      ['promise calls', promiseSeen, 'increment(1)'],
      [
        'property reads',
        propertySeen,
        'get value, get value, get value, get value, get value',
      ],
      [
        'the same object from each await of a promise',
        String((await dataPromise) === (await dataPromise)),
        'true',
      ],
      [
        'a new object from each await of a property',
        String((await dataProperty) === (await dataProperty)),
        'false',
      ],
    ]);
    counter[Symbol.dispose]();
  },
};

// What awaiting gives: a thenable adopts the RpcPromise's result, and a
// stub, a binding and a Durable Object stub are not thenables.
export const adoption = {
  async test(controller, env) {
    const counter = await env.ENTRY.counter(1);
    const actor = env.ACTOR.get(env.ACTOR.idFromName('thenable'));
    const promise = env.ENTRY.number();
    const resolved = Promise.resolve(promise);
    const rows = [
      ['await stub', String((await counter) === counter), 'true'],
      ['await binding', String((await env.ENTRY) === env.ENTRY), 'true'],
      ['await actor', String((await actor) === actor), 'true'],
      [
        'Promise.resolve(promise) !== promise',
        String(resolved !== promise),
        'true',
      ],
      ['instanceof Promise', String(promise instanceof Promise), 'false'],
      ['Promise.resolve(promise)', describeValue(await resolved), '42'],
      [
        'Promise.all',
        describeValue(await Promise.all([promise, counter.value])),
        '[42, 1]',
      ],
      [
        'an async function returning an RpcPromise',
        describeValue(await (async () => env.ENTRY.number())()),
        '42',
      ],
      [
        'an async function returning a stub',
        String((await (async () => counter)()) === counter),
        'true',
      ],
    ];
    checkRows('adoption', rows);
    counter[Symbol.dispose]();
  },
};

// Handlers see what a native promise's would: catch() the error, finally()
// no argument, passing the value or the error through.
export const handlers = {
  async test(controller, env) {
    const rows = [];
    const rejected = env.ENTRY.throwing('rangeError');
    rows.push(
      [
        'catch',
        await rejected.catch(describeError),
        'RangeError: a RangeError',
      ],
      [
        'then(f, g) on a rejection',
        await rejected.then(() => 'fulfilled', describeError),
        'RangeError: a RangeError',
      ],
      [
        'finally passes a rejection through',
        await rejected.finally(noop).catch(describeError),
        'RangeError: a RangeError',
      ]
    );
    const fulfilled = env.ENTRY.number();
    let finallyArgs;
    rows.push(
      [
        'finally passes the value through',
        describeValue(
          await fulfilled.finally((...args) => {
            finallyArgs = args;
          })
        ),
        '42',
      ],
      ['finally arguments', describeValue(finallyArgs), '[]']
    );
    const property = env.ENTRY.nested.missing;
    rows.push([
      'a property read rejecting',
      await property.catch(describeError),
      'TypeError: The RPC receiver does not implement the method "missing".',
    ]);
    checkRows('handlers', rows);
  },
};

// The microtasks before an await settles, counted from the await. The counts
// are V8's for a thenable that is not a native promise and delegates to one;
// an implementation returning a native promise, or chaining another, would
// change them.
export const microtasks = {
  async test(controller, env) {
    const promise = env.ENTRY.number();
    await promise;
    const rejected = env.ENTRY.throwing('rangeError');
    await rejected.catch(noop);
    checkRows('microtasks', [
      [
        'a settled native promise',
        String(await ticksToSettle(Promise.resolve(1))),
        '1',
      ],
      ['a settled RpcPromise', String(await ticksToSettle(promise)), '3'],
      ['a rejected RpcPromise', String(await ticksToSettle(rejected)), '3'],
      [
        'then() of a settled RpcPromise',
        String(await ticksToSettle(promise.then(noop))),
        '1',
      ],
      [
        'Promise.resolve() of a settled RpcPromise',
        String(await ticksToSettle(Promise.resolve(promise))),
        '2',
      ],
    ]);

    // Handlers registered on a settled RpcPromise run in registration order,
    // interleaved with those of native promises as theirs would be.
    const order = [];
    const native = Promise.resolve();
    promise.then(() => order.push('rpc 1'));
    native.then(() => order.push('native'));
    promise.then(() => order.push('rpc 2'));
    await promise.then(noop);
    checkRows('microtask order', [
      ['order', order.join(', '), 'rpc 1, native, rpc 2'],
      ['RpcPromise type', String(promise instanceof RpcPromise), 'true'],
    ]);
  },
};
