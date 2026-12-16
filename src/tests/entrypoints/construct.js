// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// What each constructor accepts and the errors it throws, which are JSG's,
// naming DurableObject by its C++ name, DurableObjectBase. Each check takes
// one class's entry from helpers.js and a `ctx` it accepts.

import { ok, strictEqual } from 'node:assert';
import {
  framesOf,
  isBootstrapFrame,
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
