// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// The shape of Cache and CacheStorage: the global classes, their
// prototypes' keys, descriptors and method shapes, constructors, toString
// tags, util.inspect, what serializing an instance throws, and what a method
// does on a wrong receiver; and that the cell runs the streams and flags it
// declares (which-impl.js).
//
// Some checks pin artefacts of C++ JSG rather than of the Cache API: the
// methods' [native code] source, the internal symbols on the prototypes, the
// methods being enumerable, and the constructors' length 0. The suite only
// runs the C++ classes, so they need no switch on which implementation is
// running; they get one when a cell for a TypeScript Cache is added.

/* global Cache, CacheStorage */

import { deepStrictEqual, strictEqual } from 'node:assert';
import { inspect } from 'node:util';
import {
  caught,
  dataCloneMessage,
  ILLEGAL_CONSTRUCTOR,
  ILLEGAL_INVOCATION,
  setToStringTag,
} from 'harness';
import { legacyFlags, optInFlags, tsStreams } from 'which-impl';

const compatFlags = globalThis.Cloudflare.compatibilityFlags;
// Method lengths count the required arguments, and the constructors are also
// own properties of the global.
const specCompliantPropertyAttributes =
  compatFlags['spec_compliant_property_attributes'] === true;
// The constructors' `prototype` is read-only.
const immutablePrototypes = compatFlags['immutable_api_prototypes'] === true;

// Method names and lengths, in prototype order: the required arguments under
// spec_compliant_property_attributes, and 0 for every method without it.
function methods(entries) {
  return entries.map(([name, length]) => [
    name,
    specCompliantPropertyAttributes ? length : 0,
  ]);
}
const CACHE_METHODS = methods([
  ['add', 1],
  ['addAll', 1],
  ['delete', 1],
  ['match', 1],
  ['put', 2],
  ['matchAll', 0],
  ['keys', 0],
]);
const STORAGE_METHODS = methods([
  ['open', 1],
  ['delete', 1],
  ['match', 1],
  ['has', 1],
  ['keys', 0],
]);

// The symbol-keyed properties that C++ JSG puts on every resource prototype,
// after the public ones.
const INTERNAL_SYMBOLS = [
  'Symbol(cloudflare:internal-class)',
  'Symbol(kResourceTypeInspect)',
];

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

// The descriptor of global `name`, and how far up globalThis's prototype
// chain it is.
function globalDescriptor(name) {
  let depth = 0;
  for (let o = globalThis; o !== null; o = Object.getPrototypeOf(o), ++depth) {
    if (Object.hasOwn(o, name)) return { depth, ...describeProperty(o, name) };
  }
  return '<absent>';
}

// The prototype's own keys, in order, without INTERNAL_SYMBOLS.
function prototypeKeys(proto) {
  return Reflect.ownKeys(proto).filter(
    (key) => !INTERNAL_SYMBOLS.includes(String(key))
  );
}

function prototypeTable(proto) {
  const props = {};
  for (const key of prototypeKeys(proto)) {
    props[String(key)] = describeProperty(proto, key);
  }
  return props;
}

function expectedTable(ctorName, methods) {
  const expected = {};
  for (const [name, length] of methods) {
    expected[name] = {
      writable: true,
      enumerable: true,
      configurable: true,
      value: `function ${name}/${length}`,
    };
  }
  expected.constructor = {
    writable: true,
    enumerable: false,
    configurable: true,
    value: `function ${ctorName}/0`,
  };
  if (setToStringTag) {
    expected['Symbol(Symbol.toStringTag)'] = {
      writable: true,
      enumerable: false,
      configurable: true,
      value: ctorName,
    };
  }
  return expected;
}

// Every method on the prototypes is native code.
export const nativeMethods = {
  test() {
    for (const [proto, methods] of [
      [Cache.prototype, CACHE_METHODS],
      [CacheStorage.prototype, STORAGE_METHODS],
    ]) {
      for (const [name] of methods) {
        strictEqual(
          Function.prototype.toString
            .call(proto[name])
            .includes('[native code]'),
          true,
          name
        );
      }
    }
  },
};

