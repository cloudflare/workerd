// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// The receivers and arguments the timer globals accept, and how they convert
// them.

import { deepStrictEqual, strictEqual, throws } from 'node:assert';
import {
  afterTimer,
  kIllegalInvocation,
  kInstalledNames,
  kValidCall,
  noop,
  notOfType,
  recorder,
} from 'helpers';
import { nodeJsCompatV2 } from 'which-impl';

// The globals taking a callback first.
const kSchedulers = [
  'setTimeout',
  'setInterval',
  'queueMicrotask',
  ...(nodeJsCompatV2 ? ['setImmediate'] : []),
];

// The globals clearing a timer by its id.
const kClearers = ['clearTimeout', 'clearInterval'];

export const receiver = {
  test() {
    // undefined, null or the global; JSG rejects anything else.
    for (const name of kInstalledNames) {
      const fn = globalThis[name];
      const { args, undo } = kValidCall[name];
      undo(fn(...args));
      undo(fn.call(undefined, ...args));
      undo(fn.call(null, ...args));
      undo(fn.call(globalThis, ...args));
      for (const self of [{}, 1, 'self', Object.create(globalThis), fn]) {
        throws(() => fn.call(self, ...args), {
          name: 'TypeError',
          message: kIllegalInvocation,
        });
      }
    }
  },
};

export const receiverIsCheckedFirst = {
  test() {
    for (const name of kInstalledNames) {
      throws(() => globalThis[name].call({}), {
        name: 'TypeError',
        message: kIllegalInvocation,
      });
    }
    let converted = false;
    const delay = {
      valueOf() {
        converted = true;
        return 0;
      },
    };
    throws(() => setTimeout.call({}, noop, delay), TypeError);
    throws(() => clearTimeout.call({}, delay), TypeError);
    strictEqual(converted, false);
  },
};

export const missingArgument = {
  test() {
    for (const name of kSchedulers) {
      throws(() => globalThis[name](), {
        name: 'TypeError',
        message: notOfType(name, 'function'),
      });
    }
    for (const name of kClearers) {
      throws(() => globalThis[name](), {
        name: 'TypeError',
        message: notOfType(name, 'Number'),
      });
    }
    if (nodeJsCompatV2) {
      throws(() => clearImmediate(), {
        name: 'TypeError',
        message: notOfType('clearImmediate', 'Immediate or Value'),
      });
    }
  },
};

export const callbacksAreFunctions = {
  test() {
    // A string of code is not one, as in browsers.
    const values = [undefined, null, 'noop()', 1, true, {}, [], Symbol(), 1n];
    for (const name of kSchedulers) {
      for (const value of values) {
        throws(() => globalThis[name](value), {
          name: 'TypeError',
          message: notOfType(name, 'function'),
        });
      }
    }
    // Any function is, a class or a proxy of a function included.
    const id = setTimeout(new Proxy(noop, {}), 1000);
    clearTimeout(id);
    clearTimeout(setTimeout(class {}, 1000));
  },
};

export const callbackIsCheckedBeforeTheDelay = {
  test() {
    let converted = false;
    const delay = {
      valueOf() {
        converted = true;
        return 0;
      },
    };
    throws(() => setTimeout('noop()', delay), TypeError);
    throws(() => setInterval(null, delay), TypeError);
    strictEqual(converted, false);
  },
};

export const delaysAreConvertedOnce = {
  test() {
    // ToNumber(), once; the arguments after the delay are not converted.
    for (const name of ['setTimeout', 'setInterval']) {
      const calls = [];
      const delay = {
        valueOf() {
          calls.push('delay');
          return 1000;
        },
      };
      const argument = {
        valueOf() {
          calls.push('argument');
          return 0;
        },
      };
      clearTimeout(globalThis[name](noop, delay, argument));
      deepStrictEqual(calls, ['delay']);
      for (const value of [
        undefined,
        null,
        '10',
        ' 1e3 ',
        'x',
        true,
        [],
        [5],
        NaN,
        -1,
        Infinity,
        -Infinity,
        2 ** 53,
        1.5,
      ]) {
        clearTimeout(globalThis[name](noop, value));
      }
    }
  },
};

export const unconvertibleDelays = {
  test() {
    for (const name of ['setTimeout', 'setInterval']) {
      throws(() => globalThis[name](noop, Symbol()), {
        name: 'TypeError',
        message: 'Cannot convert a Symbol value to a number',
      });
      throws(() => globalThis[name](noop, 1n), {
        name: 'TypeError',
        message: 'Cannot convert a BigInt value to a number',
      });
      const thrown = new Error('valueOf');
      throws(
        () =>
          globalThis[name](noop, {
            valueOf() {
              throw thrown;
            },
          }),
        (error) => error === thrown
      );
      throws(() => globalThis[name](noop, Object.create(null)), {
        name: 'TypeError',
        message: 'Cannot convert object to primitive value',
      });
    }
  },
};

export const idsAreConvertedOnce = {
  test() {
    for (const name of kClearers) {
      let conversions = 0;
      globalThis[name]({
        valueOf() {
          conversions++;
          return 1;
        },
      });
      strictEqual(conversions, 1);
      // null and undefined clear nothing, and are not converted.
      globalThis[name](null);
      globalThis[name](undefined);
      throws(() => globalThis[name](Symbol()), {
        name: 'TypeError',
        message: 'Cannot convert a Symbol value to a number',
      });
      throws(() => globalThis[name](1n), {
        name: 'TypeError',
        message: 'Cannot convert a BigInt value to a number',
      });
    }
  },
};

export const idsThatNameNoTimer = {
  test() {
    // Ignored, as in browsers, rather than rejected.
    for (const name of kClearers) {
      for (const id of [
        0,
        -1,
        1.5,
        NaN,
        Infinity,
        -Infinity,
        2 ** 53,
        2 ** 64,
        -0,
        'x',
        '',
        {},
        [],
        true,
        1e9,
      ]) {
        globalThis[name](id);
      }
    }
  },
};

export const convertedIdsClear = {
  async test() {
    // An id converts to the number of the timer it clears, so its string
    // does.
    const { calls, callback } = recorder();
    clearTimeout(String(setTimeout(callback, 0)));
    clearTimeout({ valueOf: () => setTimeout(callback, 0) });
    clearInterval([setInterval(callback, 0)]);
    await afterTimer(1);
    strictEqual(calls.length, 0);
  },
};

export const extraArgumentsAreIgnored = {
  async test() {
    clearTimeout(setTimeout(noop, 1000), 'extra');
    let ran = false;
    queueMicrotask(() => {
      ran = true;
    }, 'extra');
    await null;
    strictEqual(ran, true);
  },
};
