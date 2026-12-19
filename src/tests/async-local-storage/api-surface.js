// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// How the classes are laid out: the property keys, their order and attributes,
// the function names and lengths, and what util.inspect() shows. JSG decides
// all of these for the C++ classes, and the TypeScript classes copy them.
import * as asyncHooks from 'node:async_hooks';
import { AsyncLocalStorage, AsyncResource } from 'node:async_hooks';
import { deepStrictEqual, ok, strictEqual, throws } from 'node:assert';
import { inspect } from 'node:util';
import {
  immutablePrototypes,
  specCompliantPropertyAttributes,
  toStringTag,
  usingTsImpl,
} from 'which-impl';

const kInternalClass = Symbol.for('cloudflare:internal-class');

function keyName(key) {
  return typeof key === 'symbol' ? key.toString() : key;
}

// Each own property as [key, enumerable, configurable, writable, kind], where
// kind is 'name/length' for a function value, 'get:name/length' for an
// accessor, and the typeof of any other value.
function layout(object) {
  return Reflect.ownKeys(object).map((key) => {
    const d = Object.getOwnPropertyDescriptor(object, key);
    let kind;
    if (d.get !== undefined) {
      kind = `get:${d.get.name}/${d.get.length}${d.set === undefined ? '' : '+set'}`;
    } else if (typeof d.value === 'function') {
      kind = `${d.value.name}/${d.value.length}`;
    } else {
      kind = typeof d.value;
    }
    return [keyName(key), d.enumerable, d.configurable, d.writable, kind];
  });
}

const len = (n) => (specCompliantPropertyAttributes ? n : 0);
const method = (name, length) => [
  name,
  true,
  true,
  true,
  `${name}/${len(length)}`,
];
const getter = (name) => [
  name,
  true,
  true,
  undefined,
  `get:${specCompliantPropertyAttributes ? `get ${name}` : ''}/0`,
];

function constructorLayout(statics) {
  return [
    ['length', false, true, false, 'number'],
    ['name', false, true, false, 'string'],
    ['prototype', false, false, !immutablePrototypes, 'object'],
    ...statics,
  ];
}

function prototypeLayout(ctor, members) {
  return [
    ...members,
    ['constructor', false, true, true, `${ctor.name}/0`],
    ...(toStringTag
      ? [['Symbol(Symbol.toStringTag)', false, true, true, 'string']]
      : []),
    ['Symbol(cloudflare:internal-class)', false, false, false, 'symbol'],
    ['Symbol(kResourceTypeInspect)', false, true, false, 'object'],
  ];
}

// The cell runs the implementation its USING_TS_IMPL binding names. The C++
// constructors are native functions.
export const cellRunsItsImplementation = {
  test() {
    const native = (fn) =>
      Function.prototype.toString.call(fn).includes('[native code]');
    strictEqual(native(AsyncLocalStorage), !usingTsImpl);
    strictEqual(native(AsyncResource), !usingTsImpl);
  },
};

export const asyncLocalStorageLayout = {
  test() {
    deepStrictEqual(
      layout(AsyncLocalStorage),
      constructorLayout([method('bind', 1), method('snapshot', 0)])
    );
    deepStrictEqual(
      layout(AsyncLocalStorage.prototype),
      prototypeLayout(AsyncLocalStorage, [
        method('run', 2),
        method('exit', 1),
        method('getStore', 0),
        method('enterWith', 1),
        method('disable', 0),
        getter('name'),
      ])
    );
    strictEqual(AsyncLocalStorage.name, 'AsyncLocalStorage');
    strictEqual(AsyncLocalStorage.length, 0);
  },
};

export const asyncResourceLayout = {
  test() {
    deepStrictEqual(
      layout(AsyncResource),
      constructorLayout([method('bind', 1)])
    );
    deepStrictEqual(
      layout(AsyncResource.prototype),
      prototypeLayout(AsyncResource, [
        method('asyncId', 0),
        method('triggerAsyncId', 0),
        method('bind', 1),
        method('runInAsyncScope', 1),
        method('emitDestroy', 0),
      ])
    );
    strictEqual(AsyncResource.name, 'AsyncResource');
    strictEqual(AsyncResource.length, 0);
  },
};

export const instances = {
  test() {
    for (const C of [AsyncLocalStorage, AsyncResource]) {
      const instance = new C();
      deepStrictEqual(Reflect.ownKeys(instance), []);
      strictEqual(Object.getPrototypeOf(instance), C.prototype);
      strictEqual(Object.getPrototypeOf(C.prototype), Object.prototype);
      strictEqual(Object.getPrototypeOf(C), Function.prototype);
      ok(instance instanceof C);
      strictEqual(C.prototype[kInternalClass], kInternalClass);
      strictEqual(
        Object.prototype.toString.call(instance),
        toStringTag ? `[object ${C.name}]` : '[object Object]'
      );
    }
  },
};

// Neither class can be serialized: structuredClone() and postMessage() throw
// rather than copy an instance as an empty object.
export const cloning = {
  test() {
    for (const C of [AsyncLocalStorage, AsyncResource]) {
      throws(() => structuredClone(new C()), { name: 'DataCloneError' });
    }
  },
};

export const methodsAreNotConstructors = {
  test() {
    for (const fn of [
      AsyncLocalStorage.bind,
      AsyncLocalStorage.snapshot,
      AsyncLocalStorage.prototype.run,
      AsyncLocalStorage.prototype.getStore,
      AsyncResource.bind,
      AsyncResource.prototype.runInAsyncScope,
    ]) {
      strictEqual(Object.hasOwn(fn, 'prototype'), false);
      throws(() => new fn(), TypeError);
    }
  },
};

export const subclasses = {
  test() {
    class Storage extends AsyncLocalStorage {
      constructor() {
        super({ name: 'sub' });
        this.extra = 1;
      }
    }
    const storage = new Storage();
    ok(storage instanceof AsyncLocalStorage);
    strictEqual(Object.getPrototypeOf(storage), Storage.prototype);
    strictEqual(storage.name, 'sub');
    strictEqual(
      storage.run(5, () => storage.getStore()),
      5
    );

    class Resource extends AsyncResource {}
    const resource = new Resource('type');
    ok(resource instanceof AsyncResource);
    strictEqual(
      resource.runInAsyncScope(() => 1),
      1
    );
  },
};

export const inspection = {
  test() {
    strictEqual(
      inspect(new AsyncLocalStorage()),
      "AsyncLocalStorage { name: '' }"
    );
    strictEqual(
      inspect(new AsyncLocalStorage({ name: 'n' })),
      "AsyncLocalStorage { name: 'n' }"
    );
    strictEqual(inspect(new AsyncResource('x')), 'AsyncResource {}');
    strictEqual(
      inspect([[new AsyncResource('x')]], { depth: 0 }),
      '[ [Array] ]'
    );
  },
};

export const moduleExports = {
  test() {
    const names = [
      'AsyncLocalStorage',
      'AsyncResource',
      'asyncWrapProviders',
      'createHook',
      'executionAsyncId',
      'executionAsyncResource',
      'triggerAsyncId',
    ];
    deepStrictEqual(
      Object.keys(asyncHooks).sort(),
      [...names, 'default'].sort()
    );
    deepStrictEqual(Object.keys(asyncHooks.default).sort(), names);
    strictEqual(asyncHooks.default.AsyncLocalStorage, AsyncLocalStorage);
    strictEqual(asyncHooks.default.AsyncResource, AsyncResource);
  },
};
