// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Pre-flag object shape, as seen by workers predating
// workers_api_getters_setters_on_prototype (2022-01-31) and
// set_tostring_tag (2024-09-26). identity-cpp-legacy.wd-test runs both
// tests; identity-ts-legacy.wd-test runs legacyToStringTag only, since the
// TypeScript implementation consults set_tostring_tag but not the other.

import { ok, strictEqual } from 'node:assert';
import { usingTsImpl } from 'which-impl';

// The runtime's stream classes that are global whatever the flags say.
const kStreamClasses = [
  'ReadableStream',
  'ReadableStreamDefaultReader',
  'ReadableStreamBYOBReader',
  'ByteLengthQueuingStrategy',
  'CountQueuingStrategy',
  'WritableStream',
  'WritableStreamDefaultWriter',
  'TransformStream',
  'IdentityTransformStream',
  'FixedLengthStream',
  'TextEncoderStream',
  'TextDecoderStream',
  'CompressionStream',
  'DecompressionStream',
];

// C++ makes these global only under streams_enable_constructors, which this
// cell omits; TypeScript makes them global regardless (readable ledger #39).
const kControllerClasses = [
  'ReadableStreamDefaultController',
  'ReadableByteStreamController',
  'ReadableStreamBYOBRequest',
  'WritableStreamDefaultController',
  'TransformStreamDefaultController',
];

function stringTagOf(value) {
  return Object.prototype.toString.call(value);
}

export const legacyPropertyPlacement = {
  test() {
    const its = new IdentityTransformStream();
    for (const key of ['readable', 'writable']) {
      // An enumerable own DATA property on each instance...
      const own = Object.getOwnPropertyDescriptor(its, key);
      ok(own, `expected own ${key} property`);
      strictEqual(own.enumerable, true);
      ok('value' in own);
      strictEqual(typeof own.get, 'undefined');
      // ...and nothing anywhere on the prototype chain.
      let proto = Object.getPrototypeOf(its);
      while (proto !== null) {
        strictEqual(Object.getOwnPropertyDescriptor(proto, key), undefined);
        proto = Object.getPrototypeOf(proto);
      }
    }
    // Own data properties are trivially stable.
    strictEqual(its.readable, its.readable);
    strictEqual(its.writable, its.writable);
  },
};

export const legacyToStringTag = {
  async test() {
    // Without set_tostring_tag, JSG does not brand these classes, and the
    // TypeScript implementation removes its tags to match (parity).
    strictEqual(stringTagOf(new IdentityTransformStream()), '[object Object]');
    strictEqual(stringTagOf(new FixedLengthStream(0)), '[object Object]');
    const names = usingTsImpl
      ? [...kStreamClasses, ...kControllerClasses]
      : kStreamClasses;
    for (const name of names) {
      // Inherited tags count too.
      strictEqual(
        globalThis[name].prototype[Symbol.toStringTag],
        undefined,
        name
      );
    }
    // Objects the runtime makes, the async iterator among them.
    const body = new Response('x').body;
    const iterator = body.values();
    strictEqual(stringTagOf(body), '[object Object]');
    strictEqual(stringTagOf(iterator), '[object Object]');
    await iterator.return();
  },
};
