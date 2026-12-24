// Copyright (c) 2024 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0
import assert from 'node:assert';
import { waitUntil, WorkerEntrypoint, RpcStub } from 'cloudflare:workers';
import { connect } from 'cloudflare:sockets';
import { inspect } from 'node:util';
import { MyCounter, MyService, localState } from './js-rpc-test-target.js';

// Re-export MyService so MyServiceLocal runs in the test worker's isolate.
export { MyService };

try {
  waitUntil(null);
  throw new Error('This should have thrown');
} catch (error) {
  assert.match(
    error.message,
    /Disallowed operation called within global scope./
  );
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

export let crossContextSharingDoesntWork = {
  async test(controller, env, ctx) {
    // Test what happens if a JsRpcPromise or JsRpcProperty is shared cross-context. This is not
    // intended to work in general, but there are specific cases where it does work, and we should
    // avoid breaking those with future changes.

    // Sharing an RPC promise between contexts works as long as the promise returns a simple value
    // (with no I/O objects), since JsRpcPromise wraps a simple JS promise and we support sharing
    // JS promises.
    localState.rpcPromise = env.MyServiceLocal.oneArgMethod(2);
    assert.strictEqual(await env.MyServiceLocal.tryUseGlobalRpcPromise(), 24);

    // Sharing a property of a service binding works, because the service  binding itself is not
    // tied to an I/O context. Awaiting the property actually initiates a new RPC session from
    // whatever context performed the await.
    localState.rpcPromise = env.MyServiceLocal.nonFunctionProperty;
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
    localState.rpcPromise = env.MyServiceLocal.makeCounter(12);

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
    localState.rpcPromise = env.MyServiceLocal.throwingMethod();
    await assert.rejects(localState.rpcPromise, { message: 'METHOD THREW' });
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
    localState.rpcPromise = env.MyServiceLocal.getAnObject(5).counter;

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
      localState.waitUntilPromise = null;
      await env.MyServiceLocal.testWaitUntil();

      assert.ok(localState.waitUntilPromise instanceof Promise);
      await localState.waitUntilPromise;
    }

    // Tests `import { waitUntil } from 'cloudflare:workers` on WorkerEntrypoint
    {
      localState.waitUntilPromise = null;
      await env.MyServiceLocal.testImportedWaitUntil();

      assert.ok(localState.waitUntilPromise instanceof Promise);
      await localState.waitUntilPromise;
    }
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
    const constructions = localState.myServiceConstructions;
    inspect(env.MyServiceLocal);
    assert.strictEqual(await env.MyServiceLocal.oneArgMethod(1), 12);
    assert.strictEqual(localState.myServiceConstructions, constructions + 1);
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
