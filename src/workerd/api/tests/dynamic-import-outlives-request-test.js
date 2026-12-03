// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// With the legacy module registry, a dynamic import() started by a request used to never settle
// if that request finished first (https://github.com/cloudflare/workerd/issues/7779). Frameworks
// commonly cache the import() promise at module scope, so every later request that awaited it
// hung until the isolate was replaced. The config pins a compatibility date before
// new_module_registry became the default, so this exercises the legacy registry.
import { strictEqual } from 'node:assert';

let cached;

export default {
  async fetch(request) {
    const { pathname } = new URL(request.url);
    if (pathname === '/start') {
      // Start the import, then respond without waiting for it, which ends this request.
      cached ??= import('dep');
      return new Response(null, { status: 204 });
    }
    const m = await cached;
    return new Response(`settled: ${m.value}`);
  },
};

export const importOutlivesStartingRequest = {
  async test(ctrl, env) {
    const start = await env.SELF.fetch('http://example.com/start');
    strictEqual(start.status, 204);

    // Without the fix, this request awaits a promise that never settles.
    const later = env.SELF.fetch('http://example.com/later').then((r) =>
      r.text()
    );
    const timeout = scheduler.wait(5000).then(() => 'timed out');
    strictEqual(await Promise.race([later, timeout]), 'settled: 42');
  },
};
