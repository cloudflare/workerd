// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// User code that replaces built-ins changes nothing a constructor does. Each
// check takes one class's entry from helpers.js and a `ctx` it accepts, and
// restores what it replaced.

import { deepStrictEqual, strictEqual } from 'node:assert';
import { throwsTypeError, wrongTypeMessage } from 'helpers';

// Captured before withReplaced() replaces them.
const defineProperty = Object.defineProperty;
const getOwnPropertyDescriptor = Object.getOwnPropertyDescriptor;

function poison() {
  throw new Error('a replaced built-in was called');
}

// Replaces each of `targets`' named properties with poison() while `fn`
// runs.
function withReplaced(targets, fn) {
  const saved = [];
  for (const [object, key] of targets) {
    saved.push([object, key, getOwnPropertyDescriptor(object, key)]);
    defineProperty(object, key, {
      value: poison,
      writable: true,
      configurable: true,
    });
  }
  try {
    fn();
  } finally {
    for (const [object, key, descriptor] of saved) {
      defineProperty(object, key, descriptor);
    }
  }
}

export function replacedBuiltins(entry, ctx) {
  const C = entry.ctor;
  const env = { A: 1 };
  let instance;
  let error;
  withReplaced(
    [
      [Reflect, 'set'],
      [Reflect, 'apply'],
      [Object, 'defineProperty'],
      [Object, 'defineProperties'],
      [Function.prototype, 'call'],
      [Function.prototype, 'apply'],
      [Function.prototype, 'bind'],
      [Error, 'captureStackTrace'],
      [globalThis, 'TypeError'],
      [String.prototype, 'concat'],
    ],
    () => {
      instance = new C(ctx, env);
      try {
        new C();
      } catch (e) {
        error = e;
      }
    }
  );
  deepStrictEqual(Reflect.ownKeys(instance), ['ctx', 'env']);
  strictEqual(instance.env, env);
  throwsTypeError(
    () => {
      throw error;
    },
    wrongTypeMessage(entry, 1, entry.ctxType)
  );
}

// An accessor on Object.prototype runs, as for any assignment.
export function objectPrototypeAccessors(entry, ctx) {
  const seen = [];
  Object.defineProperty(Object.prototype, 'ctx', {
    set(value) {
      seen.push(value);
    },
    configurable: true,
  });
  try {
    const instance = new entry.ctor(ctx, {});
    strictEqual(seen.length, 1);
    strictEqual(seen[0], ctx);
    deepStrictEqual(Reflect.ownKeys(instance), ['env']);
  } finally {
    delete Object.prototype.ctx;
  }
}
