// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Listener exceptions under spec_compliant_dispatch_exceptions: each is
// reported, as the global scope's reportError() would, which fires the
// global 'error' event, and the dispatch carries on. The legacy cells have
// the flag off: the first exception ends the dispatch and dispatchEvent()
// throws it.
//
// Divergence (ledger in AGENTS.md):
// - #3: under TS_EVENT_TARGET the stack of an error a listener makes has the
//   bootstrap's frames between the listener's and its dispatcher's.

import { deepStrictEqual, ok, strictEqual } from 'node:assert';
import { usingTsImpl } from 'which-impl';

// Runs fn() with a global 'error' listener, which cancels the event so
// that the exception is not logged, and returns the errors it saw.
function catchingReportedErrors(fn) {
  const errors = [];
  const listener = (event) => {
    errors.push(event.error);
    event.preventDefault();
  };
  addEventListener('error', listener);
  try {
    fn();
  } finally {
    removeEventListener('error', listener);
  }
  return errors;
}

export const exceptionsAreReportedInOrder = {
  test() {
    const target = new EventTarget();
    const first = new Error('first');
    const second = new TypeError('second');
    const log = [];
    let result;
    const errors = catchingReportedErrors(() => {
      target.addEventListener('x', () => {
        log.push('a');
        throw first;
      });
      target.addEventListener('x', {
        handleEvent() {
          log.push('b');
          throw second;
        },
      });
      target.addEventListener('x', (e) => {
        log.push('c');
        e.preventDefault();
      });
      result = target.dispatchEvent(new Event('x', { cancelable: true }));
    });
    deepStrictEqual(log, ['a', 'b', 'c']);
    deepStrictEqual(errors, [first, second]);
    strictEqual(result, false);
  },
};

// Synchronously, as each listener throws.
export const exceptionIsReportedBeforeTheNextListener = {
  test() {
    const target = new EventTarget();
    const log = [];
    const errors = catchingReportedErrors(() => {
      target.addEventListener('x', () => {
        throw 1;
      });
      target.addEventListener('x', () => log.push('next'));
      const reported = () => log.push('reported');
      addEventListener('error', reported);
      try {
        target.dispatchEvent(new Event('x'));
      } finally {
        removeEventListener('error', reported);
      }
    });
    deepStrictEqual(log, ['reported', 'next']);
    deepStrictEqual(errors, [1]);
  },
};

// Any value, and the on<type> property's too.
export const anyValueIsReported = {
  test() {
    const target = new EventTarget();
    const values = [undefined, null, 'string', { an: 'object' }];
    const errors = catchingReportedErrors(() => {
      for (const value of values) {
        target.addEventListener('x', () => {
          throw value;
        });
      }
      target.onx = () => {
        throw 'on';
      };
      target.dispatchEvent(new Event('x'));
    });
    deepStrictEqual(errors, ['on', ...values]);
  },
};

// The global onerror handler sees the report too.
export const onerrorSeesTheReport = {
  test() {
    const target = new EventTarget();
    const error = new Error('boom');
    const seen = [];
    globalThis.onerror = (event) => {
      seen.push(event.error);
      return true;
    };
    try {
      target.addEventListener('x', () => {
        throw error;
      });
      strictEqual(target.dispatchEvent(new Event('x')), true);
    } finally {
      globalThis.onerror = undefined;
    }
    deepStrictEqual(seen, [error]);
  },
};

// The listener state is reset after a throw: a once listener is gone, and
// a passive listener's throw leaves the next listener able to cancel.
export const listenerStateAfterAThrow = {
  test() {
    const target = new EventTarget();
    let onceCalls = 0;
    const errors = catchingReportedErrors(() => {
      target.addEventListener(
        'x',
        () => {
          onceCalls++;
          throw new Error('once');
        },
        { once: true, passive: true }
      );
      target.addEventListener('x', (e) => e.preventDefault());
      const event = new Event('x', { cancelable: true });
      strictEqual(target.dispatchEvent(event), false);
      strictEqual(event.defaultPrevented, true);
      target.dispatchEvent(new Event('x'));
    });
    strictEqual(onceCalls, 1);
    strictEqual(errors.length, 1);
  },
};

// #3: the frames between a listener's and its dispatchEvent() caller's. The
// C++ dispatch is native, which a stack does not show.
export const listenerStacks = {
  test() {
    const target = new EventTarget();
    let stack;
    target.addEventListener('x', function listener() {
      stack = new Error('x').stack;
    });
    (function caller() {
      target.dispatchEvent(new Event('x'));
    })();
    const lines = stack.split('\n');
    ok(lines[1].includes('listener'), stack);
    const callerAt = lines.findIndex((line) => line.includes('at caller '));
    ok(callerAt > 1, stack);
    const between = lines.slice(2, callerAt);
    if (usingTsImpl) {
      ok(between.length > 0, stack);
      for (const line of between) {
        ok(line.includes('workerd:per-isolate/events/'), stack);
      }
    } else {
      deepStrictEqual(between, [], stack);
    }
  },
};
