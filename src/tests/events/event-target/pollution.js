// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// EventTarget under a polluted environment. The user's options and
// listener objects are read with [[Get]], so inherited members count, as
// does an on<type> function on Object.prototype; nothing else is read from
// Object.prototype, and no patchable built-in is used.

import { deepStrictEqual, strictEqual } from 'node:assert';

// Defines the entries on Object.prototype; returns a function removing them.
function pollute(entries) {
  for (const key of Reflect.ownKeys(entries)) {
    Object.defineProperty(Object.prototype, key, {
      __proto__: null,
      value: entries[key],
      configurable: true,
      writable: true,
    });
  }
  return () => {
    for (const key of Reflect.ownKeys(entries)) {
      Reflect.deleteProperty(Object.prototype, key);
    }
  };
}

function withPollution(entries, fn) {
  const restore = pollute(entries);
  try {
    return fn();
  } finally {
    restore();
  }
}

export const inheritedOptionsAreRead = {
  test() {
    const target = new EventTarget();
    let calls = 0;
    const listener = () => calls++;
    withPollution({ once: true, capture: true }, () => {
      target.addEventListener('x', listener, {});
    });
    target.removeEventListener('x', listener);
    target.dispatchEvent(new Event('x'));
    target.dispatchEvent(new Event('x'));
    strictEqual(calls, 1);
  },
};

// Boolean options, a function listener and no on<type> function read
// nothing.
export const nothingElseIsRead = {
  test() {
    const target = new EventTarget();
    const log = [];
    const listener = () => log.push('listener');
    const event = new Event('x', { cancelable: true });
    withPollution(
      {
        once: true,
        passive: true,
        signal: AbortSignal.abort(),
        handleEvent: () => log.push('handleEvent'),
        get: () => log.push('get'),
        set: () => log.push('set'),
        value: 'value',
        writable: false,
      },
      () => {
        target.addEventListener('x', listener, false);
        target.addEventListener('y', listener);
        target.addEventListener('x', (e) => e.preventDefault());
        target.dispatchEvent(event);
        target.dispatchEvent(new Event('x'));
        target.dispatchEvent(new Event('y'));
      }
    );
    strictEqual(event.defaultPrevented, true);
    deepStrictEqual(log, ['listener', 'listener', 'listener']);
  },
};

export const inheritedHandleEventIsUsed = {
  test() {
    const target = new EventTarget();
    const log = [];
    const object = {};
    withPollution(
      {
        handleEvent() {
          log.push(this);
        },
      },
      () => target.addEventListener('x', object)
    );
    target.dispatchEvent(new Event('x'));
    deepStrictEqual(log, [object]);
  },
};

export const inheritedOnPropertyIsCalled = {
  test() {
    const log = [];
    withPollution({ onpolluted: (e) => log.push(e.type) }, () => {
      new EventTarget().dispatchEvent(new Event('polluted'));
    });
    deepStrictEqual(log, ['polluted']);
  },
};

export const patchedBuiltinsAreNotUsed = {
  test() {
    const saved = {
      mapGet: Map.prototype.get,
      mapSet: Map.prototype.set,
      push: Array.prototype.push,
      splice: Array.prototype.splice,
      indexOf: Array.prototype.indexOf,
      iterator: Array.prototype[Symbol.iterator],
      apply: Reflect.apply,
      defineProperty: Object.defineProperty,
    };
    const fail = () => {
      throw new Error('patched built-in');
    };
    const log = [];
    const target = new EventTarget();
    const controller = new AbortController();
    Map.prototype.get = fail;
    Map.prototype.set = fail;
    Array.prototype.push = fail;
    Array.prototype.splice = fail;
    Array.prototype.indexOf = fail;
    Array.prototype[Symbol.iterator] = fail;
    Reflect.apply = fail;
    Object.defineProperty = fail;
    let result;
    try {
      const listener = () => log.unshift('listener');
      target.addEventListener('x', listener);
      target.addEventListener('x', () => log.unshift('once'), { once: true });
      target.addEventListener('x', () => log.unshift('signal'), {
        signal: controller.signal,
      });
      target.addEventListener('x', {
        handleEvent: () => log.unshift('object'),
      });
      result = target.dispatchEvent(new Event('x'));
      target.removeEventListener('x', listener);
      controller.abort();
      target.dispatchEvent(new Event('x'));
    } finally {
      Map.prototype.get = saved.mapGet;
      Map.prototype.set = saved.mapSet;
      Array.prototype.push = saved.push;
      Array.prototype.splice = saved.splice;
      Array.prototype.indexOf = saved.indexOf;
      Array.prototype[Symbol.iterator] = saved.iterator;
      Reflect.apply = saved.apply;
      Object.defineProperty = saved.defineProperty;
    }
    strictEqual(result, true);
    deepStrictEqual(log, ['object', 'object', 'signal', 'once', 'listener']);
  },
};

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

// Adding, removing and dispatching to more listeners than the 16 the
// TypeScript EventTarget keeps in a list without an index (18, then a once
// listener, one with a signal and an on<type> property) runs neither. The
// listeners log to a string, since an array's elements would run the
// accessors.
export const hostileArraysAreNotUsed = {
  test() {
    const target = new EventTarget();
    const controller = new AbortController();
    let order = '';
    const listeners = [];
    for (let i = 0; i < 18; i++) {
      const name = String.fromCharCode(97 + i);
      listeners.push(() => {
        order += name;
      });
    }
    const hits = withHostileArrays(() => {
      for (let i = 0; i < 18; i++) {
        target.addEventListener('x', listeners[i], i % 3 === 0);
      }
      target.addEventListener(
        'x',
        () => {
          order += 'O';
        },
        { once: true }
      );
      target.addEventListener(
        'x',
        () => {
          order += 'S';
        },
        { signal: controller.signal }
      );
      target.onx = () => {
        order += 'P';
      };
      target.dispatchEvent(new Event('x'));
      target.removeEventListener('x', listeners[1]);
      target.removeEventListener('x', listeners[0], true);
      controller.abort();
      target.dispatchEvent(new Event('x'));
    });
    strictEqual(hits, 0);
    strictEqual(order, 'adgjmpPbcefhiklnoqrOS' + 'dgjmpPcefhiklnoqr');
  },
};
