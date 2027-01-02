// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// MessageEvent, the class of the 'message' events a WebSocket, a
// MessagePort and an EventSource fire, which user code can construct too.
// JSG converts `origin` as a USVString, `lastEventId` with ToString,
// `source` as a MessagePort or null and `ports` as an array of
// MessagePorts, and keeps `data` as it is. Its attributes are own
// properties of each event under every flag. Holds under every cell.
//
// Divergence (ledger in AGENTS.md):
// - #1: the interface object inherits from Function.prototype on C++ and
//   from Event on TypeScript.
// - #2: Function.prototype.toString() of the C++ constructor shows no
//   source, and of the TypeScript one, its source.
// - #3: a lone surrogate in the type or the lastEventId becomes three
//   U+FFFD on C++, and is kept on TypeScript.
// - #4: `ports` is a native data property on C++ and an accessor without a
//   setter on TypeScript; either way, each read gives a new array.

import { deepStrictEqual, ok, strictEqual, throws } from 'node:assert';
import {
  attributes,
  calledWithoutNew,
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
  dontSubstituteNull,
  standardBinaryType,
} from 'which-impl';

// MessageEvent's own properties, in the order JSG defines them: its
// attributes, in the reverse of the order it registers them, then Event's.
const kOwnKeys = [
  'ports',
  'source',
  'lastEventId',
  'origin',
  'data',
  ...eventOwnKeys({ gettersOnPrototype, pedanticWpt }),
];

const kSourceMismatch = {
  name: 'TypeError',
  message:
    "Incorrect type for the 'source' field on 'Initializer': the provided " +
    "value is not of type 'MessagePort'.",
};

const kPortsMismatch = {
  name: 'TypeError',
  message:
    "Incorrect type for the 'ports' field on 'Initializer': the provided " +
    "value is not of type 'Array'.",
};

function portMismatch(index) {
  return {
    name: 'TypeError',
    message:
      `Incorrect type for array element ${index}: the provided value is ` +
      "not of type 'MessagePort'.",
  };
}

function memberOf(name, value) {
  return new MessageEvent('x', { [name]: value })[name];
}

// Calls `test` with the two ports of a new MessageChannel, and closes them
// afterwards.
async function withPorts(test) {
  const { port1, port2 } = new MessageChannel();
  try {
    return await test(port1, port2);
  } finally {
    port1.close();
    port2.close();
  }
}

// The events and what each listener saw: own keys and attributes at the
// time, for a value that a later read may give anew.
function seen(event) {
  return {
    event,
    ownKeysInListener: Reflect.ownKeys(event),
    ports: event.ports,
  };
}

// #1. A global, on the global scope's prototype, and an own property of the
// global too under spec_compliant_property_attributes.
export const messageEventInterfaceObject = {
  test() {
    const globalPrototype = Object.getPrototypeOf(globalThis);
    strictEqual(
      attributes(
        Object.getOwnPropertyDescriptor(globalPrototype, 'MessageEvent')
      ),
      'datawec'
    );
    const own = Object.getOwnPropertyDescriptor(globalThis, 'MessageEvent');
    if (specCompliantPropertyAttributes) {
      strictEqual(attributes(own), 'datawc');
      strictEqual(own.value, MessageEvent);
    } else {
      strictEqual(own, undefined);
    }
    deepStrictEqual(Reflect.ownKeys(MessageEvent), [
      'length',
      'name',
      'prototype',
    ]);
    strictEqual(MessageEvent.name, 'MessageEvent');
    strictEqual(MessageEvent.length, specCompliantPropertyAttributes ? 1 : 0);
    strictEqual(
      attributes(Object.getOwnPropertyDescriptor(MessageEvent, 'prototype')),
      immutablePrototypes ? 'data' : 'dataw'
    );
    strictEqual(
      Object.getPrototypeOf(MessageEvent),
      usingTsImpl ? Event : Function.prototype
    );
    strictEqual(Object.getPrototypeOf(MessageEvent.prototype), Event.prototype);
  },
};

