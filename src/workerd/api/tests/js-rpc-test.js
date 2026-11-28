// Copyright (c) 2024 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0
import assert from 'node:assert';
import { waitUntil } from 'cloudflare:workers';
import {
  WorkerEntrypoint,
  DurableObject,
  RpcPromise,
  RpcProperty,
  RpcStub,
  RpcTarget,
  ServiceStub,
} from 'cloudflare:workers';
import { connect } from 'cloudflare:sockets';
import { inspect } from 'node:util';

try {
  waitUntil(null);
  throw new Error('This should have thrown');
} catch (error) {
  assert.match(
    error.message,
    /Disallowed operation called within global scope./
  );
}

class MyCounter extends RpcTarget {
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

class NonRpcClass {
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

// Globals used to test passing RPC promises or properties across I/O contexts (which is expected
// to fail). MyService only sees them via the same-isolate MyServiceLocal binding.
let globalRpcPromise;

// Promise initialized by testWaitUntil() and then resolved shortly later, in a waitUntil task.
let globalWaitUntilPromise;

// How many MyService entrypoints this isolate has constructed: one per call through
// MyServiceLocal.
let myServiceConstructions = 0;

export class MyService extends WorkerEntrypoint {
  constructor(ctx, env) {
    super(ctx, env);
    ++myServiceConstructions;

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
    return await globalRpcPromise;
  }
  async tryUseGlobalRpcPromisePipeline() {
    return await globalRpcPromise.increment(1);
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
    // Initialize globalWaitUntilPromise to a promise that will be resolved in a waitUntil task
    // later on. We'll perform a cross-context wait to verify that the waitUntil task actually
    // completes and resolves the promise.
    let resolve;
    globalWaitUntilPromise = new Promise((r) => {
      resolve = r;
    });

    this.ctx.waitUntil(scheduler.wait(100).then(resolve));
  }

