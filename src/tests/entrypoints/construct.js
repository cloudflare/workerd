// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// What each constructor accepts and the errors it throws, which are JSG's,
// naming DurableObject by its C++ name, DurableObjectBase. Each check takes
// one class's entry from helpers.js and a `ctx` it accepts.

import { deepStrictEqual, ok, strictEqual } from 'node:assert';
import { WorkerEntrypoint } from 'cloudflare:workers';
import { specCompliantPropertyAttributes } from 'which-impl';
import {
  caught,
  framesOf,
  isBootstrapFrame,
  kClasses,
  notConstructedMessage,
  throwsTypeError,
  wrongTypeMessage,
} from 'helpers';

// Called without `new`, it throws before it looks at its arguments.
export function notConstructed(entry, ctx) {
  throwsTypeError(() => entry.ctor(ctx, {}), notConstructedMessage(entry));
  throwsTypeError(() => entry.ctor(), notConstructedMessage(entry));
  throwsTypeError(
    () => Reflect.apply(entry.ctor, {}, [ctx, {}]),
    notConstructedMessage(entry)
  );
}

// `ctx` is checked first, then `env`, which must be an object or a function.
export function argumentTypes(entry, ctx) {
  const C = entry.ctor;
  const ctxMessage = wrongTypeMessage(entry, 1, entry.ctxType);
  const envMessage = wrongTypeMessage(entry, 2, 'Object');
  throwsTypeError(() => new C(), ctxMessage);
  throwsTypeError(() => new C(undefined, {}), ctxMessage);
  throwsTypeError(() => new C(null, {}), ctxMessage);
  throwsTypeError(() => new C(1, undefined), ctxMessage);
  throwsTypeError(() => new C(ctx), envMessage);
  throwsTypeError(() => new C(ctx, null), envMessage);
  throwsTypeError(() => new C(ctx, 1), envMessage);
  throwsTypeError(() => new C(ctx, 'env'), envMessage);
  ok(new C(ctx, () => {}));
  // Arguments past the second are ignored.
  ok(new C(ctx, {}, 3, 4));
}

// WorkerEntrypoint takes any object as `ctx`; DurableObject only a
// DurableObjectState and WorkflowEntrypoint only an ExecutionContext, either
// of which an ordinary object is not.
export function ctxTypes(entry, ctx) {
  const C = entry.ctor;
  if (entry.ctxType === 'Object') {
    ok(new C({}, {}));
    ok(new C(() => {}, {}));
  } else {
    const message = wrongTypeMessage(entry, 1, entry.ctxType);
    throwsTypeError(() => new C({}, {}), message);
    throwsTypeError(() => new C({ __proto__: null }, {}), message);
    ok(new C(ctx, {}));
    // An object inheriting from `ctx` is accepted: the unwrap finds the
    // instance in the prototype chain, of the C++ ExecutionContext and of the
    // Rust one alike, as instrumentation libraries rely on.
    ok(new C(Object.create(ctx), {}));
  }
}

// The stack of each error starts at the code that called the constructor,
// with no frame of the bootstrap's.
export function errorStacksStartAtTheCaller(entry) {
  const C = entry.ctor;
  function callsWithoutNew() {
    return C();
  }
  function constructsWithNothing() {
    return new C();
  }
  // An explicit constructor, since V8 leaves a default derived constructor
  // out of the stack, and the first frame must be Sub's.
  class Sub extends C {
    // eslint-disable-next-line @typescript-eslint/no-useless-constructor
    constructor() {
      super();
    }
  }
  function constructsSubclass() {
    return new Sub();
  }
  for (const [fn, name] of [
    [callsWithoutNew, 'callsWithoutNew'],
    [constructsWithNothing, 'constructsWithNothing'],
    [constructsSubclass, 'Sub'],
  ]) {
    let error;
    try {
      fn();
    } catch (e) {
      error = e;
    }
    const frames = framesOf(error);
    ok(!frames.some(isBootstrapFrame), error.stack);
    ok(frames[0].includes(name), error.stack);
  }
}

// A subclass's constructor passes the arguments on, and its errors are the
// base class's.
export function subclassConstruction(entry, ctx) {
  class Sub extends entry.ctor {
    constructor(a, b) {
      super(a, b);
      this.extra = 1;
    }
  }
  const instance = new Sub(ctx, { A: 1 });
  ok(instance instanceof Sub);
  ok(instance instanceof entry.ctor);
  strictEqual(instance.extra, 1);
  throwsTypeError(() => new Sub(), wrongTypeMessage(entry, 1, entry.ctxType));
}

