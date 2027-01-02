// Copyright (c) 2024 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0
import assert from 'node:assert';
import {
  waitUntil,
  WorkerEntrypoint,
  DurableObject,
  RpcStub,
  RpcTarget,
} from 'cloudflare:workers';

export class MyCounter extends RpcTarget {
  constructor(i = 0) {
    super();
    this.i = i;
  }

  async increment(j) {
    this.i += j;
    return this.i;
  }

  disposed = false;

  #disposedResolver;
  #onDisposedPromise = new Promise(
    (resolve) => (this.#disposedResolver = resolve)
  );

  [Symbol.dispose]() {
    this.disposed = true;
    this.#disposedResolver();
  }

  onDisposed() {
    return Promise.race([
      this.#onDisposedPromise,
      scheduler.wait(1000).then(() => {
        throw new Error('timed out waiting for disposal');
      }),
    ]);
  }

  // Tests that `fetch()` is not special for RpcTargets.
  async fetch(a, b, c) {
    return `${this.i} ${a} ${b} ${c}`;
  }
}

class RpcBox extends RpcTarget {
  #value;

  constructor(value) {
    super();
    this.#value = value;
  }

  get value() {
    return this.#value;
  }
}

export class NonRpcClass {
  foo() {
    return 123;
  }
  get bar() {
    return {
      baz() {
        return 456;
      },
    };
  }

  i = 0;
  increment(i) {
    this.i += i;
  }
}

export let nonClass = {
  async noArgs(x, env, ctx) {
    assert.strictEqual(typeof ctx.waitUntil, 'function');
    return x === undefined ? env.twelve + 1 : 'param not undefined?';
  },

  async oneArg(i, env, ctx) {
    assert.strictEqual(typeof ctx.waitUntil, 'function');
    return env.twelve * i;
  },

  async oneArgOmitCtx(i, env) {
    return env.twelve * i + 1;
  },

  async oneArgOmitEnvCtx(i) {
    return 2 * i;
  },

  async twoArgs(i, j, env, ctx) {
    assert.strictEqual(typeof ctx.waitUntil, 'function');
    return i * j + env.twelve;
  },

  async fetch(req, env, ctx) {
    // This is used in the stream test to fetch some gziped data.
    if (req.url.endsWith('/gzip')) {
      return new Response('this text was gzipped', {
        headers: {
          'Content-Encoding': 'gzip',
        },
      });
    } else if (req.url.endsWith('/stream-from-rpc')) {
      let stream = await env.MyService.returnReadableStream();
      return new Response(stream);
    } else if (req.url.endsWith('/aborted-stream-from-rpc')) {
      let stream = await env.MyService.returnAbortedReadableStream();
      return new Response(stream);
    } else if (req.url.endsWith('/gzip-body-from-rpc')) {
      let resp = await env.MyService.returnResponse();
      return new Response(resp.body, {
        headers: {
          'Content-Encoding': 'gzip',
        },
      });
    } else if (req.url.endsWith('/stream-length')) {
      return Response.json({
        length: req.headers.get('Content-Length'),
        text: await req.text(),
      });
    } else {
      throw new Error('unknown route');
    }
  },
};

// Shared module-level state for same-isolate tests (via MyServiceLocal) that verify
// cross-context sharing failures, waitUntil(), and entrypoint construction counts.
export const localState = {
  rpcPromise: undefined,
  waitUntilPromise: null,
  myServiceConstructions: 0,
};

export class MyService extends WorkerEntrypoint {
  constructor(ctx, env) {
    super(ctx, env);
    ++localState.myServiceConstructions;

    assert.strictEqual(this.ctx, ctx);
    assert.strictEqual(this.env, env);

    // This shouldn't be callable!
    this.instanceMethod = () => {
      return 'nope';
    };

    this.instanceObject = {
      func: (a) => a * 5,
    };
  }

  async noArgsMethod(x) {
    return x === undefined ? this.env.twelve + 1 : 'param not undefined?';
  }

  async oneArgMethod(i) {
    return this.env.twelve * i;
  }

  async twoArgsMethod(i, j) {
    return i * j + this.env.twelve;
  }

  async makeCounter(i) {
    return new MyCounter(i);
  }

  async incrementCounter(counter, i) {
    return await counter.increment(i);
  }

  async getMyActor(name) {
    return this.env.MyActor.get(this.env.MyActor.idFromName(name));
  }

  async getMyActorInObject(name) {
    return { actor: this.env.MyActor.get(this.env.MyActor.idFromName(name)) };
  }

  async getAnObject(i) {
    return { foo: 123 + i, counter: new MyCounter(i) };
  }

