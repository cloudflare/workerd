// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Each case gets a fresh Worker with no imports that could load the module
// before the first read of the global.
export default {
  async test(_controller, { NAME: name }) {
    let ran = false;
    let inner;
    queueMicrotask(() => {
      ran = true;
      inner = globalThis[name];
    });

    const outer = globalThis[name];
    if (ran) throw new Error(`First read of ${name} ran a microtask`);

    await Promise.resolve();
    if (!ran || outer === undefined || inner !== outer) {
      throw new Error(
        `Expected both reads of ${name} to return the same value`
      );
    }
  },
};
