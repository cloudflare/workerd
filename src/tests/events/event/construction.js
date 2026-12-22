// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Constructing Event and CustomEvent: argument conversion and a new
// event's attributes. CustomEvent's detail is custom-event.js's.
//
// Where JSG's conversions are not Web IDL's: a missing type is an error
// but an undefined one is "undefined", and the attributes the DOM standard
// gives a new event differ in that target, currentTarget and srcElement are
// undefined (currentTarget null under pedantic_wpt) and timeStamp is 0.
//
// Divergence (ledger in AGENTS.md):
// - #5: C++ takes the type as a kj::String, through UTF-8, where a lone
//   surrogate becomes three U+FFFD. TypeScript keeps it, as Web IDL's
//   DOMString does.

import {
  deepStrictEqual,
  notStrictEqual,
  strictEqual,
  throws,
} from 'node:assert';
import { pedanticWpt, usingTsImpl } from 'which-impl';

const kInitMembers = ['bubbles', 'cancelable', 'composed'];

function typeMissing(name) {
  return {
    name: 'TypeError',
    message: `Failed to construct '${name}': constructor parameter 1 is not of type 'string'.`,
  };
}

function initNotAnObject(name, dictionary) {
  return {
    name: 'TypeError',
    message: `Failed to construct '${name}': constructor parameter 2 is not of type '${dictionary}'.`,
  };
}

export const typeArgumentIsRequired = {
  test() {
    throws(() => new Event(), typeMissing('Event'));
    throws(() => new CustomEvent(), typeMissing('CustomEvent'));
  },
};

// #5. A well-formed string is the same either way.
export const typeWithALoneSurrogate = {
  test() {
    const expected = usingTsImpl ? 'a\uD800b' : 'a\uFFFD\uFFFD\uFFFDb';
    strictEqual(new Event('a\uD800b').type, expected);
    strictEqual(new CustomEvent('a\uD800b').type, expected);
    strictEqual(new Event('a\u{1F600}').type, 'a\u{1F600}');
  },
};

// ToString, so a Symbol throws and a throwing toString() propagates, but an
// explicit undefined is "undefined".
export const typeIsConvertedToString = {
  test() {
    strictEqual(new Event(undefined).type, 'undefined');
    strictEqual(new Event(null).type, 'null');
    strictEqual(new Event(1).type, '1');
    strictEqual(new Event('').type, '');
    strictEqual(new CustomEvent({ toString: () => 'y' }).type, 'y');
    for (const ctor of [Event, CustomEvent]) {
      throws(() => new ctor(Symbol('s')), {
        name: 'TypeError',
        message: 'Cannot convert a Symbol value to a string',
      });
    }
    const error = new Error('toString');
    const type = {
      toString() {
        throw error;
      },
    };
    throws(
      () => new Event(type),
      (e) => e === error
    );
  },
};

// Undefined and null are an empty dictionary, any object (a function or an
// array too) is read, and every other primitive is a TypeError.
export const initDictionaryConversion = {
  test() {
    const withBubbles = () => {};
    withBubbles.bubbles = true;
    for (const [ctor, dictionary] of [
      [Event, 'Init'],
      [CustomEvent, 'CustomEventInit'],
    ]) {
      for (const init of [undefined, null, {}, [], () => {}]) {
        strictEqual(new ctor('x', init).bubbles, false);
      }
      strictEqual(new ctor('x', withBubbles).bubbles, true);
      for (const init of [true, 1, 'bubbles', Symbol('s'), 1n]) {
        throws(
          () => new ctor('x', init),
          initNotAnObject(ctor.name, dictionary),
          String(init)
        );
      }
    }
  },
};

// The type is converted first; then each member is read once with [[Get]],
// in Web IDL order, the inherited EventInit members before detail.
export const initMembersReadOnceInOrder = {
  test() {
    for (const [ctor, expected] of [
      [Event, ['type', ...kInitMembers]],
      [CustomEvent, ['type', ...kInitMembers, 'detail']],
    ]) {
      const log = [];
      const init = new Proxy(
        {},
        {
          get(target, key) {
            log.push(key);
            return true;
          },
          has(target, key) {
            log.push(`has ${String(key)}`);
            return true;
          },
        }
      );
      const type = {
        toString() {
          log.push('type');
          return 't';
        },
      };
      new ctor(type, init);
      deepStrictEqual(log, expected, ctor.name);
    }
  },
};

export const initMembersAreConvertedToBoolean = {
  test() {
    const cases = [
      [undefined, false],
      [null, false],
      [0, false],
      ['', false],
      [NaN, false],
      [0n, false],
      [1, true],
      ['false', true],
      [{}, true],
      [Symbol('s'), true],
      [1n, true],
    ];
    for (const [value, expected] of cases) {
      const init = { bubbles: value, cancelable: value, composed: value };
      for (const event of [new Event('x', init), new CustomEvent('x', init)]) {
        for (const name of kInitMembers) {
          strictEqual(event[name], expected, `${name}: ${String(value)}`);
        }
      }
    }
  },
};

export const initMembersAreIndependent = {
  test() {
    for (const name of kInitMembers) {
      const event = new Event('x', { [name]: true });
      for (const other of kInitMembers) {
        strictEqual(event[other], other === name, `${name} sets ${other}`);
      }
    }
  },
};

// A getter's exception propagates, and the members after it are not read.
export const initMemberExceptionPropagates = {
  test() {
    const error = new Error('cancelable');
    const log = [];
    throws(
      () =>
        new Event('x', {
          get bubbles() {
            log.push('bubbles');
            return undefined;
          },
          get cancelable() {
            throw error;
          },
          get composed() {
            log.push('composed');
            return undefined;
          },
        }),
      (e) => e === error
    );
    deepStrictEqual(log, ['bubbles']);
  },
};

export const defaultAttributes = {
  test() {
    for (const event of [new Event('x'), new CustomEvent('x')]) {
      strictEqual(event.type, 'x');
      strictEqual(event.bubbles, false);
      strictEqual(event.cancelable, false);
      strictEqual(event.composed, false);
      strictEqual(event.isTrusted, false);
      strictEqual(event.defaultPrevented, false);
      strictEqual(event.returnValue, true);
      strictEqual(event.cancelBubble, false);
      strictEqual(event.eventPhase, Event.NONE);
      strictEqual(event.timeStamp, 0);
      deepStrictEqual(event.composedPath(), []);
      strictEqual(event.target, undefined);
      strictEqual(event.srcElement, undefined);
      strictEqual(event.currentTarget, pedanticWpt ? null : undefined);
    }
  },
};

// Any further argument is ignored.
export const extraArgumentsAreIgnored = {
  test() {
    let read = false;
    const extra = {
      get bubbles() {
        read = true;
        return true;
      },
    };
    strictEqual(new Event('x', {}, extra).bubbles, false);
    strictEqual(new CustomEvent('x', {}, extra).bubbles, false);
    strictEqual(read, false);
  },
};

export const composedPathIsFresh = {
  test() {
    const event = new Event('x');
    const path = event.composedPath();
    notStrictEqual(event.composedPath(), path);
    path.push(1);
    deepStrictEqual(event.composedPath(), []);
  },
};
