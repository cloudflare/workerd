// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Adding and removing listeners: argument conversion, duplicates, removal,
// order, and how a listener is called. The options are options.js's.
//
// Where JSG's conversions are not Web IDL's: a missing listener is an error
// but an undefined or null one does nothing, an object listener must have a
// callable handleEvent, read once as it is added, and removeEventListener()
// takes any object as the listener to remove.

import { deepStrictEqual, strictEqual, throws } from 'node:assert';
import { recorder, wrongArgument } from 'helpers';

const kHandlerObjectField = {
  name: 'TypeError',
  message:
    "Incorrect type for the 'handleEvent' field on 'HandlerObject': " +
    "the provided value is not of type 'function'.",
};

export const argumentsAreRequired = {
  test() {
    const target = new EventTarget();
    throws(
      () => target.addEventListener(),
      wrongArgument('addEventListener', 1, 'string')
    );
    throws(
      () => target.addEventListener('x'),
      wrongArgument('addEventListener', 2, 'function or HandlerObject')
    );
    throws(
      () => target.removeEventListener(),
      wrongArgument('removeEventListener', 1, 'string')
    );
    throws(
      () => target.removeEventListener('x'),
      wrongArgument('removeEventListener', 2, 'Object')
    );
  },
};

// ToString, so a Symbol throws and a throwing toString() propagates.
export const typeIsConvertedToString = {
  test() {
    const target = new EventTarget();
    const { calls, listener } = recorder();
    target.addEventListener({ toString: () => 'x' }, listener);
    target.addEventListener(null, listener);
    target.addEventListener(undefined, listener);
    target.dispatchEvent(new Event('x'));
    target.dispatchEvent(new Event('null'));
    target.dispatchEvent(new Event('undefined'));
    strictEqual(calls.length, 3);
    for (const method of ['addEventListener', 'removeEventListener']) {
      throws(() => target[method](Symbol('s'), listener), {
        name: 'TypeError',
        message: 'Cannot convert a Symbol value to a string',
      });
      const error = new Error('toString');
      throws(
        () =>
          target[method](
            {
              toString() {
                throw error;
              },
            },
            listener
          ),
        (e) => e === error
      );
    }
  },
};

export const nullishListenerDoesNothing = {
  test() {
    const target = new EventTarget();
    for (const listener of [null, undefined]) {
      strictEqual(target.addEventListener('x', listener), undefined);
      strictEqual(target.removeEventListener('x', listener), undefined);
    }
    strictEqual(target.dispatchEvent(new Event('x')), true);
  },
};

// Under dont_substitute_null_on_type_error. The legacy cells have it off.
export const primitiveListenerIsAnError = {
  test() {
    const target = new EventTarget();
    for (const listener of [1, 'listener', true, Symbol('s'), 1n]) {
      throws(
        () => target.addEventListener('x', listener),
        wrongArgument('addEventListener', 2, 'function or HandlerObject'),
        String(listener)
      );
      throws(
        () => target.removeEventListener('x', listener),
        wrongArgument('removeEventListener', 2, 'Object'),
        String(listener)
      );
    }
  },
};

export const objectListenerNeedsCallableHandleEvent = {
  test() {
    const target = new EventTarget();
    for (const listener of [{}, [], { handleEvent: 1 }, { handleEvent: {} }]) {
      throws(() => target.addEventListener('x', listener), kHandlerObjectField);
    }
    // Removing one is not an error: it matches no listener.
    target.removeEventListener('x', {});
    // A getter's exception propagates.
    const error = new Error('handleEvent');
    throws(
      () =>
        target.addEventListener('x', {
          get handleEvent() {
            throw error;
          },
        }),
      (e) => e === error
    );
  },
};

// handleEvent is read once, as the listener is added, and called with the
// object as its receiver; a replacement is never seen.
export const handleEventIsReadOnce = {
  test() {
    const target = new EventTarget();
    const log = [];
    let reads = 0;
    const object = {
      get handleEvent() {
        reads++;
        return function (event) {
          log.push([this, event.type]);
        };
      },
    };
    target.addEventListener('x', object);
    strictEqual(reads, 1);
    target.dispatchEvent(new Event('x'));
    target.dispatchEvent(new Event('x'));
    strictEqual(reads, 1);
    deepStrictEqual(log, [
      [object, 'x'],
      [object, 'x'],
    ]);

    const replaced = [];
    const other = {
      handleEvent() {
        replaced.push('first');
      },
    };
    target.addEventListener('y', other);
    other.handleEvent = () => replaced.push('second');
    target.dispatchEvent(new Event('y'));
    deepStrictEqual(replaced, ['first']);
  },
};

