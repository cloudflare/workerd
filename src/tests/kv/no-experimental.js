// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Without the `experimental` flag the binding has no deleteBulk().

import { deepStrictEqual, strictEqual } from 'node:assert';
import { env } from 'cloudflare:workers';
import { legacyFlags } from 'which-impl';

export const noDeleteBulk = {
  test() {
    const proto = Object.getPrototypeOf(env.KV);
    strictEqual('deleteBulk' in env.KV, false);
    strictEqual(env.KV.deleteBulk, undefined);
    deepStrictEqual(Reflect.ownKeys(proto).map(String), [
      'get',
      'list',
      'put',
      'getWithMetadata',
      'delete',
      'constructor',
      ...(legacyFlags ? [] : ['Symbol(Symbol.toStringTag)']),
      'Symbol(cloudflare:internal-class)',
      'Symbol(kResourceTypeInspect)',
    ]);
  },
};
