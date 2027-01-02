// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// The shape of AbortSignal and AbortController: their members, in JSG's
// order and with JSG's attributes, names and lengths; the own properties the
// flags give each object; the constructors; the brand checks; and where the
// globals live.

import { deepStrictEqual, ok, strictEqual, throws } from 'node:assert';
import { attributes, illegalInvocation } from 'helpers';
import {
  usingTsImpl,
  tsEventTarget,
  gettersOnPrototype,
  specCompliantPropertyAttributes,
  immutablePrototypes,
  setToStringTag,
  experimental,
} from 'which-impl';

// An object's own keys, with symbols other than Symbol.toStringTag by their
// description.
function keys(object) {
  return Reflect.ownKeys(object).map((key) =>
    typeof key === 'symbol' && key !== Symbol.toStringTag
      ? key.description
      : key
  );
}

// The marks JSG puts on every runtime class's prototype, after its members.
function classMarks() {
  return [
    'constructor',
    ...(setToStringTag ? [Symbol.toStringTag] : []),
    'cloudflare:internal-class',
    'kResourceTypeInspect',
  ];
}

// JSG counts the required arguments only under
// spec_compliant_property_attributes.
function checkMethod(holder, name, length) {
  const descriptor = Object.getOwnPropertyDescriptor(holder, name);
  strictEqual(attributes(descriptor), 'datawec', name);
  strictEqual(descriptor.value.name, name);
  strictEqual(
    descriptor.value.length,
    specCompliantPropertyAttributes ? length : 0,
    name
  );
  ok(!('prototype' in descriptor.value), name);
  throws(() => new descriptor.value(), { name: 'TypeError' }, name);
}

// An accessor of a prototype: unnamed, and with no length, unless
// spec_compliant_property_attributes names it as Web IDL does.
function checkAccessor(holder, name, { settable = false } = {}) {
  const descriptor = Object.getOwnPropertyDescriptor(holder, name);
  strictEqual(attributes(descriptor), 'accessorec', name);
  strictEqual(
    descriptor.get.name,
    specCompliantPropertyAttributes ? `get ${name}` : '',
    name
  );
  strictEqual(descriptor.get.length, 0, name);
  if (settable) {
    strictEqual(
      descriptor.set.name,
      specCompliantPropertyAttributes ? `set ${name}` : '',
      name
    );
    strictEqual(
      descriptor.set.length,
      specCompliantPropertyAttributes ? 1 : 0,
      name
    );
  } else {
    strictEqual(descriptor.set, undefined, name);
  }
}

function checkConstructor(ctor, name) {
  strictEqual(ctor.name, name);
  strictEqual(ctor.length, 0);
  strictEqual(
    attributes(Object.getOwnPropertyDescriptor(ctor, 'prototype')),
    immutablePrototypes ? 'data' : 'dataw'
  );
  strictEqual(ctor.prototype.constructor, ctor);
}

export const signalStatics = {
  test() {
    checkConstructor(AbortSignal, 'AbortSignal');
    deepStrictEqual(keys(AbortSignal), [
      'length',
      'name',
      'prototype',
      'abort',
      'timeout',
      'any',
    ]);
    checkMethod(AbortSignal, 'abort', 0);
    checkMethod(AbortSignal, 'timeout', 1);
    checkMethod(AbortSignal, 'any', 1);
  },
};

export const signalPrototype = {
  test() {
    const testOnly = experimental
      ? ['getNativeRegistrationCountForTest', 'dropRpcTriggersForTest']
      : [];
    deepStrictEqual(keys(AbortSignal.prototype), [
      ...(gettersOnPrototype ? ['aborted', 'reason'] : []),
      'onabort',
      'throwIfAborted',
      ...testOnly,
      ...classMarks(),
    ]);
    if (gettersOnPrototype) {
      checkAccessor(AbortSignal.prototype, 'aborted');
      checkAccessor(AbortSignal.prototype, 'reason');
    }
    checkAccessor(AbortSignal.prototype, 'onabort', { settable: true });
    checkMethod(AbortSignal.prototype, 'throwIfAborted', 0);
    for (const name of testOnly) {
      checkMethod(AbortSignal.prototype, name, 0);
    }
    if (experimental) {
      strictEqual(
        new AbortController().signal.getNativeRegistrationCountForTest(),
        0
      );
    }
  },
};

export const controllerShape = {
  test() {
    checkConstructor(AbortController, 'AbortController');
    deepStrictEqual(keys(AbortController), ['length', 'name', 'prototype']);
    deepStrictEqual(keys(AbortController.prototype), [
      ...(gettersOnPrototype ? ['signal'] : []),
      'abort',
      ...classMarks(),
    ]);
    if (gettersOnPrototype) {
      checkAccessor(AbortController.prototype, 'signal');
    }
    checkMethod(AbortController.prototype, 'abort', 0);
  },
};

