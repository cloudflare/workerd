// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// The shape of the binding object and its class: prototype keys, descriptors
// and method shapes, the constructor, toString tags, util.inspect, what
// serializing a binding throws, and what a method does on a wrong receiver.

import { deepStrictEqual, strictEqual } from 'node:assert';
import { inspect } from 'node:util';
import { env } from 'cloudflare:workers';
import {
  ILLEGAL_CONSTRUCTOR,
  ILLEGAL_INVOCATION,
  notSerializable,
} from 'jsg-messages';

const legacyFlags = env.LEGACY_FLAGS === true;

const METHODS = ['metrics', 'send', 'sendBatch'];

// The prototype of another C++ JSG resource, whose internal symbols the
// binding's prototype is checked against.
function referencePrototype() {
  return Object.getPrototypeOf(new TextDecoder());
}

// The symbol-keyed properties that C++ JSG puts on every resource prototype,
// after the public ones: the reference prototype's symbol keys other than
// Symbol.toStringTag. internalSymbols checks that the binding's prototype has
// the same ones; prototypeShape leaves them out, so that a change to them
// shows up as a change to that test alone.
const INTERNAL_SYMBOLS = Reflect.ownKeys(referencePrototype())
  .filter((key) => typeof key === 'symbol' && key !== Symbol.toStringTag)
  .map(String);

function describeProperty(object, key) {
  const d = Object.getOwnPropertyDescriptor(object, key);
  if (d === undefined) return '<absent>';
  const out = {};
  for (const field of ['writable', 'enumerable', 'configurable']) {
    if (field in d) out[field] = d[field];
  }
  for (const field of ['value', 'get', 'set']) {
    if (!(field in d)) continue;
    const v = d[field];
    if (typeof v === 'function') out[field] = `function ${v.name}/${v.length}`;
    else if (typeof v === 'string') out[field] = v;
    else if (v === undefined) out[field] = '<undefined>';
    else out[field] = typeof v;
  }
  return out;
}

function caught(fn) {
  try {
    fn();
    return 'no error';
  } catch (e) {
    return { type: e.constructor.name, name: e.name, message: e.message };
  }
}

// The class of what `fn` throws, for an error whose message is V8's: V8
// builds "x is not a constructor" from the caller's own expression, which
// the binding has no part in.
function caughtType(fn) {
  try {
    fn();
    return 'no error';
  } catch (e) {
    return e.constructor.name;
  }
}

export const prototypeShape = {
  test(ctrl, handlerEnv) {
    const queue = env.QUEUE;
    strictEqual(handlerEnv.QUEUE, queue);
    deepStrictEqual(Reflect.ownKeys(queue), []);
    strictEqual(Object.isExtensible(queue), true);
    strictEqual(typeof queue, 'object');

    const proto = Object.getPrototypeOf(queue);
    strictEqual(Object.getPrototypeOf(proto), Object.prototype);
    const keys = [
      ...METHODS,
      'constructor',
      ...(legacyFlags ? [] : ['Symbol(Symbol.toStringTag)']),
    ];
    const publicKeys = Reflect.ownKeys(proto).filter(
      (key) => !INTERNAL_SYMBOLS.includes(String(key))
    );
    deepStrictEqual(publicKeys.map(String), keys);

    const props = {};
    for (const key of publicKeys) {
      props[String(key)] = describeProperty(proto, key);
    }
    const expected = {};
    for (const name of METHODS) {
      expected[name] = {
        writable: true,
        enumerable: true,
        configurable: true,
        value: `function ${name}/0`,
      };
    }
    expected.constructor = {
      writable: true,
      enumerable: false,
      configurable: true,
      value: 'function WorkerQueue/0',
    };
    if (!legacyFlags) {
      expected['Symbol(Symbol.toStringTag)'] = {
        writable: true,
        enumerable: false,
        configurable: true,
        value: 'WorkerQueue',
      };
    }
    deepStrictEqual(props, expected);

    for (const name of METHODS) {
      const fn = proto[name];
      deepStrictEqual(
        {
          ownKeys: Reflect.ownKeys(fn).map(String),
          hasPrototype: 'prototype' in fn,
          proto: Object.getPrototypeOf(fn) === Function.prototype,
          new: caughtType(() => new fn()),
        },
        {
          ownKeys: ['length', 'name'],
          hasPrototype: false,
          proto: true,
          new: 'TypeError',
        },
        name
      );
    }
  },
};

