// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// The timer globals do not depend on anything user code can replace.
//
// While built-ins are replaced, this module uses only what it captured
// here, syntax, and index loops: no assertion, no iterator, no method of a
// built-in. Each test collects what happened and asserts once everything
// is restored.

import { ok, strictEqual } from 'node:assert';
import { afterTimer, kIllegalInvocation, notOfType } from 'helpers';
import { nodeJsCompatV2, substituteNullOnTypeError } from 'which-impl';

const { defineProperty, getOwnPropertyDescriptor, getPrototypeOf } = Object;
const { deleteProperty } = Reflect;

const kCalled = new Error('a replaced built-in was called');
const kHolder = {};
const kSymbol = Symbol('id');
const kThrowsForNotImmediate = nodeJsCompatV2 && !substituteNullOnTypeError;

function fail() {
  throw kCalled;
}

class Fake {
  constructor() {
    throw kCalled;
  }
}

// Replaces each `[object, key, value]` while `fn` runs.
function withReplaced(replacements, fn) {
  const saved = [];
  for (let i = 0; i < replacements.length; i++) {
    saved[i] = getOwnPropertyDescriptor(replacements[i][0], replacements[i][1]);
  }
  let replaced = 0;
  try {
    for (; replaced < replacements.length; replaced++) {
      defineProperty(replacements[replaced][0], replacements[replaced][1], {
        __proto__: null,
        value: replacements[replaced][2],
        writable: true,
        configurable: true,
      });
    }
    return fn();
  } finally {
    for (let i = replaced - 1; i >= 0; i--) {
      if (saved[i] === undefined) {
        deleteProperty(replacements[i][0], replacements[i][1]);
      } else {
        defineProperty(replacements[i][0], replacements[i][1], saved[i]);
      }
    }
  }
}

function caught(thrower) {
  try {
    thrower();
  } catch (error) {
    return error;
  }
  return undefined;
}

function setTimeoutMissing() {
  setTimeout();
}
function setTimeoutReceiver() {
  kHolder.setTimeout(() => {});
}
function clearTimeoutSymbol() {
  clearTimeout(kSymbol);
}
function clearImmediateNotImmediate() {
  clearImmediate({});
}

// Everything the globals do synchronously, and a timer that fires later
// with `argument`, collected without anything a test here replaces. Arrays
// are made whole, as literals: assigning an element would call a setter of
// Object.prototype's.
function exercise(fired, argument) {
  const id = setTimeout(() => {}, 1000, 1, 2);
  clearTimeout(id);
  const interval = setInterval(() => {}, 1000);
  clearInterval(interval);
  clearTimeout(1.5);
  clearTimeout('x');
  queueMicrotask(() => {});
  setTimeout(fired, 0, argument);
  if (nodeJsCompatV2) clearImmediate(setImmediate(() => {}, 1));
  return {
    results: [typeof id === 'number' && id > 0, interval === id + 1],
    errors: [
      caught(setTimeoutMissing),
      caught(setTimeoutReceiver),
      caught(clearTimeoutSymbol),
      kThrowsForNotImmediate ? caught(clearImmediateNotImmediate) : null,
    ],
  };
}

async function check(replacements) {
  kHolder.setTimeout = setTimeout;
  const argument = {};
  const { promise, resolve } = Promise.withResolvers();
  const { results, errors } = withReplaced(replacements, () =>
    exercise(resolve, argument)
  );
  strictEqual(results.length, 2);
  for (const result of results) strictEqual(result, true);
  const messages = [
    notOfType('setTimeout', 'function'),
    kIllegalInvocation,
    'Cannot convert a Symbol value to a number',
    notOfType('clearImmediate', 'Immediate'),
  ];
  strictEqual(errors[3] === null, !kThrowsForNotImmediate);
  for (let i = 0; i < (kThrowsForNotImmediate ? 4 : 3); i++) {
    ok(errors[i] !== kCalled, `error ${i}`);
    strictEqual(getPrototypeOf(errors[i]), TypeError.prototype);
    strictEqual(errors[i].message, messages[i]);
    // No frame of the runtime's, as when nothing is replaced.
    ok(!errors[i].stack.split('\n')[1].includes('workerd:'), errors[i].stack);
  }
  strictEqual(await promise, argument);
  await afterTimer(0);
}

export const unreplaced = {
  async test() {
    await check([]);
  },
};

export const replacedGlobals = {
  async test() {
    await check([
      [globalThis, 'TypeError', Fake],
      [globalThis, 'Error', Fake],
      [globalThis, 'Number', fail],
      [globalThis, 'Object', fail],
      [globalThis, 'Reflect', {}],
      [globalThis, 'Symbol', fail],
    ]);
  },
};

export const replacedStatics = {
  async test() {
    await check([
      [Error, 'captureStackTrace', fail],
      [Number, 'isSafeInteger', fail],
      [Object, 'defineProperty', fail],
      [Object, 'defineProperties', fail],
      [Object, 'getOwnPropertyDescriptor', fail],
      [Reflect, 'apply', fail],
      [Reflect, 'construct', fail],
      [Reflect, 'defineProperty', fail],
    ]);
  },
};

export const replacedPrototypeMethods = {
  async test() {
    const arrayIteratorPrototype = getPrototypeOf([][Symbol.iterator]());
    await check([
      [Function.prototype, 'call', fail],
      [Function.prototype, 'apply', fail],
      [Function.prototype, 'bind', fail],
      [Array.prototype, Symbol.iterator, fail],
      [Array.prototype, 'push', fail],
      [Array.prototype, 'slice', fail],
      [arrayIteratorPrototype, 'next', fail],
      [Number.prototype, 'valueOf', fail],
      [Object.prototype, 'valueOf', fail],
      [Object.prototype, 'toString', fail],
    ]);
  },
};

export const objectPrototypeAccessors = {
  async test() {
    // A getter or setter on Object.prototype for a property that an
    // internal record or descriptor would read or write.
    const keys = [
      'enumerable',
      'configurable',
      'writable',
      'value',
      'get',
      'set',
      'stack',
      '0',
      'length',
      'then',
    ];
    const saved = [];
    for (let i = 0; i < keys.length; i++) {
      saved[i] = getOwnPropertyDescriptor(Object.prototype, keys[i]);
    }
    let accessed = false;
    const argument = {};
    const { promise, resolve } = Promise.withResolvers();
    let outcome;
    try {
      for (let i = 0; i < keys.length; i++) {
        defineProperty(Object.prototype, keys[i], {
          __proto__: null,
          get() {
            accessed = true;
            return undefined;
          },
          set() {
            accessed = true;
          },
          configurable: true,
        });
      }
      outcome = exercise(resolve, argument);
    } finally {
      for (let i = 0; i < keys.length; i++) {
        if (saved[i] === undefined) {
          deleteProperty(Object.prototype, keys[i]);
        } else {
          defineProperty(Object.prototype, keys[i], saved[i]);
        }
      }
    }
    strictEqual(accessed, false);
    for (const result of outcome.results) strictEqual(result, true);
    strictEqual(await promise, argument);
  },
};
