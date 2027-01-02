// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// The shape of EventTarget: its methods, in JSG's order and with JSG's
// attributes, names and lengths, the marks JSG puts on every runtime class,
// the brand checks, and where the global lives.

import { deepStrictEqual, strictEqual, throws } from 'node:assert';
import { attributes, illegalInvocation } from 'helpers';
import {
  specCompliantPropertyAttributes,
  immutablePrototypes,
  usingTsImpl,
} from 'which-impl';

const kMethods = [
  ['addEventListener', 2],
  ['removeEventListener', 2],
  ['dispatchEvent', 1],
];

const kInternalClass = Symbol.for('cloudflare:internal-class');

export const prototypeKeys = {
  test() {
    deepStrictEqual(
      Reflect.ownKeys(EventTarget.prototype).map((key) =>
        typeof key === 'symbol' && key !== Symbol.toStringTag
          ? key.description
          : key
      ),
      [
        ...kMethods.map(([name]) => name),
        'constructor',
        Symbol.toStringTag,
        'cloudflare:internal-class',
        'kResourceTypeInspect',
      ]
    );
    // A target has no own property.
    deepStrictEqual(Reflect.ownKeys(new EventTarget()), []);
  },
};

// JSG counts the required arguments only under
// spec_compliant_property_attributes.
export const methods = {
  test() {
    for (const [name, length] of kMethods) {
      const descriptor = Object.getOwnPropertyDescriptor(
        EventTarget.prototype,
        name
      );
      strictEqual(attributes(descriptor), 'datawec', name);
      strictEqual(descriptor.value.name, name);
      strictEqual(
        descriptor.value.length,
        specCompliantPropertyAttributes ? length : 0,
        name
      );
      strictEqual(Object.hasOwn(descriptor.value, 'prototype'), false, name);
      throws(() => new descriptor.value(), TypeError, name);
    }
  },
};

export const interfaceObject = {
  test() {
    strictEqual(Object.getPrototypeOf(EventTarget), Function.prototype);
    strictEqual(Object.getPrototypeOf(EventTarget.prototype), Object.prototype);
    deepStrictEqual(Reflect.ownKeys(EventTarget), [
      'length',
      'name',
      'prototype',
    ]);
    deepStrictEqual(Object.getOwnPropertyDescriptor(EventTarget, 'name'), {
      value: 'EventTarget',
      writable: false,
      enumerable: false,
      configurable: true,
    });
    deepStrictEqual(Object.getOwnPropertyDescriptor(EventTarget, 'length'), {
      value: 0,
      writable: false,
      enumerable: false,
      configurable: true,
    });
    deepStrictEqual(Object.getOwnPropertyDescriptor(EventTarget, 'prototype'), {
      value: EventTarget.prototype,
      writable: !immutablePrototypes,
      enumerable: false,
      configurable: false,
    });
    deepStrictEqual(
      Object.getOwnPropertyDescriptor(EventTarget.prototype, 'constructor'),
      {
        value: EventTarget,
        writable: true,
        enumerable: false,
        configurable: true,
      }
    );
  },
};

export const runtimeClassMarks = {
  test() {
    deepStrictEqual(
      Object.getOwnPropertyDescriptor(
        EventTarget.prototype,
        Symbol.toStringTag
      ),
      {
        value: 'EventTarget',
        writable: true,
        enumerable: false,
        configurable: true,
      }
    );
    deepStrictEqual(
      Object.getOwnPropertyDescriptor(EventTarget.prototype, kInternalClass),
      {
        value: kInternalClass,
        writable: false,
        enumerable: false,
        configurable: false,
      }
    );
    strictEqual(
      Object.prototype.toString.call(new EventTarget()),
      '[object EventTarget]'
    );
  },
};

