// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Making and aborting signals, and reading their state. Aborting a signal
// with listeners is src/bench/events/'s runtimeDispatch group.

const COUNT = 16;
const READS = 256;

export const controller = {
  bench(b) {
    b.run(`new AbortController() x${COUNT}`, () => {
      let controller;
      for (let i = 0; i < COUNT; i++) {
        controller = new AbortController();
      }
      b.blackBox(controller);
    });
    b.run(`new AbortController(), signal read x${COUNT}`, () => {
      let signal;
      for (let i = 0; i < COUNT; i++) {
        signal = new AbortController().signal;
      }
      if (signal.aborted) throw new Error('aborted');
    });
    b.run(`new AbortController(), abort(reason) x${COUNT}`, () => {
      let signal;
      for (let i = 0; i < COUNT; i++) {
        const controller = new AbortController();
        signal = controller.signal;
        controller.abort('why');
      }
      if (signal.reason !== 'why') throw new Error('reason');
    });
    b.run(`AbortSignal.abort() x${COUNT}`, () => {
      let signal;
      for (let i = 0; i < COUNT; i++) {
        signal = AbortSignal.abort();
      }
      if (!signal.aborted) throw new Error('not aborted');
    });
  },
};

export const signalState = {
  bench(b) {
    const live = new AbortController().signal;
    const aborted = AbortSignal.abort('why');
    b.run(`aborted, live signal x${READS}`, () => {
      let count = 0;
      for (let i = 0; i < READS; i++) {
        if (!live.aborted) count++;
      }
      if (count !== READS) throw new Error('aborted');
    });
    b.run(`throwIfAborted(), live signal x${READS}`, () => {
      for (let i = 0; i < READS; i++) {
        live.throwIfAborted();
      }
    });
    b.run(`reason, aborted signal x${READS}`, () => {
      let count = 0;
      for (let i = 0; i < READS; i++) {
        if (aborted.reason === 'why') count++;
      }
      if (count !== READS) throw new Error('reason');
    });
  },
};
