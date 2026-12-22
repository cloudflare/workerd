// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// AbortSignal.any(): its argument, which JSG converts as an array of
// signals, and the dependent signal it makes.

import { deepStrictEqual, ok, strictEqual, throws } from 'node:assert';

const notAnArray = {
  name: 'TypeError',
  message:
    "Failed to execute 'any' on 'AbortSignal': parameter 1 is not of type " +
    "'Array'.",
};

function notASignal(index) {
  return {
    name: 'TypeError',
    message:
      `Incorrect type for array element ${index}: the provided value is ` +
      "not of type 'AbortSignal'.",
  };
}

// Only an array, not another iterable, an array-like or a Proxy of an
// array, whose elements are each a signal.
export const anyConvertsAnArray = {
  test() {
    const { signal } = new AbortController();
    throws(() => AbortSignal.any(), notAnArray);
    for (const value of [
      undefined,
      null,
      5,
      'ab',
      {},
      { length: 1, 0: signal },
      new Set([signal]),
      new Proxy([signal], {}),
      (function* () {
        yield signal;
      })(),
    ]) {
      throws(() => AbortSignal.any(value), notAnArray, String(value));
    }
    throws(() => AbortSignal.any([5]), notASignal(0));
    throws(() => AbortSignal.any([null]), notASignal(0));
    throws(() => AbortSignal.any([signal, {}]), notASignal(1));
    throws(() => AbortSignal.any([new Proxy(signal, {})]), notASignal(0));
  },
};

// The array's elements are read in order, each checked as it is read.
export const anyReadsTheArrayInOrder = {
  test() {
    const { signal } = new AbortController();
    const log = [];
    const array = [signal, signal, 5, signal];
    for (let i = 0; i < array.length; i++) {
      const value = array[i];
      Object.defineProperty(array, i, {
        get() {
          log.push(i);
          return value;
        },
      });
    }
    throws(() => AbortSignal.any(array), notASignal(2));
    deepStrictEqual(log, [0, 1, 2]);
  },
};

export const anyOfNothingNeverAborts = {
  test() {
    const signal = AbortSignal.any([]);
    ok(signal instanceof AbortSignal);
    strictEqual(signal.aborted, false);
    strictEqual(AbortSignal.any([signal]).aborted, false);
  },
};

// A source that has aborted gives the result its reason at once.
export const anyOfAnAbortedSource = {
  test() {
    const reason = {};
    const signal = AbortSignal.any([
      new AbortController().signal,
      AbortSignal.abort(reason),
      AbortSignal.abort('later'),
    ]);
    strictEqual(signal.aborted, true);
    strictEqual(signal.reason, reason);
  },
};

// The first source to abort gives its reason; the others then change
// nothing.
export const anyAbortsWithTheFirstSource = {
  test() {
    const first = new AbortController();
    const second = new AbortController();
    const signal = AbortSignal.any([first.signal, second.signal]);
    let events = 0;
    signal.addEventListener('abort', () => events++);
    second.abort('second');
    first.abort('first');
    strictEqual(signal.reason, 'second');
    strictEqual(events, 1);
  },
};

// A dependent signal made from dependents depends on their sources.
export const anyOfDependents = {
  test() {
    const controller = new AbortController();
    const dependent = AbortSignal.any([controller.signal]);
    const signal = AbortSignal.any([dependent]);
    controller.abort('why');
    strictEqual(signal.aborted, true);
    strictEqual(signal.reason, 'why');
  },
};

// A dependent signal has no controller: only its sources abort it.
export const dependentHasNoOtherWayToAbort = {
  test() {
    const controller = new AbortController();
    const signal = AbortSignal.any([controller.signal]);
    signal.dispatchEvent(new Event('abort'));
    strictEqual(signal.aborted, false);
    controller.abort();
    strictEqual(signal.aborted, true);
  },
};