// Without workers_api_getters_setters_on_prototype, JSG makes `reason` and
// `aborted` own properties of each signal, in that order, and `signal` one
// of each controller. A signal's are data properties of C++, and accessors
// of the TypeScript implementation, whose values change (ledger); both are
// read-only. A controller's is a data property of both.
export const ownProperties = {
  test() {
    const controller = new AbortController();
    const { signal } = controller;
    if (gettersOnPrototype) {
      deepStrictEqual(Reflect.ownKeys(signal), []);
      deepStrictEqual(Reflect.ownKeys(controller), []);
      strictEqual(JSON.stringify(signal), '{}');
      return;
    }
    deepStrictEqual(Reflect.ownKeys(signal), ['reason', 'aborted']);
    for (const name of ['reason', 'aborted']) {
      const descriptor = Object.getOwnPropertyDescriptor(signal, name);
      strictEqual(
        attributes(descriptor),
        usingTsImpl ? 'accessorec' : 'dataec',
        name
      );
      if (usingTsImpl) strictEqual(descriptor.set, undefined, name);
    }
    strictEqual(JSON.stringify(signal), '{"aborted":false}');
    deepStrictEqual(Reflect.ownKeys(controller), ['signal']);
    const descriptor = Object.getOwnPropertyDescriptor(controller, 'signal');
    strictEqual(attributes(descriptor), 'dataec');
    strictEqual(descriptor.value, signal);

    // The values follow the signal's state, and stay read-only (a module is
    // strict code, so assigning one throws).
    controller.abort(3);
    strictEqual(signal.aborted, true);
    strictEqual(signal.reason, 3);
    throws(() => {
      signal.aborted = false;
    }, TypeError);
    strictEqual(signal.aborted, true);
  },
};

export const constructors = {
  test() {
    const illegalConstructor = {
      name: 'TypeError',
      message: 'Illegal constructor',
    };
    throws(() => new AbortSignal(), illegalConstructor);
    throws(() => AbortSignal(), illegalConstructor);
    class Subclass extends AbortSignal {}
    throws(() => new Subclass(), illegalConstructor);

    throws(() => AbortController(), {
      name: 'TypeError',
      message:
        "Failed to construct 'AbortController': Please use the 'new' " +
        'operator, this object constructor cannot be called as a function.',
    });
    // Arguments are ignored.
    ok(new AbortController(1, 2) instanceof AbortController);
    class Controller extends AbortController {}
    const controller = new Controller();
    ok(controller instanceof AbortController);
    ok(controller.signal instanceof AbortSignal);
    strictEqual(controller.signal, controller.signal);
    strictEqual(controller.signal.constructor, AbortSignal);
  },
};

export const brandChecks = {
  test() {
    const { signal } = new AbortController();
    const prototypeGetter = (holder, name) =>
      Object.getOwnPropertyDescriptor(holder, name).get;
    if (gettersOnPrototype) {
      for (const name of ['aborted', 'reason']) {
        throws(
          () => prototypeGetter(AbortSignal.prototype, name).call({}),
          illegalInvocation,
          name
        );
      }
      throws(
        () => prototypeGetter(AbortController.prototype, 'signal').call({}),
        illegalInvocation
      );
    }
    const onabort = Object.getOwnPropertyDescriptor(
      AbortSignal.prototype,
      'onabort'
    );
    throws(() => onabort.get.call({}), illegalInvocation);
    throws(() => onabort.set.call({}, null), illegalInvocation);
    throws(() => signal.throwIfAborted.call({}), illegalInvocation);
    throws(() => signal.throwIfAborted.call(undefined), illegalInvocation);
    const { abort } = AbortController.prototype;
    throws(() => abort.call({}), illegalInvocation);
    throws(() => abort.call(signal), illegalInvocation);
    throws(() => abort(), illegalInvocation);
    // The statics ignore their receiver.
    strictEqual(AbortSignal.abort.call(5).aborted, true);
    strictEqual(AbortSignal.any.call(undefined, []).aborted, false);
    strictEqual(AbortSignal.timeout.call(undefined, 1e9).aborted, false);
  },
};

// AbortSignal extends EventTarget. The class itself inherits from
// EventTarget under the TypeScript implementations, and from
// Function.prototype under C++ alone (ledger).
export const inheritance = {
  test() {
    strictEqual(
      Object.getPrototypeOf(AbortSignal.prototype),
      EventTarget.prototype
    );
    ok(new AbortController().signal instanceof EventTarget);
    strictEqual(
      Object.getPrototypeOf(AbortSignal),
      usingTsImpl || tsEventTarget ? EventTarget : Function.prototype
    );
    strictEqual(
      Object.getPrototypeOf(AbortController.prototype),
      Object.prototype
    );
    strictEqual(Object.getPrototypeOf(AbortController), Function.prototype);
  },
};

export const toStringTag = {
  test() {
    const controller = new AbortController();
    strictEqual(
      Object.prototype.toString.call(controller.signal),
      setToStringTag ? '[object AbortSignal]' : '[object Object]'
    );
    strictEqual(
      Object.prototype.toString.call(controller),
      setToStringTag ? '[object AbortController]' : '[object Object]'
    );
  },
};

// The classes are properties of the global scope's prototype, and own
// properties of the global too under spec_compliant_property_attributes.
export const globals = {
  test() {
    const globalPrototype = Object.getPrototypeOf(globalThis);
    for (const [name, ctor] of [
      ['AbortSignal', AbortSignal],
      ['AbortController', AbortController],
    ]) {
      const inherited = Object.getOwnPropertyDescriptor(globalPrototype, name);
      strictEqual(attributes(inherited), 'datawec', name);
      strictEqual(inherited.value, ctor, name);
      const own = Object.getOwnPropertyDescriptor(globalThis, name);
      if (specCompliantPropertyAttributes) {
        strictEqual(attributes(own), 'datawc', name);
        strictEqual(own.value, ctor, name);
      } else {
        strictEqual(own, undefined, name);
      }
    }
  },
};
