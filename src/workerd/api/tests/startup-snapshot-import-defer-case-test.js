// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// The case of startup-snapshot-import-defer-test.js.

import unsafe from 'workerd:unsafe';
import defer * as lazy from './lazy.js';

globalThis.evaluated = [];
const dynamicLazy = await import.defer('./lazy-dynamic.js');

export default {
  async fetch() {
    const evaluatedBefore = globalThis.evaluated.length;
    const checks = {
      notEvaluatedAtStartup: evaluatedBefore === 0,
      staticValue: lazy.value === 1,
      dynamicValue: dynamicLazy.value === 2,
      evaluatedOnRead: globalThis.evaluated.join() === 'lazy,lazy-dynamic',
      dynamicNamespaceStable:
        (await import.defer('./lazy-dynamic.js')) === dynamicLazy,
    };
    return Response.json({
      snapshotUsed: unsafe.startedFromStartupSnapshot(),
      checks,
    });
  },
};
