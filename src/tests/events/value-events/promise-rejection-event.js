// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// PromiseRejectionEvent, the class of the 'unhandledrejection' and
// 'rejectionhandled' events the global scope fires. It is a global, but no
// one but the runtime makes one. Its attributes are own data properties of
// each event under every flag. Holds under every cell.
//
// Divergence (ledger in AGENTS.md):
// - #1: the interface object inherits from Function.prototype on C++ and
//   from Event on TypeScript.
// - #2: Function.prototype.toString() of the C++ constructor shows no
//   source, and of the TypeScript one, its source.

import { deepStrictEqual, ok, strictEqual, throws } from 'node:assert';
import { attributes, eventOwnKeys, keyName } from 'helpers';
import {
  usingTsImpl,
  pedanticWpt,
  specCompliantPropertyAttributes,
  immutablePrototypes,
  gettersOnPrototype,
  setToStringTag,
} from 'which-impl';

// PromiseRejectionEvent's own properties, in the order JSG defines them:
// its attributes, in the reverse of the order it registers them, then
// Event's.
const kOwnKeys = [
  'reason',
  'promise',
  ...eventOwnKeys({ gettersOnPrototype, pedanticWpt }),
];

const kIllegalConstructor = {
  name: 'TypeError',
  message: 'Illegal constructor',
};

// What a listener saw of an event: the event, its own keys, and what
// structured cloning it threw.
function seen(event) {
  let cloneError;
  try {
    structuredClone(event);
  } catch (error) {
    cloneError = error;
  }
  return { event, ownKeysInListener: Reflect.ownKeys(event), cloneError };
}

// Rejects a promise with `reason` and handles it once the global scope has
// fired 'unhandledrejection' for it. Resolves with the promise and what the
// listeners saw of that event and of the 'rejectionhandled' event that
// follows.
async function rejectionEvents(reason) {
  const unhandled = Promise.withResolvers();
  const handled = Promise.withResolvers();
  addEventListener(
    'unhandledrejection',
    (event) => unhandled.resolve(seen(event)),
    { once: true }
  );
  addEventListener(
    'rejectionhandled',
    (event) => handled.resolve(seen(event)),
    { once: true }
  );
  const promise = Promise.reject(reason);
  const unhandledSeen = await unhandled.promise;
  promise.catch(() => {});
  return {
    promise,
    unhandled: unhandledSeen,
    handled: await handled.promise,
  };
}

// #1. A global, on the global scope's prototype, and an own property of the
// global too under spec_compliant_property_attributes. Its length is 0
// under every flag.
export const promiseRejectionEventInterfaceObject = {
  test() {
    const globalPrototype = Object.getPrototypeOf(globalThis);
    strictEqual(
      attributes(
        Object.getOwnPropertyDescriptor(
          globalPrototype,
          'PromiseRejectionEvent'
        )
      ),
      'datawec'
    );
    const own = Object.getOwnPropertyDescriptor(
      globalThis,
      'PromiseRejectionEvent'
    );
    if (specCompliantPropertyAttributes) {
      strictEqual(attributes(own), 'datawc');
      strictEqual(own.value, PromiseRejectionEvent);
    } else {
      strictEqual(own, undefined);
    }
    deepStrictEqual(Reflect.ownKeys(PromiseRejectionEvent), [
      'length',
      'name',
      'prototype',
    ]);
    strictEqual(PromiseRejectionEvent.name, 'PromiseRejectionEvent');
    strictEqual(PromiseRejectionEvent.length, 0);
    strictEqual(
      attributes(
        Object.getOwnPropertyDescriptor(PromiseRejectionEvent, 'prototype')
      ),
      immutablePrototypes ? 'data' : 'dataw'
    );
    strictEqual(
      Object.getPrototypeOf(PromiseRejectionEvent),
      usingTsImpl ? Event : Function.prototype
    );
    strictEqual(
      Object.getPrototypeOf(PromiseRejectionEvent.prototype),
      Event.prototype
    );
  },
};

// No member of its own: its attributes are instance properties.
export const promiseRejectionEventPrototype = {
  test() {
    const proto = PromiseRejectionEvent.prototype;
    deepStrictEqual(Reflect.ownKeys(proto).map(keyName), [
      'constructor',
      ...(setToStringTag ? ['Symbol.toStringTag'] : []),
      'cloudflare:internal-class',
      'kResourceTypeInspect',
    ]);
    strictEqual(
      attributes(Object.getOwnPropertyDescriptor(proto, 'constructor')),
      'datawc'
    );
    const tag = setToStringTag ? 'PromiseRejectionEvent' : 'Object';
    strictEqual(
      Object.prototype.toString.call(Object.create(proto)),
      `[object ${tag}]`
    );
    strictEqual(Object.create(proto).promise, undefined);
  },
};

