// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Without dont_substitute_null_on_type_error, a primitive listener stands
// for null: adding or removing it does nothing, though the options are
// still read.

import { deepStrictEqual, strictEqual } from 'node:assert';

export const legacyPrimitiveListenerIsNull = {
  test() {
    const target = new EventTarget();
    for (const listener of [1, 'listener', true, Symbol('s'), 1n]) {
      const log = [];
      const options = {
        get capture() {
          log.push('capture');
          return false;
        },
      };
      strictEqual(target.addEventListener('x', listener, options), undefined);
      strictEqual(
        target.removeEventListener('x', listener, options),
        undefined
      );
      deepStrictEqual(log, ['capture', 'capture'], String(listener));
    }
    strictEqual(target.dispatchEvent(new Event('x')), true);
  },
};
