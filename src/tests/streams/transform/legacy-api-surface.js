// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Without workers_api_getters_setters_on_prototype (2022-01-31), JSG makes
// a TransformStream's `readable` and `writable` own data properties of
// each instance, writable first, and no prototype has them. The TypeScript
// implementation does the same without spec_compliant_streams; with it,
// they stay the prototype's accessors at any date.

import { deepStrictEqual, ok, strictEqual, throws } from 'node:assert';
import { tsSpec } from 'which-impl';

const kSides = ['writable', 'readable'];

export const legacyAttributesAreOwnProperties = {
  test() {
    const transform = new TransformStream();
    if (tsSpec) {
      deepStrictEqual(Object.getOwnPropertyNames(transform), []);
      for (const name of kSides) {
        const accessor = Object.getOwnPropertyDescriptor(
          TransformStream.prototype,
          name
        );
        strictEqual(typeof accessor.get, 'function', name);
      }
      return;
    }
    deepStrictEqual(Object.getOwnPropertyNames(transform), kSides);
    for (const name of kSides) {
      const own = Object.getOwnPropertyDescriptor(transform, name);
      ok('value' in own, name);
      strictEqual(own.writable, false, name);
      strictEqual(own.enumerable, true, name);
      strictEqual(own.configurable, true, name);
      throws(() => {
        transform[name] = 1;
      }, TypeError);
      let proto = Object.getPrototypeOf(transform);
      while (proto !== null) {
        strictEqual(Object.getOwnPropertyDescriptor(proto, name), undefined);
        proto = Object.getPrototypeOf(proto);
      }
    }
  },
};
