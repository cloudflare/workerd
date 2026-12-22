// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// ErrorEvent, the class of the 'error' event the runtime fires for
// reportError(), which user code can construct too. JSG converts `message`
// and `filename` with ToString and `lineno` and `colno` as C++ ints, and
// keeps `error` as it is. Its attributes are accessors of the prototype
// under every flag. Holds under every cell.
//
// Divergence (ledger in AGENTS.md):
// - #1: the interface object inherits from Function.prototype on C++ and
//   from Event on TypeScript.
// - #2: Function.prototype.toString() of the C++ constructor shows no
//   source, and of the TypeScript one, its source.
// - #3: a lone surrogate in the type, the message or the filename becomes
//   three U+FFFD on C++, and is kept on TypeScript.

import { deepStrictEqual, ok, strictEqual, throws } from 'node:assert';
import {
  attributes,
  calledWithoutNew,
  checkIntConversion,
  eventOwnKeys,
  illegalInvocation,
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

// ErrorEvent's attributes, in the order JSG registers them, which is the
// order of ErrorEvent.prototype's own keys.
const kErrorEventAttributes = [
  'filename',
  'message',
  'lineno',
  'colno',
  'error',
];

// An ErrorEvent has only Event's own properties.
const kOwnKeys = eventOwnKeys({ gettersOnPrototype, pedanticWpt });

function memberOf(name, value) {
  return new ErrorEvent('x', { [name]: value })[name];
}

function getter(name) {
  return Object.getOwnPropertyDescriptor(ErrorEvent.prototype, name).get;
}

// Calls reportError(value) and returns the 'error' event the global scope
// fires, and the event's own keys as the listener saw them.
function reportedErrorEvent(value) {
  let result;
  const listener = (event) => {
    result = { event, ownKeysInListener: Reflect.ownKeys(event) };
  };
  globalThis.addEventListener('error', listener);
  try {
    reportError(value);
  } finally {
    globalThis.removeEventListener('error', listener);
  }
  return result;
}

// #1. A global, on the global scope's prototype, and an own property of the
// global too under spec_compliant_property_attributes.
export const errorEventInterfaceObject = {
  test() {
    const globalPrototype = Object.getPrototypeOf(globalThis);
    strictEqual(
      attributes(
        Object.getOwnPropertyDescriptor(globalPrototype, 'ErrorEvent')
      ),
      'datawec'
    );
    const own = Object.getOwnPropertyDescriptor(globalThis, 'ErrorEvent');
    if (specCompliantPropertyAttributes) {
      strictEqual(attributes(own), 'datawc');
      strictEqual(own.value, ErrorEvent);
    } else {
      strictEqual(own, undefined);
    }
    deepStrictEqual(Reflect.ownKeys(ErrorEvent), [
      'length',
      'name',
      'prototype',
    ]);
    strictEqual(ErrorEvent.name, 'ErrorEvent');
    strictEqual(ErrorEvent.length, specCompliantPropertyAttributes ? 1 : 0);
    strictEqual(
      attributes(Object.getOwnPropertyDescriptor(ErrorEvent, 'prototype')),
      immutablePrototypes ? 'data' : 'dataw'
    );
    strictEqual(
      Object.getPrototypeOf(ErrorEvent),
      usingTsImpl ? Event : Function.prototype
    );
    strictEqual(Object.getPrototypeOf(ErrorEvent.prototype), Event.prototype);
  },
};

// The attributes are enumerable, configurable accessors without a setter,
// before the constructor, under every flag. The getters are plain
// functions, with a `prototype`, whose names are Web IDL's under
// spec_compliant_property_attributes and empty otherwise.
export const errorEventPrototype = {
  test() {
    const proto = ErrorEvent.prototype;
    deepStrictEqual(Reflect.ownKeys(proto).map(keyName), [
      ...kErrorEventAttributes,
      'constructor',
      ...(setToStringTag ? ['Symbol.toStringTag'] : []),
      'cloudflare:internal-class',
      'kResourceTypeInspect',
    ]);
    for (const name of kErrorEventAttributes) {
      const descriptor = Object.getOwnPropertyDescriptor(proto, name);
      strictEqual(attributes(descriptor), 'accessorec', name);
      strictEqual(descriptor.set, undefined, name);
      strictEqual(
        descriptor.get.name,
        specCompliantPropertyAttributes ? `get ${name}` : '',
        name
      );
      strictEqual(descriptor.get.length, 0, name);
      ok('prototype' in descriptor.get, name);
    }
    strictEqual(
      attributes(Object.getOwnPropertyDescriptor(proto, 'constructor')),
      'datawc'
    );
    const tag = setToStringTag ? 'ErrorEvent' : 'Object';
    strictEqual(
      Object.prototype.toString.call(new ErrorEvent('x')),
      `[object ${tag}]`
    );
  },
};

// A getter throws on anything but an ErrorEvent: an Event, even one made
// with ErrorEvent as its new target, a plain object, and the prototype.
export const errorEventBrandChecks = {
  test() {
    const notErrorEvents = [
      new Event('x'),
      Reflect.construct(Event, ['x'], ErrorEvent),
      {},
      ErrorEvent.prototype,
      Object.create(ErrorEvent.prototype),
    ];
    for (const name of kErrorEventAttributes) {
      for (const receiver of notErrorEvents) {
        throws(() => getter(name).call(receiver), illegalInvocation, name);
      }
      throws(() => getter(name).call(undefined), illegalInvocation, name);
      throws(() => getter(name).call(1), illegalInvocation, name);
    }
    throws(() => ErrorEvent.prototype.message, illegalInvocation);
  },
};

// The type as Event's constructor takes it (#3), and JSG's errors for the
// arguments. Further arguments are ignored.
export const errorEventTypeAndArguments = {
  test() {
    throws(() => new ErrorEvent(), typeMissing('ErrorEvent'));
    throws(() => ErrorEvent('x'), calledWithoutNew('ErrorEvent'));
    strictEqual(new ErrorEvent(undefined).type, 'undefined');
    strictEqual(new ErrorEvent({ toString: () => 'y' }).type, 'y');
    throws(() => new ErrorEvent(Symbol('s')), {
      name: 'TypeError',
      message: 'Cannot convert a Symbol value to a string',
    });
    strictEqual(
      new ErrorEvent('a\uD800b').type,
      usingTsImpl ? 'a\uD800b' : 'a���b'
    );
    strictEqual(new ErrorEvent('x', {}, 5).lineno, 0);
  },
};

// Undefined and null are an empty dictionary; any other object, a function
// or an array included, is read as one, inherited members included.
export const errorEventInitDictionary = {
  test() {
    const fromNull = new ErrorEvent('x', null);
    deepStrictEqual([fromNull.message, fromNull.lineno], ['', 0]);
    for (const init of [5, 'abc', Symbol('s'), true]) {
      throws(
        () => new ErrorEvent('x', init),
        initNotAnObject('ErrorEvent', 'ErrorEventInit')
      );
    }
    const fn = () => {};
    fn.lineno = 7;
    strictEqual(new ErrorEvent('x', fn).lineno, 7);
    strictEqual(new ErrorEvent('x', [1]).lineno, 0);
    strictEqual(new ErrorEvent('x', Object.create({ colno: 9 })).colno, 9);
  },
};

// Each member is read once, in this order, and converted before the next is
// read.
export const errorEventInitMembersReadInOrder = {
  test() {
    const log = [];
    const error = new Error('e');
    const values = {
      bubbles: true,
      cancelable: true,
      composed: true,
      message: {
        toString() {
          log.push('message.toString');
          return 'm';
        },
      },
      filename: {
        toString() {
          log.push('filename.toString');
          return 'f';
        },
      },
      lineno: {
        valueOf() {
          log.push('lineno.valueOf');
          return 3;
        },
      },
      colno: {
        valueOf() {
          log.push('colno.valueOf');
          return 4;
        },
      },
      error,
    };
    const init = new Proxy(values, {
      get(target, key) {
        log.push(key);
        return target[key];
      },
    });
    const event = new ErrorEvent('x', init);
    deepStrictEqual(log, [
      'bubbles',
      'cancelable',
      'composed',
      'message',
      'message.toString',
      'filename',
      'filename.toString',
      'lineno',
      'lineno.valueOf',
      'colno',
      'colno.valueOf',
      'error',
    ]);
    deepStrictEqual(
      [
        event.bubbles,
        event.cancelable,
        event.composed,
        event.message,
        event.filename,
        event.lineno,
        event.colno,
      ],
      [true, true, true, 'm', 'f', 3, 4]
    );
    strictEqual(event.error, error);
  },
};

// ToString (#3 for a lone surrogate).
export const errorEventStringConversion = {
  test() {
    for (const name of ['message', 'filename']) {
      strictEqual(memberOf(name, undefined), '', name);
      strictEqual(memberOf(name, null), 'null', name);
      strictEqual(memberOf(name, 5), '5', name);
      strictEqual(memberOf(name, { toString: () => 'r' }), 'r', name);
      strictEqual(memberOf(name, [1, 2]), '1,2', name);
      strictEqual(memberOf(name, 'a\u{1F600}'), 'a\u{1F600}', name);
      strictEqual(
        memberOf(name, 'a\uDC00b'),
        usingTsImpl ? 'a\uDC00b' : 'a���b',
        name
      );
      throws(() => memberOf(name, Symbol('s')), {
        name: 'TypeError',
        message: 'Cannot convert a Symbol value to a string',
      });
    }
  },
};

// JSG's int.
export const errorEventIntConversion = {
  test() {
    checkIntConversion((value) => memberOf('lineno', value));
    checkIntConversion((value) => memberOf('colno', value));
  },
};

// `error` is any value, kept as it is.
export const errorEventErrorMember = {
  test() {
    for (const value of [undefined, null, 0, 'x', false, 1n]) {
      strictEqual(memberOf('error', value), value);
    }
    const error = new Error('boom');
    strictEqual(memberOf('error', error), error);
    const symbol = Symbol('s');
    strictEqual(memberOf('error', symbol), symbol);
  },
};

export const errorEventDefaults = {
  test() {
    const event = new ErrorEvent('x');
    deepStrictEqual(
      [
        event.type,
        event.message,
        event.filename,
        event.lineno,
        event.colno,
        event.error,
        event.isTrusted,
        event.bubbles,
        event.cancelable,
        event.composed,
      ],
      ['x', '', '', 0, 0, undefined, false, false, false, false]
    );
    ok('error' in event);
  },
};

// Only Event's own properties, from the time the event is made: on a
// constructed event, a subclass's, one made with another new target, and
// the runtime's. A subclass can override an attribute.
export const errorEventOwnProperties = {
  test() {
    class Subclass extends ErrorEvent {
      get message() {
        return 'overridden';
      }
    }
    class Other {}
    const { event: runtimeEvent, ownKeysInListener } =
      reportedErrorEvent('str');
    deepStrictEqual(ownKeysInListener, kOwnKeys);
    const events = [
      new ErrorEvent('x', { message: 'm', lineno: 2 }),
      new Subclass('x', { message: 'm', lineno: 2 }),
      Reflect.construct(ErrorEvent, ['x', { message: 'm', lineno: 2 }], Other),
      runtimeEvent,
    ];
    for (const event of events) {
      deepStrictEqual(Reflect.ownKeys(event), kOwnKeys);
    }
    strictEqual(Object.getPrototypeOf(events[1]), Subclass.prototype);
    deepStrictEqual(
      [events[1].message, events[1].lineno, getter('message').call(events[1])],
      ['overridden', 2, 'm']
    );
    strictEqual(Object.getPrototypeOf(events[2]), Other.prototype);
    strictEqual(getter('lineno').call(events[2]), 2);
  },
};

// reportError() fires a trusted 'error' event at the global scope, neither
// bubbling, cancelable nor composed, with the message V8 gives the value,
// the location it was reported at, and the value itself.
export const errorEventFromReportError = {
  test() {
    const error = new Error('boom');
    const { event } = reportedErrorEvent(error);
    strictEqual(Object.getPrototypeOf(event), ErrorEvent.prototype);
    deepStrictEqual(
      [
        event.type,
        event.message,
        event.isTrusted,
        event.bubbles,
        event.cancelable,
        event.composed,
      ],
      ['error', 'Uncaught Error: boom', true, false, false, false]
    );
    strictEqual(event.error, error);
    ok(event.filename.endsWith('error-event'), event.filename);
    ok(event.lineno > 0, String(event.lineno));
    ok(event.colno > 0, String(event.colno));

    const { event: fromString } = reportedErrorEvent('str');
    deepStrictEqual(
      [fromString.message, fromString.error, typeof fromString.lineno],
      ['Uncaught str', 'str', 'number']
    );
    ok(fromString.filename.endsWith('error-event'), fromString.filename);
  },
};

export const errorEventIsNotCloneable = {
  test() {
    throws(() => structuredClone(new ErrorEvent('x')), {
      name: 'DataCloneError',
      message:
        'Could not serialize object of type "ErrorEvent". This type does ' +
        'not support serialization.',
    });
  },
};

// #2.
export const errorEventSourceText = {
  test() {
    const source = Function.prototype.toString.call(ErrorEvent);
    if (usingTsImpl) {
      ok(source.startsWith('function ErrorEvent('), source);
      ok(!source.includes('[native code]'), source);
    } else {
      strictEqual(source, 'function ErrorEvent() { [native code] }');
    }
  },
};
