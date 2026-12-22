// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Event and CustomEvent under a polluted environment. A user's dictionary
// is read with [[Get]], so inherited members count, but an omitted
// dictionary reads nothing; and construction never goes through patchable
// built-ins. The legacy cells run this module too, where each event gets
// its attributes as own properties.

import { deepStrictEqual, strictEqual } from 'node:assert';

// Defines the entries on Object.prototype; returns a function removing them.
// The descriptors are null-prototype: once `get` is polluted, an ordinary
// one would inherit it.
function pollute(entries) {
  for (const key of Object.keys(entries)) {
    Object.defineProperty(Object.prototype, key, {
      __proto__: null,
      value: entries[key],
      configurable: true,
      writable: true,
    });
  }
  return () => {
    for (const key of Object.keys(entries)) {
      Reflect.deleteProperty(Object.prototype, key);
    }
  };
}

function withPollutedInitMembers(fn) {
  const restore = pollute({
    bubbles: true,
    cancelable: true,
    composed: true,
    detail: 'polluted',
  });
  try {
    fn();
  } finally {
    restore();
  }
}

export const omittedInitReadsNothing = {
  test() {
    withPollutedInitMembers(() => {
      for (const event of [new Event('x'), new CustomEvent('x')]) {
        strictEqual(event.bubbles, false);
        strictEqual(event.cancelable, false);
        strictEqual(event.composed, false);
      }
      strictEqual(new CustomEvent('x').detail, undefined);
    });
  },
};

export const inheritedInitMembersAreRead = {
  test() {
    withPollutedInitMembers(() => {
      for (const event of [new Event('x', {}), new CustomEvent('x', {})]) {
        strictEqual(event.bubbles, true);
        strictEqual(event.cancelable, true);
        strictEqual(event.composed, true);
      }
      strictEqual(new CustomEvent('x', {}).detail, 'polluted');
    });
  },
};

// A property descriptor that inherited these would mix accessor and data
// fields, or change the attributes of what it defines.
export const descriptorPollutionChangesNothing = {
  test() {
    const reference = new Event('x', { cancelable: true });
    const restore = pollute({
      get: () => true,
      set: () => {},
      value: true,
      writable: true,
      enumerable: false,
      configurable: false,
    });
    let event;
    let custom;
    try {
      event = new Event('x', { cancelable: true });
      custom = new CustomEvent('y', { detail: 1 });
    } finally {
      restore();
    }
    strictEqual(event.isTrusted, false);
    strictEqual(event.cancelable, true);
    strictEqual(custom.detail, 1);
    for (const key of Reflect.ownKeys(event)) {
      deepStrictEqual(
        { ...Object.getOwnPropertyDescriptor(event, key) },
        { ...Object.getOwnPropertyDescriptor(reference, key) },
        String(key)
      );
    }
    deepStrictEqual(Reflect.ownKeys(event), Reflect.ownKeys(reference));
  },
};

export const patchedBuiltinsAreNotUsed = {
  test() {
    const saved = {
      defineProperty: Object.defineProperty,
      defineProperties: Object.defineProperties,
      reflectDefineProperty: Reflect.defineProperty,
      toString: String.prototype.toString,
    };
    const fail = () => {
      throw new Error('patched built-in');
    };
    Object.defineProperty = fail;
    Object.defineProperties = fail;
    Reflect.defineProperty = fail;
    String.prototype.toString = fail;
    let event;
    let custom;
    try {
      event = new Event('x', { cancelable: true });
      custom = new CustomEvent('y', { detail: 1 });
    } finally {
      Object.defineProperty = saved.defineProperty;
      Object.defineProperties = saved.defineProperties;
      Reflect.defineProperty = saved.reflectDefineProperty;
      String.prototype.toString = saved.toString;
    }
    strictEqual(event.isTrusted, false);
    strictEqual(event.cancelable, true);
    strictEqual(custom.detail, 1);
  },
};
