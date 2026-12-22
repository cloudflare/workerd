// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Subclasses that use the language in unusual ways. The base constructor
// behaves as any other base class's, so each case does what it does with an
// ordinary class. Each check takes one class's entry from helpers.js and a
// `ctx` it accepts.

import { deepStrictEqual, ok, strictEqual } from 'node:assert';
import { caught } from 'helpers';

// What a derived constructor does around super(): calling it twice, never,
// or returning something else.
export function derivedConstructors(entry, ctx) {
  const C = entry.ctor;
  const env = { A: 1 };

  class SuperTwice extends C {
    constructor(c, e) {
      super(c, e);
      this.second = caught(() => super(c, e));
    }
  }
  const twice = new SuperTwice(ctx, env);
  ok(twice.second instanceof ReferenceError, String(twice.second));
  deepStrictEqual(Reflect.ownKeys(twice), ['ctx', 'env', 'second']);

  class NoSuper extends C {
    // eslint-disable-next-line constructor-super
    constructor() {}
  }
  ok(caught(() => new NoSuper(ctx, env)) instanceof ReferenceError);

  const other = { other: true };
  class ReturnsOther extends C {
    constructor(c, e) {
      super(c, e);
      return other;
    }
  }
  strictEqual(new ReturnsOther(ctx, env), other);

  class ReturnsBeforeSuper extends C {
    constructor() {
      return other;
    }
  }
  strictEqual(new ReturnsBeforeSuper(ctx, env), other);

  class ReturnsPrimitive extends C {
    constructor(c, e) {
      super(c, e);
      return 1;
    }
  }
  ok(caught(() => new ReturnsPrimitive(ctx, env)) instanceof TypeError);

  class Sub extends C {}
  ok(caught(() => Sub(ctx, env)) instanceof TypeError);
}

// A class field named `ctx` or `env` replaces what the base constructor set,
// since fields are defined once super() returns. Private fields, private
// methods' brand checks and static blocks work as with any base class.
export function classFeatures(entry, ctx) {
  const C = entry.ctor;
  const env = { A: 1 };
  class WithFields extends C {
    ctx = 'field';
    #secret = 1;
    static #count = 2;
    static seen;
    static {
      WithFields.seen = WithFields.#count;
    }
    get secret() {
      return this.#secret;
    }
    static hasSecret(object) {
      return #secret in object;
    }
  }
  const instance = new WithFields(ctx, env);
  strictEqual(instance.ctx, 'field');
  strictEqual(instance.env, env);
  strictEqual(instance.secret, 1);
  strictEqual(WithFields.seen, 2);
  deepStrictEqual(Reflect.ownKeys(instance), ['ctx', 'env']);
  ok(WithFields.hasSecret(instance));
  ok(!WithFields.hasSecret(new C(ctx, env)));
}

// super() calls whatever the subclass's [[Prototype]] is when it runs, so a
// prototype chain set up or redirected with Object.setPrototypeOf() decides
// which constructor runs, as it does for the runtime's recognition of an
// exported class (dispatch.js).
export function rewiredPrototypes(entry, ctx) {
  const C = entry.ctor;
  const env = { A: 1 };

  class ExtendsNull extends null {}
  Object.setPrototypeOf(ExtendsNull, C);
  const fromNull = new ExtendsNull(ctx, env);
  strictEqual(fromNull.ctx, ctx);
  ok(!(fromNull instanceof C));
  Object.setPrototypeOf(ExtendsNull.prototype, C.prototype);
  ok(new ExtendsNull(ctx, env) instanceof C);

  // A base class runs its own constructor however its chain is rewired.
  class Plain {
    constructor() {
      this.plain = true;
    }
  }
  Object.setPrototypeOf(Plain, C);
  Object.setPrototypeOf(Plain.prototype, C.prototype);
  const plain = new Plain(ctx, env);
  ok(plain instanceof C);
  deepStrictEqual(Reflect.ownKeys(plain), ['plain']);
  // Not constructed by the base class, so not marked, as an instance of C
  // made by Object.create() is not: it is copied as a plain object.
  deepStrictEqual(structuredClone(plain), { plain: true });
  deepStrictEqual(structuredClone(Object.create(C.prototype)), {});

  class Redirected extends C {}
  class Unrelated {}
  Object.setPrototypeOf(Redirected, Unrelated);
  deepStrictEqual(Reflect.ownKeys(new Redirected(ctx, env)), []);
}

// Symbol.hasInstance decides instanceof, on a subclass or on the base class,
// whose own property it can be.
export function hasInstanceOverrides(entry, ctx) {
  const C = entry.ctor;
  class Everything extends C {
    static [Symbol.hasInstance]() {
      return true;
    }
  }
  ok({} instanceof Everything);
  ok(new Everything(ctx, {}) instanceof C);
  Object.defineProperty(C, Symbol.hasInstance, {
    value: () => true,
    configurable: true,
  });
  try {
    ok({} instanceof C);
  } finally {
    Reflect.deleteProperty(C, Symbol.hasInstance);
  }
  ok(!({} instanceof C));
}
