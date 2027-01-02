// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// dispatchEvent(): its argument and result, an event's attributes during
// and after dispatch, the canceled and stop flags, and the listener list
// changing during a dispatch. The on<type> property is on-property.js's.
//
// Where it is not what the DOM standard says:
// - The result is false once preventDefault() is called, even for an event
//   that is not cancelable, and a listener returning true cancels the
//   event as preventDefault() does.
// - The canceled flag is unset as dispatch starts, so an event canceled
//   before, or in an earlier dispatch, is not canceled.
// - The stop propagation flag is never consulted, at a target without a
//   parent, nor unset; the stop immediate propagation flag is never unset,
//   so an event stopped immediately never reaches a listener again.
// - currentTarget stays the target once dispatch ends (under pedantic_wpt
//   it is null outside dispatch), and target and srcElement stay too.
// - A listener removed and added again during a dispatch runs in it.

import { deepStrictEqual, strictEqual, throws } from 'node:assert';
import { notAnEvent } from 'helpers';
import { pedanticWpt } from 'which-impl';

export const argumentMustBeAnEvent = {
  test() {
    const target = new EventTarget();
    for (const value of [
      undefined,
      null,
      {},
      1,
      'x',
      Object.create(Event.prototype),
    ]) {
      throws(() => target.dispatchEvent(value), notAnEvent, String(value));
    }
    throws(() => target.dispatchEvent(), notAnEvent);
  },
};

export const dispatchResult = {
  test() {
    const target = new EventTarget();
    strictEqual(target.dispatchEvent(new Event('x')), true);
    target.addEventListener('x', (e) => e.preventDefault());
    const cancelable = new Event('x', { cancelable: true });
    strictEqual(target.dispatchEvent(cancelable), false);
    strictEqual(cancelable.defaultPrevented, true);
    // Not cancelable: false, though defaultPrevented stays false.
    const plain = new Event('x');
    strictEqual(target.dispatchEvent(plain), false);
    strictEqual(plain.defaultPrevented, false);
    strictEqual(plain.returnValue, true);
  },
};

// Any other result is ignored, apart from a warning on the console (not
// pinned).
export const listenerReturningTrue = {
  test() {
    const target = new EventTarget();
    target.addEventListener('x', () => true);
    const cancelable = new Event('x', { cancelable: true });
    strictEqual(target.dispatchEvent(cancelable), false);
    strictEqual(cancelable.defaultPrevented, true);
    const plain = new Event('x');
    strictEqual(target.dispatchEvent(plain), false);
    strictEqual(plain.defaultPrevented, false);

    const other = new EventTarget();
    for (const result of [false, 1, 'true', {}, null, Promise.resolve(true)]) {
      other.addEventListener('x', () => result);
    }
    strictEqual(
      other.dispatchEvent(new Event('x', { cancelable: true })),
      true
    );
  },
};

export const attributesDuringDispatch = {
  test() {
    const target = new EventTarget();
    const event = new Event('x');
    let seen;
    target.addEventListener('x', (e) => {
      seen = {
        eventPhase: e.eventPhase,
        target: e.target,
        currentTarget: e.currentTarget,
        srcElement: e.srcElement,
        composedPath: e.composedPath(),
        isTrusted: e.isTrusted,
      };
    });
    target.dispatchEvent(event);
    deepStrictEqual(seen, {
      eventPhase: Event.AT_TARGET,
      target,
      currentTarget: target,
      srcElement: target,
      composedPath: [target],
      isTrusted: false,
    });
  },
};

export const attributesAfterDispatch = {
  test() {
    const target = new EventTarget();
    for (const listening of [false, true]) {
      if (listening) target.addEventListener('x', () => {});
      const event = new Event('x');
      target.dispatchEvent(event);
      strictEqual(event.eventPhase, Event.NONE);
      strictEqual(event.target, target);
      strictEqual(event.srcElement, target);
      strictEqual(event.currentTarget, pedanticWpt ? null : target);
      deepStrictEqual(event.composedPath(), []);
      strictEqual(event.isTrusted, false);
    }
  },
};

// Dispatched at another target, the event takes that one as its target.
export const eventCanBeDispatchedAgain = {
  test() {
    const first = new EventTarget();
    const second = new EventTarget();
    const event = new Event('x');
    const seen = [];
    first.addEventListener('x', (e) => seen.push(e.target));
    second.addEventListener('x', (e) => seen.push(e.target));
    first.dispatchEvent(event);
    second.dispatchEvent(event);
    first.dispatchEvent(event);
    deepStrictEqual(seen, [first, second, first]);
    strictEqual(event.target, first);
  },
};

