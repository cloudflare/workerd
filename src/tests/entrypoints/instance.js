// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// What a constructed instance is. Each check takes one class's entry from
// helpers.js and a `ctx` it accepts.

import { deepStrictEqual, ok, strictEqual } from 'node:assert';
import { hasToStringTag, usingTsImpl } from 'which-impl';
import { attributesOf, caught, framesOf, isBootstrapFrame } from 'helpers';

// `ctx` and `env` are the instance's own writable, enumerable, configurable
// data properties, in that order, and its only own properties.
export function ownProperties(entry, ctx) {
  const env = { A: 1 };
  const instance = new entry.ctor(ctx, env);
  strictEqual(Object.getPrototypeOf(instance), entry.ctor.prototype);
  deepStrictEqual(Reflect.ownKeys(instance), ['ctx', 'env']);
  strictEqual(instance.ctx, ctx);
  strictEqual(instance.env, env);
  strictEqual(attributesOf(instance, 'ctx'), 'datawec');
  strictEqual(attributesOf(instance, 'env'), 'datawec');
  strictEqual(JSON.stringify(Object.keys(instance)), '["ctx","env"]');
  strictEqual(
    Object.prototype.toString.call(instance),
    `[object ${hasToStringTag ? entry.cppName : 'Object'}]`
  );
}

// They are set as by assignment, so a subclass's accessors run, and an
// accessor without a setter leaves them unset without throwing.
export function setAsByAssignment(entry, ctx) {
  const env = { A: 1 };
  class WithSetters extends entry.ctor {
    set ctx(value) {
      this.seenCtx = value;
    }
    set env(value) {
      this.seenEnv = value;
    }
  }
  const withSetters = new WithSetters(ctx, env);
  strictEqual(withSetters.seenCtx, ctx);
  strictEqual(withSetters.seenEnv, env);
  deepStrictEqual(Reflect.ownKeys(withSetters), ['seenCtx', 'seenEnv']);

  class WithGetters extends entry.ctor {
    get ctx() {
      return 'getter';
    }
  }
  const withGetters = new WithGetters(ctx, env);
  strictEqual(withGetters.ctx, 'getter');
  deepStrictEqual(Reflect.ownKeys(withGetters), ['env']);
}

// What a subclass's setter throws reaches the code that constructs the
// subclass. Ledger row 3: the TypeScript implementation's stack has the
// bootstrap's frames between the setter's and the subclass constructor's.
export function setterThrows(entry, ctx) {
  class ThrowsOnCtx extends entry.ctor {
    set ctx(value) {
      throw new Error('ctx');
    }
  }
  class ThrowsOnEnv extends entry.ctor {
    set env(value) {
      throw new Error('env');
    }
  }
  for (const [Sub, message] of [
    [ThrowsOnCtx, 'ctx'],
    [ThrowsOnEnv, 'env'],
  ]) {
    const error = caught(() => new Sub(ctx, {}));
    ok(error instanceof Error, String(error));
    strictEqual(error.message, message);
    const frames = framesOf(error);
    ok(frames[0].includes(`set ${message}`), error.stack);
    ok(
      frames.some((frame) => frame.includes(`new ${Sub.name}`)),
      error.stack
    );
    strictEqual(frames.some(isBootstrapFrame), usingTsImpl, error.stack);
  }
}

// Reflect.construct() makes the instance from the new target's prototype, or
// Object.prototype where that is not an object.
export function newTarget(entry, ctx) {
  function Target() {}
  const instance = Reflect.construct(entry.ctor, [ctx, {}], Target);
  strictEqual(Object.getPrototypeOf(instance), Target.prototype);
  deepStrictEqual(Reflect.ownKeys(instance), ['ctx', 'env']);
  Target.prototype = null;
  strictEqual(
    Object.getPrototypeOf(Reflect.construct(entry.ctor, [ctx, {}], Target)),
    Object.prototype
  );
}

// An instance is not serializable, by structuredClone() or otherwise.
export function notSerializable(entry, ctx) {
  const instance = new entry.ctor(ctx, {});
  const error = caught(() => structuredClone(instance));
  ok(error instanceof DOMException, String(error));
  strictEqual(error.name, 'DataCloneError');
  strictEqual(
    error.message,
    `Could not serialize object of type "${entry.name}". This type does not ` +
      'support serialization.'
  );

  // Ledger row 2: an instance whose prototype is Object.prototype, here from
  // a new target without an object `prototype`, is copied as a plain object
  // by the TypeScript implementation. Only WorkerEntrypoint takes a `ctx`
  // that can be copied.
  if (entry.ctxType !== 'Object') return;
  function Target() {}
  Target.prototype = null;
  const plain = Reflect.construct(entry.ctor, [{}, { A: 1 }], Target);
  if (usingTsImpl) {
    deepStrictEqual(structuredClone(plain), { ctx: {}, env: { A: 1 } });
  } else {
    strictEqual(caught(() => structuredClone(plain))?.name, 'DataCloneError');
  }
}

// instanceof says what the prototype chain says.
export function instanceOf(entry, ctx) {
  ok(new entry.ctor(ctx, {}) instanceof entry.ctor);
  ok(!({} instanceof entry.ctor));
  ok(Object.create(entry.ctor.prototype) instanceof entry.ctor);
}
