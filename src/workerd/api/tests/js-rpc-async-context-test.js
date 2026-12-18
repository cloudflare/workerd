// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Tests which async context application code runs in when a call arrives on a stub's target: an
// RpcTarget, function or plain object that became a stub, either through `new RpcStub()` or by
// being serialized as an argument or a return value.

import assert from 'node:assert';
import { AsyncLocalStorage } from 'node:async_hooks';
import {
  RpcStub,
  RpcTarget,
  WorkerEntrypoint,
  env as importedEnv,
  withEnv,
} from 'cloudflare:workers';

const als = new AsyncLocalStorage();

// Without the flag, a call that arrives on a stub runs in the root async context frame. Each
// config states which behaviour it expects, so that a flag that did not take effect fails the
// test.
const inheritsAsyncContext = importedEnv.STUBS_CAPTURE_ASYNC_CONTEXT;
assert.strictEqual(typeof inheritsAsyncContext, 'boolean');
assert.strictEqual(
  Cloudflare.compatibilityFlags['rpc_stubs_capture_async_context'],
  inheritsAsyncContext
);

// The store that a call sees when it arrives on a stub that was made while `store` was current.
function seenByCall(store) {
  return inheritsAsyncContext ? store : undefined;
}

class StoreReader extends RpcTarget {
  getStore() {
    return als.getStore();
  }

  // Returns null rather than undefined when there is no store, because a property whose value is
  // undefined is reported to the caller as a method the target does not implement.
  get store() {
    return als.getStore() ?? null;
  }

  makeReader() {
    return new StoreReader();
  }

  makeFunction() {
    return () => als.getStore();
  }

  // The object is serialized by value, and its members become stubs.
  makeObject() {
    return { reader: new StoreReader(), read: () => als.getStore() };
  }
}

// Two of these share a gate, so that a call on one can be left waiting until a call on the other
// lets it continue.
class GatedReader extends RpcTarget {
  #gate;

  constructor(gate) {
    super();
    this.#gate = gate;
  }

  async getStoreAroundGate() {
    const before = als.getStore();
    await this.#gate.promise;
    return [before, als.getStore()];
  }

  openGate() {
    this.#gate.resolve();
    return als.getStore();
  }
}

class EnvReader extends RpcTarget {
  getName() {
    return importedEnv.NAME;
  }
}

class DisposeReporter extends RpcTarget {
  #disposed;

  constructor(disposed) {
    super();
    this.#disposed = disposed;
  }

  [Symbol.dispose]() {
    this.#disposed.resolve(als.getStore());
  }
}

function makeTarget(kind) {
  switch (kind) {
    case 'target':
      return new StoreReader();
    case 'function':
      return () => als.getStore();
    case 'object':
      return { getStore: () => als.getStore() };
  }
  throw new Error(`unknown kind: ${kind}`);
}

function readStore(stub, kind) {
  return kind === 'function' ? stub() : stub.getStore();
}

export class Service extends WorkerEntrypoint {
  getStore() {
    return als.getStore();
  }

  // The stub is made inside run(), and returned after run() has returned.
  makeStub(store, kind) {
    return als.run(store, () => new RpcStub(makeTarget(kind)));
  }

  // The target is made inside run(), but it only becomes a stub when the return value is
  // serialized, which is after run() has returned.
  returnFromRun(store, kind) {
    return als.run(store, () => makeTarget(kind));
  }

  // Calls the target through a stub made inside run(), so that the return value is serialized
  // in the async context of that call.
  returnThroughStub(store) {
    return als.run(store, async () => {
      using stub = new RpcStub(new StoreReader());
      return await stub.makeReader();
    });
  }

  makeGatedPair(storeA, storeB) {
    const gate = Promise.withResolvers();
    return [storeA, storeB].map((store) =>
      als.run(store, () => new RpcStub(new GatedReader(gate)))
    );
  }

  makeEnvStub(name) {
    return withEnv({ NAME: name }, () => new RpcStub(new EnvReader()));
  }

  async invoke(callback) {
    return await callback();
  }

  async invokeGetStore(target) {
    return await target.getStore();
  }
}

// A stub made by `new RpcStub()` inside run(), called after run() has returned.
export const stubMadeInRun = {
  async test(controller, env) {
    for (const kind of ['target', 'function', 'object']) {
      using stub = await env.Service.makeStub('made', kind);
      assert.strictEqual(await readStore(stub, kind), seenByCall('made'));

      // The caller's own async context never reaches the callee.
      assert.strictEqual(
        await als.run('caller', () => readStore(stub, kind)),
        seenByCall('made')
      );
    }

    // Reading a property runs the target's getter.
    using stub = await env.Service.makeStub('made', 'target');
    assert.strictEqual(await stub.store, seenByCall('made') ?? null);

    // A duplicate of the stub points to the same target.
    using dup = stub.dup();
    assert.strictEqual(await dup.getStore(), seenByCall('made'));

    // A pipelined call, sent before the stub has been received.
    assert.strictEqual(
      await env.Service.makeStub('pipelined', 'target').getStore(),
      seenByCall('pipelined')
    );

    // A stub whose target lives in this same request.
    using local = als.run('local', () => new RpcStub(new StoreReader()));
    assert.strictEqual(await local.getStore(), seenByCall('local'));
  },
};

