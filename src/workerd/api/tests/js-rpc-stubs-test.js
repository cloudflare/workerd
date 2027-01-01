// Copyright (c) 2024 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0
import assert from 'node:assert';
import {
  RpcPromise,
  RpcProperty,
  RpcStub,
  RpcTarget,
  ServiceStub,
} from 'cloudflare:workers';
import { MyCounter, NonRpcClass } from './js-rpc-test-target.js';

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
      // TODO(bug): This should propagate the abort reason. The error must at least be marked
      // as a Durable Object reset, so callers know to get a new RpcTarget without comparing
      // the message.
      await assert.rejects(stub.ping(), (err) => {
        assert.strictEqual(err.name, 'Error');
        assert.strictEqual(
          err.message,
          'The execution context which hosts this callback is no longer running.'
        );
        assert.strictEqual(err.durableObjectReset, true);
        assert.strictEqual(err.retryable, undefined);
        return true;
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
      // TODO(bug): This should propagate the abort reason. The error must at least be marked
      // as a Durable Object reset, so callers know to get a new RpcTarget without comparing
      // the message.
      await assert.rejects(stub.ping(), (err) => {
        assert.strictEqual(err.name, 'Error');
        assert.strictEqual(
          err.message,
          'The execution context which hosts this callback is no longer running.'
        );
        assert.strictEqual(err.durableObjectReset, true);
        assert.strictEqual(err.retryable, undefined);
        return true;
      });
      await assert.rejects(actor.increment(2), {
        name: 'Error',
        message: 'test broken critical section',
      });
    }
  },
};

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