// The instance is made from new.target's `prototype`, read once, as for any
// constructor, before the arguments are checked: so what reading it throws
// wins over a bad argument. A Proxy new.target's `get` trap sees only that
// read, and a `prototype` that is a Proxy sees only the two assignments.
export function newTargets(entry, ctx) {
  const C = entry.ctor;
  const env = { A: 1 };
  function Target() {}
  const reads = [];
  const proxyTarget = new Proxy(Target, {
    get(target, key, receiver) {
      reads.push(String(key));
      return Reflect.get(target, key, receiver);
    },
  });
  strictEqual(
    Object.getPrototypeOf(Reflect.construct(C, [ctx, env], proxyTarget)),
    Target.prototype
  );
  deepStrictEqual(reads, ['prototype']);

  // A bound function has no `prototype`, so Object.prototype is used.
  strictEqual(
    Object.getPrototypeOf(Reflect.construct(C, [ctx, env], Target.bind(null))),
    Object.prototype
  );

  const throwing = new Proxy(Target, {
    get(target, key, receiver) {
      if (key === 'prototype') throw new RangeError('prototype');
      return Reflect.get(target, key, receiver);
    },
  });
  for (const args of [[ctx, env], []]) {
    const error = caught(() => Reflect.construct(C, args, throwing));
    ok(error instanceof RangeError, String(error));
    strictEqual(error.message, 'prototype');
  }

  const { proxy: revoked, revoke } = Proxy.revocable(Target, {});
  revoke();
  ok(
    caught(() => Reflect.construct(C, [ctx, env], revoked)) instanceof TypeError
  );
  ok(
    caught(() => Reflect.construct(C, [ctx, env], () => {})) instanceof
      TypeError
  );

  // Another base class as new.target makes an instance of that one.
  for (const other of kClasses) {
    if (other === entry) continue;
    const instance = Reflect.construct(C, [ctx, env], other.ctor);
    ok(instance instanceof other.ctor);
    ok(!(instance instanceof C));
    deepStrictEqual(Reflect.ownKeys(instance), ['ctx', 'env']);
  }

  const traps = [];
  function WithProxyPrototype() {}
  WithProxyPrototype.prototype = new Proxy(
    {},
    Object.fromEntries(
      ['get', 'set', 'has', 'getOwnPropertyDescriptor', 'defineProperty'].map(
        (trap) => [
          trap,
          (...args) => {
            traps.push(`${trap} ${String(args[1])}`);
            return Reflect[trap](...args);
          },
        ]
      )
    )
  );
  const instance = Reflect.construct(C, [ctx, env], WithProxyPrototype);
  deepStrictEqual(traps, ['set ctx', 'set env']);
  deepStrictEqual(Reflect.ownKeys(instance), ['ctx', 'env']);
}

// Wrapping the constructor in a Proxy or binding it changes nothing it
// checks; a bound constructor has no `prototype` to extend.
export function wrappedConstructors(entry, ctx) {
  const C = entry.ctor;
  const env = { A: 1 };
  const proxied = new Proxy(C, {});
  strictEqual(Object.getPrototypeOf(new proxied(ctx, env)), C.prototype);
  throwsTypeError(() => proxied(ctx, env), notConstructedMessage(entry));
  class ExtendsProxy extends proxied {}
  ok(new ExtendsProxy(ctx, env) instanceof C);

  const bound = C.bind(null, ctx);
  strictEqual(bound.name, `bound ${entry.name}`);
  strictEqual(bound.length, specCompliantPropertyAttributes ? 1 : 0);
  const instance = new bound(env);
  strictEqual(Object.getPrototypeOf(instance), C.prototype);
  strictEqual(instance.ctx, ctx);
  throwsTypeError(() => bound(env), notConstructedMessage(entry));
  ok(
    caught(() => {
      class ExtendsBound extends C.bind(null) {}
      return ExtendsBound;
    }) instanceof TypeError
  );
}

// Values that are objects only in some sense. WorkerEntrypoint takes any
// object as `ctx` without looking at it, so even a revoked Proxy or one whose
// every trap throws. The others take only an object whose prototype chain
// reaches their `ctx`, which no Proxy's does, even a Proxy of `ctx` itself.
// `env` is never looked at either.
export function unusualArguments(entry, ctx) {
  const C = entry.ctor;
  const env = { A: 1 };
  const { proxy: revoked, revoke } = Proxy.revocable({}, {});
  revoke();
  const throwsOnEveryTrap = new Proxy(
    {},
    {
      get() {
        throw new Error('get');
      },
      getPrototypeOf() {
        throw new Error('getPrototypeOf');
      },
      has() {
        throw new Error('has');
      },
      set() {
        throw new Error('set');
      },
    }
  );
  function OverCtx() {}
  OverCtx.prototype = ctx;
  const inheritsCtx = [
    Object.freeze(Object.create(ctx)),
    Object.create(Object.create(Object.create(ctx))),
    Object.setPrototypeOf([], ctx),
    Object.setPrototypeOf(() => {}, ctx),
    new OverCtx(),
  ];
  const otherObjects = [
    new Proxy(ctx, {}),
    new Proxy(Object.create(ctx), {}),
    new Proxy({}, { getPrototypeOf: () => ctx }),
    revoked,
    throwsOnEveryTrap,
    Object(1),
    C,
    C.prototype,
    new WorkerEntrypoint({}, {}),
  ];
  const ctxMessage = wrongTypeMessage(entry, 1, entry.ctxType);
  for (const value of inheritsCtx) {
    strictEqual(new C(value, env).ctx, value);
  }
  for (const value of otherObjects) {
    if (entry.ctxType === 'Object') {
      strictEqual(new C(value, env).ctx, value);
    } else {
      throwsTypeError(() => new C(value, env), ctxMessage);
    }
  }
  for (const value of [Symbol('ctx'), 1n, 'ctx', true]) {
    throwsTypeError(() => new C(value, env), ctxMessage);
  }

  for (const value of [revoked, throwsOnEveryTrap, Object(1), class {}, []]) {
    strictEqual(new C(ctx, value).env, value);
  }
  const envMessage = wrongTypeMessage(entry, 2, 'Object');
  for (const value of [Symbol('env'), 1n, true]) {
    throwsTypeError(() => new C(ctx, value), envMessage);
  }
  // A hole is undefined.
  // eslint-disable-next-line no-sparse-arrays
  throwsTypeError(() => new C(...[ctx, , env]), envMessage);
}
