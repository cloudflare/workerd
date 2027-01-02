// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// dispatchEvent() on an EventTarget that user code made, with 0, 1, 10 and
// 256 listeners, dispatching one event again and again, and a new event each
// time; and adding and removing listeners, 16 and 256 of them.

const COUNT = 16;
const MANY = 256;

function targetWith(listeners) {
  const target = new EventTarget();
  const state = { calls: 0 };
  for (let i = 0; i < listeners; i++) {
    target.addEventListener('x', () => {
      state.calls++;
    });
  }
  return { target, state };
}

export const dispatch = {
  bench(b) {
    for (const listeners of [0, 1, 10, MANY]) {
      const { target, state } = targetWith(listeners);
      const event = new Event('x');
      const noun = listeners === 1 ? 'listener' : 'listeners';
      b.run(`dispatchEvent(event), ${listeners} ${noun} x${COUNT}`, () => {
        const before = state.calls;
        for (let i = 0; i < COUNT; i++) target.dispatchEvent(event);
        if (state.calls - before !== COUNT * listeners) {
          throw new Error('listener calls');
        }
      });
    }
    const { target, state } = targetWith(1);
    b.run(`dispatchEvent(new Event()), 1 listener x${COUNT}`, () => {
      const before = state.calls;
      for (let i = 0; i < COUNT; i++) target.dispatchEvent(new Event('x'));
      if (state.calls - before !== COUNT) throw new Error('listener calls');
    });
  },
};

export const listeners = {
  bench(b) {
    const target = new EventTarget();
    const functions = Array.from({ length: COUNT }, () => () => {});
    const event = new Event('x');
    b.run(`addEventListener() then removeEventListener() x${COUNT}`, () => {
      for (const listener of functions) target.addEventListener('x', listener);
      for (const listener of functions) {
        target.removeEventListener('x', listener);
      }
    });
    const many = Array.from({ length: MANY }, () => () => {});
    b.run(`addEventListener() then removeEventListener() x${MANY}`, () => {
      for (const listener of many) target.addEventListener('x', listener);
      for (const listener of many) target.removeEventListener('x', listener);
    });
    b.run(`once listener, added and dispatched x${COUNT}`, () => {
      let calls = 0;
      for (let i = 0; i < COUNT; i++) {
        target.addEventListener(
          'x',
          () => {
            calls++;
          },
          { once: true }
        );
        target.dispatchEvent(event);
      }
      if (calls !== COUNT) throw new Error('listener calls');
    });
    b.run(`signal listener, added and aborted x${COUNT}`, () => {
      let calls = 0;
      for (let i = 0; i < COUNT; i++) {
        const controller = new AbortController();
        target.addEventListener(
          'x',
          () => {
            calls++;
          },
          {
            signal: controller.signal,
          }
        );
        controller.abort();
      }
      target.dispatchEvent(event);
      if (calls !== 0) throw new Error('a listener outlived its signal');
    });
  },
};
