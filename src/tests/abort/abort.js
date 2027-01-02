// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Aborting: the reasons a signal gets, the abort steps and their order, and
// what a reentrant abort or a throwing reason does.

import { deepStrictEqual, ok, strictEqual, throws } from 'node:assert';
import {
  enhancedErrorSerialization,
  specCompliantDispatchExceptions,
} from 'which-impl';

// The default reason: a new AbortError, with the own properties of the
// runtime's DOMExceptions: the `stack` accessor of a native error, and
// `retryable`.
function checkDefaultReason(reason) {
  ok(reason instanceof DOMException);
  strictEqual(reason.name, 'AbortError');
  strictEqual(reason.message, 'The operation was aborted');
  strictEqual(reason.code, 20);
  deepStrictEqual(Object.getOwnPropertyNames(reason), ['stack', 'retryable']);
  const stack = Object.getOwnPropertyDescriptor(reason, 'stack');
  const errorStack = Object.getOwnPropertyDescriptor(new Error(), 'stack');
  strictEqual(typeof stack.get, 'function');
  strictEqual(stack.get, errorStack.get);
  strictEqual(stack.set, errorStack.set);
  strictEqual(stack.enumerable, false);
  strictEqual(stack.configurable, true);
  deepStrictEqual(Object.getOwnPropertyDescriptor(reason, 'retryable'), {
    value: true,
    writable: true,
    enumerable: true,
    configurable: true,
  });
}

export const defaultReasons = {
  test() {
    checkDefaultReason(AbortSignal.abort().reason);
    checkDefaultReason(AbortSignal.abort(undefined).reason);
    const controller = new AbortController();
    strictEqual(controller.abort(), undefined);
    checkDefaultReason(controller.signal.reason);
    const explicit = new AbortController();
    explicit.abort(undefined);
    checkDefaultReason(explicit.signal.reason);
    // Each abort makes a new one.
    ok(AbortSignal.abort().reason !== AbortSignal.abort().reason);
  },
};

// A default reason's stack starts at the code that aborted, not in the
// runtime.
export const defaultReasonStack = {
  test() {
    for (const reason of [
      AbortSignal.abort().reason,
      (() => {
        const controller = new AbortController();
        controller.abort();
        return controller.signal.reason;
      })(),
    ]) {
      const frames = String(reason.stack).split('\n');
      strictEqual(frames[0], 'AbortError: The operation was aborted');
      ok(/^ {4}at .*abort:\d+:\d+\)?$/.test(frames[1]), frames[1]);
    }
  },
};

export const explicitReasons = {
  test() {
    const reason = {};
    strictEqual(AbortSignal.abort(reason).reason, reason);
    strictEqual(AbortSignal.abort(null).reason, null);
    strictEqual(AbortSignal.abort(5).aborted, true);
    const controller = new AbortController();
    controller.abort(reason);
    strictEqual(controller.signal.reason, reason);
    try {
      controller.signal.throwIfAborted();
      ok(false, 'throwIfAborted() did not throw');
    } catch (error) {
      strictEqual(error, reason);
    }
    strictEqual(new AbortController().signal.throwIfAborted(), undefined);
  },
};

// The reason of the first abort stays.
export const abortIsIdempotent = {
  test() {
    const controller = new AbortController();
    let events = 0;
    controller.signal.addEventListener('abort', () => events++);
    controller.abort('first');
    controller.abort('second');
    strictEqual(controller.signal.reason, 'first');
    strictEqual(events, 1);
  },
};

export const abortEvent = {
  test() {
    const controller = new AbortController();
    let seen;
    controller.signal.addEventListener('abort', (event) => {
      seen = {
        type: event.type,
        isTrusted: event.isTrusted,
        cancelable: event.cancelable,
        bubbles: event.bubbles,
        isEvent: event.constructor === Event,
        target: event.target === controller.signal,
        aborted: controller.signal.aborted,
        reason: controller.signal.reason,
      };
    });
    controller.abort('why');
    deepStrictEqual(seen, {
      type: 'abort',
      isTrusted: true,
      cancelable: false,
      bubbles: false,
      isEvent: true,
      target: true,
      aborted: true,
      reason: 'why',
    });
  },
};

// The abort steps run the signal's abort algorithms, such as the one that
// removes a listener added with it, before its abort event.
export const algorithmsRunBeforeTheEvent = {
  test() {
    const controller = new AbortController();
    const target = new EventTarget();
    const log = [];
    target.addEventListener('x', () => log.push('x'), {
      signal: controller.signal,
    });
    controller.signal.addEventListener('abort', () => {
      target.dispatchEvent(new Event('x'));
      log.push('abort');
    });
    controller.abort();
    deepStrictEqual(log, ['abort']);
  },
};

// A source marks its dependents aborted before its listeners run, and their
// listeners run after its own, in the order the dependents were made.
export const dependentsAbortWithTheirSource = {
  test() {
    const controller = new AbortController();
    const dependent = AbortSignal.any([controller.signal]);
    const nested = AbortSignal.any([dependent]);
    const log = [];
    controller.signal.addEventListener('abort', () =>
      log.push(['source', dependent.aborted, dependent.reason, nested.aborted])
    );
    dependent.addEventListener('abort', () => log.push(['dependent']));
    nested.addEventListener('abort', () => log.push(['nested']));
    controller.abort('why');
    deepStrictEqual(log, [
      ['source', true, 'why', true],
      ['dependent'],
      ['nested'],
    ]);
    strictEqual(nested.reason, 'why');
  },
};