// The same TypeError with or without `new`, whatever the arguments, and
// through a subclass or another new target.
export const promiseRejectionEventIsNotConstructible = {
  test() {
    const init = { promise: Promise.resolve(), reason: 1 };
    throws(() => new PromiseRejectionEvent(), kIllegalConstructor);
    throws(
      () => new PromiseRejectionEvent('unhandledrejection', init),
      kIllegalConstructor
    );
    throws(() => PromiseRejectionEvent('x'), kIllegalConstructor);
    class Subclass extends PromiseRejectionEvent {}
    throws(() => new Subclass('x'), kIllegalConstructor);
    throws(
      () => Reflect.construct(PromiseRejectionEvent, ['x'], Object),
      kIllegalConstructor
    );
  },
};

// Trusted, neither bubbling, cancelable nor composed, and dispatched at the
// global scope. 'unhandledrejection' carries the promise and its reason;
// 'rejectionhandled' the promise, and an undefined reason.
export const promiseRejectionEventFromTheRuntime = {
  async test() {
    const reason = new Error('rejected');
    const { promise, unhandled, handled } = await rejectionEvents(reason);
    for (const [{ event }, type, expectedReason] of [
      [unhandled, 'unhandledrejection', reason],
      [handled, 'rejectionhandled', undefined],
    ]) {
      strictEqual(
        Object.getPrototypeOf(event),
        PromiseRejectionEvent.prototype,
        type
      );
      deepStrictEqual(
        [
          event.type,
          event.isTrusted,
          event.bubbles,
          event.cancelable,
          event.composed,
          event.target,
        ],
        [type, true, false, false, false, globalThis],
        type
      );
      strictEqual(event.promise, promise, type);
      strictEqual(event.reason, expectedReason, type);
      event.preventDefault();
      strictEqual(event.defaultPrevented, false, type);
    }
  },
};

// Read-only, enumerable and configurable data properties, before Event's
// own properties, from the time a listener sees the event.
export const promiseRejectionEventOwnProperties = {
  async test() {
    const { unhandled, handled } = await rejectionEvents(new Error('own'));
    for (const { event, ownKeysInListener } of [unhandled, handled]) {
      deepStrictEqual(ownKeysInListener, kOwnKeys);
      for (const key of ['reason', 'promise']) {
        strictEqual(
          attributes(Object.getOwnPropertyDescriptor(event, key)),
          'dataec',
          key
        );
      }
      strictEqual(
        Object.prototype.toString.call(event),
        `[object ${setToStringTag ? 'PromiseRejectionEvent' : 'Object'}]`
      );
    }
    const { event } = unhandled;
    throws(
      () => {
        event.promise = 5;
      },
      {
        name: 'TypeError',
        message:
          "Cannot assign to read only property 'promise' of object " +
          "'#<PromiseRejectionEvent>'",
      }
    );
    ok(delete event.reason);
    strictEqual(event.reason, undefined);
  },
};

// The reason is the value the promise was rejected with, whatever it is.
export const promiseRejectionEventReason = {
  async test() {
    for (const reason of [42, 'why', null, undefined]) {
      const { unhandled } = await rejectionEvents(reason);
      strictEqual(unhandled.event.reason, reason, String(reason));
    }
  },
};

export const promiseRejectionEventIsNotCloneable = {
  async test() {
    const { unhandled } = await rejectionEvents(new Error('clone'));
    const { cloneError } = unhandled;
    strictEqual(cloneError?.name, 'DataCloneError');
    strictEqual(
      cloneError.message,
      'Could not serialize object of type "PromiseRejectionEvent". This ' +
        'type does not support serialization.'
    );
  },
};

// #2.
export const promiseRejectionEventSourceText = {
  test() {
    const source = Function.prototype.toString.call(PromiseRejectionEvent);
    if (usingTsImpl) {
      ok(source.startsWith('function PromiseRejectionEvent('), source);
      ok(!source.includes('[native code]'), source);
    } else {
      strictEqual(source, 'function PromiseRejectionEvent() { [native code] }');
    }
  },
};
