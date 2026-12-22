// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// The on<type> property. EventTarget declares no event handler attribute,
// but dispatch reads the target's on<type> property, own or inherited, once
// per dispatch, after gathering the capture listeners and before the
// others, and calls a function it finds, with the global as its receiver,
// between the two passes.

import { deepStrictEqual, strictEqual, throws } from 'node:assert';

export const onPropertyRunsBetweenThePasses = {
  test() {
    const target = new EventTarget();
    const log = [];
    target.addEventListener('x', () => log.push('bubble'));
    target.addEventListener('x', () => log.push('capture'), true);
    target.onx = function (event) {
      log.push(['on', this === globalThis, event.type]);
    };
    target.dispatchEvent(new Event('x'));
    deepStrictEqual(log, ['capture', ['on', true, 'x'], 'bubble']);
    // Its result counts as a listener's does.
    target.onx = () => true;
    strictEqual(target.dispatchEvent(new Event('x')), false);
  },
};

export const onPropertyIsReadOncePerDispatch = {
  test() {
    const target = new EventTarget();
    let reads = 0;
    Object.defineProperty(target, 'onx', {
      get() {
        reads++;
        return undefined;
      },
    });
    target.dispatchEvent(new Event('x'));
    target.dispatchEvent(new Event('x'));
    target.dispatchEvent(new Event('y'));
    strictEqual(reads, 2);
  },
};

// A listener the getter adds runs in the second pass.
export const listenerAddedByTheGetterRuns = {
  test() {
    const target = new EventTarget();
    const log = [];
    target.addEventListener('x', () => log.push('capture'), true);
    Object.defineProperty(target, 'onx', {
      get() {
        target.addEventListener('x', () => log.push('added'));
        return () => log.push('on');
      },
    });
    target.dispatchEvent(new Event('x'));
    deepStrictEqual(log, ['capture', 'on', 'added']);
  },
};

// Whatever spec_compliant_dispatch_exceptions says, before any listener
// runs, and the dispatch is over.
export const getterExceptionPropagates = {
  test() {
    const target = new EventTarget();
    const error = new Error('getter');
    const log = [];
    target.addEventListener('x', () => log.push('capture'), true);
    target.addEventListener('x', () => log.push('bubble'));
    Object.defineProperty(target, 'onx', {
      get() {
        throw error;
      },
    });
    const event = new Event('x');
    throws(
      () => target.dispatchEvent(event),
      (e) => e === error
    );
    deepStrictEqual(log, []);
    strictEqual(event.eventPhase, Event.NONE);
    strictEqual(new EventTarget().dispatchEvent(event), true);
  },
};

export const nonCallableOnPropertyIsIgnored = {
  test() {
    const target = new EventTarget();
    for (const value of [
      { handleEvent: () => target.dispatchEvent(1) },
      'onx',
      1,
      null,
    ]) {
      target.onx = value;
      strictEqual(target.dispatchEvent(new Event('x')), true);
    }
  },
};

export const inheritedOnPropertyRuns = {
  test() {
    let calls = 0;
    class Target extends EventTarget {
      onx() {
        calls++;
      }
    }
    new Target().dispatchEvent(new Event('x'));
    const target = new EventTarget();
    Object.setPrototypeOf(
      target,
      Object.create(EventTarget.prototype, { onx: { value: () => calls++ } })
    );
    target.dispatchEvent(new Event('x'));
    strictEqual(calls, 2);
  },
};