  async getADeeperObject(i) {
    return { foo: 123 + i, box: new RpcBox(new RpcStub(new MyCounter(i))) };
  }

  async getMap() {
    let map = new Map();
    map.set('foo', 123);
    map.set('bar', 456);
    return map;
  }

  async fetch(req, x) {
    assert.strictEqual(x, undefined);
    return new Response('method = ' + req.method + ', url = ' + req.url);
  }

  async connect(socket) {
    const enc = new TextEncoder();
    let writer = socket.writable.getWriter();
    await writer.write(enc.encode('hello'));
    await writer.close();
  }

  // Define a property to test behavior of property accessors.
  get nonFunctionProperty() {
    return { foo: 123 };
  }

  get functionProperty() {
    return (a, b) => a - b;
  }

  get objectProperty() {
    let nullPrototype = { foo: 123 };
    nullPrototype.__proto__ = null;

    return {
      func: (a, b) => a * b,
      deeper: {
        deepFunc: (a, b) => a / b,
      },
      counter5: new MyCounter(5),
      nonRpc: new NonRpcClass(),
      nullPrototype,
      someText: 'hello',
    };
  }

  get promiseProperty() {
    return scheduler.wait(10).then(() => 123);
  }

  get rejectingPromiseProperty() {
    return Promise.reject(new Error('REJECTED'));
  }

  get throwingProperty() {
    throw new Error('PROPERTY THREW');
  }

  throwingMethod() {
    const err = new Error('METHOD THREW');
    err.abc = 123;
    throw err;
  }

  async neverReturn() {
    await new Promise((resolve) => {});
  }

  async tryUseGlobalRpcPromise() {
    return await localState.rpcPromise;
  }
  async tryUseGlobalRpcPromisePipeline() {
    return await localState.rpcPromise.increment(1);
  }

  async getNonRpcClass() {
    return { obj: new NonRpcClass() };
  }

  async getNullPrototypeObject() {
    let obj = { foo: 123 };
    obj.__proto__ = null;
    return obj;
  }

  async getFunction() {
    let func = (a, b) => a ^ b;
    func.someProperty = 123;
    return func;
  }

  async getSocket() {
    // Connect to our own connect() handler (which writes "hello" and closes) and return the client
    // socket. Returning it over RPC transfers the socket to the caller, which can then read the
    // bytes back through the reconstructed (transferred) socket.
    const socket = this.env.MyService.connect('localhost:1234');
    // A Socket can only be serialized for RPC once its connection has been established; await
    // `opened` before returning it (Socket::serialize() is synchronous and cannot await this).
    await socket.opened;
    return socket;
  }

  async getEchoSocket() {
    // Connect to the default entrypoint's echo connect() handler and return the client socket, so
    // the caller can transfer it over RPC and exercise a write→peer→read round-trip.
    const socket = this.env.defaultExport.connect('localhost:1234');
    await socket.opened;
    return socket;
  }

  getRpcPromise(callback) {
    return callback();
  }
  async callTwice(callback) {
    await callback();
    // Bounded so that a second call that can't enter the caller's critical section fails the
    // test instead of hanging it.
    return await Promise.race([
      callback(),
      scheduler.wait(1000).then(() => {
        throw new Error('second callback call did not complete');
      }),
    ]);
  }
  getNestedRpcPromise(callback) {
    return { value: callback() };
  }
  getRemoteNestedRpcPromise(callback) {
    // Use a function as a cheap way to return a JsRpcStub that has a remote property `value` which
    // itself is initialized as a JsRpcPromise.
    let result = () => {};
    result.value = callback();
    return result;
  }
  getRpcProperty(callback) {
    return callback.foo;
  }
  getNestedRpcProperty(callback) {
    return { value: callback.foo };
  }
  getRemoteNestedRpcProperty(callback) {
    // Use a function as a cheap way to return a JsRpcStub that has a remote property `value` which
    // itself is initialized as a JsRpcProperty.
    let result = () => {};

    // We have to dup() the callback because otherwise it will be implicitly disposed when this
    // function returns, but we want it to remain accessible as a property of the returned
    // function.
    let dupCallback = callback.dup();
    result.value = dupCallback.foo;

    // Not really
    result[Symbol.dispose] = () => dupCallback[Symbol.dispose]();

    return result;
  }

  get(a) {
    return a + 1;
  }
  put(a, b) {
    return a + b;
  }
  delete(a) {
    return a - 1;
  }

