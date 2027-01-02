// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Without workers_api_getters_setters_on_prototype (2022-01-31), JSG makes
// a WritableStream's `locked` and a writer's `closed`, `ready` and
// `desiredSize` own properties of each instance, and no prototype has
// them. V8 lists them in the reverse of the order JSG registers them. The
// TypeScript implementation does the same without spec_compliant_streams.
//
// DIVERGENCE: JSG's property is a data property whose getter runs on every
// read, which no JavaScript property can be. The TypeScript implementation
// defines an own accessor instead.

import { deepStrictEqual, ok, strictEqual, throws } from 'node:assert';
import { usingTsImpl } from 'which-impl';

// Asserts that `names` are the own properties of `object`, in that order,
// enumerable, configurable and read-only, with a value that changes, and
// that nothing on its prototype chain has them.
function assertOwnAttributes(object, names) {
  deepStrictEqual(Object.getOwnPropertyNames(object), names);
  for (const name of names) {
    const own = Object.getOwnPropertyDescriptor(object, name);
    strictEqual(own.enumerable, true, name);
    strictEqual(own.configurable, true, name);
    if (usingTsImpl) {
      strictEqual(typeof own.get, 'function', name);
      strictEqual(own.set, undefined, name);
    } else {
      ok('value' in own, name);
      strictEqual(own.writable, false, name);
    }
    throws(() => {
      object[name] = 1;
    }, TypeError);
    let proto = Object.getPrototypeOf(object);
    while (proto !== null) {
      strictEqual(Object.getOwnPropertyDescriptor(proto, name), undefined);
      proto = Object.getPrototypeOf(proto);
    }
  }
}

export const legacyAttributesAreOwnProperties = {
  test() {
    const { writable } = new IdentityTransformStream();
    assertOwnAttributes(writable, ['locked']);
    // Each read reflects the stream's state.
    strictEqual(writable.locked, false);
    const writer = writable.getWriter();
    strictEqual(writable.locked, true);
    assertOwnAttributes(writer, ['desiredSize', 'ready', 'closed']);
    writer.releaseLock();
  },
};
