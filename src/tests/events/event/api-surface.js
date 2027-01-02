// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// The shape of Event and CustomEvent: their members, in JSG's order and
// with JSG's attributes, names and lengths, the marks JSG puts on every
// runtime class, the brand checks, and where the globals live.
//
// Divergences (ledger in AGENTS.md):
// - #1: assigning a read-only attribute throws V8's TypeError for a
//   getter-only accessor, whose message differs from C++'s.
// - #3: TypeScript's CustomEvent inherits from Event, so it has Event's
//   constants.

import { deepStrictEqual, strictEqual, throws } from 'node:assert';
import {
  attributes,
  calledWithoutNew,
  illegalInvocation,
  kAttributes,
} from 'helpers';
import {
  usingTsImpl,
  pedanticWpt,
  specCompliantPropertyAttributes,
  immutablePrototypes,
} from 'which-impl';

const kMethods = [
  'stopImmediatePropagation',
  'preventDefault',
  'stopPropagation',
  'composedPath',
];

const kConstants = [
  ['NONE', 0],
  ['CAPTURING_PHASE', 1],
  ['AT_TARGET', 2],
  ['BUBBLING_PHASE', 3],
];

const kInternalClass = Symbol.for('cloudflare:internal-class');

// pedantic_wpt moves isTrusted to each event.
const kPrototypeAttributes = pedanticWpt
  ? kAttributes.filter((name) => name !== 'isTrusted')
  : kAttributes;

// The attributes with a setter.
function hasSetter(name) {
  return name === 'cancelBubble' || (name === 'returnValue' && pedanticWpt);
}

function symbolDescriptions(object) {
  return Object.getOwnPropertySymbols(object).map((symbol) =>
    symbol === Symbol.toStringTag ? 'Symbol.toStringTag' : symbol.description
  );
}

export const prototypeKeys = {
  test() {
    deepStrictEqual(
      Reflect.ownKeys(Event.prototype).filter((key) => typeof key === 'string'),
      [
        ...kPrototypeAttributes,
        ...kMethods,
        ...kConstants.map(([name]) => name),
        'constructor',
      ]
    );
    deepStrictEqual(
      Reflect.ownKeys(CustomEvent.prototype).filter(
        (key) => typeof key === 'string'
      ),
      ['detail', 'constructor']
    );
    for (const proto of [Event.prototype, CustomEvent.prototype]) {
      deepStrictEqual(symbolDescriptions(proto), [
        'Symbol.toStringTag',
        'cloudflare:internal-class',
        'kResourceTypeInspect',
      ]);
    }
  },
};

export const attributeAccessors = {
  test() {
    for (const [proto, name] of [
      ...kPrototypeAttributes.map((name) => [Event.prototype, name]),
      [CustomEvent.prototype, 'detail'],
    ]) {
      const descriptor = Object.getOwnPropertyDescriptor(proto, name);
      strictEqual(attributes(descriptor), 'accessorec', name);
      const { get, set } = descriptor;
      strictEqual(
        get.name,
        specCompliantPropertyAttributes ? `get ${name}` : '',
        name
      );
      strictEqual(get.length, 0, name);
      if (hasSetter(name)) {
        strictEqual(
          set.name,
          specCompliantPropertyAttributes ? `set ${name}` : '',
          name
        );
        strictEqual(set.length, specCompliantPropertyAttributes ? 1 : 0, name);
      } else {
        strictEqual(set, undefined, name);
      }
    }
  },
};

// The C++ Event's members are its prototype's accessors, so an event has no
// own property but pedantic_wpt's isTrusted.
export const instanceOwnProperties = {
  test() {
    for (const event of [new Event('x'), new CustomEvent('x', { detail: 1 })]) {
      if (pedanticWpt) {
        deepStrictEqual(Reflect.ownKeys(event), ['isTrusted']);
        deepStrictEqual(Object.getOwnPropertyDescriptor(event, 'isTrusted'), {
          value: false,
          writable: false,
          enumerable: true,
          configurable: true,
        });
      } else {
        deepStrictEqual(Reflect.ownKeys(event), []);
      }
    }
  },
};

export const methods = {
  test() {
    for (const name of kMethods) {
      const descriptor = Object.getOwnPropertyDescriptor(Event.prototype, name);
      strictEqual(attributes(descriptor), 'datawec', name);
      strictEqual(descriptor.value.name, name);
      strictEqual(descriptor.value.length, 0, name);
      strictEqual(Object.hasOwn(descriptor.value, 'prototype'), false, name);
      throws(() => new descriptor.value(), TypeError, name);
    }
  },
};

export const phaseConstants = {
  test() {
    for (const [name, value] of kConstants) {
      for (const holder of [Event, Event.prototype]) {
        deepStrictEqual(
          Object.getOwnPropertyDescriptor(holder, name),
          {
            value,
            writable: false,
            enumerable: true,
            configurable: !specCompliantPropertyAttributes,
          },
          name
        );
      }
      strictEqual(new CustomEvent('x')[name], value, name);
    }
  },
};