export const eventBeingDispatchedCannotBeDispatched = {
  test() {
    const target = new EventTarget();
    const other = new EventTarget();
    const event = new Event('x');
    const errors = [];
    target.addEventListener('x', () => {
      for (const at of [target, other]) {
        try {
          at.dispatchEvent(event);
        } catch (error) {
          errors.push(error);
        }
      }
    });
    target.dispatchEvent(event);
    strictEqual(errors.length, 2);
    for (const error of errors) {
      strictEqual(error instanceof DOMException, true);
      strictEqual(error.name, 'InvalidStateError');
      strictEqual(error.code, 11);
      strictEqual(error.message, 'The event is already being dispatched.');
    }
    // It can be dispatched once that dispatch ends.
    strictEqual(other.dispatchEvent(event), true);
  },
};

// A listener can dispatch another event, at the same target or another.
export const nestedDispatch = {
  test() {
    const target = new EventTarget();
    const log = [];
    target.addEventListener('outer', (e) => {
      log.push(['outer', e.eventPhase]);
      target.dispatchEvent(new Event('inner'));
      log.push(['outer', e.eventPhase, e.currentTarget === target]);
    });
    target.addEventListener('inner', (e) => log.push(['inner', e.eventPhase]));
    target.dispatchEvent(new Event('outer'));
    deepStrictEqual(log, [
      ['outer', Event.AT_TARGET],
      ['inner', Event.AT_TARGET],
      ['outer', Event.AT_TARGET, true],
    ]);
  },
};

export const canceledFlagIsUnsetAsDispatchStarts = {
  test() {
    const target = new EventTarget();
    const event = new Event('x', { cancelable: true });
    event.preventDefault();
    strictEqual(event.defaultPrevented, true);
    let inside;
    target.addEventListener('x', (e) => {
      inside = e.defaultPrevented;
    });
    strictEqual(target.dispatchEvent(event), true);
    strictEqual(inside, false);
    strictEqual(event.defaultPrevented, false);
  },
};

export const stopImmediatePropagation = {
  test() {
    const target = new EventTarget();
    const log = [];
    target.addEventListener('x', () => log.push('capture'), true);
    target.addEventListener('x', (e) => {
      log.push('first');
      e.stopImmediatePropagation();
    });
    target.addEventListener('x', () => log.push('second'));
    const event = new Event('x');
    strictEqual(target.dispatchEvent(event), true);
    deepStrictEqual(log, ['capture', 'first']);
    // The flag is never unset.
    strictEqual(target.dispatchEvent(event), true);
    deepStrictEqual(log, ['capture', 'first']);
    const before = new Event('x');
    before.stopImmediatePropagation();
    strictEqual(target.dispatchEvent(before), true);
    deepStrictEqual(log, ['capture', 'first']);
  },
};

export const stopPropagationStopsNothing = {
  test() {
    const target = new EventTarget();
    const log = [];
    target.addEventListener(
      'x',
      (e) => {
        log.push('capture');
        e.stopPropagation();
      },
      true
    );
    target.addEventListener('x', () => log.push('bubble'));
    const event = new Event('x');
    target.dispatchEvent(event);
    strictEqual(event.cancelBubble, true);
    target.dispatchEvent(event);
    const before = new Event('x');
    before.cancelBubble = true;
    target.dispatchEvent(before);
    deepStrictEqual(log, [
      'capture',
      'bubble',
      'capture',
      'bubble',
      'capture',
      'bubble',
    ]);
  },
};

// A listener added during a dispatch waits for the next one.
export const listenerAddedDuringDispatch = {
  test() {
    const target = new EventTarget();
    const log = [];
    target.addEventListener('x', () => {
      log.push('first');
      target.addEventListener('x', () => log.push('added'));
      target.addEventListener('x', () => log.push('added capture'), true);
    });
    target.dispatchEvent(new Event('x'));
    deepStrictEqual(log, ['first']);
  },
};

// Both passes' listeners are gathered as dispatch starts, so one a capture
// listener adds waits too.
export const listenerAddedDuringCaptureWaits = {
  test() {
    const target = new EventTarget();
    const log = [];
    target.addEventListener(
      'x',
      () => {
        log.push('capture');
        target.addEventListener('x', () => log.push('added'));
      },
      true
    );
    target.dispatchEvent(new Event('x'));
    deepStrictEqual(log, ['capture']);
  },
};