// No member of its own: its attributes are instance properties.
export const messageEventPrototype = {
  test() {
    const proto = MessageEvent.prototype;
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
    const tag = setToStringTag ? 'MessageEvent' : 'Object';
    strictEqual(
      Object.prototype.toString.call(new MessageEvent('x')),
      `[object ${tag}]`
    );
    strictEqual(Object.create(proto).data, undefined);
  },
};

// The type as Event's constructor takes it (#3), and JSG's errors for the
// arguments. Further arguments are ignored.
export const messageEventTypeAndArguments = {
  test() {
    throws(() => new MessageEvent(), typeMissing('MessageEvent'));
    throws(() => MessageEvent('x'), calledWithoutNew('MessageEvent'));
    strictEqual(new MessageEvent(undefined).type, 'undefined');
    strictEqual(new MessageEvent({ toString: () => 'y' }).type, 'y');
    throws(() => new MessageEvent(Symbol('s')), {
      name: 'TypeError',
      message: 'Cannot convert a Symbol value to a string',
    });
    strictEqual(
      new MessageEvent('a\uD800b').type,
      usingTsImpl ? 'a\uD800b' : 'a���b'
    );
    strictEqual(new MessageEvent('x', {}, 5).data, null);
  },
};

// Undefined and null are an empty dictionary; any other object, a function
// or an array included, is read as one, inherited members included.
export const messageEventInitDictionary = {
  test() {
    strictEqual(new MessageEvent('x', null).data, null);
    for (const init of [5, 'abc', Symbol('s'), true]) {
      throws(
        () => new MessageEvent('x', init),
        initNotAnObject('MessageEvent', 'Initializer')
      );
    }
    const fn = () => {};
    fn.data = 7;
    strictEqual(new MessageEvent('x', fn).data, 7);
    strictEqual(new MessageEvent('x', [1]).data, null);
    strictEqual(new MessageEvent('x', Object.create({ data: 9 })).data, 9);
  },
};

// Each member is read once, in this order, and converted before the next is
// read.
export const messageEventInitMembersReadInOrder = {
  test() {
    const log = [];
    const data = {};
    const values = {
      bubbles: true,
      cancelable: true,
      composed: true,
      data,
      origin: {
        toString() {
          log.push('origin.toString');
          return 'o';
        },
      },
      lastEventId: {
        toString() {
          log.push('lastEventId.toString');
          return 'l';
        },
      },
      source: null,
      ports: [],
    };
    const init = new Proxy(values, {
      get(target, key) {
        log.push(key);
        return target[key];
      },
    });
    const event = new MessageEvent('x', init);
    deepStrictEqual(log, [
      'bubbles',
      'cancelable',
      'composed',
      'data',
      'origin',
      'origin.toString',
      'lastEventId',
      'lastEventId.toString',
      'source',
      'ports',
    ]);
    deepStrictEqual(
      [
        event.bubbles,
        event.cancelable,
        event.composed,
        event.origin,
        event.lastEventId,
        event.source,
        event.ports,
      ],
      [true, true, true, 'o', 'l', null, []]
    );
    strictEqual(event.data, data);
  },
};

// `data` is any value, kept as it is, but undefined, which is null.
export const messageEventDataMember = {
  test() {
    strictEqual(memberOf('data', undefined), null);
    for (const value of [null, 0, 'x', false, 1n]) {
      strictEqual(memberOf('data', value), value);
    }
    const object = {};
    strictEqual(memberOf('data', object), object);
  },
};

// JSG's USVString: ToString, with each lone surrogate replaced by U+FFFD.
export const messageEventOriginConversion = {
  test() {
    strictEqual(memberOf('origin', undefined), '');
    strictEqual(memberOf('origin', null), 'null');
    strictEqual(memberOf('origin', 5), '5');
    strictEqual(memberOf('origin', '\uD800'), '�');
    strictEqual(memberOf('origin', 'a\uDC00b'), 'a�b');
    strictEqual(memberOf('origin', { toString: () => 'o' }), 'o');
    throws(() => memberOf('origin', Symbol('s')), {
      name: 'TypeError',
      message: 'Cannot convert a Symbol value to a string',
    });
  },
};