  async testDispose(counter) {
    // Prove that the counter works at this point.
    let count = await counter.increment(5);

    let counterDup = counter.dup();

    return {
      count,
      counter: counter.dup(), // need to dup() for return
      async incrementOriginal(n) {
        // This will fail because after the call ends, the counter stub is disposed.
        return await counter.increment(n);
      },
      async incrementDup(n) {
        // This will succeed since we kept a dup.
        return await counterDup.increment(n);
      },
      [Symbol.dispose]() {
        counterDup[Symbol.dispose]();
      },
    };
  }

  async leak(stub) {
    // Leak the input stub
    stub.dup();

    let ctx = this.ctx;

    // Return something that contains stubs, holding the context open.
    return {
      noop() {},
      abort() {
        ctx.abort(new RangeError('foo bar abort reason'));
      },
    };
  }

  async leakButReturnPlainObject(stub) {
    // Leak the input stub, so it will be disposed when the context is torn down.
    stub.dup();

    // Return a plain object (one with no stubs and no disposer). This should NOT
    // hold the context open, so the stub should be dropped promptly.
    return { foo: 123 };
  }

  async writeToStream(stream) {
    let writer = stream.getWriter();
    let enc = new TextEncoder();
    await writer.write(enc.encode('foo, '));
    await writer.write(enc.encode('bar, '));
    await writer.write(enc.encode('baz!'));
    await writer.close();
  }

  async writeToStreamExpectingError(stream) {
    // We expect the writes to fail on the remote end. However, that won't happen
    // right away. Due to backpressure and flow control, write does not wait until
    // the remote end has received the data. It resolves as soon as there is space
    // in the buffer to perform another write. Here we'll just keep writing until
    // we get the expected error.
    let writer = stream.getWriter();
    let enc = new TextEncoder();
    for (;;) {
      await writer.write(enc.encode('foo, '));
    }
  }

  async writeToStreamAbort(stream) {
    // In this test, aborting the stream should propagate back to the remote
    // side, causing the stream to be errored and the abort algorithm to be
    // called with the provided error. Unfortunately the current implementation
    // does not allow for that. The reason passed to abort is cached locally and
    // is never communicated to the remote. Instead, the remote side will end up
    // with a generic disconnect error. Sad face.
    let writer = stream.getWriter();
    writer.abort(new Error('boom'));
  }

  async readFromStream(stream) {
    return await new Response(stream).text();
  }

  async inspectStreamLength(stream) {
    const response = await this.env.self.fetch('http://foo/stream-length', {
      method: 'POST',
      body: stream,
    });
    return response.json();
  }

  async returnReadableStream() {
    let { readable, writable } = new IdentityTransformStream();
    this.ctx.waitUntil(this.writeToStream(writable));
    return readable;
  }

  async returnAbortedReadableStream() {
    let { readable, writable } = new IdentityTransformStream();
    this.ctx.waitUntil(
      (async () => {
        let writer = writable.getWriter();
        await writer.write(new TextEncoder().encode('foo, '));
        await writer.abort(new Error('boom'));
      })()
    );
    return readable;
  }

  async returnMultipleReadableStreams() {
    let { readable, writable } = new IdentityTransformStream();
    this.ctx.waitUntil(this.writeToStream(writable));

    let pair2 = new IdentityTransformStream();
    this.ctx.waitUntil(this.writeToStream(pair2.writable));
    let readable2 = pair2.readable;

    return [readable, readable2];
  }

  async roundTrip(value) {
    return value;
  }

  async returnEmptyHeaders() {
    return new Headers();
  }

  async returnHeaders() {
    let result = new Headers();
    result.append('foo', 'bar');
    result.append('Set-Cookie', 'abc');
    result.append('set-cookie', 'def');
    result.append('corge', '!@#');
    result.append('Content-Length', '123');
    return result;
  }

  async returnRequest() {
    return new Request('http://my-url.com', {
      method: 'PUT',
      headers: {
        'Accept-Encoding': 'bazzip',
        Foo: 'Bar',
      },
      redirect: 'manual',
      body: 'Hello every body!',
      cf: {
        abc: 123,
        hello: 'goodbye',
      },
    });
  }

  async returnResponse() {
    return new Response('Response body!', {
      status: 404,
      headers: {
        'Content-Type': 'abc',
      },
      cf: { foo: 123, bar: 'def' },
    });
  }

  testWaitUntil() {
    // Initialize localState.waitUntilPromise to a promise that will be resolved in a waitUntil task
    // later on. We'll perform a cross-context wait to verify that the waitUntil task actually
    // completes and resolves the promise.
    let resolve;
    localState.waitUntilPromise = new Promise((r) => {
      resolve = r;
    });

    this.ctx.waitUntil(scheduler.wait(100).then(resolve));
  }

