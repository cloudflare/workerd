// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// CloseEvent, the class of the 'close' event a WebSocket fires, which user
// code can construct too. JSG converts `code` as a C++ int and `reason` as a
// USVString, and its attributes are own data properties of each event under
// every flag. Holds under every cell.
//
// Divergence (ledger in AGENTS.md):
// - #1: the interface object inherits from Function.prototype on C++ and
//   from Event on TypeScript.
// - #2: Function.prototype.toString() of the C++ constructor shows no
//   source, and of the TypeScript one, its source.
// - #3: a lone surrogate in the type becomes three U+FFFD on C++, and is
//   kept on TypeScript.

import { deepStrictEqual, ok, strictEqual, throws } from 'node:assert';
import {
  attributes,
  calledWithoutNew,
  checkIntConversion,
  closeEvent,
  eventOwnKeys,
  initNotAnObject,
  keyName,
  typeMissing,
} from 'helpers';
import {
  usingTsImpl,
  pedanticWpt,
  specCompliantPropertyAttributes,
  immutablePrototypes,
  gettersOnPrototype,
  setToStringTag,
} from 'which-impl';

// CloseEvent's own properties, in the order JSG defines them: its
// attributes, in the reverse of the order it registers them, then Event's.
const kOwnKeys = [
  'wasClean',
  'reason',
  'code',
  ...eventOwnKeys({ gettersOnPrototype, pedanticWpt }),
];

function codeOf(code) {
  return new CloseEvent('x', { code }).code;
}

function reasonOf(reason) {
  return new CloseEvent('x', { reason }).reason;
}

// #1. A global, on the global scope's prototype, and an own property of the
// global too under spec_compliant_property_attributes.
export const closeEventInterfaceObject = {
  test() {
    const globalPrototype = Object.getPrototypeOf(globalThis);
    strictEqual(
      attributes(
        Object.getOwnPropertyDescriptor(globalPrototype, 'CloseEvent')
      ),
      'datawec'
    );
    const own = Object.getOwnPropertyDescriptor(globalThis, 'CloseEvent');
    if (specCompliantPropertyAttributes) {
      strictEqual(attributes(own), 'datawc');
      strictEqual(own.value, CloseEvent);
    } else {
      strictEqual(own, undefined);
    }
    deepStrictEqual(Reflect.ownKeys(CloseEvent), [
      'length',
      'name',
      'prototype',
    ]);
    strictEqual(CloseEvent.name, 'CloseEvent');
    strictEqual(CloseEvent.length, specCompliantPropertyAttributes ? 1 : 0);
    strictEqual(
      attributes(Object.getOwnPropertyDescriptor(CloseEvent, 'prototype')),
      immutablePrototypes ? 'data' : 'dataw'
    );
    strictEqual(
      Object.getPrototypeOf(CloseEvent),
      usingTsImpl ? Event : Function.prototype
    );
    strictEqual(Object.getPrototypeOf(CloseEvent.prototype), Event.prototype);
  },
};

// No member of its own: its attributes are instance properties.
export const closeEventPrototype = {
  test() {
    const proto = CloseEvent.prototype;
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
    const tag = setToStringTag ? 'CloseEvent' : 'Object';
    strictEqual(
      Object.prototype.toString.call(new CloseEvent('x')),
      `[object ${tag}]`
    );
    strictEqual(Object.create(proto).code, undefined);
  },
};

// The type as Event's constructor takes it (#3), and JSG's errors for the
// arguments. Further arguments are ignored.
export const closeEventTypeAndArguments = {
  test() {
    throws(() => new CloseEvent(), typeMissing('CloseEvent'));
    throws(() => CloseEvent('x'), calledWithoutNew('CloseEvent'));
    strictEqual(new CloseEvent(undefined).type, 'undefined');
    strictEqual(new CloseEvent({ toString: () => 'y' }).type, 'y');
    throws(() => new CloseEvent(Symbol('s')), {
      name: 'TypeError',
      message: 'Cannot convert a Symbol value to a string',
    });
    strictEqual(
      new CloseEvent('a\uD800b').type,
      usingTsImpl ? 'a\uD800b' : 'a���b'
    );
    strictEqual(new CloseEvent('x', {}, 5).code, 0);
  },
};

// Undefined and null are an empty dictionary; any other object, a function
// or an array included, is read as one, inherited members included.
export const closeEventInitDictionary = {
  test() {
    deepStrictEqual(
      [new CloseEvent('x', null).code, new CloseEvent('x', null).reason],
      [0, '']
    );
    for (const init of [5, 'abc', Symbol('s'), true]) {
      throws(
        () => new CloseEvent('x', init),
        initNotAnObject('CloseEvent', 'Initializer')
      );
    }
    const fn = () => {};
    fn.code = 7;
    strictEqual(new CloseEvent('x', fn).code, 7);
    strictEqual(new CloseEvent('x', [1]).code, 0);
    strictEqual(new CloseEvent('x', Object.create({ code: 9 })).code, 9);
  },
};

