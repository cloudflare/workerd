// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// The shape of the constructor, the prototype and instances, and where the
// global lives.

import { deepStrictEqual, ok, strictEqual } from 'node:assert';
import { attributesOf, kLegacyCodes, instanceKeys } from 'helpers';

const kConstantNames = kLegacyCodes.map(([constant]) => constant);

export const constructorShape = {
  test() {
    strictEqual(typeof DOMException, 'function');
    strictEqual(DOMException.name, 'DOMException');
    strictEqual(DOMException.length, 0);
    strictEqual(Object.getPrototypeOf(DOMException), Function.prototype);
    strictEqual(attributesOf(DOMException, 'length'), 'datac');
    strictEqual(attributesOf(DOMException, 'name'), 'datac');
    strictEqual(attributesOf(DOMException, 'prototype'), 'data');
    deepStrictEqual(
      Reflect.ownKeys(DOMException).map(String).sort(),
      ['length', 'name', 'prototype', ...kConstantNames].sort()
    );
  },
};

export const prototypeShape = {
  test() {
    const proto = DOMException.prototype;
    strictEqual(Object.getPrototypeOf(proto), Error.prototype);
    strictEqual(proto.constructor, DOMException);
    strictEqual(attributesOf(proto, 'constructor'), 'datawc');

    // WebIDL attributes are prototype accessors.
    const symbols = Object.getOwnPropertySymbols(proto).map(String);
    deepStrictEqual(symbols, ['Symbol(Symbol.toStringTag)']);
    deepStrictEqual(
      Object.getOwnPropertyNames(proto).sort(),
      ['constructor', 'code', 'message', 'name', ...kConstantNames].sort()
    );
  },
};

export const attributeAccessors = {
  test() {
    for (const attribute of ['name', 'message', 'code']) {
      const descriptor = Object.getOwnPropertyDescriptor(
        DOMException.prototype,
        attribute
      );
      strictEqual(
        attributesOf(DOMException.prototype, attribute),
        'accessorec'
      );
      strictEqual(descriptor.set, undefined);
      strictEqual(descriptor.get.name, `get ${attribute}`);
      strictEqual(descriptor.get.length, 0);
    }
  },
};

export const legacyCodeConstants = {
  test() {
    for (const [constant, value] of kLegacyCodes) {
      strictEqual(DOMException[constant], value);
      strictEqual(DOMException.prototype[constant], value);
      // WebIDL constants are not configurable.
      strictEqual(attributesOf(DOMException, constant), 'datae');
      strictEqual(attributesOf(DOMException.prototype, constant), 'datae');
    }
  },
};

export const toStringTag = {
  test() {
    strictEqual(DOMException.prototype[Symbol.toStringTag], 'DOMException');
    strictEqual(
      attributesOf(DOMException.prototype, Symbol.toStringTag),
      'datac'
    );
  },
};

export const instanceShape = {
  test() {
    const error = new DOMException('m', 'AbortError');
    deepStrictEqual(Reflect.ownKeys(error).map(String), instanceKeys());
    // An own, non-enumerable accessor.
    strictEqual(attributesOf(error, 'stack'), 'accessorc');
    ok(Object.isExtensible(error));
  },
};

export const subclassing = {
  test() {
    class Sub extends DOMException {
      constructor() {
        super('m', 'NotFoundError');
      }
    }
    const error = new Sub();
    ok(error instanceof Sub);
    ok(error instanceof DOMException);
    ok(error instanceof Error);
    strictEqual(Object.getPrototypeOf(error), Sub.prototype);
    strictEqual(error.name, 'NotFoundError');
    strictEqual(error.message, 'm');
    strictEqual(error.code, 8);
    deepStrictEqual(Reflect.ownKeys(error).map(String), instanceKeys());
  },
};

export const globalPlacement = {
  test() {
    // An own, non-enumerable property of the global, whatever the flags.
    strictEqual(
      attributesOf(Object.getPrototypeOf(globalThis), 'DOMException'),
      'none'
    );
    strictEqual(attributesOf(globalThis, 'DOMException'), 'datawc');
  },
};
