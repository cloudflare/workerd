// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// The errors the timer globals throw, and their stacks.

import { deepStrictEqual, ok, strictEqual } from 'node:assert';
import { attributesOf, catching, noop } from 'helpers';
import {
  nodeJsCompatV2,
  substituteNullOnTypeError,
  usingTsImpl,
} from 'which-impl';

// At the top level, outside of a request, setting a timer is disallowed;
// queueMicrotask() is not.
function setTimeoutAtTopLevel() {
  setTimeout(noop);
}
function setIntervalAtTopLevel() {
  setInterval(noop, 10);
}
function setImmediateAtTopLevel() {
  setImmediate(noop);
}
const topLevelThrowers = [
  setTimeoutAtTopLevel,
  setIntervalAtTopLevel,
  ...(nodeJsCompatV2 ? [setImmediateAtTopLevel] : []),
];
const topLevelErrors = topLevelThrowers.map((thrower) => catching(thrower));
// Each thrown a second time, for freshErrorEachTime.
const topLevelErrorsAgain = topLevelThrowers.map((thrower) =>
  catching(thrower)
);
let topLevelMicrotaskRan = false;
queueMicrotask(() => {
  topLevelMicrotaskRan = true;
});

const kDisallowed =
  'Disallowed operation called within global scope. Asynchronous I/O ' +
  '(ex: fetch() or connect()), setting a timeout, and generating random ' +
  'values are not allowed within global scope. To fix this error, perform ' +
  'this operation within a handler. ' +
  'https://developers.cloudflare.com/workers/runtime-apis/handlers/';

// The first frame of an error's stack.
function firstFrame(error) {
  return error.stack.split('\n')[1];
}

export const topLevel = {
  test() {
    strictEqual(topLevelMicrotaskRan, true);
    const throwers = [
      'setTimeoutAtTopLevel',
      'setIntervalAtTopLevel',
      'setImmediateAtTopLevel',
    ];
    for (const [index, error] of topLevelErrors.entries()) {
      strictEqual(Object.getPrototypeOf(error), Error.prototype);
      strictEqual(error.message, kDisallowed);
      // The stack starts at the caller.
      ok(firstFrame(error).includes(`at ${throwers[index]} `), error.stack);
    }
  },
};

// Every way the globals throw a TypeError of their own making, each from a
// function called `thrower`.
const kTypeErrorThrowers = [
  () => setTimeout(),
  () => setTimeout.call({}, noop),
  () => setTimeout(noop, Symbol()),
  () => setTimeout(noop, 1n),
  () => clearTimeout(),
  () => clearTimeout(Symbol()),
  () => setInterval('code'),
  () => clearInterval.call(1, 1),
  () => queueMicrotask(),
  ...(nodeJsCompatV2 ? [() => setImmediate(1), () => clearImmediate()] : []),
  ...(nodeJsCompatV2 && !substituteNullOnTypeError
    ? [() => clearImmediate({})]
    : []),
].map(
  (call) =>
    function thrower() {
      call();
    }
);

export const stacksStartAtTheCaller = {
  test() {
    for (const thrower of kTypeErrorThrowers) {
      const error = catching(thrower);
      strictEqual(Object.getPrototypeOf(error), TypeError.prototype);
      // The arrow function that called the global, then `thrower`.
      const lines = error.stack.split('\n');
      ok(!lines[1].includes('workerd:'), error.stack);
      ok(lines[2].includes('at thrower '), error.stack);
      // An own data property, as any error's stack.
      strictEqual(
        attributesOf(error, 'stack'),
        attributesOf(new TypeError(), 'stack')
      );
    }
  },
};

export const freshErrorEachTime = {
  test() {
    for (const thrower of kTypeErrorThrowers) {
      ok(catching(thrower) !== catching(thrower));
    }
    // The runtime's own errors too, whose stacks the TypeScript functions
    // capture anew (thrownBy() in timers.ts).
    for (const [index, error] of topLevelErrors.entries()) {
      ok(error !== topLevelErrorsAgain[index]);
    }
  },
};

export const quotaExceeded = {
  test() {
    // IoContext limits the active timeouts of a request. Its
    // QuotaExceededError is shaped as the others the runtime throws, such as
    // getRandomValues()'s, and its stack starts at the caller.
    const ids = [];
    let error;
    function setOneTooMany() {
      for (;;) ids.push(setTimeout(noop, 100000));
    }
    try {
      error = catching(setOneTooMany);
    } finally {
      for (const id of ids) clearTimeout(id);
    }
    strictEqual(error.name, 'QuotaExceededError');
    ok(error instanceof DOMException);
    ok(
      error.message.startsWith(
        'You have exceeded the number of active timeouts'
      )
    );
    ok(firstFrame(error).includes('at setOneTooMany '), error.stack);
    const other = catching(() => crypto.getRandomValues(new Uint8Array(65537)));
    strictEqual(other.name, 'QuotaExceededError');
    deepStrictEqual(Reflect.ownKeys(error), Reflect.ownKeys(other));
    for (const key of Reflect.ownKeys(other)) {
      strictEqual(attributesOf(error, key), attributesOf(other, key), key);
    }
  },
};

export const stackFramesDuringConversion = {
  test() {
    // Ledger #2: code that the conversion of an argument runs.
    function thrower() {
      setTimeout(noop, {
        valueOf() {
          throw new Error('valueOf');
        },
      });
    }
    const lines = catching(thrower).stack.split('\n');
    ok(lines[1].includes('valueOf'), lines.join('\n'));
    const callerAt = lines.findIndex((line) => line.includes('at thrower '));
    const between = lines.slice(2, callerAt);
    if (usingTsImpl) {
      ok(between.length > 0, lines.join('\n'));
      for (const line of between) {
        ok(line.includes('workerd:per-isolate/timers'), lines.join('\n'));
      }
    } else {
      deepStrictEqual(between, []);
    }
  },
};