// A listener's exception keeps no other signal's abort steps from running.
// Without spec_compliant_dispatch_exceptions, abort() throws the first
// exception once they all have, and the later ones are reported.
export const dependentsAbortWhenAListenerThrows = {
  test() {
    const controller = new AbortController();
    const first = AbortSignal.any([controller.signal]);
    const second = AbortSignal.any([controller.signal]);
    const target = new EventTarget();
    const log = [];
    target.addEventListener('x', () => log.push('x'), { signal: first });
    controller.signal.addEventListener('abort', () => {
      log.push('source');
      throw 'source error';
    });
    first.addEventListener('abort', () => {
      log.push('first');
      throw 'first error';
    });
    second.addEventListener('abort', () => log.push('second'));
    const reported = [];
    const onError = (event) => {
      reported.push(event.error);
      event.preventDefault();
    };
    globalThis.addEventListener('error', onError);
    let thrown;
    try {
      controller.abort();
    } catch (error) {
      thrown = error;
    } finally {
      globalThis.removeEventListener('error', onError);
    }
    if (specCompliantDispatchExceptions) {
      strictEqual(thrown, undefined);
      deepStrictEqual(reported, ['source error', 'first error']);
    } else {
      strictEqual(thrown, 'source error');
      deepStrictEqual(reported, ['first error']);
    }
    // The steps ran first's abort algorithm, which removed target's listener.
    target.dispatchEvent(new Event('x'));
    deepStrictEqual(log, ['source', 'first', 'second']);
  },
};

// An abort from one of the signal's own listeners changes nothing.
export const reentrantAbortDoesNothing = {
  test() {
    const controller = new AbortController();
    const log = [];
    controller.signal.addEventListener('abort', () => {
      controller.abort('second');
      log.push(controller.signal.reason);
    });
    controller.signal.addEventListener('abort', () => log.push('next'));
    controller.abort('first');
    deepStrictEqual(log, ['first', 'next']);
    strictEqual(controller.signal.reason, 'first');
  },
};

// The abort steps end by removing every listener, so an abort from a
// listener of another event leaves out that event's later listeners.
export const abortDuringAnotherDispatch = {
  test() {
    const controller = new AbortController();
    const log = [];
    controller.signal.addEventListener('other', () => {
      log.push('first');
      controller.abort();
    });
    controller.signal.addEventListener('other', () => log.push('second'));
    controller.signal.dispatchEvent(new Event('other'));
    deepStrictEqual(log, ['first']);
  },
};

// The runtime reads an Error reason's properties as it aborts, before the
// signal counts as aborted, so a getter that aborts the signal again sees it
// not yet aborted, and the first reason wins.
export const reasonGettersRunBeforeTheAbort = {
  test() {
    const controller = new AbortController();
    const reason = new Error('outer');
    let seen;
    Object.defineProperty(reason, 'message', {
      get() {
        seen ??= [controller.signal.aborted, controller.signal.reason];
        controller.abort('inner');
        return 'outer';
      },
    });
    controller.abort(reason);
    deepStrictEqual(seen, [false, undefined]);
    strictEqual(controller.signal.reason, reason);
  },
};

// A throwing getter of an Error reason ends the abort, but under
// enhanced_error_serialization. The signal then stays not aborted, and a
// later abort with the same reason succeeds.
export const throwingReasonGetter = {
  test() {
    const controller = new AbortController();
    const reason = new Error('reason');
    let first = true;
    Object.defineProperty(reason, 'message', {
      get() {
        if (first) {
          first = false;
          throw new Error('getter');
        }
        return 'reason';
      },
    });
    let threw = false;
    try {
      controller.abort(reason);
    } catch (error) {
      threw = true;
      strictEqual(error.message, 'getter');
    }
    strictEqual(threw, !enhancedErrorSerialization);
    strictEqual(controller.signal.aborted, !threw);
    controller.abort(reason);
    strictEqual(controller.signal.aborted, true);
    strictEqual(controller.signal.reason, reason);
  },
};

// Under spec_compliant_dispatch_exceptions a listener's exception is
// reported and the other listeners run. Without it, the exception ends the
// dispatch and propagates out of abort(), which still removes every
// listener and leaves the signal aborted.
export const listenerExceptions = {
  test() {
    const controller = new AbortController();
    const error = new Error('listener');
    const log = [];
    controller.signal.addEventListener('abort', () => {
      log.push('a');
      throw error;
    });
    controller.signal.addEventListener('abort', () => log.push('b'));
    if (specCompliantDispatchExceptions) {
      const onError = (event) => {
        log.push(['reported', event.error === error]);
        event.preventDefault();
      };
      globalThis.addEventListener('error', onError);
      try {
        controller.abort();
      } finally {
        globalThis.removeEventListener('error', onError);
      }
      deepStrictEqual(log, ['a', ['reported', true], 'b']);
    } else {
      throws(
        () => controller.abort(),
        (e) => e === error
      );
      deepStrictEqual(log, ['a']);
    }
    strictEqual(controller.signal.aborted, true);
    controller.signal.dispatchEvent(new Event('abort'));
    strictEqual(log.length, specCompliantDispatchExceptions ? 3 : 1);
  },
};
