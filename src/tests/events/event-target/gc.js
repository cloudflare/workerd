// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Garbage collection: a target keeps its listeners alive, and nothing else
// does. In particular a long-lived signal keeps neither a dead target nor
// its listeners alive, and a registration that has ended (removed, run
// once, aborted) no longer keeps its listener alive. Each cell runs with
// --expose-gc and enable_weak_ref.

import { strictEqual } from 'node:assert';

// Runs up to three major collections, until every WeakRef is cleared.
async function collect(weakRefs) {
  for (
    let i = 0;
    i < 3 && weakRefs.some((weakRef) => weakRef.deref() !== undefined);
    i++
  ) {
    // Queue stackless GC before yielding so its task runs before this
    // request resumes.
    const collected = gc({ type: 'major', execution: 'async' });
    await scheduler.wait(0);
    await collected;
  }
}

function liveCount(weakRefs) {
  return weakRefs.filter((weakRef) => weakRef.deref() !== undefined).length;
}

export const signalDoesNotRetainDeadTargets = {
  async test() {
    const controller = new AbortController();
    const weakRefs = [];
    // A separate frame, so that no target lingers in this one's slots.
    (() => {
      for (let i = 0; i < 4; i++) {
        const target = new EventTarget();
        const listener = () => {};
        target.addEventListener('x', listener, { signal: controller.signal });
        weakRefs.push(new WeakRef(target), new WeakRef(listener));
      }
    })();
    await collect(weakRefs);
    strictEqual(liveCount(weakRefs), 0);
    // Aborting finds nothing to remove.
    controller.abort();
  },
};

export const targetRetainsItsListeners = {
  async test() {
    const target = new EventTarget();
    const weakRefs = [];
    let calls = 0;
    (() => {
      const listener = () => calls++;
      const object = { handleEvent: () => calls++ };
      target.addEventListener('x', listener);
      target.addEventListener('x', object, { once: true });
      weakRefs.push(new WeakRef(listener), new WeakRef(object));
    })();
    const collected = gc({ type: 'major', execution: 'async' });
    await scheduler.wait(0);
    await collected;
    strictEqual(liveCount(weakRefs), 2);
    target.dispatchEvent(new Event('x'));
    strictEqual(calls, 2);
  },
};

export const endedRegistrationsReleaseTheirListeners = {
  async test() {
    const target = new EventTarget();
    const controller = new AbortController();
    const weakRefs = [];
    (() => {
      const removed = () => {};
      const once = () => {};
      const aborted = () => {};
      target.addEventListener('x', removed);
      target.addEventListener('x', once, { once: true });
      target.addEventListener('x', aborted, { signal: controller.signal });
      weakRefs.push(
        new WeakRef(removed),
        new WeakRef(once),
        new WeakRef(aborted)
      );
      target.removeEventListener('x', removed);
      target.dispatchEvent(new Event('x'));
      controller.abort();
    })();
    await collect(weakRefs);
    strictEqual(liveCount(weakRefs), 0);
  },
};