export const prototypeShape = {
  test() {
    for (const [proto, ctorName, methods] of [
      [Cache.prototype, 'Cache', CACHE_METHODS],
      [CacheStorage.prototype, 'CacheStorage', STORAGE_METHODS],
    ]) {
      const expected = expectedTable(ctorName, methods);
      // deepStrictEqual ignores the order of an object's keys, so the order
      // is compared on its own.
      deepStrictEqual(prototypeKeys(proto).map(String), Object.keys(expected));
      deepStrictEqual(prototypeTable(proto), expected);
    }
    strictEqual(Object.getPrototypeOf(Cache.prototype), Object.prototype);
    strictEqual(
      Object.getPrototypeOf(CacheStorage.prototype),
      Object.prototype
    );
    deepStrictEqual(Reflect.ownKeys(caches.default), []);
    deepStrictEqual(Reflect.ownKeys(caches).map(String), ['default']);
    deepStrictEqual(describeProperty(caches, 'default'), {
      writable: false,
      enumerable: true,
      configurable: true,
      value: 'object',
    });
    for (const [proto, methods] of [
      [Cache.prototype, CACHE_METHODS],
      [CacheStorage.prototype, STORAGE_METHODS],
    ]) {
      for (const [name] of methods) {
        const fn = proto[name];
        // `new` fails with V8's TypeError, whose message names the
        // expression, so only the type is pinned.
        const { type, name: errorName } = caught(() => new fn());
        deepStrictEqual(
          {
            ownKeys: Reflect.ownKeys(fn).map(String),
            hasPrototype: 'prototype' in fn,
            new: { type, name: errorName },
          },
          {
            ownKeys: ['length', 'name'],
            hasPrototype: false,
            new: { type: 'TypeError', name: 'TypeError' },
          },
          name
        );
      }
    }
  },
};

export const internalSymbols = {
  test() {
    for (const proto of [Cache.prototype, CacheStorage.prototype]) {
      const keys = Reflect.ownKeys(proto).map(String);
      deepStrictEqual(keys.slice(-INTERNAL_SYMBOLS.length), INTERNAL_SYMBOLS);
    }
  },
};

export const constructorShape = {
  test() {
    const illegal = {
      type: 'TypeError',
      name: 'TypeError',
      message: ILLEGAL_CONSTRUCTOR,
    };
    const actual = {};
    const expected = {};
    for (const [Ctor, name, instance] of [
      [Cache, 'Cache', caches.default],
      [CacheStorage, 'CacheStorage', caches],
    ]) {
      actual[name] = {
        name: Ctor.name,
        length: Ctor.length,
        ownKeys: Reflect.ownKeys(Ctor).map(String),
        prototypeDescriptor: describeProperty(Ctor, 'prototype'),
        global: globalDescriptor(name),
        new: caught(() => new Ctor()),
        call: caught(() => Ctor()),
        instanceof: instance instanceof Ctor,
      };
      expected[name] = {
        name,
        length: 0,
        ownKeys: ['length', 'name', 'prototype'],
        prototypeDescriptor: {
          writable: !immutablePrototypes,
          enumerable: false,
          configurable: false,
          value: 'object',
        },
        global: specCompliantPropertyAttributes
          ? {
              depth: 0,
              writable: true,
              enumerable: false,
              configurable: true,
              value: `function ${name}/0`,
            }
          : {
              depth: 1,
              writable: true,
              enumerable: true,
              configurable: true,
              value: `function ${name}/0`,
            },
        new: illegal,
        call: illegal,
        instanceof: true,
      };
    }
    deepStrictEqual(actual, expected);
  },
};

export const stringTags = {
  test() {
    deepStrictEqual(
      {
        cache: Object.prototype.toString.call(caches.default),
        storage: String(caches),
        json: JSON.stringify({ c: caches.default, s: caches }),
        inspectCache: inspect(caches.default),
        inspectStorage: inspect(caches),
      },
      {
        cache: setToStringTag ? '[object Cache]' : '[object Object]',
        storage: setToStringTag ? '[object CacheStorage]' : '[object Object]',
        json: '{"c":{},"s":{"default":{}}}',
        inspectCache: 'Cache {}',
        inspectStorage: 'CacheStorage { default: Cache {} }',
      }
    );
  },
};

