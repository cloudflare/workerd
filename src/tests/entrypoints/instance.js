// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// What a constructed instance is. Each check takes one class's entry from
// helpers.js and a `ctx` it accepts.

import { deepStrictEqual, ok, strictEqual } from 'node:assert';
import { hasToStringTag, immutablePrototypes, usingTsImpl } from 'which-impl';
import {
  attributesOf,
  caught,
  cloneErrorMessage,
  framesOf,
  isBootstrapFrame,
  kClasses,
  throwsCloneError,
  throwsTypeError,
  wrongTypeMessage,
} from 'helpers';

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
  throwsCloneError(new entry.ctor(ctx, {}), entry.name);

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

// Being set as by assignment, `ctx` and `env` meet whatever the prototype
// chain holds: a read-only `ctx` leaves the property unset without throwing,
// and a setter or method added to the base class's prototype applies.
export function inheritedProperties(entry, ctx) {
  const C = entry.ctor;
  const env = { A: 1 };
  class ReadOnlyCtx extends C {}
  Object.defineProperty(ReadOnlyCtx.prototype, 'ctx', { value: 'inherited' });
  const readOnly = new ReadOnlyCtx(ctx, env);
  strictEqual(readOnly.ctx, 'inherited');
  deepStrictEqual(Reflect.ownKeys(readOnly), ['env']);

  const seen = [];
  Object.defineProperty(C.prototype, 'env', {
    set(value) {
      seen.push(value);
    },
    configurable: true,
  });
  C.prototype.method = function () {
    return this.ctx;
  };
  try {
    const instance = new C(ctx, env);
    deepStrictEqual(seen, [env]);
    deepStrictEqual(Reflect.ownKeys(instance), ['ctx']);
    strictEqual(instance.method(), ctx);
  } finally {
    delete C.prototype.env;
    delete C.prototype.method;
  }
}

// A subclass's setter gets the instance before construction is done: it can
// freeze it, so that `env` is left unset without throwing; anything it
// throws, not only an Error, reaches the caller. The instance is not marked
// uncloneable until both are set, so the setter copies it as a plain object.
export function unfinishedInstance(entry, ctx) {
  const C = entry.ctor;
  const env = { A: 1 };
  class Freezes extends C {
    set ctx(value) {
      Object.freeze(this);
    }
  }
  const frozen = new Freezes(ctx, env);
  ok(Object.isFrozen(frozen));
  deepStrictEqual(Reflect.ownKeys(frozen), []);

  class ThrowsNumber extends C {
    set env(value) {
      throw 42;
    }
  }
  strictEqual(
    caught(() => new ThrowsNumber(ctx, env)),
    42
  );

  let inSetter;
  let copy;
  class Observes extends C {
    set ctx(value) {
      inSetter = {
        isInstance: this instanceof C,
        tag: Object.prototype.toString.call(this),
      };
      copy = structuredClone(this);
    }
  }
  new Observes(ctx, env);
  deepStrictEqual(inSetter, {
    isInstance: true,
    tag: `[object ${hasToStringTag ? entry.cppName : 'Object'}]`,
  });
  strictEqual(Object.getPrototypeOf(copy), Object.prototype);
  deepStrictEqual(copy, {});

  // Set aside from `ctx`, a plain object, as only WorkerEntrypoint takes.
  if (entry.ctxType !== 'Object') return;
  class CopiesInEnvSetter extends C {
    set env(value) {
      copy = structuredClone(this);
    }
  }
  new CopiesInEnvSetter({ B: 2 }, env);
  deepStrictEqual(copy, { ctx: { B: 2 } });
}

