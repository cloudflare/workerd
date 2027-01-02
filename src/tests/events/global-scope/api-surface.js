// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// The global scope's prototype chain. The TypeScript EventTarget re-parents
// WorkerGlobalScope onto EventTarget, so the global is an EventTarget
// (D-11, event-target ledger row 1); the C++ global is not one.

import { strictEqual } from 'node:assert';
import { usingTsImpl } from 'which-impl';

export const prototypeChain = {
  test() {
    const workerGlobalScope = Object.getPrototypeOf(
      Object.getPrototypeOf(globalThis)
    );
    strictEqual(workerGlobalScope.constructor.name, 'WorkerGlobalScope');
    strictEqual(
      Object.getPrototypeOf(workerGlobalScope) === EventTarget.prototype,
      usingTsImpl
    );
    strictEqual(globalThis instanceof EventTarget, usingTsImpl);
    strictEqual(self, globalThis);
  },
};