// ToString (#3 for a lone surrogate).
export const messageEventLastEventIdConversion = {
  test() {
    strictEqual(memberOf('lastEventId', undefined), '');
    strictEqual(memberOf('lastEventId', null), 'null');
    strictEqual(memberOf('lastEventId', 5), '5');
    strictEqual(memberOf('lastEventId', 'a\u{1F600}'), 'a\u{1F600}');
    strictEqual(
      memberOf('lastEventId', 'a\uDC00b'),
      usingTsImpl ? 'a\uDC00b' : 'a���b'
    );
    throws(() => memberOf('lastEventId', Symbol('s')), {
      name: 'TypeError',
      message: 'Cannot convert a Symbol value to a string',
    });
  },
};

// A MessagePort, or null for undefined and null. Anything else is a
// TypeError under dont_substitute_null_on_type_error, and null without it.
export const messageEventSourceConversion = {
  async test() {
    await withPorts((port1) => {
      strictEqual(memberOf('source', undefined), null);
      strictEqual(memberOf('source', null), null);
      strictEqual(memberOf('source', port1), port1);
      const notPorts = [
        {},
        5,
        'str',
        MessagePort.prototype,
        Object.create(port1),
        new EventTarget(),
      ];
      for (const value of notPorts) {
        if (dontSubstituteNull) {
          throws(() => memberOf('source', value), kSourceMismatch);
        } else {
          strictEqual(memberOf('source', value), null);
        }
      }
    });
  },
};

// An array, not a proxy of one, an array-like or another iterable, whose
// elements, read by index, must each be a MessagePort. The event's ports
// are a new array.
export const messageEventPortsConversion = {
  async test() {
    await withPorts((port1, port2) => {
      deepStrictEqual(memberOf('ports', undefined), []);
      const list = [port1, port2];
      const ports = memberOf('ports', list);
      ok(ports !== list);
      ok(Array.isArray(ports));
      strictEqual(Object.getPrototypeOf(ports), Array.prototype);
      strictEqual(ports.length, 2);
      ok(ports[0] === port1 && ports[1] === port2);
      ok(!Object.isFrozen(ports));
      const notArrays = [
        null,
        5,
        'ab',
        {},
        { length: 1, 0: port1 },
        new Set([port1]),
        new Proxy([port1], {}),
      ];
      for (const value of notArrays) {
        throws(() => memberOf('ports', value), kPortsMismatch);
      }
      throws(() => memberOf('ports', [port1, {}]), portMismatch(1));
      throws(() => memberOf('ports', [1]), portMismatch(0));
      // eslint-disable-next-line no-sparse-arrays
      throws(() => memberOf('ports', [, port1]), portMismatch(0));
      // The array's iterator is not used.
      const iterable = [port1];
      iterable[Symbol.iterator] = function* () {
        yield port2;
      };
      strictEqual(memberOf('ports', iterable)[0], port1);
      // A getter on an element runs once.
      let reads = 0;
      const withGetter = [];
      Object.defineProperty(withGetter, 0, {
        get() {
          reads++;
          return port2;
        },
      });
      strictEqual(memberOf('ports', withGetter)[0], port2);
      strictEqual(reads, 1);
    });
  },
};

// #4. Each read gives a new, unfrozen array of the same ports, which is
// read-only: assigning it throws, and changing what a read gave changes
// nothing.
export const messageEventPortsIsANewArrayOnEveryRead = {
  async test() {
    await withPorts((port1) => {
      const event = new MessageEvent('x', { ports: [port1] });
      const ports = event.ports;
      ok(ports !== event.ports);
      deepStrictEqual(event.ports, ports);
      ports.push(port1);
      strictEqual(event.ports.length, 1);
      const descriptor = Object.getOwnPropertyDescriptor(event, 'ports');
      strictEqual(
        attributes(descriptor),
        usingTsImpl ? 'accessorec' : 'dataec'
      );
      if (usingTsImpl) {
        strictEqual(descriptor.set, undefined);
      }
      throws(
        () => {
          event.ports = [];
        },
        {
          name: 'TypeError',
          message: usingTsImpl
            ? 'Cannot set property ports of #<MessageEvent> which has only ' +
              'a getter'
            : "Cannot assign to read only property 'ports' of object " +
              "'#<MessageEvent>'",
        }
      );
      const empty = new MessageEvent('x');
      ok(empty.ports !== empty.ports);
    });
  },
};