// V8 makes an instance whose new.target is the class itself from the
// prototype the class was created with, even once user code has replaced the
// constructor's `prototype`, which is possible unless
// immutable_api_prototypes. Any other new.target's `prototype` is read: a
// Proxy of the class's, or a subclass's, which `extends` read. A bound
// constructor constructs with the class itself as new.target. The instance is
// still checked, marked and given `ctx` and `env` as usual, through the
// original prototype's chain, never the replacement's.
export function prototypeReplaced(entry, ctx) {
  if (immutablePrototypes) return;
  const C = entry.ctor;
  const env = { A: 1 };
  const original = C.prototype;
  for (const replacement of [{}, null, 1]) {
    C.prototype = replacement;
    try {
      const instance = new C(ctx, env);
      strictEqual(Object.getPrototypeOf(instance), original);
      deepStrictEqual(Reflect.ownKeys(instance), ['ctx', 'env']);
      throwsCloneError(instance, entry.name);
      strictEqual(
        Object.getPrototypeOf(Reflect.construct(C, [ctx, env], C)),
        original
      );
      strictEqual(
        Object.getPrototypeOf(new (C.bind(null))(ctx, env)),
        original
      );
      strictEqual(
        Object.getPrototypeOf(new (C.bind(null, ctx))(env)),
        original
      );
      throwsTypeError(() => new C(), wrongTypeMessage(entry, 1, entry.ctxType));
      const viaProxy = new new Proxy(C, {})(ctx, env);
      strictEqual(
        Object.getPrototypeOf(viaProxy),
        typeof replacement === 'object' && replacement !== null
          ? replacement
          : Object.prototype
      );
      if (replacement !== 1) {
        class Sub extends C {}
        strictEqual(Object.getPrototypeOf(Sub.prototype), replacement);
        strictEqual(Object.getPrototypeOf(new Sub(ctx, env)), Sub.prototype);
      }
    } finally {
      C.prototype = original;
    }
  }

  // The prototype is restored before `ctx` and `env` are set, so a setter on
  // the replacement runs only for a new.target that reads it.
  const seen = [];
  C.prototype = {
    set ctx(value) {
      seen.push(value);
    },
  };
  try {
    deepStrictEqual(Reflect.ownKeys(new C(ctx, env)), ['ctx', 'env']);
    deepStrictEqual(seen, []);
    deepStrictEqual(Reflect.ownKeys(new new Proxy(C, {})(ctx, env)), ['env']);
    deepStrictEqual(seen, [ctx]);
  } finally {
    C.prototype = original;
  }
}

// Ordinary operations on an instance: deleting or replacing its properties,
// spreading it, instanceof across the classes.
export function ordinaryOperations(entry, ctx) {
  const C = entry.ctor;
  const env = { A: 1 };
  const instance = new C(ctx, env);
  deepStrictEqual({ ...instance }, { ctx, env });
  deepStrictEqual(Object.assign({}, instance), { ctx, env });
  for (const other of kClasses) {
    strictEqual(instance instanceof other.ctor, other === entry);
  }
  ok(Object.prototype.isPrototypeOf.call(C.prototype, instance));
  delete instance.ctx;
  instance.env = 2;
  deepStrictEqual(Reflect.ownKeys(instance), ['env']);
  strictEqual(instance.env, 2);
  // Object.assign() copies no own enumerable property of the constructor.
  deepStrictEqual(Reflect.ownKeys(Object.assign({}, C)), []);
}

