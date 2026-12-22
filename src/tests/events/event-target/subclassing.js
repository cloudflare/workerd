// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Subclassing EventTarget.

import { deepStrictEqual, ok, strictEqual } from 'node:assert';

export const subclassConstruction = {
  test() {
    class Target extends EventTarget {
      constructor() {
        super();
        this.extra = 1;
      }
    }
    const target = new Target();
    ok(target instanceof Target);
    ok(target instanceof EventTarget);
    deepStrictEqual(Object.keys(target), ['extra']);
    strictEqual(Object.prototype.toString.call(target), '[object EventTarget]');
    const seen = [];
    target.addEventListener('x', function (e) {
      seen.push(this, e.target, e.currentTarget);
    });
    target.dispatchEvent(new Event('x'));
    deepStrictEqual(seen, [target, target, target]);
  },
};

// A subclass can override the methods and call the base class's.
export const subclassOverridesMethods = {
  test() {
    const log = [];
    class Target extends EventTarget {
      addEventListener(type, listener, options) {
        log.push(`add ${type}`);
        super.addEventListener(type, listener, options);
      }
      dispatchEvent(event) {
        log.push(`dispatch ${event.type}`);
        return super.dispatchEvent(event);
      }
    }
    const target = new Target();
    target.addEventListener('x', () => log.push('listener'));
    strictEqual(target.dispatchEvent(new Event('x')), true);
    deepStrictEqual(log, ['add x', 'dispatch x', 'listener']);
  },
};

export const reflectConstructUsesNewTarget = {
  test() {
    function Derived() {}
    Derived.prototype = Object.create(EventTarget.prototype);
    const target = Reflect.construct(EventTarget, [], Derived);
    strictEqual(Object.getPrototypeOf(target), Derived.prototype);
    let calls = 0;
    target.addEventListener('x', () => calls++);
    target.dispatchEvent(new Event('x'));
    strictEqual(calls, 1);
  },
};
