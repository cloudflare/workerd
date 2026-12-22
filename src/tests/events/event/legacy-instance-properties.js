// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Without workers_api_getters_setters_on_prototype, Event's attributes are
// own properties of each event, in the reverse of the order JSG registers
// them, and none is on the prototype, so a subclass cannot override one.
// (CustomEvent's detail is a prototype accessor either way.) srcElement
// reads the current target, not the target: outside dispatch it is null
// where target is undefined. The event-target suite's legacy cells have it
// during and after a dispatch.
//
// Divergence (ledger in AGENTS.md):
// - #2: C++'s are native data properties, which run the getter on every
//   read, and cancelBubble's (and under pedantic_wpt returnValue's) setter
//   on assignment. TypeScript's are data properties for the attributes
//   whose value never changes, and accessors for the others.

import { deepStrictEqual, strictEqual } from 'node:assert';
import { attributes, kAttributes } from 'helpers';
import { usingTsImpl, pedanticWpt } from 'which-impl';

// The attributes whose value never changes.
const kFixed = [
  'type',
  'composed',
  'bubbles',
  'cancelable',
  'timeStamp',
  'isTrusted',
];

function hasSetter(name) {
  return name === 'cancelBubble' || (name === 'returnValue' && pedanticWpt);
}

// #2.
export const legacyAttributesAreOwnProperties = {
  test() {
    for (const event of [new Event('x'), new CustomEvent('x')]) {
      deepStrictEqual(Reflect.ownKeys(event), [...kAttributes].reverse());
      for (const name of kAttributes) {
        strictEqual(Object.hasOwn(Event.prototype, name), false, name);
        const descriptor = Object.getOwnPropertyDescriptor(event, name);
        if (usingTsImpl && !kFixed.includes(name)) {
          strictEqual(attributes(descriptor), 'accessorec', name);
          strictEqual(descriptor.get.call(event), event[name], name);
          strictEqual(
            typeof descriptor.set,
            hasSetter(name) ? 'function' : 'undefined',
            name
          );
        } else {
          strictEqual(
            attributes(descriptor),
            hasSetter(name) ? 'datawec' : 'dataec',
            name
          );
          strictEqual(descriptor.value, event[name], name);
        }
      }
    }
    const detail = Object.getOwnPropertyDescriptor(
      CustomEvent.prototype,
      'detail'
    );
    strictEqual(attributes(detail), 'accessorec');
  },
};

export const legacyAttributesFollowTheEventsState = {
  test() {
    const event = new Event('x', { cancelable: true });
    strictEqual(event.defaultPrevented, false);
    event.preventDefault();
    strictEqual(event.defaultPrevented, true);
    strictEqual(event.returnValue, false);
    event.stopPropagation();
    strictEqual(event.cancelBubble, true);
  },
};

// The setter converts the value; the property keeps no value of its own.
export const legacyAssignmentRunsTheSetter = {
  test() {
    const event = new Event('x', { cancelable: true });
    event.cancelBubble = 'yes';
    strictEqual(event.cancelBubble, true);
    event.cancelBubble = 0;
    strictEqual(event.cancelBubble, false);
    if (pedanticWpt) {
      event.returnValue = 0;
      strictEqual(event.defaultPrevented, true);
      strictEqual(event.returnValue, false);
    }
  },
};

// The instance's own property shadows the subclass's accessor.
export const legacySubclassCannotOverrideAnAttribute = {
  test() {
    class MyEvent extends Event {
      get type() {
        return 'overridden';
      }
    }
    strictEqual(new MyEvent('x').type, 'x');
  },
};

export const legacyTargetsBeforeDispatch = {
  test() {
    const event = new Event('x');
    strictEqual(event.target, undefined);
    strictEqual(event.currentTarget, pedanticWpt ? null : undefined);
    strictEqual(event.srcElement, null);
  },
};
