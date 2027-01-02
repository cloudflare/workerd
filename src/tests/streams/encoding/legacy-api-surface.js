// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Without workers_api_getters_setters_on_prototype (2022-01-31), JSG makes
// the encoding streams' `readable` and `writable`, which they inherit from
// TransformStream, own data properties of each instance, writable first,
// and no prototype has them. `encoding`, `fatal` and `ignoreBOM` stay the
// prototype's accessors, as JSG registers them there at any date. The
// TypeScript implementation does the same without spec_compliant_streams;
// with it, `readable` and `writable` stay the prototype's accessors too.

import { deepStrictEqual, ok, strictEqual } from 'node:assert';
import { tsSpec } from 'which-impl';

const kSides = ['writable', 'readable'];

function assertNotOnPrototypeChain(object, name) {
  let proto = Object.getPrototypeOf(object);
  while (proto !== null) {
    strictEqual(Object.getOwnPropertyDescriptor(proto, name), undefined);
    proto = Object.getPrototypeOf(proto);
  }
}

function assertPrototypeAccessor(Class, name) {
  const accessor = Object.getOwnPropertyDescriptor(Class.prototype, name);
  strictEqual(typeof accessor?.get, 'function', `${Class.name}.${name}`);
}

export const legacyAttributesAreOwnProperties = {
  test() {
    for (const stream of [new TextEncoderStream(), new TextDecoderStream()]) {
      if (tsSpec) {
        deepStrictEqual(Object.getOwnPropertyNames(stream), []);
        continue;
      }
      deepStrictEqual(Object.getOwnPropertyNames(stream), kSides);
      for (const name of kSides) {
        const own = Object.getOwnPropertyDescriptor(stream, name);
        ok('value' in own, name);
        strictEqual(own.writable, false, name);
        strictEqual(own.enumerable, true, name);
        assertNotOnPrototypeChain(stream, name);
      }
    }
    assertPrototypeAccessor(TextEncoderStream, 'encoding');
    for (const name of ['encoding', 'fatal', 'ignoreBOM']) {
      assertPrototypeAccessor(TextDecoderStream, name);
    }
  },
};
