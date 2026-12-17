// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Under spec_compliant_property_attributes a method's length is the number of
// arguments before its first optional one.

import { deepStrictEqual } from 'node:assert';
import { env } from 'cloudflare:workers';

export const methodLengths = {
  test() {
    const proto = Object.getPrototypeOf(env.KV);
    const lengths = {};
    for (const name of [
      'get',
      'list',
      'put',
      'getWithMetadata',
      'delete',
      'deleteBulk',
      'constructor',
    ]) {
      lengths[name] = proto[name].length;
    }
    deepStrictEqual(lengths, {
      get: 1,
      list: 0,
      put: 2,
      getWithMetadata: 1,
      delete: 1,
      deleteBulk: 0,
      constructor: 0,
    });
  },
};