export const internalSymbols = {
  test() {
    const proto = Object.getPrototypeOf(env.QUEUE);
    const reference = referencePrototype();
    const internalOf = (object) =>
      Reflect.ownKeys(object).filter((key) =>
        INTERNAL_SYMBOLS.includes(String(key))
      );
    // Not vacuous: the reference prototype has some.
    deepStrictEqual(INTERNAL_SYMBOLS.length > 0, true);
    // They come last, after the public keys, in the reference's order.
    deepStrictEqual(
      Reflect.ownKeys(proto).slice(-INTERNAL_SYMBOLS.length).map(String),
      INTERNAL_SYMBOLS
    );
    // The same symbols, with the same descriptors, as the reference's.
    const describeAll = (object) =>
      internalOf(object).map((key) => [key, describeProperty(object, key)]);
    deepStrictEqual(describeAll(proto), describeAll(reference));
  },
};

export const constructorShape = {
  test() {
    const Ctor = env.QUEUE.constructor;
    const illegal = {
      type: 'TypeError',
      name: 'TypeError',
      message: ILLEGAL_CONSTRUCTOR,
    };
    deepStrictEqual(
      {
        name: Ctor.name,
        length: Ctor.length,
        ownKeys: Reflect.ownKeys(Ctor).map(String),
        protoMatches: Ctor.prototype === Object.getPrototypeOf(env.QUEUE),
        ctorProto: Object.getPrototypeOf(Ctor) === Function.prototype,
        prototypeDescriptor: describeProperty(Ctor, 'prototype'),
        global: typeof globalThis.WorkerQueue,
        new: caught(() => new Ctor()),
        call: caught(() => Ctor()),
        instanceof: env.QUEUE instanceof Ctor,
      },
      {
        name: 'WorkerQueue',
        length: 0,
        ownKeys: ['length', 'name', 'prototype'],
        protoMatches: true,
        ctorProto: true,
        prototypeDescriptor: {
          writable: true,
          enumerable: false,
          configurable: false,
          value: 'object',
        },
        global: 'undefined',
        new: illegal,
        call: illegal,
        instanceof: true,
      }
    );
  },
};

// util.inspect() output comes from node:util, which formats a C++ JSG
// resource by the symbol internalSymbols checks. Users can see it, so it is
// pinned here, although a change to either would change it.
export const stringTags = {
  test() {
    const tag = legacyFlags ? '[object Object]' : '[object WorkerQueue]';
    deepStrictEqual(
      {
        toString: Object.prototype.toString.call(env.QUEUE),
        String: String(env.QUEUE),
        json: JSON.stringify({ q: env.QUEUE }),
        inspect: inspect(env.QUEUE),
        inspectDepth0: inspect({ q: env.QUEUE }, { depth: 0 }),
        inspectHidden: inspect(env.QUEUE, { showHidden: true }),
      },
      {
        toString: tag,
        String: tag,
        json: '{"q":{}}',
        inspect: 'WorkerQueue {}',
        inspectDepth0: '{ q: [WorkerQueue] }',
        inspectHidden: 'WorkerQueue {}',
      }
    );
  },
};

export const serialization = {
  test() {
    const expected = {
      type: 'DOMException',
      name: 'DataCloneError',
      message: notSerializable('WorkerQueue'),
    };
    deepStrictEqual(
      caught(() => structuredClone(env.QUEUE)),
      expected
    );
    deepStrictEqual(
      caught(() => structuredClone({ q: env.QUEUE })),
      expected
    );
  },
};

// A method called on anything but a binding throws, even where the flags
// make a conversion error reject, before it reads any argument.
export const wrongReceivers = {
  test() {
    const proto = Object.getPrototypeOf(env.QUEUE);
    const illegal = {
      type: 'TypeError',
      name: 'TypeError',
      message: ILLEGAL_INVOCATION,
    };
    let read = false;
    const messages = {
      get [Symbol.iterator]() {
        read = true;
        return undefined;
      },
    };
    const receivers = {
      undefined: undefined,
      null: null,
      object: {},
      prototype: proto,
      derived: Object.create(proto),
    };
    const results = {};
    const expected = {};
    for (const [label, receiver] of Object.entries(receivers)) {
      for (const name of METHODS) {
        results[`${name} on ${label}`] = caught(() =>
          proto[name].call(receiver, messages)
        );
        expected[`${name} on ${label}`] = illegal;
      }
    }
    deepStrictEqual(results, expected);
    strictEqual(read, false);
  },
};
