// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// An EventTarget listener registered with `{signal}` owns an abort algorithm registration. A
// target collected with or before its signal drops that registration during GC finalization, so
// the registration's destructor must not touch the signal, which may be condemned in the same GC.
// These check that the signal keeps working; run them under ASan for memory errors.

import * as assert from 'node:assert';

function makeGarbage(targets, listenersPerTarget, sharedListener) {
  const ac = new AbortController();
  for (let t = 0; t < targets; t++) {
    const target = new EventTarget();
    for (let i = 0; i < listenersPerTarget; i++) {
      target.addEventListener(`e${i}`, sharedListener ?? (() => {}), {
        signal: ac.signal,
      });
    }
  }
}

async function churn(rounds, fn) {
  for (let r = 0; r < rounds; r++) {
    fn();
    // Trace once while the objects are fresh, then again once they are garbage, so the
    // registrations' handles have been visited (and made traced) before they are swept.
    globalThis.gc();
    await scheduler.wait(0);
    globalThis.gc();
  }
}

// Many targets on one signal, each with several listeners, all dying together: finalization
// order varies, so some targets are finalized before the signal.
export const listenersOnOneSignalCollectedTogether = {
  async test() {
    await churn(50, () => makeGarbage(8, 3));
  },
};

// The same, with one listener function shared by all registrations and kept alive by the test,
// so the handle the native abort algorithm captured is still live when the array is shifted.
export const sharedLiveListener = {
  async test() {
    let calls = 0;
    const shared = () => {
      calls++;
    };
    await churn(50, () => makeGarbage(8, 3, shared));
    assert.strictEqual(calls, 0);
  },
};

// Removing listeners from JS while the signal is alive keeps working afterwards.
export const signalStillWorksAfterChurn = {
  async test() {
    await churn(10, () => makeGarbage(4, 2));
    const ac = new AbortController();
    const target = new EventTarget();
    let fired = 0;
    target.addEventListener('x', () => fired++, { signal: ac.signal });
    target.dispatchEvent(new Event('x'));
    ac.abort();
    target.dispatchEvent(new Event('x'));
    assert.strictEqual(fired, 1);
  },
};

// Targets die while their signal lives, so their registrations are dropped in the GC with the
// signal alive. The signal must not run the dead targets' algorithms, and the next listener
// added on it (which sweeps marked entries) still works.
export const liveSignalAfterTargetsCollected = {
  async test() {
    const ac = new AbortController();
    let deadCalls = 0;
    const deadListener = () => {
      deadCalls++;
    };
    await churn(10, () => {
      for (let t = 0; t < 4; t++) {
        const target = new EventTarget();
        target.addEventListener('x', deadListener, { signal: ac.signal });
        target.addEventListener('y', deadListener, { signal: ac.signal });
      }
    });
    const target = new EventTarget();
    let fired = 0;
    target.addEventListener('x', () => fired++, { signal: ac.signal });
    target.dispatchEvent(new Event('x'));
    ac.abort();
    target.dispatchEvent(new Event('x'));
    assert.strictEqual(fired, 1);
    assert.strictEqual(deadCalls, 0);
    assert.ok(ac.signal.aborted);
  },
};

// A signal that is its own listener's `{signal}` drops that listener's registration while it is
// destroyed. A minor GC drops the unmodified wrapper, so the signal is destroyed outside GC
// finalization, where the registration would otherwise reach the signal being destroyed.
export const signalListeningToItself = {
  async test() {
    for (let r = 0; r < 10; r++) {
      for (let i = 0; i < 100; i++) {
        const s = new AbortController().signal;
        s.addEventListener('x', { handleEvent() {} }, { signal: s });
      }
      globalThis.gc({ type: 'minor' });
      await scheduler.wait(0);
      globalThis.gc({ type: 'minor' });
      globalThis.gc();
    }
  },
};