// A target returned from inside run() without being wrapped in a stub there. It becomes a stub
// when the return value is serialized, after the method has returned, so the store is not current
// where the stub is made.
export const targetReturnedFromRun = {
  async test(controller, env) {
    for (const kind of ['target', 'function']) {
      using stub = await env.Service.returnFromRun('returned', kind);
      assert.strictEqual(await readStore(stub, kind), undefined);
    }
  },
};

// A method can still give what it returns its store, without wrapping each returned target, by
// making the call that returns it through a stub made inside run().
export const targetReturnedThroughStub = {
  async test(controller, env) {
    using stub = await env.Service.returnThroughStub('through');
    assert.strictEqual(await stub.getStore(), seenByCall('through'));
  },
};

// A function or RpcTarget passed as an argument becomes a stub where the call is made.
export const callbackArgument = {
  async test(controller, env) {
    assert.strictEqual(
      await als.run('argument', () => env.Service.invoke(() => als.getStore())),
      seenByCall('argument')
    );
    assert.strictEqual(
      await als.run('argument', () =>
        env.Service.invokeGetStore(new StoreReader())
      ),
      seenByCall('argument')
    );
  },
};

// Calls on two stubs made under different stores, running at the same time.
export const interleavedCalls = {
  async test(controller, env) {
    using a = await env.Service.makeStub('a', 'target');
    using b = await env.Service.makeStub('b', 'target');
    assert.deepStrictEqual(
      await Promise.all([
        a.getStore(),
        b.getStore(),
        a.getStore(),
        b.getStore(),
      ]),
      [seenByCall('a'), seenByCall('b'), seenByCall('a'), seenByCall('b')]
    );

    // The call on `first` waits at the gate until the call on `second` opens it, so `first`
    // continues from a promise that was resolved under the other store.
    using pair = await env.Service.makeGatedPair('first', 'second');
    const [first, second] = pair;
    const waiting = first.getStoreAroundGate();
    assert.strictEqual(await second.openGate(), seenByCall('second'));
    assert.deepStrictEqual(await waiting, [
      seenByCall('first'),
      seenByCall('first'),
    ]);
  },
};

// A target returned by a call on a stub becomes a stub while that call's return value is
// serialized, which happens in the async context of the call.
export const targetReturnedByStubCall = {
  async test(controller, env) {
    using stub = await env.Service.makeStub('outer', 'target');

    using child = await stub.makeReader();
    assert.strictEqual(await child.getStore(), seenByCall('outer'));

    using grandchild = await child.makeReader();
    assert.strictEqual(await grandchild.getStore(), seenByCall('outer'));

    using fn = await stub.makeFunction();
    assert.strictEqual(await fn(), seenByCall('outer'));

    using object = await stub.makeObject();
    assert.strictEqual(await object.reader.getStore(), seenByCall('outer'));
    assert.strictEqual(await object.read(), seenByCall('outer'));

    // Pipelined through the returned object, before it has been received.
    assert.strictEqual(await stub.makeObject().read(), seenByCall('outer'));
  },
};

// withEnv() overrides the importable `env` by async context.
export const withEnvOverride = {
  async test(controller, env) {
    assert.strictEqual(importedEnv.NAME, 'original');

    using stub = await env.Service.makeEnvStub('overridden');
    assert.strictEqual(
      await stub.getName(),
      seenByCall('overridden') ?? 'original'
    );
  },
};

// The target's disposer runs in the async context the stub was made in.
export const disposer = {
  async test() {
    const disposed = Promise.withResolvers();
    const stub = als.run(
      'disposable',
      () => new RpcStub(new DisposeReporter(disposed))
    );
    stub[Symbol.dispose]();
    assert.strictEqual(await disposed.promise, 'disposable');
  },
};

// Nothing is current where these calls are delivered: a top-level call has no stub that was made
// anywhere, and the last stub is made outside of any run().
export const noStoreToSee = {
  async test(controller, env) {
    assert.strictEqual(
      await als.run('caller', () => env.Service.getStore()),
      undefined
    );

    using stub = new RpcStub(new StoreReader());
    assert.strictEqual(
      await als.run('caller', () => stub.getStore()),
      undefined
    );
  },
};
