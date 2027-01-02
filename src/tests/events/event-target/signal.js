// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// The signal option. Aborting the signal removes the listener, through an
// abort algorithm, which runs before the signal's 'abort' listeners; an
// aborted signal adds nothing. The signal must be an AbortSignal, whose
// state is read natively, not through its properties.

import { deepStrictEqual, strictEqual, throws } from 'node:assert';

const kNotASignal = {
  name: 'TypeError',
  message:
    "Incorrect type for the 'signal' field on 'AddEventListenerOptions': " +
    "the provided value is not of type 'AbortSignal'.",
};

export const abortRemovesTheListener = {
  test() {
    const target = new EventTarget();
    const controller = new AbortController();
    let calls = 0;
    target.addEventListener('x', () => calls++, { signal: controller.signal });
    target.dispatchEvent(new Event('x'));
    controller.abort();
    target.dispatchEvent(new Event('x'));
    strictEqual(calls, 1);
    // Aborting it again does nothing.
    controller.abort();
  },
};

export const abortedSignalAddsNothing = {
  test() {
    const target = new EventTarget();
    let calls = 0;
    const listener = () => calls++;
    target.addEventListener('x', listener, { signal: AbortSignal.abort() });
    target.dispatchEvent(new Event('x'));
    strictEqual(calls, 0);
    // Not even a registration that a later add would duplicate.
    target.addEventListener('x', listener);
    target.dispatchEvent(new Event('x'));
    strictEqual(calls, 1);
  },
};

// The listener added with the signal: a duplicate's signal is ignored, and
// once that listener is removed, aborting leaves a new registration alone.
export const signalBelongsToItsRegistration = {
  test() {
    const target = new EventTarget();
    let calls = 0;
    const listener = () => calls++;
    const first = new AbortController();
    target.addEventListener('x', listener);
    target.addEventListener('x', listener, { signal: first.signal });
    first.abort();
    target.dispatchEvent(new Event('x'));
    strictEqual(calls, 1);

    const second = new AbortController();
    const other = new EventTarget();
    other.addEventListener('x', listener, { signal: second.signal });
    other.removeEventListener('x', listener);
    other.addEventListener('x', listener);
    second.abort();
    other.dispatchEvent(new Event('x'));
    strictEqual(calls, 2);

    // Once aborted, the listener can be added again.
    const third = new AbortController();
    other.addEventListener('y', listener, { signal: third.signal });
    third.abort();
    other.addEventListener('y', listener);
    other.dispatchEvent(new Event('y'));
    strictEqual(calls, 3);
  },
};

// Only for the listener's (type, capture).
export const abortRemovesOnlyItsListener = {
  test() {
    const target = new EventTarget();
    const controller = new AbortController();
    const log = [];
    const listener = (e) => log.push(e.type);
    target.addEventListener('x', listener, { signal: controller.signal });
    target.addEventListener('x', listener, true);
    target.addEventListener('y', listener);
    controller.abort();
    target.dispatchEvent(new Event('x'));
    target.dispatchEvent(new Event('y'));
    deepStrictEqual(log, ['x', 'y']);
  },
};

export const oneSignalForManyListeners = {
  test() {
    const controller = new AbortController();
    const targets = [new EventTarget(), new EventTarget()];
    let calls = 0;
    for (const target of targets) {
      for (const type of ['x', 'y']) {
        target.addEventListener(type, () => calls++, {
          signal: controller.signal,
        });
      }
    }
    controller.abort();
    for (const target of targets) {
      target.dispatchEvent(new Event('x'));
      target.dispatchEvent(new Event('y'));
    }
    strictEqual(calls, 0);
  },
};

// The abort algorithm runs before the 'abort' event, so a listener on the
// signal itself, with that signal, does not run.
export const abortAlgorithmRunsBeforeAbortListeners = {
  test() {
    const controller = new AbortController();
    const { signal } = controller;
    const log = [];
    signal.addEventListener('abort', () => log.push('first'));
    signal.addEventListener('abort', () => log.push('removed'), { signal });
    signal.addEventListener('abort', () => log.push('last'));
    const target = new EventTarget();
    target.addEventListener('x', () => log.push('target'), { signal });
    signal.addEventListener('abort', () => {
      target.dispatchEvent(new Event('x'));
    });
    controller.abort();
    deepStrictEqual(log, ['first', 'last']);
  },
};

// A synthetic 'abort' event aborts nothing. It is one of the runtime's
// events: under TS_EVENT_TARGET the global Event cannot be dispatched at an
// AbortSignal yet (interop.js).
export const syntheticAbortEventRemovesNothing = {
  test() {
    const controller = new AbortController();
    const target = new EventTarget();
    let calls = 0;
    target.addEventListener('x', () => calls++, { signal: controller.signal });
    controller.signal.dispatchEvent(new MessageEvent('abort'));
    target.dispatchEvent(new Event('x'));
    strictEqual(calls, 1);
  },
};

// The signal's state is read natively: its properties do not matter.
export const signalStateIsReadNatively = {
  test() {
    const target = new EventTarget();
    let calls = 0;
    const aborted = AbortSignal.abort();
    Object.defineProperty(aborted, 'aborted', {
      get() {
        throw new Error('aborted');
      },
    });
    target.addEventListener('x', () => calls++, { signal: aborted });
    const live = new AbortController().signal;
    Object.defineProperty(live, 'aborted', { value: true });
    target.addEventListener('x', () => calls++, { signal: live });
    target.dispatchEvent(new Event('x'));
    strictEqual(calls, 1);
  },
};

// Any other value, for a null listener too, but undefined is no signal.
export const signalMustBeAnAbortSignal = {
  test() {
    const target = new EventTarget();
    for (const signal of [
      null,
      1,
      'signal',
      {},
      { aborted: false },
      Object.create(AbortSignal.prototype),
      new EventTarget(),
    ]) {
      for (const listener of [() => {}, null]) {
        throws(
          () => target.addEventListener('x', listener, { signal }),
          kNotASignal,
          String(signal)
        );
      }
    }
    let calls = 0;
    target.addEventListener('x', () => calls++, { signal: undefined });
    target.dispatchEvent(new Event('x'));
    strictEqual(calls, 1);
  },
};

export const signalFromAbortSignalAny = {
  test() {
    const controller = new AbortController();
    const target = new EventTarget();
    let calls = 0;
    target.addEventListener('x', () => calls++, {
      signal: AbortSignal.any([controller.signal]),
    });
    target.dispatchEvent(new Event('x'));
    controller.abort();
    target.dispatchEvent(new Event('x'));
    strictEqual(calls, 1);
  },
};