// Serialization names the instance's class as V8 does: the class a subclass
// instance was made by, whatever its Symbol.toStringTag; a base instance's
// constructor's `name` even once it is redefined; and it fails nested in
// another value too. An instance stays uncloneable whatever its prototype is
// changed to, except as ledger row 2 says (notSerializable).
export function serializationNames(entry, ctx) {
  const C = entry.ctor;
  const env = { A: 1 };
  class Sub extends C {
    get [Symbol.toStringTag]() {
      return 'Tagged';
    }
  }
  throwsCloneError(new Sub(ctx, env), 'Sub');
  throwsCloneError({ nested: new C(ctx, env) }, entry.name);
  throwsCloneError(new Set([new C(ctx, env)]), entry.name);
  throwsCloneError(Object.freeze(new C(ctx, env)), entry.name);
  // V8's own message, as the serializer does not look through a Proxy.
  const proxied = caught(() => structuredClone(new Proxy(new C(ctx, env), {})));
  strictEqual(proxied?.name, 'DataCloneError', String(proxied));
  strictEqual(proxied.message, `#<${entry.name}> could not be cloned.`);
  for (const proto of [Array.prototype, class Unrelated {}.prototype]) {
    const instance = new C(ctx, env);
    Object.setPrototypeOf(instance, proto);
    throwsCloneError(instance, entry.name);
  }

  const name = Object.getOwnPropertyDescriptor(C, 'name');
  Object.defineProperty(C, 'name', { value: 'Renamed' });
  try {
    throwsCloneError(new C(ctx, env), 'Renamed');
    // JSG's errors name the C++ class all the same.
    throwsTypeError(() => new C(), wrongTypeMessage(entry, 1, entry.ctxType));
  } finally {
    Object.defineProperty(C, 'name', name);
  }
  delete C.name;
  try {
    throwsCloneError(new C(ctx, env), entry.name);
  } finally {
    Object.defineProperty(C, 'name', name);
  }
  const constructor = Object.getOwnPropertyDescriptor(
    C.prototype,
    'constructor'
  );
  delete C.prototype.constructor;
  try {
    throwsCloneError(new C(ctx, env), entry.name);
  } finally {
    Object.defineProperty(C.prototype, 'constructor', constructor);
  }
}

// Ledger row 2 again: an instance whose prototype becomes Object.prototype
// or null after it is constructed, or while a subclass's setter runs, is
// copied as a plain object by the TypeScript implementation, which then
// fails on a `ctx` that cannot be copied, naming its type instead.
export function prototypeChangedLater(entry, ctx) {
  const C = entry.ctor;
  // Only WorkerEntrypoint takes a `ctx` that can be copied.
  const copyable = entry.ctxType === 'Object';
  for (const proto of [Object.prototype, null]) {
    const instance = new C(copyable ? {} : ctx, { A: 1 });
    Object.setPrototypeOf(instance, proto);
    if (!usingTsImpl) {
      throwsCloneError(instance, entry.name);
    } else if (copyable) {
      deepStrictEqual(structuredClone(instance), { ctx: {}, env: { A: 1 } });
    } else {
      throwsCloneError(instance, entry.ctxClass);
    }
  }

  // The setter leaves `ctx` unset, so TypeScript copies even the instances of
  // the other classes; C++ names an object with a null prototype `Object`.
  class NullsPrototype extends C {
    set ctx(value) {
      Object.setPrototypeOf(this, null);
    }
  }
  const nulled = new NullsPrototype(ctx, { A: 1 });
  if (usingTsImpl) {
    deepStrictEqual(structuredClone(nulled), { env: { A: 1 } });
  } else {
    throwsCloneError(nulled, 'Object');
  }
}

// Durable Object storage serializes as structuredClone() does: an instance is
// refused, nested or not, except as ledger row 2 says.
export async function storedInDurableObject(entry, state) {
  if (entry.name !== 'DurableObject') return;
  const C = entry.ctor;
  class Sub extends C {}
  for (const [value, name] of [
    [new C(state, {}), 'DurableObject'],
    [{ nested: new Sub(state, {}) }, 'Sub'],
  ]) {
    let error;
    try {
      await state.storage.put('instance', value);
    } catch (e) {
      error = e;
    }
    strictEqual(error?.name, 'DataCloneError', String(error));
    strictEqual(error.message, cloneErrorMessage(name));
  }

  // Without the `ctx` that cannot be copied.
  const instance = new C(state, { A: 1 });
  delete instance.ctx;
  Object.setPrototypeOf(instance, Object.prototype);
  let error;
  try {
    await state.storage.put('instance', instance);
  } catch (e) {
    error = e;
  }
  if (usingTsImpl) {
    strictEqual(error, undefined, String(error));
    deepStrictEqual(await state.storage.get('instance'), { env: { A: 1 } });
  } else {
    strictEqual(error?.name, 'DataCloneError', String(error));
  }
}