  testImportedWaitUntil() {
    // Initialize localState.waitUntilPromise to a promise that will be resolved in a waitUntil task
    // later on. We'll perform a cross-context wait to verify that the waitUntil task actually
    // completes and resolves the promise.
    let resolve;
    localState.waitUntilPromise = new Promise((r) => {
      resolve = r;
    });

    waitUntil(scheduler.wait(100).then(resolve));
  }

  async call(func, arg) {
    return await func(arg);
  }

  async getProp(obj, prop) {
    return await obj[prop];
  }

  // Useful to test pipelining.
  async identity(x) {
    return x;
  }
}

// An entrypoint which forwards methods calls to MyService, thus acting as a proxy.
export class MyServiceProxy extends WorkerEntrypoint {
  makeCounter(i) {
    return this.env.MyService.makeCounter(i);
  }

  getMyActor(name) {
    return this.env.MyService.getMyActor(name);
  }

  getMyActorInObject(name) {
    return this.env.MyService.getMyActorInObject(name);
  }

  getAnObject(i) {
    return this.env.MyService.getAnObject(i);
  }

  getADeeperObject(i) {
    return this.env.MyService.getADeeperObject(i);
  }
}

class PostAbortCallTester extends RpcTarget {
  constructor(ctx) {
    super();
    this.ctx = ctx;
  }

  ping() {
    return 'pong';
  }

  hang() {
    // Keep the pending call reachable so GC can't reject it before the actor aborts.
    this.pending = Promise.withResolvers();
    return this.pending.promise;
  }

  abort() {
    this.ctx.abort('test aborted by abort()');
  }

  async failCriticalSection() {
    await this.ctx.blockConcurrencyWhile(() => {
      throw new Error('test broken critical section');
    });
  }
}

export class MyActor extends DurableObject {
  #counter = 0;

  constructor(ctx, env) {
    super(ctx, env);

    assert.strictEqual(this.ctx, ctx);
    assert.strictEqual(this.env, env);
  }

  async increment(amount) {
    this.#counter += amount;
    return this.#counter;
  }

  async throwingMethod() {
    throw new Error('ACTOR METHOD THREW');
  }

  async doCallbackBlockingConcurrency() {
    // Check that we can receive RPC callbacks during blockConcurrencyWhile(), if they are from
    // an RPC running inside the block. This verifies that the critical section is captured
    // correctly in IoContext::makeReentryCallback().
    return this.ctx.blockConcurrencyWhile(async () => {
      let func = () => {
        return 12345;
      };
      return await this.env.MyService.getRpcPromise(func);
    });
  }

  async doCallbackTwiceBlockingConcurrency() {
    // Like doCallbackBlockingConcurrency(), but the callback is invoked more than once, and every
    // call must run in the critical section.
    return this.ctx.blockConcurrencyWhile(async () => {
      return await this.env.MyService.callTwice(() => 12345);
    });
  }

  makePostAbortCallTester() {
    return new PostAbortCallTester(this.ctx);
  }
}

export class ActorNoExtends {
  async fetch(req) {
    return new Response('from ActorNoExtends');
  }

  // This can't be called!
  async foo() {
    return 123;
  }
}

export default class DefaultService extends WorkerEntrypoint {
  async fetch(req) {
    // Test this.env here just to prove omitting the constructor entirely works.
    return new Response('default service ' + this.env.twelve);
  }

  // Echoes everything written to the socket back to the reader. Used by getEchoSocket() so the
  // socket-transfer test can exercise a write→peer→read round-trip through a transferred socket.
  async connect(socket) {
    await socket.readable.pipeTo(socket.writable);
  }
}

export class Greeter extends WorkerEntrypoint {
  async greet(name) {
    return `${this.ctx.props.greeting}, ${name}!`;
  }
  // Expose ctx.mapVirtualHost to callers so we can test it on fetchers received over RPC.
  async mapVirtualHost(fetcher, port) {
    return this.ctx.mapVirtualHost(fetcher, port);
  }

  // Make an RPC call through the provided fetcher to verify it still works after being mapped
  // (or after being received over RPC).
  async greetThrough(fetcher) {
    return await fetcher.greet('foo');
  }
}

export class GreeterFactory extends WorkerEntrypoint {
  async makeGreeter(greeting) {
    return this.ctx.exports.Greeter({ props: { greeting } });
  }
  async makeGreeterWrapped(greeting) {
    return { greeter: this.ctx.exports.Greeter({ props: { greeting } }) };
  }
}