// #3. Each interface object is a function inheriting from
// Function.prototype in C++, but TypeScript's CustomEvent inherits from
// Event, as Web IDL says it should, and so has Event's constants.
export const interfaceObjects = {
  test() {
    strictEqual(Object.getPrototypeOf(Event.prototype), Object.prototype);
    strictEqual(Object.getPrototypeOf(CustomEvent.prototype), Event.prototype);
    strictEqual(Object.getPrototypeOf(Event), Function.prototype);
    strictEqual(
      Object.getPrototypeOf(CustomEvent),
      usingTsImpl ? Event : Function.prototype
    );
    strictEqual(CustomEvent.AT_TARGET, usingTsImpl ? 2 : undefined);
    deepStrictEqual(Reflect.ownKeys(Event), [
      'length',
      'name',
      'prototype',
      ...kConstants.map(([name]) => name),
    ]);
    deepStrictEqual(Reflect.ownKeys(CustomEvent), [
      'length',
      'name',
      'prototype',
    ]);
    for (const [ctor, name] of [
      [Event, 'Event'],
      [CustomEvent, 'CustomEvent'],
    ]) {
      deepStrictEqual(Object.getOwnPropertyDescriptor(ctor, 'name'), {
        value: name,
        writable: false,
        enumerable: false,
        configurable: true,
      });
      deepStrictEqual(Object.getOwnPropertyDescriptor(ctor, 'length'), {
        value: specCompliantPropertyAttributes ? 1 : 0,
        writable: false,
        enumerable: false,
        configurable: true,
      });
      deepStrictEqual(Object.getOwnPropertyDescriptor(ctor, 'prototype'), {
        value: ctor.prototype,
        writable: !immutablePrototypes,
        enumerable: false,
        configurable: false,
      });
      deepStrictEqual(
        Object.getOwnPropertyDescriptor(ctor.prototype, 'constructor'),
        { value: ctor, writable: true, enumerable: false, configurable: true }
      );
    }
  },
};

export const runtimeClassMarks = {
  test() {
    for (const [proto, name] of [
      [Event.prototype, 'Event'],
      [CustomEvent.prototype, 'CustomEvent'],
    ]) {
      deepStrictEqual(
        Object.getOwnPropertyDescriptor(proto, Symbol.toStringTag),
        { value: name, writable: true, enumerable: false, configurable: true }
      );
      deepStrictEqual(Object.getOwnPropertyDescriptor(proto, kInternalClass), {
        value: kInternalClass,
        writable: false,
        enumerable: false,
        configurable: false,
      });
    }
    strictEqual(
      Object.prototype.toString.call(new Event('x')),
      '[object Event]'
    );
    strictEqual(
      Object.prototype.toString.call(new CustomEvent('x')),
      '[object CustomEvent]'
    );
  },
};

// Every member rejects any receiver that is not an Event, an object that
// merely inherits from Event.prototype included, and detail rejects an
// Event that is not a CustomEvent.
export const brandChecks = {
  test() {
    const receivers = [
      {},
      undefined,
      null,
      1,
      Object.create(Event.prototype),
      new EventTarget(),
    ];
    for (const receiver of receivers) {
      for (const name of kPrototypeAttributes) {
        const { get, set } = Object.getOwnPropertyDescriptor(
          Event.prototype,
          name
        );
        throws(() => get.call(receiver), illegalInvocation, name);
        if (set !== undefined) {
          throws(() => set.call(receiver, false), illegalInvocation, name);
        }
      }
      for (const name of kMethods) {
        throws(
          () => Event.prototype[name].call(receiver),
          illegalInvocation,
          name
        );
      }
    }
    // Reading an attribute of the prototype itself.
    throws(() => Event.prototype.type, illegalInvocation);
    const detail = Object.getOwnPropertyDescriptor(
      CustomEvent.prototype,
      'detail'
    ).get;
    throws(() => detail.call(new Event('x')), illegalInvocation);
    throws(() => CustomEvent.prototype.detail, illegalInvocation);
    // Event's members accept a CustomEvent.
    const type = Object.getOwnPropertyDescriptor(Event.prototype, 'type').get;
    strictEqual(type.call(new CustomEvent('y')), 'y');
  },
};

export const constructorsRequireNew = {
  test() {
    throws(() => Event('x'), calledWithoutNew('Event'));
    throws(() => CustomEvent('x'), calledWithoutNew('CustomEvent'));
    throws(() => Event.call(new Event('x'), 'x'), calledWithoutNew('Event'));
  },
};

// #1. Module code is strict, so assigning an attribute without a setter
// throws.
export const readOnlyAttributesRejectAssignment = {
  test() {
    const event = new Event('x');
    for (const name of ['type', 'target', 'bubbles', 'eventPhase']) {
      throws(
        () => {
          event[name] = 'y';
        },
        {
          name: 'TypeError',
          message: usingTsImpl
            ? `Cannot set property ${name} of #<Event> which has only a getter`
            : `Cannot assign to read only property '${name}' of object ` +
              "'#<Event>'",
        },
        name
      );
    }
    strictEqual(event.type, 'x');
  },
};

// JSG defines the classes on the global scope's prototype chain, where
// JSG_NESTED_TYPE puts them. Under spec_compliant_property_attributes they
// are also own, non-enumerable properties of the global.
export const globals = {
  test() {
    const globalPrototype = Object.getPrototypeOf(globalThis);
    for (const [ctor, name] of [
      [Event, 'Event'],
      [CustomEvent, 'CustomEvent'],
    ]) {
      deepStrictEqual(
        Object.getOwnPropertyDescriptor(globalPrototype, name),
        { value: ctor, writable: true, enumerable: true, configurable: true },
        name
      );
      if (specCompliantPropertyAttributes) {
        deepStrictEqual(
          Object.getOwnPropertyDescriptor(globalThis, name),
          {
            value: ctor,
            writable: true,
            enumerable: false,
            configurable: true,
          },
          name
        );
      } else {
        strictEqual(Object.hasOwn(globalThis, name), false, name);
      }
    }
  },
};
