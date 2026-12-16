// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Under spec_compliant_property_attributes a method's length is the number of
// arguments before its first optional one.

import { deepStrictEqual } from 'node:assert';
import { env } from 'cloudflare:workers';

export const methodLengths = {
  test() {
    const proto = Object.getPrototypeOf(env.QUEUE);
    const lengths = {};
    for (const name of ['metrics', 'send', 'sendBatch', 'constructor']) {
      lengths[name] = proto[name].length;
    }
    deepStrictEqual(lengths, {
      metrics: 0,
      send: 1,
      sendBatch: 1,
      constructor: 0,
    });
  },
};
