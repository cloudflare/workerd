// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// The options of addEventListener() and removeEventListener(): capture,
// passive and once. The signal option is signal.js's.
//
// Where JSG's conversions are not Web IDL's: addEventListener() reads the
// options in the order capture, passive, once, signal (Web IDL reads the
// inherited capture, then the rest in lexicographic order).

import { deepStrictEqual, strictEqual, throws } from 'node:assert';

// Logs each member read from an options object.
function loggingOptions(log, names) {
  const options = {};
  for (const name of names) {
    Object.defineProperty(options, name, {
      get() {
        log.push(name);
        return undefined;
      },
    });
  }
  return options;
}

// Every member is read, for a null listener too, and only capture by
// removeEventListener().
export const optionsReadOrder = {
  test() {
    const target = new EventTarget();
    const names = ['signal', 'once', 'passive', 'capture'];
    for (const listener of [() => {}, null]) {
      const log = [];
      target.addEventListener('x', listener, loggingOptions(log, names));
      deepStrictEqual(log, ['capture', 'passive', 'once', 'signal']);
      const removeLog = [];
      target.removeEventListener(
        'x',
        listener,
        loggingOptions(removeLog, names)
      );
      deepStrictEqual(removeLog, ['capture']);
    }
  },
};

// The arguments are converted in order: the type, then the listener, then
// the options.
export const argumentsAreConvertedInOrder = {
  test() {
    const target = new EventTarget();
    const log = [];
    target.addEventListener(
      {
        toString() {
          log.push('type');
          return 'x';
        },
      },
      {
        get handleEvent() {
          log.push('handleEvent');
          return () => {};
        },
      },
      {
        get capture() {
          log.push('capture');
          return false;
        },
      }
    );
    deepStrictEqual(log, ['type', 'handleEvent', 'capture']);
  },
};

// A getter's exception propagates, and nothing is added.
export const optionGetterExceptionPropagates = {
  test() {
    const target = new EventTarget();
    const error = new Error('once');
    let calls = 0;
    throws(
      () =>
        target.addEventListener('x', () => calls++, {
          get once() {
            throw error;
          },
        }),
      (e) => e === error
    );
    target.dispatchEvent(new Event('x'));
    strictEqual(calls, 0);
  },
};

// Anything but an object (a function included) is capture, converted with
// ToBoolean; undefined and null are no options.
export const nonObjectOptionsAreCapture = {
  test() {
    for (const [options, capture] of [
      [undefined, false],
      [null, false],
      [false, false],
      [0, false],
      ['', false],
      [true, true],
      [1, true],
      ['capture', true],
      [Symbol('s'), true],
    ]) {
      const target = new EventTarget();
      let calls = 0;
      const listener = () => calls++;
      target.addEventListener('x', listener, options);
      target.removeEventListener('x', listener, !capture);
      target.dispatchEvent(new Event('x'));
      strictEqual(calls, 1, String(options));
      target.removeEventListener('x', listener, options);
      target.dispatchEvent(new Event('x'));
      strictEqual(calls, 1, String(options));
    }
    // A function's properties are read as options.
    const target = new EventTarget();
    let calls = 0;
    const options = () => {};
    options.once = true;
    target.addEventListener('x', () => calls++, options);
    target.dispatchEvent(new Event('x'));
    target.dispatchEvent(new Event('x'));
    strictEqual(calls, 1);
  },
};

// The members are converted with ToBoolean.
export const optionMembersAreBooleans = {
  test() {
    const target = new EventTarget();
    let calls = 0;
    const listener = () => calls++;
    target.addEventListener('x', listener, { capture: 'yes', once: 1 });
    target.removeEventListener('x', listener, { capture: 0 });
    target.dispatchEvent(new Event('x'));
    target.dispatchEvent(new Event('x'));
    strictEqual(calls, 1);
  },
};

