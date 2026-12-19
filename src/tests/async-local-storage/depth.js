// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Node.js's test-async-local-storage-deep-stack nests run() 1000 deep. The
// TypeScript run() calls the callback without leaving JavaScript, so only the
// JavaScript stack limits it. The C++ run() enters V8 again from C++ at each
// level, and in a test build, which links V8 with debug checks, overflows
// after about 230 levels (about 550 in a release build).
import { AsyncLocalStorage, AsyncResource } from 'node:async_hooks';
import { strictEqual, throws } from 'node:assert';
import { usingTsImpl } from 'which-impl';

export const deepNesting = {
  test() {
    const als = new AsyncLocalStorage();
    const run = (n) => (n === 0 ? als.getStore() : als.run(n, run, n - 1));
    if (!usingTsImpl) {
      throws(() => run(1000), RangeError);
      return;
    }
    strictEqual(run(1000), 1);
    const exit = (n) => (n === 0 ? als.getStore() : als.exit(exit, n - 1));
    strictEqual(
      als.run(1, () => exit(1000)),
      undefined
    );
    const bind = (n) => (n === 0 ? 0 : AsyncLocalStorage.bind(bind)(n - 1) + 1);
    strictEqual(bind(1000), 1000);
    const resource = new AsyncResource('deep');
    const scope = (n) =>
      n === 0 ? 0 : resource.runInAsyncScope(scope, null, n - 1) + 1;
    strictEqual(scope(1000), 1000);
  },
};