export const serialization = {
  test() {
    for (const [value, name] of [
      [caches.default, 'Cache'],
      [caches, 'CacheStorage'],
    ]) {
      deepStrictEqual(
        caught(() => structuredClone(value)),
        {
          type: 'DOMException',
          name: 'DataCloneError',
          message: dataCloneMessage(name),
        }
      );
    }
  },
};

// A method called on anything but an instance throws before it reads any
// argument, even where the flags make a conversion error reject, and even a
// method that is not implemented.
export const wrongReceivers = {
  test() {
    const illegal = {
      type: 'TypeError',
      name: 'TypeError',
      message: ILLEGAL_INVOCATION,
    };
    let read = false;
    const arg = {
      toString() {
        read = true;
        return 'https://example.com/';
      },
    };
    const results = {};
    const expected = {};
    for (const [proto, methods, label] of [
      [
        Cache.prototype,
        [
          ['match'],
          ['put'],
          ['delete'],
          ['add'],
          ['addAll'],
          ['matchAll'],
          ['keys'],
        ],
        'Cache',
      ],
      [
        CacheStorage.prototype,
        [['open'], ['delete'], ['match'], ['has'], ['keys']],
        'CacheStorage',
      ],
    ]) {
      const receivers = {
        undefined: undefined,
        object: {},
        prototype: proto,
        derived: Object.create(proto),
      };
      for (const [which, receiver] of Object.entries(receivers)) {
        for (const [name] of methods) {
          const key = `${label}.${name} on ${which}`;
          results[key] = caught(() => proto[name].call(receiver, arg, arg));
          expected[key] = illegal;
        }
      }
    }
    deepStrictEqual(results, expected);
    strictEqual(read, false);
  },
};

// The cell runs on the streams it says it does: the TypeScript streams where
// it sets TS_STREAMS, the C++ streams elsewhere. This looks at what runs, not
// at how the class prints (a TypeScript class can print as [native code]):
// the TypeScript ReadableStream constructor is JavaScript, so its frames,
// with their script positions, sit between the source's start() and the
// test on the stack; the C++ one's frame has no position.
export const streamsImplementation = {
  test() {
    let stack;
    new ReadableStream({
      start() {
        stack = new Error().stack;
      },
    });
    // The frames under start()'s own, down to this module's.
    const frames = [];
    for (const line of stack.split('\n').slice(2)) {
      if (line.includes('api-surface')) break;
      frames.push(line.trim());
    }
    const jsFrames = frames.filter((frame) => /:\d+:\d+\)?$/.test(frame));
    deepStrictEqual(
      { tsStreams: jsFrames.length > 0 },
      { tsStreams },
      `frames between start() and the test:\n${frames.join('\n')}`
    );
  },
};

// The cell has the flags it declares: the suite's base flags are on in every
// cell, the date-gated flags the suite pins are off only where it sets
// LEGACY_FLAGS, and the dateless opt-ins are on only where it sets
// OPT_IN_FLAGS. The expectations elsewhere follow the flags the cell has, so
// without this a cell whose flags drifted would pass as a copy of another.
export const cellFlags = {
  test() {
    const actual = {};
    const expected = {};
    for (const [flag, on] of [
      ['nodejs_compat', true],
      ['streams_enable_constructors', true],
      ['no_cf_botmanagement_default', true],
      ['enable_request_signal', true],
      ['capture_async_api_throws', !legacyFlags],
      ['set_tostring_tag', !legacyFlags],
      ['fetch_standard_url', !legacyFlags],
      ['spec_compliant_property_attributes', optInFlags],
      ['immutable_api_prototypes', optInFlags],
    ]) {
      actual[flag] = compatFlags[flag] === true;
      expected[flag] = on;
    }
    deepStrictEqual(actual, expected);
  },
};
