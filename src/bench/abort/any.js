// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// AbortSignal.any(): linking a dependent to its sources, and an abort that
// reaches it from one of them.

const COUNT = 16;

// Signals of `count` new controllers, and the controllers.
function makeSources(count) {
  const controllers = [];
  const signals = [];
  for (let i = 0; i < count; i++) {
    const controller = new AbortController();
    controllers.push(controller);
    signals.push(controller.signal);
  }
  return { controllers, signals };
}

export const any = {
  bench(b) {
    for (const count of [1, 4, 16]) {
      b.run(`any() of ${count}, then one aborts x${COUNT}`, () => {
        let dependent;
        for (let i = 0; i < COUNT; i++) {
          const { controllers, signals } = makeSources(count);
          dependent = AbortSignal.any(signals);
          controllers[count - 1].abort('why');
        }
        if (dependent.reason !== 'why') throw new Error('reason');
      });
    }
    b.run(`any() of 4, none aborts x${COUNT}`, () => {
      let dependent;
      for (let i = 0; i < COUNT; i++) {
        dependent = AbortSignal.any(makeSources(4).signals);
      }
      if (dependent.aborted) throw new Error('aborted');
    });
  },
};