// Runs fn with accessors for the indices 0 to 31 on Array.prototype, and an
// Array.prototype.constructor whose species makes the arrays that
// Array.prototype.slice() makes from an ordinary array. Returns how many
// times any of them ran.
function withHostileArrays(fn) {
  let hits = 0;
  const saved = Object.getOwnPropertyDescriptor(Array.prototype, 'constructor');
  function Hijacked(length) {
    hits++;
    return new Array(length);
  }
  Hijacked[Symbol.species] = Hijacked;
  for (let i = 0; i < 32; i++) {
    Object.defineProperty(Array.prototype, i, {
      __proto__: null,
      configurable: true,
      get() {
        hits++;
        return undefined;
      },
      set() {
        hits++;
      },
    });
  }
  Object.defineProperty(Array.prototype, 'constructor', {
    __proto__: null,
    ...saved,
    value: Hijacked,
  });
  try {
    fn();
  } finally {
    for (let i = 0; i < 32; i++) Reflect.deleteProperty(Array.prototype, i);
    Object.defineProperty(Array.prototype, 'constructor', saved);
  }
  return hits;
}

// Converting `ports` and reading it run no accessor and no `constructor`
// that user code puts on Array.prototype, and the array a read gives is an
// ordinary one.
export const messageEventPortsRunNoArrayAccessors = {
  async test() {
    await withPorts((port1, port2) => {
      let ports;
      const hits = withHostileArrays(() => {
        ports = new MessageEvent('x', { ports: [port1, port2] }).ports;
      });
      strictEqual(hits, 0);
      strictEqual(Object.getPrototypeOf(ports), Array.prototype);
      strictEqual(ports.length, 2);
      ok(ports[0] === port1 && ports[1] === port2);
    });
  },
};

export const messageEventDefaults = {
  test() {
    const event = new MessageEvent('x');
    deepStrictEqual(
      [
        event.type,
        event.data,
        event.origin,
        event.lastEventId,
        event.source,
        event.ports,
        event.isTrusted,
        event.bubbles,
        event.cancelable,
        event.composed,
      ],
      ['x', null, '', '', null, [], false, false, false, false]
    );
  },
};

// Read-only, enumerable and configurable data properties (#4 for `ports`),
// before Event's own properties, from the time the event is made: on a
// constructed event, a subclass's, one made with another new target, and
// the runtime's.
export const messageEventOwnProperties = {
  async test(ctrl, env) {
    class Subclass extends MessageEvent {}
    class Other {}
    const { event: runtimeEvent, ownKeysInListener } =
      await eventSourceMessage(env);
    deepStrictEqual(ownKeysInListener, kOwnKeys);
    const events = [
      new MessageEvent('x', { data: 1 }),
      new Subclass('x', { data: 1 }),
      Reflect.construct(MessageEvent, ['x', { data: 1 }], Other),
      runtimeEvent,
    ];
    for (const event of events) {
      deepStrictEqual(Reflect.ownKeys(event), kOwnKeys);
      for (const key of ['source', 'lastEventId', 'origin', 'data']) {
        strictEqual(
          attributes(Object.getOwnPropertyDescriptor(event, key)),
          'dataec',
          key
        );
      }
    }
    strictEqual(Object.getPrototypeOf(events[1]), Subclass.prototype);
    strictEqual(Object.getPrototypeOf(events[2]), Other.prototype);
    strictEqual(events[2].data, 1);
    const event = events[0];
    throws(
      () => {
        event.data = 5;
      },
      {
        name: 'TypeError',
        message:
          "Cannot assign to read only property 'data' of object " +
          "'#<MessageEvent>'",
      }
    );
    ok(delete event.data);
    strictEqual(event.data, undefined);
  },
};

