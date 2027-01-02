// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// The callees, and the caller-side objects that report what a callee did.
// The Worker binds to itself, so the callees run in the tests' isolate, in
// their own requests. They record what they ran in `seen`, plain data the
// tests read directly. What happens in the caller's request (a target's
// disposal, a callee calling back) is reported through a Probe, whose
// promises the tests await, so no test waits on time.

import { DurableObject, RpcTarget, WorkerEntrypoint } from 'cloudflare:workers';

// What the callees ran, in order.
export const seen = [];
export function takeSeen() {
  return seen.splice(0);
}

// A caller-side RpcTarget handed to a callee. The callee calls start() once
// it is running and waits on waitForRelease() until the test calls
// localRelease(). Each time the Probe is wrapped in a capability, by passing it
// over RPC or by `new RpcStub(probe)`, the wrapper calls its Symbol.dispose
// when the last stub to that wrapper is released, in the caller's request.
// So `localDisposed` settles when the first wrapper is released, not the
// last; `localDisposedTimes(n)` settles once `n` wrappers have been.
export class Probe extends RpcTarget {
  #started = Promise.withResolvers();
  #released = Promise.withResolvers();
  #disposals = 0;
  #waiters = [];

  start() {
    this.#started.resolve();
  }
  waitForRelease() {
    return this.#released.promise;
  }
  ping() {
    return 'pong';
  }

  // Not reachable over RPC: names starting with `local`, by convention, are
  // only called by the tests on the object itself.
  get localStarted() {
    return this.#started.promise;
  }
  get localDisposed() {
    return this.localDisposedTimes(1);
  }
  get localDisposals() {
    return this.#disposals;
  }
  localDisposedTimes(n) {
    if (this.#disposals >= n) return Promise.resolve();
    const waiter = Promise.withResolvers();
    this.#waiters.push({ n, resolve: waiter.resolve });
    return waiter.promise;
  }
  localRelease(value = 'released') {
    this.#released.resolve(value);
  }

  [Symbol.dispose]() {
    this.#disposals++;
    this.#waiters = this.#waiters.filter(({ n, resolve }) => {
      if (this.#disposals < n) return true;
      resolve();
      return false;
    });
  }
}

// A callee-side RpcTarget. If given a Probe, it holds a stub to it until it
// is disposed, so the caller sees its disposal as the Probe's wrapper's.
export class Counter extends RpcTarget {
  #count;
  #probe;

  constructor(count, probe) {
    super();
    this.#count = count;
    this.#probe = probe;
  }

  increment(by = 1) {
    seen.push(`increment(${by})`);
    this.#count += by;
    return this.#count;
  }
  get value() {
    seen.push('get value');
    return this.#count;
  }
  get self() {
    return this;
  }
  toJSON() {
    seen.push('toJSON');
    return 'Counter.toJSON';
  }
  echo(...args) {
    return args;
  }
  throwing(kind) {
    throw kThrown[kind]();
  }

  [Symbol.dispose]() {
    seen.push('Counter disposed');
    this.#probe?.[Symbol.dispose]();
  }
}

class MyError extends Error {
  constructor(message) {
    super(message);
    this.name = 'MyError';
  }
}

// What each `throw*` method throws.
export const kThrown = {
  typeError() {
    const error = new TypeError('a TypeError');
    error.code = 'E_CUSTOM';
    return error;
  },
  rangeError: () => new RangeError('a RangeError'),
  customClass: () => new MyError('a MyError'),
  string: () => 'a string',
  number: () => 42,
  plainObject: () => ({ message: 'a plain object' }),
  undefined: () => undefined,
  domException: () => new DOMException('a DOMException', 'NotFoundError'),
};

// Held by `stash()` for `useStash()`, which runs in another request.
let stashed = null;

// Members shared by the WorkerEntrypoint and the Durable Object.
function withMembers(Base) {
  return class extends Base {
    echo(...args) {
      return args;
    }
    add(a, b) {
      return a + b;
    }
    number() {
      return 42;
    }
    nothing() {}
    data() {
      return { value: 1, nested: { value: 2 } };
    }
    array() {
      return [1, 2];
    }
    map() {
      return new Map([['k', 1]]);
    }
    counter(count = 0, probe) {
      return new Counter(count, probe?.dup());
    }
    // A plain object holding stubs and plain values.
    holder(count = 0, probe) {
      return {
        value: count,
        counter: new Counter(count, probe?.dup()),
        nested: { deep: { triple: (x) => x * 3 } },
      };
    }
    // A plain object with its own disposer, which releases `probe`.
    disposable(probe) {
      const held = probe.dup();
      return {
        value: 'disposable',
        [Symbol.dispose]() {
          seen.push('disposable disposed');
          held[Symbol.dispose]();
        },
      };
    }
    fn() {
      const triple = (x) => x * 3;
      triple.extra = 'extra';
      return triple;
    }
    // A nested plain object reached as a getter.
    get nested() {
      return { deep: { triple: (x) => x * 3 }, value: 'nested' };
    }
    get prop() {
      seen.push('get prop');
      return 'prop';
    }
    throwing(kind) {
      throw kThrown[kind]();
    }
    async rejecting(kind) {
      await null;
      throw kThrown[kind]();
    }
    // Returns `stub` (dup()ed, since parameters are disposed when the call
    // returns) or a property of the stub.
    returnArg(arg) {
      return arg?.dup ? arg.dup() : arg;
    }
    // Describes what arrived, from the callee's side.
    describeArg(arg) {
      return {
        type: typeof arg,
        constructor: arg?.constructor?.name,
        isCounter: arg instanceof Counter,
      };
    }
    // Calls `stub[method](...args)` and returns the result.
    callArg(stub, method, ...args) {
      return method === null ? stub(...args) : stub[method](...args);
    }
    // Calls `probe.start()`, then waits for the test to release `gate`, a
    // second Probe. It waits on `gate` rather than `probe` so that no call
    // to `probe` is in flight: an in-flight call keeps its target alive even
    // after the stub it was made through is disposed, so the caller could not
    // see `probe` released when the call is canceled. It records nothing
    // after the release, so a hold whose call was canceled, and which a test
    // releases at its end, leaves no trace in a later test; the caller sees
    // that it finished from its result.
    async hold(probe, gate) {
      seen.push('hold started');
      await probe.start();
      return await gate.waitForRelease();
    }
    // Like hold(), and also takes a stub, which it calls after the release.
    async holdThenCall(probe, stub) {
      await probe.start();
      await probe.waitForRelease();
      return await stub.ping();
    }
    stash(stub) {
      stashed = stub.dup();
    }
    // then() marks the call's rejection handled at once, as outcomeOf()
    // does (see helpers.js).
    useStash() {
      return stashed.ping().then((pong) => pong);
    }
    dropStash() {
      stashed[Symbol.dispose]();
      stashed = null;
    }
  };
}

export class Entry extends withMembers(WorkerEntrypoint) {}

export class Actor extends withMembers(DurableObject) {}
