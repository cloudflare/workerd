// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// OpenEvent, the class of the 'open' event an EventSource fires. It is not
// a global, and no one but the runtime can construct one; user code reaches
// the class only through an event's prototype. Holds under every cell.
//
// Divergence (ledger in AGENTS.md):
// - #1: the interface object inherits from Function.prototype on C++ and
//   from Event on TypeScript.
// - #2: Function.prototype.toString() of the C++ constructor shows no
//   source, and of the TypeScript one, its source.

import { deepStrictEqual, ok, strictEqual, throws } from 'node:assert';
import { attributes, eventOwnKeys, keyName, openEvent } from 'helpers';
import {
  usingTsImpl,
  pedanticWpt,
  immutablePrototypes,
  gettersOnPrototype,
  setToStringTag,
} from 'which-impl';

const kIllegalConstructor = {
  name: 'TypeError',
  message: 'Illegal constructor',
};

export const openEventInterfaceObject = {
  async test(ctrl, env) {
    const { event } = await openEvent(env);
    const OpenEvent = Object.getPrototypeOf(event).constructor;
    strictEqual('OpenEvent' in globalThis, false);
    deepStrictEqual(Reflect.ownKeys(OpenEvent), [
      'length',
      'name',
      'prototype',
    ]);
    strictEqual(OpenEvent.name, 'OpenEvent');
    strictEqual(OpenEvent.length, 0);
    strictEqual(
      attributes(Object.getOwnPropertyDescriptor(OpenEvent, 'prototype')),
      immutablePrototypes ? 'data' : 'dataw'
    );
    // #1.
    strictEqual(
      Object.getPrototypeOf(OpenEvent),
      usingTsImpl ? Event : Function.prototype
    );
    strictEqual(Object.getPrototypeOf(OpenEvent.prototype), Event.prototype);
  },
};

export const openEventPrototype = {
  async test(ctrl, env) {
    const { event } = await openEvent(env);
    const proto = Object.getPrototypeOf(event);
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
    const tag = setToStringTag ? 'OpenEvent' : 'Object';
    strictEqual(Object.prototype.toString.call(event), `[object ${tag}]`);
    strictEqual(Object.prototype.toString.call(proto), `[object ${tag}]`);
  },
};

// Not even through a subclass.
export const openEventIsNotConstructible = {
  async test(ctrl, env) {
    const { event } = await openEvent(env);
    const OpenEvent = Object.getPrototypeOf(event).constructor;
    throws(() => new OpenEvent(), kIllegalConstructor);
    throws(() => new OpenEvent('open', {}), kIllegalConstructor);
    throws(() => OpenEvent(), kIllegalConstructor);
    class Subclass extends OpenEvent {}
    throws(() => new Subclass(), kIllegalConstructor);
  },
};

// Trusted, and neither bubbling, cancelable nor composed.
export const openEventState = {
  async test(ctrl, env) {
    const { source, event } = await openEvent(env);
    ok(event instanceof Event);
    deepStrictEqual(
      [
        event.type,
        event.isTrusted,
        event.bubbles,
        event.cancelable,
        event.composed,
        event.eventPhase,
        event.target,
      ],
      ['open', true, false, false, false, 0, source]
    );
    event.preventDefault();
    strictEqual(event.defaultPrevented, false);
  },
};

// The own properties Event's flags call for, the same in the listener as
// afterwards.
export const openEventOwnProperties = {
  async test(ctrl, env) {
    const { event, ownKeysInListener } = await openEvent(env);
    const expected = eventOwnKeys({ gettersOnPrototype, pedanticWpt });
    deepStrictEqual(ownKeysInListener, expected);
    deepStrictEqual(Reflect.ownKeys(event), expected);
    if (expected.length > 0) {
      const descriptor = Object.getOwnPropertyDescriptor(event, 'isTrusted');
      strictEqual(attributes(descriptor), 'dataec');
      strictEqual(descriptor.value, true);
    }
  },
};

export const openEventIsNotCloneable = {
  async test(ctrl, env) {
    const { event } = await openEvent(env);
    throws(() => structuredClone(event), {
      name: 'DataCloneError',
      message:
        'Could not serialize object of type "OpenEvent". This type does ' +
        'not support serialization.',
    });
  },
};

// #2.
export const openEventSourceText = {
  async test(ctrl, env) {
    const { event } = await openEvent(env);
    const OpenEvent = Object.getPrototypeOf(event).constructor;
    const source = Function.prototype.toString.call(OpenEvent);
    if (usingTsImpl) {
      ok(source.startsWith('function OpenEvent('), source);
      ok(!source.includes('[native code]'), source);
    } else {
      strictEqual(source, 'function OpenEvent() { [native code] }');
    }
  },
};
