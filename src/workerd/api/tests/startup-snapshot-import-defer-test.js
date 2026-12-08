// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Deferred module namespaces and startup snapshots. The case Worker
// (startup-snapshot-import-defer-case-test.js) holds deferred namespaces from its top level. V8
// links a module by running its body up to an initial suspension, and a deferred module stays
// suspended until it is evaluated, so the snapshot creator refuses the heap
// (HasSuspendedGenerators()). The Worker starts without a snapshot instead, with the deferred
// modules intact. This runner asserts its report.

import { strictEqual } from 'node:assert';

export default {
  async test(ctrl, env) {
    const r = await (await env.case.fetch('http://case/')).json();
    strictEqual(r.snapshotUsed, false, 'case: snapshotUsed');
    for (const [check, value] of Object.entries(r.checks)) {
      strictEqual(value, true, `case: ${check}`);
    }
  },
};