// The object, not its handleEvent, is the listener's identity.
export const objectListenerIdentity = {
  test() {
    const target = new EventTarget();
    let calls = 0;
    const object = { handleEvent: () => calls++ };
    target.addEventListener('x', object);
    target.addEventListener('x', object);
    target.addEventListener('x', object.handleEvent);
    target.dispatchEvent(new Event('x'));
    strictEqual(calls, 2);
    target.removeEventListener('x', object);
    target.dispatchEvent(new Event('x'));
    strictEqual(calls, 3);
  },
};

// A function is called itself, whatever properties it has.
export const functionListenerIsCalled = {
  test() {
    const target = new EventTarget();
    const log = [];
    const listener = () => log.push('function');
    listener.handleEvent = () => log.push('handleEvent');
    target.addEventListener('x', listener);
    target.addEventListener('x', new Proxy(() => log.push('proxy'), {}));
    target.dispatchEvent(new Event('x'));
    deepStrictEqual(log, ['function', 'proxy']);
  },
};

// Under set_event_target_this. A bound function keeps its own receiver.
export const listenerReceiver = {
  test() {
    const target = new EventTarget();
    const { calls, listener } = recorder();
    target.addEventListener('x', listener);
    target.addEventListener('x', listener.bind(undefined));
    const event = new Event('x');
    target.dispatchEvent(event);
    strictEqual(calls.length, 2);
    strictEqual(calls[0].receiver, target);
    strictEqual(calls[1].receiver, undefined);
    for (const call of calls) {
      strictEqual(call.event, event);
    }
  },
};

export const listenerGetsTheEventOnly = {
  test() {
    const target = new EventTarget();
    let args;
    target.addEventListener('x', (...rest) => {
      args = rest;
    });
    const event = new Event('x');
    target.dispatchEvent(event);
    deepStrictEqual(args, [event]);
  },
};

export const duplicatesAreIgnored = {
  test() {
    const target = new EventTarget();
    let calls = 0;
    const listener = () => calls++;
    target.addEventListener('x', listener);
    target.addEventListener('x', listener);
    target.addEventListener('x', listener, false);
    target.addEventListener('x', listener, { capture: false, once: true });
    target.dispatchEvent(new Event('x'));
    target.dispatchEvent(new Event('x'));
    // The first registration's options hold: not `once`.
    strictEqual(calls, 2);
  },
};

export const listenersRunInRegistrationOrder = {
  test() {
    const target = new EventTarget();
    const log = [];
    for (const name of ['a', 'b', 'c']) {
      target.addEventListener('x', () => log.push(name));
    }
    target.dispatchEvent(new Event('x'));
    deepStrictEqual(log, ['a', 'b', 'c']);
  },
};

// By (type, listener, capture).
export const removal = {
  test() {
    const target = new EventTarget();
    const log = [];
    const a = () => log.push('a');
    const b = () => log.push('b');
    target.addEventListener('x', a);
    target.addEventListener('x', b);
    target.addEventListener('y', a);
    target.removeEventListener('x', a, true);
    target.removeEventListener('z', a);
    target.removeEventListener('x', () => {});
    target.dispatchEvent(new Event('x'));
    deepStrictEqual(log, ['a', 'b']);
    target.removeEventListener('x', a);
    target.dispatchEvent(new Event('x'));
    target.dispatchEvent(new Event('y'));
    deepStrictEqual(log, ['a', 'b', 'b', 'a']);
    // Removing again, or what was never added, does nothing.
    target.removeEventListener('x', a);
    strictEqual(target.removeEventListener('w', b), undefined);
  },
};

// Removing a type's last listener and adding one again.
export const typeCanBeReused = {
  test() {
    const target = new EventTarget();
    let calls = 0;
    const listener = () => calls++;
    for (let i = 0; i < 3; i++) {
      target.addEventListener('x', listener);
      target.dispatchEvent(new Event('x'));
      target.removeEventListener('x', listener);
      target.dispatchEvent(new Event('x'));
    }
    strictEqual(calls, 3);
  },
};

export const targetsAreIndependent = {
  test() {
    const first = new EventTarget();
    const second = new EventTarget();
    let calls = 0;
    const listener = () => calls++;
    first.addEventListener('x', listener);
    second.dispatchEvent(new Event('x'));
    strictEqual(calls, 0);
    second.addEventListener('x', listener);
    first.removeEventListener('x', listener);
    second.dispatchEvent(new Event('x'));
    strictEqual(calls, 1);
  },
};
