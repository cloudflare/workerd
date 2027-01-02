// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Dispatches the runtime makes from C++, through the events bridge, to an
// AbortSignal: one whose wrapper JavaScript never made (where the bridge
// calls no JavaScript under TS_EVENT_TARGET), one that has a wrapper but no
// listener, and one with a listener or an onabort handler.

const COUNT = 16;

export const runtimeDispatch = {
  bench(b) {
    b.run(`abort(), signal never read x${COUNT}`, () => {
      let controller;
      for (let i = 0; i < COUNT; i++) {
        controller = new AbortController();
        controller.abort();
      }
      b.blackBox(controller);
    });
    b.run(`abort(), signal read, no listener x${COUNT}`, () => {
      let signal;
      for (let i = 0; i < COUNT; i++) {
        const controller = new AbortController();
        signal = controller.signal;
        controller.abort();
      }
      if (!signal.aborted) throw new Error('not aborted');
    });
    b.run(`abort(), one listener x${COUNT}`, () => {
      let calls = 0;
      for (let i = 0; i < COUNT; i++) {
        const controller = new AbortController();
        controller.signal.addEventListener('abort', () => {
          calls++;
        });
        controller.abort();
      }
      if (calls !== COUNT) throw new Error('listener calls');
    });
    b.run(`abort(), onabort x${COUNT}`, () => {
      let calls = 0;
      for (let i = 0; i < COUNT; i++) {
        const controller = new AbortController();
        controller.signal.onabort = () => {
          calls++;
        };
        controller.abort();
      }
      if (calls !== COUNT) throw new Error('listener calls');
    });
  },
};
