// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Targets and the rest of the runtime: the global, the runtime's own
// targets and events, node:events, structured clone and inspection.
//
// Divergence (ledger in AGENTS.md):
// - #1: under TS_EVENT_TARGET the global inherits from EventTarget.prototype,
//   whose methods are the global's, so they accept the global, and an
//   undefined or null receiver stands for the global, as WebIDL has it.
//   Under the C++ implementation the global has methods of its own, and
//   EventTarget.prototype's reject the global.
// - #2: under TS_EVENT_TARGET the runtime's targets' interface objects
//   inherit from EventTarget, as Web IDL has it, not from
//   Function.prototype.

import { deepStrictEqual, strictEqual, throws } from 'node:assert';
import { getMaxListeners, setMaxListeners } from 'node:events';
import util from 'node:util';
import { usingTsImpl } from 'which-impl';

// The runtime's targets take the global Event, and the global EventTarget
// takes the runtime's events.
export const runtimeEventsAndTargets = {
  test() {
    const { signal } = new AbortController();
    const target = new EventTarget();
    const seen = [];
    const listener = (e) => seen.push(e.target);
    addEventListener('interop', listener);
    signal.addEventListener('interop', listener);
    target.addEventListener('interop', listener);
    try {
      for (const runtimeTarget of [globalThis, signal]) {
        strictEqual(runtimeTarget.dispatchEvent(new Event('interop')), true);
        strictEqual(
          runtimeTarget.dispatchEvent(new MessageEvent('interop')),
          true
        );
      }
      strictEqual(target.dispatchEvent(new MessageEvent('interop')), true);
    } finally {
      removeEventListener('interop', listener);
    }
    deepStrictEqual(seen, [globalThis, globalThis, signal, signal, target]);
  },
};

// The runtime's targets inherit from EventTarget.prototype, and so, under
// the TypeScript implementation, does the global (#1), and their interface
// objects from EventTarget (#2).
export const runtimeTargets = {
  test() {
    const { signal } = new AbortController();
    const [webSocket] = Object.values(new WebSocketPair());
    for (const runtimeTarget of [signal, webSocket]) {
      strictEqual(runtimeTarget instanceof EventTarget, true);
      EventTarget.prototype.addEventListener.call(runtimeTarget, 'x', null);
    }
    for (const RuntimeClass of [AbortSignal, WebSocket, WorkerGlobalScope]) {
      strictEqual(
        Object.getPrototypeOf(RuntimeClass.prototype),
        EventTarget.prototype
      );
      strictEqual(
        Object.getPrototypeOf(RuntimeClass),
        usingTsImpl ? EventTarget : Function.prototype
      );
    }
    strictEqual(globalThis instanceof EventTarget, usingTsImpl);
    if (usingTsImpl) {
      EventTarget.prototype.addEventListener.call(globalThis, 'x', null);
    } else {
      throws(
        () =>
          EventTarget.prototype.addEventListener.call(globalThis, 'x', null),
        { name: 'TypeError' }
      );
    }
  },
};

// The global's methods, called bare, or with an undefined or null receiver,
// act on the global. Under the TypeScript implementation they are
// EventTarget.prototype's (#1).
export const theGlobal = {
  test() {
    strictEqual(
      globalThis.addEventListener === EventTarget.prototype.addEventListener,
      usingTsImpl
    );
    const seen = [];
    const listener = function (e) {
      seen.push(this, e.target);
    };
    globalThis.addEventListener.call(undefined, 'global', listener);
    try {
      dispatchEvent(new MessageEvent('global'));
      globalThis.dispatchEvent.call(null, new MessageEvent('global'));
    } finally {
      removeEventListener('global', listener);
    }
    dispatchEvent(new MessageEvent('global'));
    deepStrictEqual(seen, [globalThis, globalThis, globalThis, globalThis]);
  },
};

// node:events checks `instanceof EventTarget`, which the runtime's targets
// pass, and so, under the TypeScript implementation, does the global (#1).
export const nodeEventsHelpers = {
  test() {
    const target = new EventTarget();
    setMaxListeners(3, target);
    strictEqual(getMaxListeners(target), 3);
    const { signal } = new AbortController();
    setMaxListeners(3, signal);
    strictEqual(getMaxListeners(signal), 3);
    if (usingTsImpl) {
      setMaxListeners(3, globalThis);
      strictEqual(getMaxListeners(globalThis), 3);
    } else {
      throws(() => setMaxListeners(3, globalThis), {
        code: 'ERR_INVALID_ARG_TYPE',
      });
    }
  },
};

export const targetsAreNotCloneable = {
  test() {
    throws(() => structuredClone(new EventTarget()), {
      name: 'DataCloneError',
      message:
        'Could not serialize object of type "EventTarget". This type does ' +
        'not support serialization.',
    });
  },
};

export const inspect = {
  test() {
    const target = new EventTarget();
    target.addEventListener('x', () => {});
    strictEqual(util.inspect(target), 'EventTarget {}');
  },
};
