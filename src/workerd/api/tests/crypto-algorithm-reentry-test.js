// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// F17: a setter on Object.prototype that re-reads CryptoKey.algorithm while the
// slow struct path is filling the outer wrap.
import { strictEqual } from 'node:assert';

export const reentry = {
  async test() {
    const { publicKey } = await crypto.subtle.generateKey(
      {
        name: 'RSASSA-PKCS1-v1_5',
        modulusLength: 1024,
        publicExponent: new Uint8Array([1, 0, 1]),
        hash: 'SHA-256',
      },
      true,
      ['sign', 'verify']
    );
    let depth = 0;
    let inner;
    for (const name of ['name', 'modulusLength', 'publicExponent', 'hash']) {
      Object.defineProperty(Object.prototype, name, {
        configurable: true,
        set(v) {
          Object.defineProperty(this, name, {
            value: v,
            writable: true,
            enumerable: true,
            configurable: true,
          });
          if (depth++ === 0) inner = publicKey.algorithm;
        },
      });
    }
    const outer = publicKey.algorithm;
    for (const name of ['name', 'modulusLength', 'publicExponent', 'hash']) {
      Reflect.deleteProperty(Object.prototype, name);
    }
    // The outer read gets the whole algorithm, and keeps returning the same
    // object. The re-entrant read sees undefined while the wrap is running.
    strictEqual(outer.name, 'RSASSA-PKCS1-v1_5');
    strictEqual(outer.modulusLength, 1024);
    strictEqual(outer.hash.name, 'SHA-256');
    strictEqual(inner, undefined);
    strictEqual(publicKey.algorithm, outer);
  },
};