export const constructor = {
  test() {
    throws(() => EventTarget(), {
      name: 'TypeError',
      message:
        "Failed to construct 'EventTarget': Please use the 'new' operator, " +
        'this object constructor cannot be called as a function.',
    });
    // Arguments are ignored.
    let read = false;
    const argument = {
      get capture() {
        read = true;
        return true;
      },
    };
    strictEqual(new EventTarget(argument, 1) instanceof EventTarget, true);
    strictEqual(read, false);
  },
};

// Every method rejects any receiver that is not a target, an object that
// merely inherits from EventTarget.prototype, and the prototype itself,
// included. Under the TypeScript implementation the methods are the global's,
// so an undefined or null receiver, a detached method's included, stands for
// the global, as WebIDL has it; under the C++ implementation it is rejected
// (#1).
export const brandChecks = {
  test() {
    const receivers = [
      {},
      1,
      new Event('x'),
      Object.create(EventTarget.prototype),
      EventTarget.prototype,
    ];
    if (!usingTsImpl) receivers.push(undefined, null);
    const listener = () => {};
    for (const receiver of receivers) {
      throws(
        () =>
          EventTarget.prototype.addEventListener.call(receiver, 'x', listener),
        illegalInvocation
      );
      throws(
        () =>
          EventTarget.prototype.removeEventListener.call(
            receiver,
            'x',
            listener
          ),
        illegalInvocation
      );
      throws(
        () =>
          EventTarget.prototype.dispatchEvent.call(receiver, new Event('x')),
        illegalInvocation
      );
    }
    const { addEventListener, removeEventListener } = new EventTarget();
    if (!usingTsImpl) {
      throws(() => addEventListener('x', listener), illegalInvocation);
      return;
    }
    let calls = 0;
    const counting = () => {
      calls++;
    };
    addEventListener('brand', counting);
    EventTarget.prototype.dispatchEvent.call(null, new Event('brand'));
    removeEventListener('brand', counting);
    globalThis.dispatchEvent(new Event('brand'));
    strictEqual(calls, 1);
  },
};

// The brand check comes before any argument is looked at.
export const brandCheckComesFirst = {
  test() {
    let read = false;
    const type = {
      toString() {
        read = true;
        return 'x';
      },
    };
    throws(
      () => EventTarget.prototype.addEventListener.call({}, type, () => {}),
      illegalInvocation
    );
    throws(
      () => EventTarget.prototype.addEventListener.call({}),
      illegalInvocation
    );
    throws(
      () => EventTarget.prototype.dispatchEvent.call({}),
      illegalInvocation
    );
    strictEqual(read, false);
  },
};

// main-post.ts defines EventTarget on WorkerGlobalScope.prototype, where
// JSG_NESTED_TYPE put it: on the global's, and on the exposed class's, which
// JSG builds from a different template. Under
// spec_compliant_property_attributes, it also defines it on the global
// scope's prototype, enumerable, and on the global, not.
export const globals = {
  test() {
    const globalPrototype = Object.getPrototypeOf(globalThis);
    const workerGlobalScopePrototype = Object.getPrototypeOf(globalPrototype);
    for (const prototype of [
      workerGlobalScopePrototype,
      WorkerGlobalScope.prototype,
    ]) {
      deepStrictEqual(
        Object.getOwnPropertyDescriptor(prototype, 'EventTarget'),
        {
          value: EventTarget,
          writable: true,
          enumerable: true,
          configurable: true,
        }
      );
    }
    if (specCompliantPropertyAttributes) {
      deepStrictEqual(
        Object.getOwnPropertyDescriptor(globalPrototype, 'EventTarget'),
        {
          value: EventTarget,
          writable: true,
          enumerable: true,
          configurable: true,
        }
      );
      deepStrictEqual(
        Object.getOwnPropertyDescriptor(globalThis, 'EventTarget'),
        {
          value: EventTarget,
          writable: true,
          enumerable: false,
          configurable: true,
        }
      );
    } else {
      strictEqual(Object.hasOwn(globalPrototype, 'EventTarget'), false);
      strictEqual(Object.hasOwn(globalThis, 'EventTarget'), false);
    }
  },
};