  testImportedWaitUntil() {
    // Initialize globalWaitUntilPromise to a promise that will be resolved in a waitUntil task
    // later on. We'll perform a cross-context wait to verify that the waitUntil task actually
    // completes and resolves the promise.
    let resolve;
    globalWaitUntilPromise = new Promise((r) => {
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
    return new Promise((resolve) => {});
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

export let basicServiceBinding = {
  async test(controller, env, ctx) {
    // Test service binding RPC.
    assert.strictEqual(await env.self.oneArg(3), 36);
    assert.strictEqual(await env.self.oneArgOmitCtx(3), 37);
    assert.strictEqual(await env.self.oneArgOmitEnvCtx(3), 6);
    await assert.rejects(() => env.self.twoArgs(123, 2), {
      name: 'TypeError',
      message:
        'Cannot call handler function "twoArgs" over RPC because it has the wrong ' +
        'number of arguments. A simple function handler can only be called over RPC if it has ' +
        'exactly the arguments (arg, env, ctx), where only the first argument comes from the ' +
        'client. To support multi-argument RPC functions, use class-based syntax (extending ' +
        'WorkerEntrypoint) instead.',
    });
    await assert.rejects(() => env.self.noArgs(), {
      name: 'TypeError',
      message:
        'Attempted to call RPC function "noArgs" with the wrong number of arguments. ' +
        'When calling a top-level handler function that is not declared as part of a class, you ' +
        'must always send exactly one argument. In order to support variable numbers of ' +
        'arguments, the server must use class-based syntax (extending WorkerEntrypoint) ' +
        'instead.',
    });
    await assert.rejects(() => env.self.oneArg(1, 2), {
      name: 'TypeError',
      message:
        'Attempted to call RPC function "oneArg" with the wrong number of arguments. ' +
        'When calling a top-level handler function that is not declared as part of a class, you ' +
        'must always send exactly one argument. In order to support variable numbers of ' +
        'arguments, the server must use class-based syntax (extending WorkerEntrypoint) ' +
        'instead.',
    });

    // If we restore multi-arg support, remove the `rejects` checks above and un-comment these:
    // assert.strictEqual(await env.self.noArgs(), 13);
    // assert.strictEqual(await env.self.twoArgs(123, 2), 258);
    // assert.strictEqual(await env.self.twoArgs(123, 2, "foo", "bar", "baz"), 258);
  },
};

export let extendingEntrypointClasses = {
  async test(controller, env, ctx) {
    // Verify that we can instantiate classes that inherit built-in classes.
    let svc = new MyService(ctx, env);
    assert.equal(svc instanceof WorkerEntrypoint, true);
  },
};
export let connectBinding = {
  async test(controller, env, ctx) {
    let socket = await env.MyService.connect('localhost:8081');
    await socket.opened;
    const dec = new TextDecoder();
    let result = '';
    for await (const chunk of socket.readable) {
      result += dec.decode(chunk, { stream: true });
    }
    result += dec.decode();
    assert.strictEqual(result, 'hello');
    await socket.closed;
  },
};

export let namedServiceBinding = {
  async test(controller, env, ctx) {
    assert.strictEqual(await env.MyService.noArgsMethod(), 13);
    assert.strictEqual(await env.MyService.oneArgMethod(3), 36);
    assert.strictEqual(await env.MyService.twoArgsMethod(123, 2), 258);

    // Properties that return a function can actually be called.
    assert.strictEqual(await env.MyService.functionProperty(19, 6), 13);

    // Members of an object-typed property can be invoked.
    assert.strictEqual(await env.MyService.objectProperty.func(6, 4), 24);
    assert.strictEqual(
      await env.MyService.objectProperty.deeper.deepFunc(6, 3),
      2
    );
    assert.strictEqual(
      await env.MyService.objectProperty.counter5.increment(3),
      8
    );

    // Awaiting a property itself gets the value.
    assert.strictEqual(
      JSON.stringify(await env.MyService.nonFunctionProperty),
      '{"foo":123}'
    );
    assert.strictEqual(await env.MyService.objectProperty.someText, 'hello');
    {
      let counter = await env.MyService.objectProperty.counter5;
      assert.strictEqual(await counter.increment(3), 8);
      assert.strictEqual(await counter.increment(7), 15);
    }

    {
      let func = await env.MyService.objectProperty.func;
      assert.strictEqual(await func(3, 7), 21);
    }
    {
      let func = await env.MyService.getFunction();
      assert.strictEqual(await func(3, 6), 5);
      assert.strictEqual(await func.someProperty, 123);
    }
    {
      // Pipeline the function call.
      let func = env.MyService.getFunction();
      assert.strictEqual(await func(3, 6), 5);
      assert.strictEqual(await func.someProperty, 123);
    }

    // A property that returns a Promise will wait for the Promise.
    assert.strictEqual(await env.MyService.promiseProperty, 123);

    let sawFinally = false;
    assert.strictEqual(
      await env.MyService.promiseProperty.finally(() => {
        sawFinally = true;
      }),
      123
    );
    assert.strictEqual(sawFinally, true);

    // `fetch()` is special, the params get converted into a Request.
    let resp = await env.MyService.fetch('http://foo/', { method: 'POST' });
    assert.strictEqual(await resp.text(), 'method = POST, url = http://foo/');

    await assert.rejects(() => env.MyService.instanceMethod(), {
      name: 'TypeError',
      message:
        'The RPC receiver does not implement the method "instanceMethod".',
    });

    await assert.rejects(() => env.MyService.instanceObject.func(3), {
      name: 'TypeError',
      message:
        'The RPC receiver does not implement the method "instanceObject".',
    });

    await assert.rejects(() => env.MyService.instanceObject, {
      name: 'TypeError',
      message:
        'The RPC receiver does not implement the method "instanceObject".',
    });

    await assert.rejects(() => env.MyService.throwingProperty, {
      name: 'Error',
      message: 'PROPERTY THREW',
    });
    await assert.rejects(() => env.MyService.throwingMethod(), {
      name: 'Error',
      message: 'METHOD THREW',
    });

    await assert.rejects(() => env.MyService.rejectingPromiseProperty, {
      name: 'Error',
      message: 'REJECTED',
    });
    assert.strictEqual(
      await env.MyService.rejectingPromiseProperty.catch((err) => {
        assert.strictEqual(err.message, 'REJECTED');
        return 234;
      }),
      234
    );
    assert.strictEqual(
      await env.MyService.rejectingPromiseProperty.then(
        () => 432,
        (err) => {
          assert.strictEqual(err.message, 'REJECTED');
          return 234;
        }
      ),
      234
    );

    let getByName = (name) => {
      return env.MyService.getRpcMethodForTestOnly(name);
    };

    // Check getRpcMethodForTestOnly() actually works.
    assert.strictEqual(await getByName('twoArgsMethod')(2, 3), 18);

    // Check we cannot call reserved methods.
    await assert.rejects(() => getByName('constructor')(), {
      name: 'TypeError',
      message:
        "'constructor' is a reserved method and cannot be called over RPC.",
    });
    await assert.rejects(() => getByName('fetch')(), {
      name: 'TypeError',
      message: "'fetch' is a reserved method and cannot be called over RPC.",
    });

    // Check we cannot call methods of Object.
    await assert.rejects(() => getByName('toString')(), {
      name: 'TypeError',
      message: 'The RPC receiver does not implement the method "toString".',
    });
    await assert.rejects(() => getByName('hasOwnProperty')(), {
      name: 'TypeError',
      message:
        'The RPC receiver does not implement the method "hasOwnProperty".',
    });

    // Check we cannot access `env` or `ctx`.
    await assert.rejects(() => getByName('env')(), {
      name: 'TypeError',
      message: 'The RPC receiver does not implement the method "env".',
    });
    await assert.rejects(() => getByName('ctx')(), {
      name: 'TypeError',
      message: 'The RPC receiver does not implement the method "ctx".',
    });

    // Check what happens if we access something that's actually declared as a property on the
    // class. The difference in error message proves to us that `env` and `ctx` weren't visible at
    // all, which is what we want.
    await assert.rejects(() => getByName('nonFunctionProperty')(), {
      name: 'TypeError',
      message: '"nonFunctionProperty" is not a function.',
    });
    await assert.rejects(() => getByName('nonFunctionProperty').foo(), {
      name: 'TypeError',
      message: '"nonFunctionProperty.foo" is not a function.',
    });

    // Check that we can't access contents of a property that is a class but not derived from
    // RpcTarget.
    await assert.rejects(() => env.MyService.objectProperty.nonRpc.foo(), {
      name: 'TypeError',
      message: 'The RPC receiver does not implement the method "nonRpc".',
    });
    await assert.rejects(() => env.MyService.objectProperty.nonRpc.bar.baz(), {
      name: 'TypeError',
      message: 'The RPC receiver does not implement the method "nonRpc".',
    });
    await assert.rejects(() => env.MyService.objectProperty.nullPrototype.foo, {
      name: 'TypeError',
      message:
        'The RPC receiver does not implement the method "nullPrototype".',
    });

    // Extra-paranoid check that we can't access methods on env or ctx.
    await assert.rejects(
      () => env.MyService.objectProperty.env.MyService.noArgsMethod(),
      {
        name: 'TypeError',
        message: 'The RPC receiver does not implement the method "env".',
      }
    );
    await assert.rejects(() => env.MyService.objectProperty.ctx.waitUntil(), {
      name: 'TypeError',
      message: 'The RPC receiver does not implement the method "ctx".',
    });

    // Can't serialize instances of classes that aren't derived from RpcTarget.
    await assert.rejects(() => env.MyService.getNonRpcClass(), {
      name: 'DataCloneError',
      message:
        'Could not serialize object of type "NonRpcClass". This type does not support ' +
        'serialization.',
    });
    await assert.rejects(() => env.MyService.getNullPrototypeObject(), {
      name: 'DataCloneError',
      message:
        'Could not serialize object of type "Object". This type does not support ' +
        'serialization.',
    });
    // Socket transfer over RPC is only exercised in the socket (loopback) variant of this test.
    // The in-process variant can't sustain it: once getSocket() returns, the producer's request
    // context tears down (there is no persistent RPC session to hold it open), so the byte pump
    // feeding the transferred readable stops. The `socketTransfer` marker binding is present only in
    // js-rpc-socket-test.wd-test.
    if (env.socketTransfer) {
      // A Socket returned over RPC is transferred to the caller. Verify a real byte round-trip
      // through the reconstructed (transferred) socket: getSocket() connects to our connect()
      // handler which writes "hello" and closes, so reading to EOF must yield "hello".
      {
        const socket = await env.MyService.getSocket();

        // The `opened` metadata must survive the transfer: getSocket() connected to
        // 'localhost:1234', so the deserialized socket should report that as its remote address.
        const info = await socket.opened;
        assert.strictEqual(info.remoteAddress, 'localhost:1234');

        const dec = new TextDecoder();
        let result = '';
        for await (const chunk of socket.readable) {
          result += dec.decode(chunk, { stream: true });
        }
        result += dec.decode();
        assert.strictEqual(result, 'hello');
      }

      // Exercise the write direction through a transferred socket: getEchoSocket() connects to an
      // echo handler, so bytes we write must come back unchanged. This proves both socket.writable
      // and socket.readable survive the RPC transfer.
      {
        const socket = await env.MyService.getEchoSocket();
        await socket.opened;

        const enc = new TextEncoder();
        const dec = new TextDecoder();
        const writer = socket.writable.getWriter();
        await writer.write(enc.encode('ping'));
        await writer.close();

        let result = '';
        for await (const chunk of socket.readable) {
          result += dec.decode(chunk, { stream: true });
        }
        result += dec.decode();
        assert.strictEqual(result, 'ping');
      }
    }

    // A stateless entryponit method that never returns should fail due to PendingEvent tracking.
    await assert.rejects(() => env.MyService.neverReturn(), {
      name: 'Error',
      message:
        "The Workers runtime canceled this request because it detected that your Worker's code " +
        'had hung and would never generate a response. Refer to: ' +
        'https://developers.cloudflare.com/workers/observability/errors/',
    });

    {
      let map = await env.MyService.getMap();
      assert.strictEqual(map.get('foo'), 123);
      assert.strictEqual(map.get('bar'), 456);
      assert.strictEqual(map.get('baz'), undefined);
    }
  },
};

export let namedActorBinding = {
  async test(controller, env, ctx) {
    let id = env.MyActor.idFromName('foo');
    let stub = env.MyActor.get(id);

    assert.strictEqual(await stub.increment(5), 5);
    assert.strictEqual(await stub.increment(2), 7);
    assert.strictEqual(await stub.increment(8), 15);

    assert.strictEqual(await stub.doCallbackBlockingConcurrency(), 12345);
    assert.strictEqual(await stub.doCallbackTwiceBlockingConcurrency(), 12345);
  },
};

// Test that if the actor class doesn't extend `DurableObject`, we don't allow RPC.
export let actorWithoutExtendsRejectsRpc = {
  async test(controller, env, ctx) {
    let id = env.ActorNoExtends.idFromName('foo');
    let stub = env.ActorNoExtends.get(id);

    // fetch() works.
    let resp = await stub.fetch('http://foo');
    assert.strictEqual(await resp.text(), 'from ActorNoExtends');

    // RPC does not.
    await assert.rejects(() => stub.foo(), {
      name: 'TypeError',
      message:
        'The receiving Durable Object does not support RPC, because its class was not declared ' +
        'with `extends DurableObject`. In order to enable RPC, make sure your class ' +
        'extends the special class `DurableObject`, which can be imported from the module ' +
        '"cloudflare:workers".',
    });
  },
};

// Test calling the default export when it is a class.
export let defaultExportClass = {
  async test(controller, env, ctx) {
    let resp = await env.defaultExport.fetch('http://foo');
    assert.strictEqual(await resp.text(), 'default service 12');
  },
};

export let loopbackJsRpcTarget = {
  async test(controller, env, ctx) {
    {
      let counter = new MyCounter(4);
      let stub = new RpcStub(counter);
      assert.strictEqual(await stub.increment(5), 9);
      assert.strictEqual(await stub.increment(7), 16);

      assert.strictEqual(await stub.fetch(true, 123, 'baz'), '16 true 123 baz');

      assert.strictEqual(counter.disposed, false);
      stub[Symbol.dispose]();

      await assert.rejects(stub.increment(2), {
        name: 'Error',
        message: 'RPC stub used after being disposed.',
      });

      await counter.onDisposed();
      assert.strictEqual(counter.disposed, true);

      assert.strictEqual(stub instanceof RpcStub, true);
      assert.strictEqual(stub.increment instanceof RpcProperty, true);
      assert.strictEqual(stub.increment(1) instanceof RpcPromise, true);
      assert.strictEqual(env.MyService instanceof ServiceStub, true);
    }

    // In fact, RpcStubs can be created from any old object.
    {
      let stub = new RpcStub({
        sum(a, b) {
          return a + b;
        },
      });

      assert.strictEqual(await stub.sum(12, 34), 46);
    }

    // Or function.
    {
      let func = (a, b) => {
        return a + b;
      };
      func.ownProperty = 'hello';
      let stub = new RpcStub(func);

      assert.strictEqual(await stub(12, 34), 46);
      assert.strictEqual(await stub.ownProperty, 'hello');
    }

    // Or Proxy of an RpcTarget.
    {
      let counter = new MyCounter(4);
      let stub = new RpcStub(new Proxy(counter, {}));
      assert.strictEqual(await stub.increment(5), 9);
    }
  },
};

export let sendStubOverRpc = {
  async test(controller, env, ctx) {
    let stub = new RpcStub(new MyCounter(4));
    let stubDup = stub.dup();

    assert.strictEqual(await env.MyService.incrementCounter(stub, 5), 9);

    await assert.rejects(() => stub.increment(7), {
      name: 'Error',
      message: 'RPC stub used after being disposed.',
    });

    assert.strictEqual(await stubDup.increment(7), 16);

    let actor = env.MyActor.get(
      env.MyActor.idFromName('send-durable-object-stub')
    );
    assert.strictEqual(await env.MyService.incrementCounter(actor, 5), 5);
    assert.strictEqual(await actor.increment(7), 12);
  },
};

export let receiveStubOverRpc = {
  async test(controller, env, ctx) {
    let stub = await env.MyService.makeCounter(17);
    assert.strictEqual(await stub.increment(2), 19);
    assert.strictEqual(await stub.increment(-10), 9);

    // Do multiple concurrent calls, they should be delivered in the order in which they were made.
    let promise1 = stub.increment(6);
    let promise2 = stub.increment(4);
    let promise3 = stub.increment(3);
    assert.deepEqual(
      await Promise.all([promise1, promise2, promise3]),
      [15, 19, 22]
    );

    let actor = await env.MyService.getMyActor('receive-durable-object-stub');
    assert.strictEqual(await actor.increment(2), 2);
    assert.strictEqual(await actor.increment(6), 8);
  },
};

export let promisePipelining = {
  async test(controller, env, ctx) {
    assert.strictEqual(await env.MyService.makeCounter(12).increment(3), 15);
    assert.strictEqual(
      await env.MyService.getMyActor(
        'promise-pipeline-durable-object-stub'
      ).increment(3),
      3
    );

    assert.strictEqual(await env.MyService.getAnObject(5).foo, 128);
    assert.strictEqual(
      await env.MyService.getAnObject(5).counter.increment(7),
      12
    );
    assert.strictEqual(
      await env.MyService.getMyActorInObject(
        'promise-pipeline-durable-object-stub-wrapped'
      ).actor.increment(4),
      4
    );

    assert.rejects(() => env.MyService.oneArgMethod(5).foo(), {
      name: 'TypeError',
      message: 'The RPC receiver does not implement the method "foo".',
    });

    assert.rejects(() => env.MyService.getMap().foo(), {
      name: 'TypeError',
      message: 'The RPC receiver does not implement the method "foo".',
    });
  },
};

// A result that is not an object cannot be pipelined on. Calls made on it anyway fail as calls
// on an empty object do, whether the callee returned a pipeline for them to fail on, as a
// stateless Worker does, or returned none and is sent them again to fail, as a Durable Object
// may (`callPipelineOptional`). Calls pipelined on those fail with the same error.
export let pipeliningOnNonObject = {
  async test(controller, env, ctx) {
    const notImplemented = (name) => ({
      name: 'TypeError',
      message: `The RPC receiver does not implement the method "${name}".`,
    });

    const id = env.MyActor.idFromName('pipelining-on-non-object');
    const actor = env.MyActor.get(id);
    await assert.rejects(() => actor.increment(1).foo(), notImplemented('foo'));
    // The error is the object's own, however it was produced.
    await assert.rejects(
      () => actor.increment(1).foo(),
      (e) => e.remote === true && e.durableObjectId === id.toString()
    );
    // A method of the object is not a method of the number that it returned.
    await assert.rejects(
      () => actor.increment(1).increment(100),
      notImplemented('increment')
    );
    await assert.rejects(() => actor.increment(1).foo, notImplemented('foo'));
    await assert.rejects(
      () => actor.increment(1).foo.bar(),
      notImplemented('foo')
    );
    await assert.rejects(
      () => actor.increment(1).foo().bar(),
      notImplemented('foo')
    );
    await assert.rejects(
      () => actor.increment(1).foo().bar.baz(1, 2),
      notImplemented('foo')
    );
    await assert.rejects(() => actor.increment(1)(), {
      name: 'TypeError',
      message: '"(this)" is not a function.',
    });
    {
      const promise = actor.increment(1);
      const first = promise.foo();
      const second = promise.bar();
      assert.strictEqual(await promise, 9);
      await assert.rejects(() => first, notImplemented('foo'));
      await assert.rejects(() => second, notImplemented('bar'));
    }
    // A call that fails does not have a result to be without a pipeline. Calls pipelined on it
    // fail with its error.
    await assert.rejects(() => actor.throwingMethod().foo(), {
      name: 'Error',
      message: 'ACTOR METHOD THREW',
    });
    // Through a stub that a stateless Worker returned, the call is still made on the object.
    const stub = env.MyService.getMyActor('pipelining-on-non-object');
    await assert.rejects(() => stub.increment(1).foo(), notImplemented('foo'));

    await assert.rejects(
      () => env.MyService.oneArgMethod(5).foo(),
      notImplemented('foo')
    );
    await assert.rejects(
      () => env.MyService.getMap().foo(),
      notImplemented('foo')
    );
    await assert.rejects(
      () => env.MyService.oneArgMethod(5).foo,
      notImplemented('foo')
    );
    await assert.rejects(
      () => env.MyService.oneArgMethod(5).foo.bar(),
      notImplemented('foo')
    );
    await assert.rejects(
      () => env.MyService.oneArgMethod(5).foo().bar(),
      notImplemented('foo')
    );
    await assert.rejects(
      () => env.MyService.oneArgMethod(5).foo().bar.baz(1, 2),
      notImplemented('foo')
    );
    await assert.rejects(() => env.MyService.oneArgMethod(5)(), {
      name: 'TypeError',
      message: '"(this)" is not a function.',
    });

    // The call that was pipelined on still returns its result.
    const promise = env.MyService.oneArgMethod(5);
    const pipelined = promise.foo();
    assert.strictEqual(await promise, 60);
    await assert.rejects(() => pipelined, notImplemented('foo'));

    // A call pipelined on a property that an object lacks fails at the callee.
    await assert.rejects(
      () => env.MyService.getAnObject(5).nonexistent(),
      notImplemented('nonexistent')
    );
    assert.strictEqual(
      await env.MyService.getAnObject(5).counter.increment(7),
      12
    );
  },
};

// Test promise pipelining through a proxy.
export let promisePipeliningProxy = {
  async test(controller, env, ctx) {
    // Pipeline on a proxied call that just returns a stub.
    {
      let counter = env.MyServiceProxy.makeCounter(12);
      let promise1 = counter.increment(3);
      let promise2 = counter.increment(5);
      assert.strictEqual(await promise1, 15);
      assert.strictEqual(await promise2, 20);
    }

    // Pipeline on a proxied call that returns an object containing a stub.
    {
      let counter = env.MyServiceProxy.getAnObject(12).counter;
      let promise1 = counter.increment(3);
      let promise2 = counter.increment(5);
      assert.strictEqual(await promise1, 15);
      assert.strictEqual(await promise2, 20);
    }

    {
      let actor = env.MyServiceProxy.getMyActor(
        'promise-pipeline-proxy-durable-object-stub'
      );
      let promise1 = actor.increment(3);
      let promise2 = actor.increment(5);
      assert.strictEqual(await promise1, 3);
      assert.strictEqual(await promise2, 8);
    }

    // Pipeline on a proxied call that returns an object containing an object that contains a
    // stub. (This ensures that pipelining can traverse JsRpcProperty values.)
    {
      let counter = env.MyServiceProxy.getADeeperObject(12).box.value;
      let promise1 = counter.increment(3);
      let promise2 = counter.increment(5);
      assert.strictEqual(await promise1, 15);
      assert.strictEqual(await promise2, 20);
    }

    {
      let actor = env.MyServiceProxy.getMyActorInObject(
        'promise-pipeline-proxy-durable-object-stub-wrapped'
      ).actor;
      let promise1 = actor.increment(2);
      let promise2 = actor.increment(6);
      assert.strictEqual(await promise1, 2);
      assert.strictEqual(await promise2, 8);
    }
  },
};

export let disposal = {
  async test(controller, env, ctx) {
    // Call function that returns plain stub. Dispose it.
    {
      let counter = await env.MyService.makeCounter(12);
      assert.strictEqual(await counter.increment(3), 15);
      counter[Symbol.dispose]();
      await assert.rejects(counter.increment(2), {
        name: 'Error',
        message: 'RPC stub used after being disposed.',
      });
    }

    // Call function that returns an object containing a stub. The object has a dispose() method
    // added that disposes everything inside.
    {
      let obj = await env.MyService.getAnObject(5);
      assert.strictEqual(await obj.counter.increment(7), 12);

      obj[Symbol.dispose]();
      await assert.rejects(obj.counter.increment(2), {
        name: 'Error',
        message: 'RPC stub used after being disposed.',
      });
    }

    // Verify a capability passed as an RPC param receives the disposal callback.
    {
      let counter = new MyCounter(3);
      assert.strictEqual(await env.MyService.incrementCounter(counter, 5), 8);
      await counter.onDisposed();
      assert.strictEqual(counter.disposed, true);
    }

    // A more complex case with testDispose().
    {
      let counter = new MyCounter(3);
      let obj = await env.MyService.testDispose(counter);

      // The counter was able to be incremented during the call.
      assert.strictEqual(obj.count, 8);

      // But after the call, the stub is disposed.
      await assert.rejects(obj.incrementOriginal(), {
        name: 'Error',
        message: 'RPC stub used after being disposed.',
      });

      // The duplicate we created in the call still works though.
      assert.strictEqual(await obj.incrementDup(7), 15);

      // Also, the returned copy works.
      assert.strictEqual(await obj.counter.increment(4), 19);

      // But of course, disposing the return value overall breaks everything.
      obj[Symbol.dispose]();
      await assert.rejects(obj.counter.increment(2), {
        name: 'Error',
        message: 'RPC stub used after being disposed.',
      });
      await assert.rejects(obj.incrementDup(7), {
        name: 'Error',
        message: 'RPC stub used after being disposed.',
      });

      await counter.onDisposed();
      assert.strictEqual(counter.disposed, true);
    }

    // Test a leak situation.
    {
      let counter = new MyCounter(3);
      let obj = await env.MyService.leak(counter);

      // Give a chance for disposal to happen.
      await obj.noop();
      await scheduler.wait(10);

      // It should not have happened.
      assert.strictEqual(counter.disposed, false);

      // Even if we GC the leaked stub, still no disposal!
      gc();
      await scheduler.wait(10);
      assert.strictEqual(counter.disposed, false);

      // If we abort the server's I/O context, though, then the counter is disposed.
      await assert.rejects(obj.abort(), {
        name: 'RangeError',
        message: 'foo bar abort reason',
      });

      await counter.onDisposed();
      assert.strictEqual(counter.disposed, true);
    }

    // Test that a call which returns a plain object does not need to be disposed.
    // Historically, the callee context would not be torn down promptly.
    {
      let counter = new MyCounter(3);
      await env.MyService.leakButReturnPlainObject(counter);

      // Give a chance for disposal to happen. When running with a real socket, this involves
      // non-deterministic scheduling, and it can be relatively slower when running under ASAN etc.
      // so we'll try to dynamically adjust how much time we wait, up to 10s.
      for (let i = 0; i < 1000; i++) {
        if (counter.disposed) break;
        await scheduler.wait(10);
      }

      // It should have happened! A call that returns a plain object should NOT
      // require disposal to clean up its context!
      assert.strictEqual(counter.disposed, true);
    }
  },
};

export let crossContextSharingDoesntWork = {
  async test(controller, env, ctx) {
    // Test what happens if a JsRpcPromise or JsRpcProperty is shared cross-context. This is not
    // intended to work in general, but there are specific cases where it does work, and we should
    // avoid breaking those with future changes.

    // Sharing an RPC promise between contexts works as long as the promise returns a simple value
    // (with no I/O objects), since JsRpcPromise wraps a simple JS promise and we support sharing
    // JS promises.
    globalRpcPromise = env.MyServiceLocal.oneArgMethod(2);
    assert.strictEqual(await env.MyServiceLocal.tryUseGlobalRpcPromise(), 24);

    // Sharing a property of a service binding works, because the service  binding itself is not
    // tied to an I/O context. Awaiting the property actually initiates a new RPC session from
    // whatever context performed the await.
    globalRpcPromise = env.MyServiceLocal.nonFunctionProperty;
    assert.strictEqual(
      JSON.stringify(await env.MyServiceLocal.tryUseGlobalRpcPromise()),
      '{"foo":123}'
    );

    // OK, now let's look at cases that do NOT work. These all produce the same error.
    let _expectedError = {
      name: 'Error',
      message:
        'Cannot perform I/O on behalf of a different request. I/O objects (such as streams, ' +
        'request/response bodies, and others) created in the context of one request handler ' +
        "cannot be accessed from a different request's handler. This is a limitation of " +
        'Cloudflare Workers which allows us to improve overall performance.',
    };

    // A promise which resolves to a value that contains a stub. The stub cannot be used from a
    // different context.
    //
    // Note that the part that actually fails here is not awaiting the promise, but rather when
    // tryUseGlobalRpcPromise() tries to return the result, it tries to serialize the stub, but
    // it can't do that from the wrong context.
    globalRpcPromise = env.MyServiceLocal.makeCounter(12);

    await assert.rejects(() => env.MyServiceLocal.tryUseGlobalRpcPromise(), {
      name: 'Error',
      message:
        'Cannot perform I/O on behalf of a different request. I/O objects (such as streams, ' +
        'request/response bodies, and others) created in the context of one request handler ' +
        "cannot be accessed from a different request's handler. This is a limitation of " +
        'Cloudflare Workers which allows us to improve overall performance. (I/O type: Client)',
    });

    // Pipelining on someone else's promise straight-up doesn't work.
    await assert.rejects(
      () => env.MyServiceLocal.tryUseGlobalRpcPromisePipeline(),
      {
        name: 'Error',
        message:
          'Cannot perform I/O on behalf of a different request. I/O objects (such as streams, ' +
          'request/response bodies, and others) created in the context of one request handler ' +
          "cannot be accessed from a different request's handler. This is a limitation of " +
          'Cloudflare Workers which allows us to improve overall performance. ' +
          '(I/O type: JsRpcPromise)',
      }
    );

    // The same holds after the call rejects: pipelining from another request reports the
    // cross-request error, not the error the call rejected with.
    globalRpcPromise = env.MyServiceLocal.throwingMethod();
    await assert.rejects(globalRpcPromise, { message: 'METHOD THREW' });
    await assert.rejects(
      () => env.MyServiceLocal.tryUseGlobalRpcPromisePipeline(),
      {
        name: 'Error',
        message:
          'Cannot perform I/O on behalf of a different request. I/O objects (such as streams, ' +
          'request/response bodies, and others) created in the context of one request handler ' +
          "cannot be accessed from a different request's handler. This is a limitation of " +
          'Cloudflare Workers which allows us to improve overall performance. ' +
          '(I/O type: JsRpcPromise)',
      }
    );

    // Now let's try accessing a JsRpcProperty, where the property is NOT a direct property of a
    // top-level service binding. This works even less than a JsRpcPromise, since there's no inner
    // JS promise, it tries to create one on-demand, which fails because the parent object is
    // tied to the original I/O context.
    globalRpcPromise = env.MyServiceLocal.getAnObject(5).counter;

    await assert.rejects(() => env.MyServiceLocal.tryUseGlobalRpcPromise(), {
      name: 'Error',
      message:
        'Cannot perform I/O on behalf of a different request. I/O objects (such as streams, ' +
        'request/response bodies, and others) created in the context of one request handler ' +
        "cannot be accessed from a different request's handler. This is a limitation of " +
        'Cloudflare Workers which allows us to improve overall performance. (I/O type: Pipeline)',
    });

    await assert.rejects(
      () => env.MyServiceLocal.tryUseGlobalRpcPromisePipeline(),
      {
        name: 'Error',
        message:
          'Cannot perform I/O on behalf of a different request. I/O objects (such as streams, ' +
          'request/response bodies, and others) created in the context of one request handler ' +
          "cannot be accessed from a different request's handler. This is a limitation of " +
          'Cloudflare Workers which allows us to improve overall performance. ' +
          '(I/O type: JsRpcPromise)',
      }
    );
  },
};

export let waitUntilWorks = {
  async test(controller, env, ctx) {
    // Tests ctx.waitUntil
    {
      globalWaitUntilPromise = null;
      await env.MyServiceLocal.testWaitUntil();

      assert.ok(globalWaitUntilPromise instanceof Promise);
      await globalWaitUntilPromise;
    }

    // Tests `import { waitUntil } from 'cloudflare:workers` on WorkerEntrypoint
    {
      globalWaitUntilPromise = null;
      await env.MyServiceLocal.testImportedWaitUntil();

      assert.ok(globalWaitUntilPromise instanceof Promise);
      await globalWaitUntilPromise;
    }
  },
};

export let serializeRpcPromiseOrProprety = {
  async test(controller, env, ctx) {
    // What happens if we actually try to serialize a JsRpcPromise or JsRpcProperty? Let's make
    // sure these aren't, for instance, treated as functions because they are callable.

    let func = () => {
      return { x: 123 };
    };
    func.foo = { x: 456 };

    // If we directly return returning a JsRpcPromise, the system automatically awaits it on the
    // server side because it's a thenable.
    assert.deepEqual(await env.MyService.getRpcPromise(func), {
      x: 123,
    });

    // Pipelining also works.
    assert.strictEqual(await env.MyService.getRpcPromise(func).x, 123);

    // If a JsRpcPromise appears somewhere in the serialization tree, it'll just fail serialization.
    // NOTE: We could choose to make this work later.
    await assert.rejects(() => env.MyService.getNestedRpcPromise(func), {
      name: 'DataCloneError',
      message:
        'Could not serialize object of type "RpcPromise". This type does not support ' +
        'serialization.',
    });
    await assert.rejects(() => env.MyService.getNestedRpcPromise(func).value, {
      name: 'DataCloneError',
      message:
        'Could not serialize object of type "RpcPromise". This type does not support ' +
        'serialization.',
    });
    await assert.rejects(
      () => env.MyService.getNestedRpcPromise(func).value.x,
      {
        name: 'DataCloneError',
        message:
          'Could not serialize object of type "RpcPromise". This type does not support ' +
          'serialization.',
      }
    );

    // Things get a little weird when we return a stub which itself has properties that reflect
    // our RPC promise. If we await fetch the JsRpcPromise itself, this works, again because
    // somewhere along the line V8 says "oh look a thenable" and awaits it, before it can be
    // subject to serialization. That's fine.
    assert.deepEqual(
      await env.MyService.getRemoteNestedRpcPromise(func).value,
      { x: 123 }
    );
    await assert.rejects(
      () => env.MyService.getRemoteNestedRpcPromise(func).value.x,
      {
        name: 'TypeError',
        message: 'The RPC receiver does not implement the method "value".',
      }
    );

    // The story is similar for a JsRpcProperty -- though the implementation details differ.
    assert.deepEqual(await env.MyService.getRpcProperty(func), {
      x: 456,
    });
    assert.strictEqual(await env.MyService.getRpcProperty(func).x, 456);
    await assert.rejects(() => env.MyService.getNestedRpcProperty(func), {
      name: 'DataCloneError',
      message:
        'Could not serialize object of type "RpcProperty". This type does not support ' +
        'serialization.',
    });
    await assert.rejects(() => env.MyService.getNestedRpcProperty(func).value, {
      name: 'DataCloneError',
      message:
        'Could not serialize object of type "RpcProperty". This type does not support ' +
        'serialization.',
    });
    await assert.rejects(
      () => env.MyService.getNestedRpcProperty(func).value.x,
      {
        name: 'DataCloneError',
        message:
          'Could not serialize object of type "RpcProperty". This type does not support ' +
          'serialization.',
      }
    );

    assert.deepEqual(
      await env.MyService.getRemoteNestedRpcProperty(func).value,
      { x: 456 }
    );
    await assert.rejects(
      () => env.MyService.getRemoteNestedRpcProperty(func).value.x,
      {
        name: 'TypeError',
        message: 'The RPC receiver does not implement the method "value".',
      }
    );
    await assert.rejects(
      () => env.MyService.getRemoteNestedRpcProperty(func).value(),
      {
        name: 'TypeError',
        message: '"foo" is not a function.',
      }
    );
  },
};

export let streams = {
  async test(controller, env, ctx) {
    // Send WritableStream.
    {
      let { readable, writable } = new IdentityTransformStream();
      let promise = env.MyService.writeToStream(writable);
      let text = await new Response(readable).text();
      assert.strictEqual(text, 'foo, bar, baz!');
      await promise;
    }

    {
      const dec = new TextDecoder();
      let result = '';
      const { promise, resolve } = Promise.withResolvers();
      const writable = new WritableStream({
        write(chunk) {
          result += dec.decode(chunk, { stream: true });
        },
        close() {
          result += dec.decode();
          resolve();
        },
      });
      const p1 = env.MyService.writeToStream(writable);
      await promise;
      assert.strictEqual(result, 'foo, bar, baz!');
      await p1;
    }

    {
      // In this test, the remote side writes a chunk to the stream below, which throws
      // an error. Ideally the error would propagate back to the calling side so that the
      // remote knows the stream failed and can no longer be written to. The call to
      // writeToStreamExpectingError should throw because the error should be propagated
      // through the round trip.
      let _result = '';
      let writeCalled = 0;
      const writable = new WritableStream({
        write(chunk) {
          writeCalled++;
          throw new Error('boom');
        },
      });

      try {
        await env.MyService.writeToStreamExpectingError(writable);
        throw new Error('should have thrown');
      } catch (err) {
        assert.strictEqual(err.message, 'boom');
        // The write method should have been called once.
        assert.strictEqual(writeCalled, 1);
      }
    }

    {
      // In this test, the remote side aborts the writable stream it receives.
      // The abort should propagate such that the abort algorithm is called and the
      // writeToStreamAbort call should succeed. The error passed on to abort(reason)
      // should be the error that was given on the remote side when abort is called,
      // but we currently do not propagate the abort reason through. What ends up
      // happening is that the local stream is dropped with a generic cancelation
      // error.
      const { promise, resolve } = Promise.withResolvers();
      const writable = new WritableStream({
        write(chunk) {},
        abort(reason) {
          resolve(reason);
        },
      });
      await env.MyService.writeToStreamAbort(writable);
      const reason = await promise;
      // TODO(someday): The reason should be the error that was passed to abort on the
      // remote side, but we currently do not propagate this. We end up with a generic
      // disconnection error instead, which certainly not ideal.
      assert.strictEqual(
        reason.message,
        'WritableStream received over RPC was disconnected because the remote execution ' +
          'context has ended.'
      );
    }

    // TODO(someday): Is there any way to construct an encoded WritableStream? Only system
    //   streams can be encoded, but there's no API that returns an encoded WritableStream I think.

    // Send ReadableStream.
    {
      let { readable, writable } = new IdentityTransformStream();
      let promise = env.MyService.readFromStream(readable);

      let writer = writable.getWriter();
      let enc = new TextEncoder();
      await writer.write(enc.encode('foo, '));
      await writer.write(enc.encode('bar, '));
      await writer.write(enc.encode('baz!'));
      await writer.close();

      assert.strictEqual(await promise, 'foo, bar, baz!');
    }

    // Send a JS-backed ReadableStream.
    {
      let controller;
      let readable = new ReadableStream({
        start(c) {
          controller = c;
        },
      });
      let promise = env.MyService.readFromStream(readable);

      let enc = new TextEncoder();
      controller.enqueue(enc.encode('foo, '));
      controller.enqueue(enc.encode('bar, '));
      controller.enqueue(enc.encode('baz!'));
      controller.close();

      assert.strictEqual(await promise, 'foo, bar, baz!');
    }

    // Send streams that are locked.
    {
      let { readable, writable } = new IdentityTransformStream();

      let writer = writable.getWriter();
      let enc = new TextEncoder();
      writer.write(enc.encode('foo'));

      let reader = readable.getReader();

      assert.rejects(env.MyService.writeToStream(writable), {
        name: 'TypeError',
        message: 'The WritableStream has been locked to a writer.',
      });
      assert.rejects(env.MyService.readFromStream(readable), {
        name: 'TypeError',
        message: 'The ReadableStream has been locked to a reader.',
      });

      // Verify the streams still work.
      let dec = new TextDecoder();
      assert.strictEqual(dec.decode((await reader.read()).value), 'foo');

      writer.write(enc.encode('bar'));
      assert.strictEqual(dec.decode((await reader.read()).value), 'bar');

      writer.close();
      assert.strictEqual((await reader.read()).done, true);
    }

    // Receive ReadableStream.
    {
      let readable = await env.MyService.returnReadableStream();
      let text = await new Response(readable).text();
      assert.strictEqual(text, 'foo, bar, baz!');
    }

    // Receive multiple ReadableStreams.
    {
      let readables = await env.MyService.returnMultipleReadableStreams();
      assert.strictEqual(
        await new Response(readables[0]).text(),
        'foo, bar, baz!'
      );
      assert.strictEqual(
        await new Response(readables[1]).text(),
        'foo, bar, baz!'
      );
    }

    // Send ReadableStream, but fail to fully write it.
    {
      let { readable, writable } = new IdentityTransformStream();
      let promise = env.MyService.readFromStream(readable);

      let writer = writable.getWriter();
      let enc = new TextEncoder();
      await writer.write(enc.encode('foo, '));
      await writer.write(enc.encode('bar, '));
      await writer.write(enc.encode('baz!'));
      await writer.abort('foo');

      await assert.rejects(promise, {
        name: 'Error',
        // TODO(someday): Propagate the actual error.
        message: 'ReadableStream received over RPC disconnected prematurely.',
      });
    }

    // Send fixed-length ReadableStream.
    {
      let { readable, writable } = new FixedLengthStream(
        'foo, bar, baz!'.length
      );
      let promise = env.MyService.readFromStream(readable);

      let writer = writable.getWriter();
      let enc = new TextEncoder();
      await writer.write(enc.encode('foo, '));
      await writer.write(enc.encode('bar, '));
      await writer.write(enc.encode('baz!'));
      await writer.close();

      assert.strictEqual(await promise, 'foo, bar, baz!');
    }

    // Send an encoded ReadableStream
    {
      let gzippedResp = await env.self.fetch('http://foo/gzip');

      let text = await env.MyService.readFromStream(gzippedResp.body);

      assert.strictEqual(text, 'this text was gzipped');
    }

    // Round trip streams.
    {
      let { readable, writable } = new IdentityTransformStream();

      readable = await env.MyService.roundTrip(readable);
      writable = await env.MyService.roundTrip(writable);

      let readPromise = new Response(readable).text();

      let writer = writable.getWriter();
      let enc = new TextEncoder();
      await writer.write(enc.encode('foo, '));
      await writer.write(enc.encode('bar, '));
      await writer.write(enc.encode('baz!'));
      await writer.close();

      assert.strictEqual(await readPromise, 'foo, bar, baz!');
    }

    // Perform an HTTP request whose response uses a ReadableStream obtained over RPC.
    {
      let resp = await env.self.fetch('http://foo/stream-from-rpc');

      assert.strictEqual(await resp.text(), 'foo, bar, baz!');
    }

    // Same, but the stream has a known length and the response is gzip-encoded, so the body is
    // pumped by length into an encoder that must still be ended afterwards.
    {
      let resp = await env.self.fetch('http://foo/gzip-body-from-rpc');

      assert.strictEqual(resp.headers.get('Content-Encoding'), 'gzip');
      assert.strictEqual(await resp.text(), 'Response body!');
    }

    // When the producer of a stream obtained over RPC fails partway through, the response must
    // fail rather than end cleanly with truncated content. Depending on the transport, the failure
    // surfaces either from fetch() or from reading the body.
    await assert.rejects(async () => {
      let resp = await env.self.fetch('http://foo/aborted-stream-from-rpc');
      await resp.text();
    });
  },
};

export const rpcStreamLength = {
  async test(controller, env) {
    for (const text of ['', 'known remaining bytes']) {
      assert.deepStrictEqual(
        await env.MyService.inspectStreamLength(new Response(text).body),
        { length: String(text.length), text }
      );
      const returned = await env.MyService.roundTrip(new Response(text).body);
      const response = await env.self.fetch('http://foo/stream-length', {
        method: 'POST',
        body: returned,
      });
      assert.deepStrictEqual(await response.json(), {
        length: String(text.length),
        text,
      });
    }
  },
};

export let serializeHttpTypes = {
  async test(controller, env, ctx) {
    {
      let headers = await env.MyService.returnEmptyHeaders();
      assert.deepEqual([...headers], []);
    }

    {
      let headers = await env.MyService.returnHeaders();
      assert.strictEqual(headers instanceof Headers, true);

      // Awkwardly, there's actually no API to get the non-lowercased header names.
      assert.deepEqual(
        [...headers],
        [
          ['content-length', '123'],
          ['corge', '!@#'],
          ['foo', 'bar'],
          ['set-cookie', 'abc'],
          ['set-cookie', 'def'],
        ]
      );

      assert.deepEqual(headers.getSetCookie(), ['abc', 'def']);
    }

    {
      let req = await env.MyService.returnRequest();

      assert.strictEqual(req.url, 'http://my-url.com');
      assert.strictEqual(req.method, 'PUT');
      assert.strictEqual(req.headers.get('Accept-Encoding'), 'bazzip');
      assert.strictEqual(req.headers.get('Foo'), 'Bar');
      assert.strictEqual(req.redirect, 'manual');

      assert.strictEqual(await req.text(), 'Hello every body!');

      assert.deepEqual(req.cf, {
        abc: 123,
        hello: 'goodbye',
      });
    }

    {
      let req = await env.MyService.roundTrip(
        new Request('http://foo', { signal: AbortSignal.timeout(100) })
      );
      assert.strictEqual(req.url, 'http://foo');
      assert.ok(req.signal instanceof AbortSignal);
    }

    {
      let req = await env.MyService.returnResponse();

      assert.strictEqual(req.status, 404);
      assert.strictEqual(req.statusText, '');
      assert.strictEqual(req.headers.get('Content-Type'), 'abc');
      assert.deepEqual(req.cf, { foo: 123, bar: 'def' });

      assert.strictEqual(await req.text(), 'Response body!');
    }
  },
};

// A received Request or Response clones its `cf` with JSON.stringify(), which calls a `toJSON()`
// that `cf` inherits. It does that once the whole value has been read: while V8 reads a value, no
// JavaScript can run.
export let serializeRequestAndResponseCfWithToJson = {
  async test(controller, env, ctx) {
    // Made first, so that only the readers call toJSON().
    const request = new Request('http://foo', { cf: { abc: 123 } });
    const response = new Response('body', { cf: { foo: 'bar' } });
    let calls = 0;
    Object.defineProperty(Object.prototype, 'toJSON', {
      value() {
        calls++;
        return this;
      },
      writable: true,
      configurable: true,
    });
    let req;
    let res;
    try {
      req = await env.MyService.roundTrip(request);
      res = await env.MyService.roundTrip(response);
    } finally {
      delete Object.prototype.toJSON;
    }
    assert.deepEqual(req.cf, { abc: 123 });
    assert.deepEqual(res.cf, { foo: 'bar' });
    assert.strictEqual(await res.text(), 'body');
    assert.ok(calls > 0);
  },
};

export let serializeBlob = {
  async test(controller, env, ctx) {
    // Blob round-trips over RPC, both directly and nested in a plain object.
    let blob = await env.MyService.roundTrip(
      new Blob(['hello ', 'world'], { type: 'text/plain' })
    );
    assert.ok(blob instanceof Blob);
    assert.strictEqual(blob.type, 'text/plain');
    assert.strictEqual(await blob.text(), 'hello world');

    let doc = await env.MyService.roundTrip({
      name: 'doc.txt',
      blob: new Blob(['contents']),
    });
    assert.strictEqual(doc.name, 'doc.txt');
    assert.ok(doc.blob instanceof Blob);
    assert.strictEqual(await doc.blob.text(), 'contents');
  },
};

// Test that exceptions thrown from async native functions have a proper stack trace. (This is
// not specific to RPC but RPC is a convenient place to test it since we can easily define the
// callee to throw an exception.)
//
// Note that it's only a *local* stack trace of the client-side stack leading up to the call. The
// stack on the server side is not, at present, transmitted to the client.
export let testAsyncStackTrace = {
  async test(controller, env, ctx) {
    try {
      await env.MyService.throwingMethod();
    } catch (e) {
      // check that the custom property made it through
      assert.strictEqual(e.abc, 123);
      // verify a local stack trace was produced
      assert.strictEqual(e.stack.includes('at async Object.test'), true);
    }
  },
};

// Test that exceptions thrown over RPC have the .remote property.
export let testExceptionProperties = {
  async test(controller, env, ctx) {
    try {
      await env.MyService.throwingMethod();
    } catch (e) {
      assert.strictEqual(e.abc, 123);
      assert.strictEqual(e.remote, true);
      assert.strictEqual(e.message, 'METHOD THREW');
    }
  },
};

export let testDurableObjectExceptionProperties = {
  async test(controller, env, ctx) {
    let id = env.MyActor.idFromName('exception-properties');
    try {
      await env.MyActor.get(id).throwingMethod();
      assert.fail('expected actor RPC to throw');
    } catch (e) {
      assert.strictEqual(e.remote, true);
      assert.strictEqual(e.message, 'ACTOR METHOD THREW');
      assert.strictEqual(e.durableObjectId, id.toString());
    }

    try {
      await env.MyService.throwingMethod();
      assert.fail('expected service RPC to throw');
    } catch (e) {
      assert.strictEqual(e.remote, true);
      assert.strictEqual(e.durableObjectId, undefined);
    }
  },
};

// Test that get(), put(), and delete() are valid RPC method names, not hijacked by Fetcher.
export let canUseGetPutDelete = {
  async test(controller, env, ctx) {
    assert.strictEqual(await env.MyService.get(12), 13);
    assert.strictEqual(await env.MyService.put(5, 7), 12);
    assert.strictEqual(await env.MyService.delete(3), 2);
  },
};

// Test that stubs can still be used after logging them.
export let logging = {
  async test(controller, env, ctx) {
    let counter = new MyCounter(0);
    let stub = new RpcStub(counter);
    assert.strictEqual(await stub.increment(1), 1);
    assert.strictEqual(await stub.increment(1), 2);
    console.log(stub);
    assert.strictEqual(await stub.increment(1), 3);

    // A ServiceStub's RPC wildcard makes every property look like a method, `entries` included.
    // Inspecting the stub must not call it.
    const constructions = myServiceConstructions;
    inspect(env.MyServiceLocal);
    assert.strictEqual(await env.MyServiceLocal.oneArgMethod(1), 12);
    assert.strictEqual(myServiceConstructions, constructions + 1);
  },
};

export let proxiedRpcTarget = {
  async test(controller, env, ctx) {
    // Proxy RPC target.
    {
      let counter = new MyCounter(0);
      let proxy = new Proxy(counter, {
        get(target, prop, receiver) {
          if (prop == 'increment') {
            return (i) => target.increment(i + 123);
          } else {
            let result = target[prop];
            if (result instanceof Function) {
              result = result.bind(target);
            }
            return result;
          }
        },
      });

      await env.MyService.incrementCounter(proxy, 1);

      assert.strictEqual(counter.i, 124);
    }

    // Proxy plain object.
    {
      let counter = {
        i: 0,
        increment(i) {
          this.i += i;
        },
      };

      let proxy = new Proxy(counter, {
        get(target, prop, receiver) {
          if (prop == 'increment') {
            return (i) => target.increment(i + 123);
          } else {
            let result = target[prop];
            if (result instanceof Function) {
              result = result.bind(target);
            }
            return result;
          }
        },
      });

      await env.MyService.incrementCounter(proxy, 1);

      assert.strictEqual(counter.i, 124);
    }

    // Proxy function.
    {
      let func = (i) => {
        return i * 3;
      };
      func.ownProp = 123;
      let proxy = new Proxy(func, {
        apply(target, thisArg, argumentsList) {
          return target(...argumentsList) + 2;
        },
      });

      assert.strictEqual(await env.MyService.call(proxy, 2), 8);
      assert.strictEqual(await env.MyService.getProp(proxy, 'ownProp'), 123);

      // Try pipelining.
      assert.strictEqual(await env.MyService.identity(() => proxy)()(4), 14);
      assert.strictEqual(
        await env.MyService.identity(() => proxy)().ownProp,
        123
      );

      assert.strictEqual(
        await env.MyService.identity(() => ({ x: proxy }))().x(4),
        14
      );
      assert.strictEqual(
        await env.MyService.identity(() => ({ x: proxy }))().x.ownProp,
        123
      );
    }

    // Proxy RPC target that is callable.
    {
      let counter = new MyCounter(0);

      // We make the proxy target be a function so that it is callable, but we implement
      // getPrototypeOf() to make it appear to implement RpcTarget.
      let func = (i) => i * 11;
      func.ownProp = 123;
      let proxy = new Proxy(func, {
        get(target, prop, receiver) {
          if (prop == 'increment') {
            return (i) => counter.increment(i + 123);
          } else if (prop == 'ownProp') {
            return target.ownProp;
          } else {
            let result = counter[prop];
            if (result instanceof Function) {
              result = result.bind(counter);
            }
            return result;
          }
        },
        has(target, prop) {
          return prop in counter || prop === 'ownProp';
        },
        getPrototypeOf(target) {
          return Object.getPrototypeOf(counter);
        },
      });

      // We can call it.
      assert.strictEqual(await env.MyService.call(proxy, 3), 33);

      // We *cannot* access own properties of the function.
      assert.rejects(() => env.MyService.getProp(proxy, 'ownProp'), {
        name: 'TypeError',
        message: 'The RPC receiver does not implement the method "ownProp".',
      });

      // We *can* access prototype properties, becaues it's an RpcTarget.
      await env.MyService.incrementCounter(proxy, 1);
      assert.strictEqual(counter.i, 124);

      // Try pipelined calls.
      assert.strictEqual(
        await env.MyService.identity(() => proxy)().increment(3),
        250
      );
      assert.strictEqual(
        await env.MyService.identity(() => ({ p: proxy }))().p.increment(4),
        377
      );
    }

    // Can't proxy a class that doesn't extend `RpcTarget`.
    {
      let nonRpc = new NonRpcClass();
      let proxy = new Proxy(nonRpc, {
        get(target, prop, receiver) {
          if (prop == 'increment') {
            return (i) => target.increment(i + 123);
          } else {
            let result = target[prop];
            if (result instanceof Function) {
              result = result.bind(target);
            }
            return result;
          }
        },
      });

      await assert.rejects(() => env.MyService.incrementCounter(proxy, 1), {
        name: 'DataCloneError',
        message:
          'Proxy could not be serialized because it is not a valid RPC receiver type. The ' +
          'Proxy must emulate either a plain object or an RpcTarget, as indicated by the ' +
          "Proxy's prototype chain.",
      });
    }

    // Can't proxy an RpcTarget if we've overridden the prototype to say it's something else.
    {
      let counter = new MyCounter(0);
      let proxy = new Proxy(counter, {
        getPrototypeOf(target) {
          return NonRpcClass.prototype;
        },
      });

      await assert.rejects(() => env.MyService.incrementCounter(proxy, 1), {
        name: 'DataCloneError',
        message:
          'Proxy could not be serialized because it is not a valid RPC receiver type. The ' +
          'Proxy must emulate either a plain object or an RpcTarget, as indicated by the ' +
          "Proxy's prototype chain.",
      });
    }

    // CAN proxy a class that doesn't extend `RpcTarget` if we fake the prototype.
    {
      let nonRpc = new NonRpcClass();
      let proxy = new Proxy(nonRpc, {
        getPrototypeOf(target) {
          return RpcTarget.prototype;
        },
      });

      await env.MyService.incrementCounter(proxy, 321);
      assert.strictEqual(nonRpc.i, 321);
    }
  },
};

// Test that we can construct a WorkerEntrypoint
export class MyEntrypoint extends WorkerEntrypoint {
  rpcFunc() {
    return 'hello from entrypoint';
  }
}
function constructEntrypoint(cls, env) {
  return new cls({ waitUntil: () => {} }, env);
}
export let testConstructEntrypoint = {
  async test(controller, env, ctx) {
    const constructed = constructEntrypoint(MyEntrypoint, env);
    assert.strictEqual(await constructed.rpcFunc(), 'hello from entrypoint');
  },
};

// Test that calls to an RpcTarget made after the context is aborted don't get delivered.
export let portAbortCall = {
  async test(controller, env, ctx) {
    {
      let id = env.MyActor.newUniqueId();
      let actor = env.MyActor.get(id);
      let stub = await actor.makePostAbortCallTester();

      let hangPromise = stub.hang();
      assert.strictEqual(await stub.ping(), 'pong');
      let abortPromise = stub.abort();
      let pingPromise = stub.ping();

      await assert.rejects(abortPromise, {
        name: 'Error',
        message: 'test aborted by abort()',
      });
      await assert.rejects(pingPromise, {
        name: 'Error',
        message: 'test aborted by abort()',
      });
      await assert.rejects(hangPromise, {
        name: 'Error',
        message: 'test aborted by abort()',
      });
      // TODO(bug): This should propagate the abort reason.
      await assert.rejects(stub.ping(), {
        name: 'Error',
        message:
          'The execution context which hosts this callback is no longer running.',
      });
      await assert.rejects(actor.increment(2), {
        name: 'Error',
        message: 'test aborted by abort()',
      });
    }

    // Start over with a new stub, this time use failCriticalSection() to break the actor. As of
    // this writing, this differs significantly from plain `abort()` in that
    // `IoContext::abortException` never gets set, since `IoContext::abort()` is not directly
    // called, but instead the exception is joined into the on-abort promise.
    {
      let id = env.MyActor.newUniqueId();
      let actor = env.MyActor.get(id);
      let stub = await actor.makePostAbortCallTester();

      let hangPromise = stub.hang();
      assert.strictEqual(await stub.ping(), 'pong');
      let failPromise = stub.failCriticalSection();
      let pingPromise = stub.ping();

      await assert.rejects(failPromise, {
        name: 'Error',
        message: 'test broken critical section',
      });
      await assert.rejects(pingPromise, {
        name: 'Error',
        message: 'test broken critical section',
      });
      await assert.rejects(hangPromise, {
        name: 'Error',
        message: 'test broken critical section',
      });
      // TODO(bug): This should propagate the abort reason.
      await assert.rejects(stub.ping(), {
        name: 'Error',
        message:
          'The execution context which hosts this callback is no longer running.',
      });
      await assert.rejects(actor.increment(2), {
        name: 'Error',
        message: 'test broken critical section',
      });
    }
  },
};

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

export let sendServiceStubOverRpc = {
  async test(controller, env, ctx) {
    {
      let greeter = await env.GreeterFactory.makeGreeter('Yo');
      assert.strictEqual(await greeter.greet('Alice'), 'Yo, Alice!');
    }

    // Test that we can pipeline on service stubs.
    {
      let greeter = env.GreeterFactory.makeGreeter('Yo');
      assert.strictEqual(await greeter.greet('Alice'), 'Yo, Alice!');
    }

    // Pipelining works a little differently when the service stub is returned as the top-level
    // value vs. an inner value, so test an inner value too.
    {
      let greeter = env.GreeterFactory.makeGreeterWrapped('Yo').greeter;
      assert.strictEqual(await greeter.greet('Alice'), 'Yo, Alice!');
    }
  },
};

// Make sure that calls are delivered in e-order, even in the presence of pushed externals.
export let eOrderTest = {
  async test(controller, env, ctx) {
    let abortController = new AbortController();
    let abortSignal = abortController.signal;

    let _readableController;
    let readableStream = new ReadableStream({
      start(c) {
        _readableController = c;
      },
    });

    let stub = await env.MyService.makeCounter(0);

    let promises = [];
    promises.push(stub.increment(1));
    promises.push(stub.increment(1));
    promises.push(stub.increment(1, abortSignal));
    promises.push(stub.increment(1));
    promises.push(stub.increment(1, readableStream));
    promises.push(stub.increment(1));

    let results = await Promise.all(promises);

    assert.deepEqual(results, [1, 2, 3, 4, 5, 6]);
  },
};

// Regression test for AUTOVULN-CLOUDFLARE-WORKERD-297:
// Unbounded JsRpcProperty parent chain causes native stack overflow
// (SIGSEGV) on destruction. Building a deep chain of pipelined
// property accesses must be rejected once the depth exceeds
// MAX_PROPERTY_DEPTH (64).
export let stubDepthLimitTest = {
  async test() {
    // Create a local RPC stub wrapping a plain object.
    let stub = new RpcStub({});

    // Build a chain of pipelined property accesses. Before the fix,
    // this would create an unbounded linked list of native
    // JsRpcProperty objects whose recursive destruction overflows
    // the native stack. After the fix, getProperty() throws a
    // TypeError once depth >= 64.
    let p = stub;
    let threw = false;
    let depthReached = 0;
    try {
      for (let i = 0; i < 100; i++) {
        p = p.x;
        depthReached = i + 1;
      }
    } catch (e) {
      threw = true;
      assert.ok(
        e instanceof TypeError,
        `Expected TypeError, got ${e.constructor.name}: ${e.message}`
      );
      assert.ok(
        e.message.includes('too deep'),
        `Expected error message about "too deep", got: ${e.message}`
      );
    }

    assert.ok(
      threw,
      'Expected TypeError to be thrown at depth limit, ' +
        `but reached depth ${depthReached} without error`
    );
    // The depth limit is 64, so we should have reached at least 64
    // before the throw.
    assert.ok(
      depthReached >= 64,
      `Expected to reach at least depth 64, only reached ${depthReached}`
    );
    // And we should NOT have reached 100 (the full loop).
    assert.ok(
      depthReached < 100,
      'Should not have reached depth 100 without error'
    );
  },
};

// Test connection string override via mapVirtualHost().
export let mapVirtualHostIdempotent = {
  async test(controller, env, ctx) {
    let host1 = ctx.mapVirtualHost(env.MyService, 5432);
    assert.ok(typeof host1 === 'string');
    assert.match(host1, /^[0-9a-f]{32}\.workers\.alt:5432$/);

    // Once the override is installed, it doesn't change in future calls.
    let host2 = ctx.mapVirtualHost(env.MyService, 1234);
    assert.strictEqual(host1, host2);

    // Different fetchers should be assigned distinct virtual hosts.
    let host3 = ctx.mapVirtualHost(env.self, 5432);
    assert.notStrictEqual(host1, host3);
  },
};

export let mapVirtualHostConnect = {
  async test(controller, env, ctx) {
    // Test that we can connect to the magic host obtained via mapVirtualHost().
    let magicHost = ctx.mapVirtualHost(env.MyService, 5432);
    assert.ok(typeof magicHost === 'string');
    assert.match(magicHost, /^[0-9a-f]{32}\.workers\.alt:5432$/);

    let socket = await connect(magicHost);
    await socket.opened;
    const dec = new TextDecoder();
    let result = '';
    for await (const chunk of socket.readable) {
      result += dec.decode(chunk, { stream: true });
    }
    result += dec.decode();
    assert.strictEqual(result, 'hello');
    await socket.closed;
  },
};

export let mapVirtualHostSerialization = {
  async test(controller, env, ctx) {
    // A fetcher with a connection-string override can still be serialized over RPC and remains
    // usable for RPC on the other side.
    let greeter = await env.GreeterFactory.makeGreeter('Yo');
    let magicHost = ctx.mapVirtualHost(greeter, 5432);
    assert.strictEqual(await greeter.greetThrough(greeter), 'Yo, foo!');

    // A fetcher that was serialized and passed over jsRpc does not remember the magic host it was
    // set up with before
    let magicHostSerial = await greeter.mapVirtualHost(greeter, 5432);
    assert.notStrictEqual(magicHost, magicHostSerial);
  },
};
