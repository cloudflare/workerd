// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Events and the rest of the runtime: structured clone, inspection, and
// the runtime's own events. How events cross targets of the other
// implementation is event-target/interop.js's.
//
// Divergence (ledger in AGENTS.md):
// - #3: under TS_EVENT_TARGET the runtime's events' interface objects
//   inherit from Event, as Web IDL has it, not from Function.prototype.

import { strictEqual, throws } from 'node:assert';
import util from 'node:util';
import { usingTsImpl, pedanticWpt } from 'which-impl';

export const eventsAreNotCloneable = {
  test() {
    for (const [event, name] of [
      [new Event('x'), 'Event'],
      [new CustomEvent('x', { detail: 1 }), 'CustomEvent'],
    ]) {
      throws(() => structuredClone(event), {
        name: 'DataCloneError',
        message: `Could not serialize object of type "${name}". This type does not support serialization.`,
      });
    }
  },
};

// util.inspect() shows every attribute, read through its getter.
export const inspect = {
  test() {
    const isTrusted = pedanticWpt ? '  isTrusted: false,\n' : '';
    const currentTarget = pedanticWpt ? 'null' : 'undefined';
    const attributes =
      "  type: 'x',\n" +
      '  eventPhase: 0,\n' +
      '  composed: false,\n' +
      '  bubbles: false,\n' +
      '  cancelable: false,\n' +
      '  defaultPrevented: false,\n' +
      '  returnValue: true,\n' +
      `  currentTarget: ${currentTarget},\n` +
      '  target: undefined,\n' +
      '  srcElement: undefined,\n' +
      '  timeStamp: 0,\n' +
      (pedanticWpt ? '' : '  isTrusted: false,\n') +
      '  cancelBubble: false';
    strictEqual(
      util.inspect(new Event('x')),
      `Event {\n${isTrusted}${attributes}\n}`
    );
    strictEqual(
      util.inspect(new CustomEvent('x', { detail: 1 })),
      `CustomEvent {\n${isTrusted}  detail: 1,\n${attributes},\n` +
        '  NONE: 0,\n' +
        '  CAPTURING_PHASE: 1,\n' +
        '  AT_TARGET: 2,\n' +
        '  BUBBLING_PHASE: 3\n}'
    );
  },
};

// The runtime's events are events, which Event's members take (#3).
export const runtimeEvents = {
  test() {
    const { get } = Object.getOwnPropertyDescriptor(Event.prototype, 'type');
    for (const RuntimeEvent of [MessageEvent, ErrorEvent, CloseEvent]) {
      const { name } = RuntimeEvent;
      strictEqual(
        Object.getPrototypeOf(RuntimeEvent.prototype),
        Event.prototype,
        name
      );
      strictEqual(
        Object.getPrototypeOf(RuntimeEvent),
        usingTsImpl ? Event : Function.prototype,
        name
      );
      const event = new RuntimeEvent('x');
      strictEqual(event instanceof Event, true, name);
      if (pedanticWpt) {
        strictEqual(Object.hasOwn(event, 'isTrusted'), true, name);
      }
      strictEqual(get.call(event), 'x', name);
      strictEqual(event.isTrusted, false, name);
    }
  },
};

// The runtime makes its events from Event.prototype as it was, whatever user
// code has assigned to Event.prototype since (unless immutable_api_prototypes
// forbids that).
export const runtimeEventsKeepEventPrototype = {
  test() {
    const prototype = Event.prototype;
    if (!Object.getOwnPropertyDescriptor(Event, 'prototype').writable) return;
    for (const assigned of [{}, undefined]) {
      const controller = new AbortController();
      let event;
      controller.signal.addEventListener('abort', (e) => {
        event = e;
      });
      Event.prototype = assigned;
      try {
        controller.abort();
      } finally {
        Event.prototype = prototype;
      }
      strictEqual(Object.getPrototypeOf(event), prototype, String(assigned));
      strictEqual(event.type, 'abort', String(assigned));
    }
  },
};
