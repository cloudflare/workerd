// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// AbortSignal under a polluted Array.prototype: its abort algorithms, the
// links between dependent signals and their sources, AbortSignal.any()'s
// argument and the abort steps run no accessor and no `constructor` that
// user code puts on Array.prototype.

import { strictEqual } from 'node:assert';

// Runs fn with accessors for the indices 0 to 31 on Array.prototype, and an
// Array.prototype.constructor whose species makes the arrays that
// Array.prototype.slice() and splice() make from an ordinary array. Returns
// how many times any of them ran.
function withHostileArrays(fn) {
  let hits = 0;
  const saved = Object.getOwnPropertyDescriptor(Array.prototype, 'constructor');
  function Hijacked(length) {
    hits++;
    return new Array(length);
  }
  Hijacked[Symbol.species] = Hijacked;
  for (let i = 0; i < 32; i++) {
    Object.defineProperty(Array.prototype, i, {
      __proto__: null,
      configurable: true,
      get() {
        hits++;
        return undefined;
      },
      set() {
        hits++;
      },
    });
  }
  Object.defineProperty(Array.prototype, 'constructor', {
    __proto__: null,
    ...saved,
    value: Hijacked,
  });
  try {
    fn();
  } finally {
    for (let i = 0; i < 32; i++) Reflect.deleteProperty(Array.prototype, i);
    Object.defineProperty(Array.prototype, 'constructor', saved);
  }
  return hits;
}

// Two dependent signals of one source, twenty listeners added with one
// of them, enough that the signal sweeps its abort algorithms for collected
// ones, and one of those removed again, then the source's abort. The
// listeners log to a string, since an array's elements would run the
// accessors.
export const hostileArraysAreNotUsed = {
  test() {
    let order = '';
    let dependentReason;
    let otherReason;
    const hits = withHostileArrays(() => {
      const first = new AbortController();
      const second = new AbortController();
      const dependent = AbortSignal.any([
        first.signal,
        second.signal,
        first.signal,
      ]);
      const other = AbortSignal.any([dependent, second.signal]);
      const target = new EventTarget();
      for (let i = 0; i < 20; i++) {
        const listener = () => {
          order += 'x';
        };
        target.addEventListener(`t${i}`, listener, { signal: dependent });
      }
      const removed = () => {
        order += 'r';
      };
      target.addEventListener('t0', removed, { signal: dependent });
      target.removeEventListener('t0', removed);
      first.signal.addEventListener('abort', () => {
        order += 'f';
      });
      dependent.addEventListener('abort', () => {
        order += 'd';
      });
      other.addEventListener('abort', () => {
        order += 'o';
      });
      first.abort('reason');
      for (let i = 0; i < 20; i++) target.dispatchEvent(new Event(`t${i}`));
      dependentReason = dependent.reason;
      otherReason = other.reason;
    });
    strictEqual(hits, 0);
    strictEqual(order, 'fdo');
    strictEqual(dependentReason, 'reason');
    strictEqual(otherReason, 'reason');
  },
};
