// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Shared by more than one behavior module.

import { ok, strictEqual, throws } from 'node:assert';

// A property descriptor's attributes as a short string: its kind ('data'
// or 'accessor'), then w, e and c for writable, enumerable and
// configurable.
export function attributes(descriptor) {
  return [
    'value' in descriptor ? 'data' : 'accessor',
    descriptor.writable ? 'w' : '',
    descriptor.enumerable ? 'e' : '',
    descriptor.configurable ? 'c' : '',
  ].join('');
}

// Event's attributes, in the order JSG registers them, which is the order
// of Event.prototype's own keys.
export const kAttributes = [
  'type',
  'eventPhase',
  'composed',
  'bubbles',
  'cancelable',
  'defaultPrevented',
  'returnValue',
  'currentTarget',
  'target',
  'srcElement',
  'timeStamp',
  'isTrusted',
  'cancelBubble',
];

// The 'open' event of an EventSource connected to this worker's own server
// (main.js), which the listener closes, so that it fires nothing else.
// Returns the source, the event, and the event's own keys as the listener
// saw them.
export function openEvent(env) {
  const source = new EventSource('http://example.org/', {
    fetcher: env.subrequest,
  });
  return new Promise((resolve) => {
    source.addEventListener(
      'open',
      (event) => {
        source.close();
        resolve({ source, event, ownKeysInListener: Reflect.ownKeys(event) });
      },
      { once: true }
    );
  });
}

// The own properties an event has for Event's attributes, which follow the
// flags: every attribute, in the reverse of JSG's order, without
// workers_api_getters_setters_on_prototype, and isTrusted under
// pedantic_wpt.
export function eventOwnKeys({ gettersOnPrototype, pedanticWpt }) {
  if (!gettersOnPrototype) return [...kAttributes].reverse();
  return pedanticWpt ? ['isTrusted'] : [];
}

// A key as a string: a symbol's description.
export function keyName(key) {
  return typeof key === 'symbol' ? key.description : key;
}

// JSG's TypeErrors for a constructor called without `new`, without its type,
// and with a dictionary that is not an object.
export function calledWithoutNew(name) {
  return {
    name: 'TypeError',
    message:
      `Failed to construct '${name}': Please use the 'new' operator, ` +
      'this object constructor cannot be called as a function.',
  };
}

export function typeMissing(name) {
  return {
    name: 'TypeError',
    message: `Failed to construct '${name}': constructor parameter 1 is not of type 'string'.`,
  };
}

export function initNotAnObject(name, dictionary) {
  return {
    name: 'TypeError',
    message: `Failed to construct '${name}': constructor parameter 2 is not of type '${dictionary}'.`,
  };
}

// JSG's TypeError for a member called on a receiver of the wrong type.
export const illegalInvocation = {
  name: 'TypeError',
  message:
    'Illegal invocation: function called with incorrect `this` reference. ' +
    'See https://developers.cloudflare.com/workers/observability/errors/' +
    '#illegal-invocation-errors for details.',
};

// JSG's TypeError for an int out of range.
const kIntOutOfRange = {
  name: 'TypeError',
  message:
    'Value out of range. Must be between -2147483648 and 2147483647 ' +
    '(inclusive).',
};

// Checks that `convert` takes a value as JSG converts a C++ int: ToNumber,
// NaN and the infinities as 0, truncated, and a TypeError outside the int32
// range.
export function checkIntConversion(convert) {
  const cases = [
    [1.9, 1],
    [-1.9, -1],
    ['12', 12],
    ['abc', 0],
    [NaN, 0],
    [Infinity, 0],
    [-Infinity, 0],
    [2 ** 31 - 1, 2 ** 31 - 1],
    [-(2 ** 31), -(2 ** 31)],
    [true, 1],
    [null, 0],
    [{ valueOf: () => 3 }, 3],
    [65536, 65536],
    [-1, -1],
    [[], 0],
    [[7], 7],
    [{}, 0],
  ];
  for (const [value, expected] of cases) {
    strictEqual(convert(value), expected, String(value));
  }
  ok(Object.is(convert(-0), 0));
  for (const value of [2 ** 31, -(2 ** 31) - 1, 2 ** 32 + 5, 1e20]) {
    throws(() => convert(value), kIntOutOfRange);
  }
  throws(() => convert(Symbol('s')), {
    name: 'TypeError',
    message: 'Cannot convert a Symbol value to a number',
  });
  throws(() => convert(1n), {
    name: 'TypeError',
    message: 'Cannot convert a BigInt value to a number',
  });
  const error = new RangeError('valueOf');
  throws(
    () =>
      convert({
        valueOf() {
          throw error;
        },
      }),
    (e) => e === error
  );
}

// Resolves with the 'close' event that `a` fires when `b` closes with
// `code` and `reason`, and the event's own keys as the listener saw them.
// Both ends are closed afterwards.
export async function closeEvent(code, reason) {
  const [a, b] = Object.values(new WebSocketPair());
  a.accept();
  b.accept();
  const { promise, resolve } = Promise.withResolvers();
  a.addEventListener('close', (event) => {
    resolve({ event, ownKeysInListener: Reflect.ownKeys(event) });
  });
  b.close(code, reason);
  const result = await promise;
  a.close(code, reason);
  return { ...result, target: a };
}