// The 'message' event of an EventSource connected to this worker's own
// server (server.js), which the listener closes.
function eventSourceMessage(env) {
  const source = new EventSource('http://example.org/', {
    fetcher: env.subrequest,
  });
  return new Promise((resolve) => {
    source.addEventListener(
      'message',
      (event) => {
        source.close();
        resolve({ source, ...seen(event) });
      },
      { once: true }
    );
  });
}

// What every 'message' event the runtime fires has: trusted, neither
// bubbling, cancelable nor composed, and no ports.
function checkRuntimeEvent(event, ports) {
  strictEqual(Object.getPrototypeOf(event), MessageEvent.prototype);
  deepStrictEqual(
    [
      event.type,
      event.isTrusted,
      event.bubbles,
      event.cancelable,
      event.composed,
      ports,
    ],
    ['message', true, false, false, false, []]
  );
}

// A WebSocket's: the message as its data, no source, no lastEventId, and a
// null origin. A binary message is a Blob under
// websocket_standard_binary_type, and an ArrayBuffer without it.
export const messageEventFromAWebSocket = {
  async test() {
    const [a, b] = Object.values(new WebSocketPair());
    a.accept();
    b.accept();
    const events = [];
    const { promise, resolve } = Promise.withResolvers();
    a.addEventListener('message', (event) => {
      events.push(seen(event));
      if (events.length === 2) resolve();
    });
    b.send('hello');
    b.send(new Uint8Array([1, 2]));
    await promise;
    a.close();
    b.close();
    for (const { event, ports, ownKeysInListener } of events) {
      checkRuntimeEvent(event, ports);
      deepStrictEqual(ownKeysInListener, kOwnKeys);
      deepStrictEqual(
        [event.origin, event.lastEventId, event.source, event.target],
        [null, '', null, a]
      );
    }
    strictEqual(events[0].event.data, 'hello');
    const binary = events[1].event.data;
    if (standardBinaryType) {
      ok(binary instanceof Blob);
      deepStrictEqual(
        new Uint8Array(await binary.arrayBuffer()),
        new Uint8Array([1, 2])
      );
    } else {
      ok(binary instanceof ArrayBuffer);
      deepStrictEqual(new Uint8Array(binary), new Uint8Array([1, 2]));
    }
  },
};

// A MessagePort's: a copy of the message as its data, the receiving port as
// its source, no lastEventId, and a null origin.
export const messageEventFromAMessagePort = {
  async test() {
    await withPorts(async (port1, port2) => {
      const { promise, resolve } = Promise.withResolvers();
      port2.onmessage = (event) => resolve(seen(event));
      const message = { v: 1 };
      port1.postMessage(message);
      const { event, ports, ownKeysInListener } = await promise;
      checkRuntimeEvent(event, ports);
      deepStrictEqual(ownKeysInListener, kOwnKeys);
      deepStrictEqual(event.data, message);
      ok(event.data !== message);
      deepStrictEqual(
        [event.origin, event.lastEventId, event.source === port2],
        [null, '', true]
      );
    });
  },
};

// An EventSource's: the message's data, its origin, its lastEventId, and no
// source.
export const messageEventFromAnEventSource = {
  async test(ctrl, env) {
    const { event, ports } = await eventSourceMessage(env);
    checkRuntimeEvent(event, ports);
    deepStrictEqual(
      [event.data, event.origin, event.lastEventId, event.source],
      ['x', 'http://example.org', '', null]
    );
  },
};

export const messageEventIsNotCloneable = {
  test() {
    throws(() => structuredClone(new MessageEvent('x')), {
      name: 'DataCloneError',
      message:
        'Could not serialize object of type "MessageEvent". This type does ' +
        'not support serialization.',
    });
  },
};

// #2.
export const messageEventSourceText = {
  test() {
    const source = Function.prototype.toString.call(MessageEvent);
    if (usingTsImpl) {
      ok(source.startsWith('function MessageEvent('), source);
      ok(!source.includes('[native code]'), source);
    } else {
      strictEqual(source, 'function MessageEvent() { [native code] }');
    }
  },
};
