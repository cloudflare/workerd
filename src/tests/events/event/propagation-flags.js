// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// The stop propagation flags outside dispatch, through stopPropagation(),
// stopImmediatePropagation() and cancelBubble. How dispatch consults them
// is event-target/dispatch.js's.
//
// Where they are not what the DOM standard says: setting cancelBubble to
// false clears the stop propagation flag, its setter takes a missing
// argument as false, and stopImmediatePropagation() leaves cancelBubble
// false.

import { strictEqual } from 'node:assert';
import { specCompliantPropertyAttributes } from 'which-impl';

export const stopPropagationSetsCancelBubble = {
  test() {
    const event = new Event('x');
    strictEqual(event.cancelBubble, false);
    event.stopPropagation();
    strictEqual(event.cancelBubble, true);
    event.stopPropagation();
    strictEqual(event.cancelBubble, true);
  },
};

// ToBoolean.
export const cancelBubbleSetter = {
  test() {
    const cases = [
      [true, true],
      ['yes', true],
      [1, true],
      [{}, true],
      [false, false],
      [0, false],
      ['', false],
      [null, false],
      [undefined, false],
    ];
    for (const [value, expected] of cases) {
      const event = new Event('x');
      event.cancelBubble = value;
      strictEqual(event.cancelBubble, expected, String(value));
    }
  },
};

export const cancelBubbleFalseClearsTheFlag = {
  test() {
    const stopped = new Event('x');
    stopped.stopPropagation();
    stopped.cancelBubble = false;
    strictEqual(stopped.cancelBubble, false);

    const set = new Event('x');
    set.cancelBubble = true;
    set.cancelBubble = false;
    strictEqual(set.cancelBubble, false);
  },
};

export const stopImmediatePropagationLeavesCancelBubble = {
  test() {
    const event = new Event('x');
    event.stopImmediatePropagation();
    strictEqual(event.cancelBubble, false);
  },
};

// Only a direct call can omit a setter's argument, which is then
// undefined, whatever the setter's length.
export const setterWithoutAnArgument = {
  test() {
    const { set } = Object.getOwnPropertyDescriptor(
      Event.prototype,
      'cancelBubble'
    );
    strictEqual(set.length, specCompliantPropertyAttributes ? 1 : 0);
    const event = new Event('x');
    event.stopPropagation();
    set.call(event);
    strictEqual(event.cancelBubble, false);
  },
};