// A target has no parent, so dispatch reaches it alone, and runs its
// capture listeners first, then the rest.
export const captureListenersRunFirst = {
  test() {
    const target = new EventTarget();
    const log = [];
    target.addEventListener('x', () => log.push('bubble 1'));
    target.addEventListener('x', () => log.push('capture 1'), true);
    target.addEventListener('x', () => log.push('bubble 2'));
    target.addEventListener('x', () => log.push('capture 2'), {
      capture: true,
    });
    target.dispatchEvent(new Event('x'));
    deepStrictEqual(log, ['capture 1', 'capture 2', 'bubble 1', 'bubble 2']);
  },
};

export const captureIsPartOfIdentity = {
  test() {
    const target = new EventTarget();
    let calls = 0;
    const listener = () => calls++;
    target.addEventListener('x', listener);
    target.addEventListener('x', listener, true);
    target.dispatchEvent(new Event('x'));
    strictEqual(calls, 2);
    target.removeEventListener('x', listener, { capture: true });
    target.dispatchEvent(new Event('x'));
    strictEqual(calls, 3);
    target.removeEventListener('x', listener);
    target.dispatchEvent(new Event('x'));
    strictEqual(calls, 3);
  },
};

// During the dispatch, a capture listener sees the event at the target.
export const captureListenerEventPhase = {
  test() {
    const target = new EventTarget();
    const phases = [];
    target.addEventListener('x', (e) => phases.push(e.eventPhase), true);
    target.addEventListener('x', (e) => phases.push(e.eventPhase));
    target.dispatchEvent(new Event('x'));
    deepStrictEqual(phases, [Event.AT_TARGET, Event.AT_TARGET]);
  },
};

// preventDefault() does nothing in a passive listener, nor does returning
// true; neither is passive part of a listener's identity.
export const passiveListenerCannotCancel = {
  test() {
    const target = new EventTarget();
    let inside;
    target.addEventListener(
      'x',
      (e) => {
        e.preventDefault();
        inside = e.defaultPrevented;
      },
      { passive: true }
    );
    target.addEventListener('x', () => true, { passive: true });
    const event = new Event('x', { cancelable: true });
    strictEqual(target.dispatchEvent(event), true);
    strictEqual(inside, false);
    strictEqual(event.defaultPrevented, false);

    // The next listener, not passive, can.
    target.addEventListener('x', (e) => e.preventDefault());
    const second = new Event('x', { cancelable: true });
    strictEqual(target.dispatchEvent(second), false);
    strictEqual(second.defaultPrevented, true);
  },
};

export const passiveIsNotPartOfIdentity = {
  test() {
    const target = new EventTarget();
    let calls = 0;
    const listener = () => calls++;
    target.addEventListener('x', listener, { passive: true });
    target.addEventListener('x', listener, { passive: false });
    target.dispatchEvent(new Event('x'));
    strictEqual(calls, 1);
    target.removeEventListener('x', listener);
    target.dispatchEvent(new Event('x'));
    strictEqual(calls, 1);
  },
};

// A once listener is removed before it is called, so dispatching from it
// does not call it again.
export const onceListener = {
  test() {
    const target = new EventTarget();
    let calls = 0;
    const listener = () => {
      calls++;
      target.dispatchEvent(new Event('x'));
    };
    target.addEventListener('x', listener, { once: true });
    target.dispatchEvent(new Event('x'));
    target.dispatchEvent(new Event('x'));
    strictEqual(calls, 1);
    // It can be added again.
    target.addEventListener('x', () => calls++, { once: true });
    target.dispatchEvent(new Event('x'));
    strictEqual(calls, 2);
  },
};

// A once listener the dispatch does not reach stays.
export const onceListenerNotReachedStays = {
  test() {
    const target = new EventTarget();
    const stop = (e) => e.stopImmediatePropagation();
    let calls = 0;
    target.addEventListener('x', stop);
    target.addEventListener('x', () => calls++, { once: true });
    target.dispatchEvent(new Event('x'));
    strictEqual(calls, 0);
    target.removeEventListener('x', stop);
    target.dispatchEvent(new Event('x'));
    target.dispatchEvent(new Event('x'));
    strictEqual(calls, 1);
  },
};
