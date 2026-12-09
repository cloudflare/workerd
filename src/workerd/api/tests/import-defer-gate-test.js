// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0
import { rejects, strictEqual } from 'node:assert';

const notEnabled = {
  name: 'SyntaxError',
  message: /"import_defer" compatibility flag/,
};

export const gate = {
  async test(ctrl, env) {
    await rejects(import.defer('plain'), notEnabled);
    // The original registry compiles every module at startup, where the static form fails the
    // Worker instead.
    if (env.lazyCompile) {
      await rejects(import('uses-defer'), notEnabled);
      // V8's flag is process-wide, so it must not change the meaning of `defer` as a binding name.
      strictEqual((await import('defer-name')).defer, 2);
    }
  },
};
