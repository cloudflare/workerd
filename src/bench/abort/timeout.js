// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// AbortSignal.timeout(): signals that the runtime aborts when their timers
// fire. A timeout of 0 fires once the run yields to the event loop.

const COUNT = 16;

export const timeout = {
  bench(b) {
    b.run(`timeout(0), abort awaited x${COUNT}`, async () => {
      const aborts = [];
      for (let i = 0; i < COUNT; i++) {
        const signal = AbortSignal.timeout(0);
        aborts.push(
          new Promise((resolve) => {
            signal.onabort = () => {
              resolve(signal.reason.name);
            };
          })
        );
      }
      const names = await Promise.all(aborts);
      if (names[COUNT - 1] !== 'TimeoutError') throw new Error('reason');
    });
  },
};