export const listenerRemovedDuringDispatch = {
  test() {
    const target = new EventTarget();
    const log = [];
    const second = () => log.push('second');
    target.addEventListener('x', () => {
      log.push('first');
      target.removeEventListener('x', second);
    });
    target.addEventListener('x', second);
    target.dispatchEvent(new Event('x'));
    deepStrictEqual(log, ['first']);
  },
};

export const listenerRemovedAndAddedDuringDispatchRuns = {
  test() {
    const target = new EventTarget();
    const log = [];
    const second = () => log.push('second');
    target.addEventListener('x', () => {
      log.push('first');
      target.removeEventListener('x', second);
      target.addEventListener('x', second);
    });
    target.addEventListener('x', second);
    target.dispatchEvent(new Event('x'));
    deepStrictEqual(log, ['first', 'second']);
  },
};

// Twenty listeners, which the TypeScript EventTarget indexes, behave as a
// few do: registration order, capture listeners first, duplicates ignored
// and removal by (listener, capture).
export const longListKeepsItsOrder = {
  test() {
    const target = new EventTarget();
    const log = [];
    const listeners = [];
    for (let i = 0; i < 20; i++) listeners.push(() => log.push(i));
    for (let pass = 0; pass < 2; pass++) {
      for (let i = 0; i < 20; i++) {
        target.addEventListener('x', listeners[i], i % 4 === 0);
      }
    }
    target.addEventListener('x', listeners[1], true);
    target.removeEventListener('x', listeners[4]);
    target.removeEventListener('x', listeners[8], true);
    target.removeEventListener('x', listeners[5]);
    target.dispatchEvent(new Event('x'));
    deepStrictEqual(
      log,
      [0, 4, 12, 16, 1, 1, 2, 3, 6, 7, 9, 10, 11, 13, 14, 15, 17, 18, 19]
    );
  },
};

// The same changes during a dispatch of a long list as of a short one. A
// listener removed and added again runs where it was gathered, with the
// handleEvent read as it was first added; a once listener runs once; one
// whose signal aborts no longer runs.
export const longListChangesDuringDispatch = {
  test() {
    const target = new EventTarget();
    const controller = new AbortController();
    const log = [];
    const listeners = [];
    for (let i = 0; i < 20; i++) listeners.push(() => log.push(i));
    const object = { handleEvent: () => log.push('original') };
    target.addEventListener('x', () => {
      log.push('first');
      target.removeEventListener('x', listeners[3]);
      target.removeEventListener('x', listeners[5]);
      target.addEventListener('x', listeners[5]);
      target.removeEventListener('x', object);
      object.handleEvent = () => log.push('replacement');
      target.addEventListener('x', object);
      controller.abort();
    });
    for (let i = 0; i < 20; i++) {
      const signal = i === 9 ? controller.signal : undefined;
      target.addEventListener('x', listeners[i], { once: i === 7, signal });
    }
    target.addEventListener('x', object);
    target.dispatchEvent(new Event('x'));
    deepStrictEqual(log, [
      'first',
      ...[0, 1, 2, 4, 5, 6, 7, 8, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19],
      'original',
    ]);
    log.length = 0;
    target.dispatchEvent(new Event('x'));
    deepStrictEqual(log, [
      'first',
      ...[0, 1, 2, 4, 6, 8, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 5],
      'replacement',
    ]);
  },
};

// A type is any string, matched exactly.
export const typesMatchExactly = {
  test() {
    const target = new EventTarget();
    const log = [];
    for (const type of ['x', 'X', '', ' x', 'constructor', '__proto__']) {
      target.addEventListener(type, () => log.push(type));
    }
    for (const type of [
      '',
      'X',
      '__proto__',
      'constructor',
      'x ',
      'hasOwnProperty',
    ]) {
      target.dispatchEvent(new Event(type));
    }
    deepStrictEqual(log, ['', 'X', '__proto__', 'constructor']);
  },
};

export const subclassedEventsDispatch = {
  test() {
    class MyEvent extends Event {}
    const target = new EventTarget();
    const seen = [];
    target.addEventListener('x', (e) => seen.push(e));
    const event = new MyEvent('x');
    const custom = new CustomEvent('x', { detail: 1 });
    target.dispatchEvent(event);
    target.dispatchEvent(custom);
    deepStrictEqual(seen, [event, custom]);
  },
};
