// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// A FormData whose File points back at it is garbage once JS drops both, so it must be
// collected. FormData used to keep its Files strong, which leaked such cycles.

import { strictEqual } from 'node:assert';

async function collected(make) {
  let done = false;
  const registry = new FinalizationRegistry(() => {
    done = true;
  });
  (() => {
    registry.register(make(), 'x');
  })();
  for (let i = 0; i < 20 && !done; i++) {
    gc();
    await scheduler.wait(1);
  }
  return done;
}

export const formDataWithoutCycle = {
  async test() {
    const ok = await collected(() => {
      const fd = new FormData();
      fd.append('k', new File(['x'], 'f'));
      return fd;
    });
    strictEqual(ok, true);
  },
};

export const formDataFileCycle = {
  async test() {
    const ok = await collected(() => {
      const fd = new FormData();
      fd.append('k', new File(['x'], 'f'));
      fd.get('k').owner = fd;
      return fd;
    });
    strictEqual(ok, true);
  },
};

export const formDataFileCycleAfterSetAndDelete = {
  async test() {
    // Entries move inside the FormData's vector on set() and delete(); the visit still finds
    // each File. The gc() first traces the FormData, so the Refs that move have been traced.
    const ok = await collected(() => {
      const fd = new FormData();
      for (let i = 0; i < 8; i++) fd.append(`k${i}`, new File(['x'], `f${i}`));
      // A second k3, so set() removes it and moves the entries after it.
      fd.append('k3', new File(['z'], 'h'));
      fd.append('k8', new File(['x'], 'f8'));
      for (const [, f] of fd) f.owner = fd;
      gc();
      fd.delete('k0');
      fd.set('k3', new File(['y'], 'g'));
      fd.get('k3').owner = fd;
      return fd;
    });
    strictEqual(ok, true);
  },
};
