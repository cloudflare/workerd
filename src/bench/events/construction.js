// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Making events, and reading them. Under TS_EVENT_TARGET, Event and
// CustomEvent are TypeScript classes, while the value events (MessageEvent,
// ...) stay C++ until they move too: Event's code adopts such an event the
// first time it reads it, which the "first read" cases include.

const COUNT = 16;

function construct(b, name, make) {
  b.run(`${name} x${COUNT}`, () => {
    let event;
    for (let i = 0; i < COUNT; i++) event = make();
    b.blackBox(event);
  });
}

function firstRead(b, name, make) {
  b.run(`${name}, first read of type x${COUNT}`, () => {
    let type;
    for (let i = 0; i < COUNT; i++) type = make().type;
    if (type === undefined) throw new Error('no type');
    b.blackBox(type);
  });
}

export const construction = {
  bench(b) {
    construct(b, "new Event('x')", () => new Event('x'));
    construct(
      b,
      "new Event('x', init)",
      () => new Event('x', { bubbles: true, cancelable: true })
    );
    construct(
      b,
      "new CustomEvent('x', { detail })",
      () => new CustomEvent('x', { detail: 1 })
    );
    construct(
      b,
      "new MessageEvent('message', { data })",
      () => new MessageEvent('message', { data: 1 })
    );
    firstRead(b, 'Event', () => new Event('x'));
    firstRead(
      b,
      'MessageEvent',
      () => new MessageEvent('message', { data: 1 })
    );
  },
};

// Reads of events made in bench(), 256 different ones, so that V8 can't
// hoist the read out of the loop. The MessageEvents are read once first, so
// that the TypeScript cell has adopted them.
const EVENTS = 256;

export const attributes = {
  bench(b) {
    const events = Array.from(
      { length: EVENTS },
      () => new Event('x', { cancelable: true })
    );
    const messages = Array.from(
      { length: EVENTS },
      () => new MessageEvent('message', { data: 1 })
    );
    for (const message of messages) b.blackBox(message.type);
    b.run(`event.type x${EVENTS}`, () => {
      let length = 0;
      for (const event of events) length += event.type.length;
      if (length !== EVENTS) throw new Error('type');
    });
    b.run(`messageEvent.type x${EVENTS}`, () => {
      let length = 0;
      for (const message of messages) length += message.type.length;
      if (length !== EVENTS * 'message'.length) throw new Error('type');
    });
    b.run(`event.preventDefault() x${EVENTS}`, () => {
      for (const event of events) event.preventDefault();
      if (!events[EVENTS - 1].defaultPrevented) throw new Error('canceled');
    });
  },
};
