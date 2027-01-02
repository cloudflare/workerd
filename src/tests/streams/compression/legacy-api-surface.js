// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Without workers_api_getters_setters_on_prototype (2022-01-31), JSG makes
// the compression streams' `readable` and `writable`, which they inherit
// from TransformStream, own data properties of each instance, writable
// first, and no prototype has them. The TypeScript implementation does the
// same without spec_compliant_streams.

import { deepStrictEqual, ok, strictEqual } from 'node:assert';

const kSides = ['writable', 'readable'];

export const legacyAttributesAreOwnProperties = {
  test() {
    const streams = [
      new CompressionStream('gzip'),
      new DecompressionStream('gzip'),
    ];
    for (const stream of streams) {
      deepStrictEqual(Object.getOwnPropertyNames(stream), kSides);
      for (const name of kSides) {
        const own = Object.getOwnPropertyDescriptor(stream, name);
        ok('value' in own, name);
        strictEqual(own.writable, false, name);
        strictEqual(own.enumerable, true, name);
        let proto = Object.getPrototypeOf(stream);
        while (proto !== null) {
          strictEqual(Object.getOwnPropertyDescriptor(proto, name), undefined);
          proto = Object.getPrototypeOf(proto);
        }
      }
    }
  },
};
