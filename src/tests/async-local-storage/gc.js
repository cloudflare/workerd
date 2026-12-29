// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Stores are collected once nothing can reach them, including through a cycle
// back to the frame that holds them, and once their AsyncLocalStorage is gone.
import { AsyncLocalStorage } from 'node:async_hooks';
import { strictEqual } from 'node:assert';

// A synchronous gc() scans the native stack conservatively for C++ heap
// objects, so a stale stack slot can keep a store alive. This GC runs from a V8
// task, which skips the scan, queued before yielding so that it and the
// finalizers run before the test resumes.
async function collect(isDone) {
  for (let i = 0; i < 10 && !isDone(); i++) {
    const collected = gc({ type: 'major', execution: 'async' });
    await scheduler.wait(0);
    await collected;
  }
}

// The Response captures the current frame, and the frame holds the store, so
// this is a cycle through C++.
export const storeReachingResponseIsCollected = {
  async test() {
    const als = new AsyncLocalStorage();
    const count = 100;
    let finalized = 0;
    const registry = new FinalizationRegistry(() => finalized++);
    for (let i = 0; i < count; i++) {
      const store = {};
      registry.register(store, undefined);
      als.run(store, () => {
        store.res = new Response(null);
      });
    }
    await collect(() => finalized === count);
    strictEqual(finalized, count);
  },
};

// A frame drops the value of a collected AsyncLocalStorage the next time a
// frame is made from it.
export const storeOfCollectedStorageIsDropped = {
  async test() {
    let finalized = false;
    const registry = new FinalizationRegistry(() => (finalized = true));
    const other = new AsyncLocalStorage();
    let snapshot;
    (() => {
      const als = new AsyncLocalStorage();
      const store = {};
      registry.register(store, undefined);
      snapshot = als.run(store, () => AsyncLocalStorage.snapshot());
    })();
    await collect(() => false);
    snapshot(() => other.run(1, () => {}));
    await collect(() => finalized);
    strictEqual(finalized, true);
  },
};