// Each member is read once, in this order, and converted before the next is
// read.
export const closeEventInitMembersReadInOrder = {
  test() {
    const log = [];
    const values = {
      bubbles: true,
      cancelable: true,
      composed: true,
      code: {
        valueOf() {
          log.push('code.valueOf');
          return 3;
        },
      },
      reason: {
        toString() {
          log.push('reason.toString');
          return 'r';
        },
      },
      wasClean: 1,
    };
    const init = new Proxy(values, {
      get(target, key) {
        log.push(key);
        return target[key];
      },
    });
    const event = new CloseEvent('x', init);
    deepStrictEqual(log, [
      'bubbles',
      'cancelable',
      'composed',
      'code',
      'code.valueOf',
      'reason',
      'reason.toString',
      'wasClean',
    ]);
    deepStrictEqual(
      [
        event.bubbles,
        event.cancelable,
        event.composed,
        event.code,
        event.reason,
        event.wasClean,
      ],
      [true, true, true, 3, 'r', true]
    );
  },
};

// JSG's int.
export const closeEventCodeConversion = {
  test() {
    checkIntConversion(codeOf);
  },
};

// JSG's USVString: ToString, with each lone surrogate replaced by U+FFFD.
export const closeEventReasonConversion = {
  test() {
    strictEqual(reasonOf(undefined), '');
    strictEqual(reasonOf(null), 'null');
    strictEqual(reasonOf(5), '5');
    strictEqual(reasonOf('\uD800'), '�');
    strictEqual(reasonOf('a\uDC00b'), 'a�b');
    strictEqual(reasonOf('a\u{1F600}'), 'a\u{1F600}');
    strictEqual(reasonOf({ toString: () => 'r' }), 'r');
    strictEqual(reasonOf([1, 2]), '1,2');
    throws(() => reasonOf(Symbol('s')), {
      name: 'TypeError',
      message: 'Cannot convert a Symbol value to a string',
    });
  },
};

export const closeEventWasCleanConversion = {
  test() {
    const cases = [
      [0, false],
      [1, true],
      ['', false],
      ['a', true],
      [null, false],
      [{}, true],
    ];
    for (const [wasClean, expected] of cases) {
      strictEqual(new CloseEvent('x', { wasClean }).wasClean, expected);
    }
  },
};

export const closeEventDefaults = {
  test() {
    const event = new CloseEvent('x');
    deepStrictEqual(
      [
        event.type,
        event.code,
        event.reason,
        event.wasClean,
        event.isTrusted,
        event.bubbles,
        event.cancelable,
        event.composed,
      ],
      ['x', 0, '', false, false, false, false, false]
    );
  },
};

// Read-only, enumerable and configurable data properties, before Event's
// own properties, from the time the event is made: on a constructed event,
// a subclass's, one made with another new target, and the runtime's.
export const closeEventOwnProperties = {
  async test() {
    class Subclass extends CloseEvent {}
    class Other {}
    const { event: runtimeEvent, ownKeysInListener } = await closeEvent(
      4001,
      'bye'
    );
    deepStrictEqual(ownKeysInListener, kOwnKeys);
    const events = [
      new CloseEvent('x', { code: 1 }),
      new Subclass('x', { code: 1 }),
      Reflect.construct(CloseEvent, ['x', { code: 1 }], Other),
      runtimeEvent,
    ];
    for (const event of events) {
      deepStrictEqual(Reflect.ownKeys(event), kOwnKeys);
      for (const key of ['wasClean', 'reason', 'code']) {
        strictEqual(
          attributes(Object.getOwnPropertyDescriptor(event, key)),
          'dataec',
          key
        );
      }
    }
    strictEqual(Object.getPrototypeOf(events[1]), Subclass.prototype);
    strictEqual(Object.getPrototypeOf(events[2]), Other.prototype);
    strictEqual(events[2].code, 1);
    const event = events[0];
    throws(
      () => {
        event.code = 5;
      },
      {
        name: 'TypeError',
        message:
          "Cannot assign to read only property 'code' of object " +
          "'#<CloseEvent>'",
      }
    );
    ok(delete event.code);
    strictEqual(event.code, undefined);
  },
};

// Trusted, and neither bubbling, cancelable nor composed.
export const closeEventFromTheRuntime = {
  async test() {
    const { event, target } = await closeEvent(4001, 'bye');
    strictEqual(Object.getPrototypeOf(event), CloseEvent.prototype);
    deepStrictEqual(
      [
        event.type,
        event.code,
        event.reason,
        event.wasClean,
        event.isTrusted,
        event.bubbles,
        event.cancelable,
        event.composed,
        event.target,
      ],
      ['close', 4001, 'bye', true, true, false, false, false, target]
    );
  },
};

export const closeEventIsNotCloneable = {
  test() {
    throws(() => structuredClone(new CloseEvent('x')), {
      name: 'DataCloneError',
      message:
        'Could not serialize object of type "CloseEvent". This type does ' +
        'not support serialization.',
    });
  },
};

// #2.
export const closeEventSourceText = {
  test() {
    const source = Function.prototype.toString.call(CloseEvent);
    if (usingTsImpl) {
      ok(source.startsWith('function CloseEvent('), source);
      ok(!source.includes('[native code]'), source);
    } else {
      strictEqual(source, 'function CloseEvent() { [native code] }');
    }
  },
};
