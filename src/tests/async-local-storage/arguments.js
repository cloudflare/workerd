// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Receiver checks and argument conversions, in JSG's order and with its
// messages.
import { AsyncLocalStorage, AsyncResource } from 'node:async_hooks';
import { deepStrictEqual, strictEqual, throws } from 'node:assert';
import { usingTsImpl } from 'which-impl';

const kIllegalInvocation = {
  name: 'TypeError',
  message:
    'Illegal invocation: function called with incorrect `this` reference. ' +
    'See https://developers.cloudflare.com/workers/observability/errors/' +
    '#illegal-invocation-errors for details.',
};

function notOfType(type, method, index, expected) {
  return {
    name: 'TypeError',
    message: `Failed to execute '${method}' on '${type}': parameter ${index} is not of type '${expected}'.`,
  };
}

function notOfTypeInConstructor(type, index, expected) {
  return {
    name: 'TypeError',
    message: `Failed to construct '${type}': constructor parameter ${index} is not of type '${expected}'.`,
  };
}

const notFunctions = [undefined, null, 1, 'x', {}, Symbol('s'), 1n];

export const calledWithoutNew = {
  test() {
    for (const C of [AsyncLocalStorage, AsyncResource]) {
      throws(() => C(), {
        name: 'TypeError',
        message: `Failed to construct '${C.name}': Please use the 'new' operator, this object constructor cannot be called as a function.`,
      });
    }
  },
};

// Every member checks its receiver before it looks at an argument.
export const receivers = {
  test() {
    const als = AsyncLocalStorage.prototype;
    const ar = AsyncResource.prototype;
    const nameGetter = Object.getOwnPropertyDescriptor(als, 'name').get;
    for (const receiver of [undefined, null, {}, als, new AsyncResource()]) {
      throws(() => als.getStore.call(receiver), kIllegalInvocation);
      throws(() => als.run.call(receiver), kIllegalInvocation);
      throws(() => als.exit.call(receiver), kIllegalInvocation);
      throws(() => als.enterWith.call(receiver), kIllegalInvocation);
      throws(() => als.disable.call(receiver), kIllegalInvocation);
      throws(() => nameGetter.call(receiver), kIllegalInvocation);
    }
    for (const receiver of [undefined, null, {}, ar, new AsyncLocalStorage()]) {
      throws(() => ar.bind.call(receiver), kIllegalInvocation);
      throws(() => ar.runInAsyncScope.call(receiver), kIllegalInvocation);
      throws(() => ar.asyncId.call(receiver), kIllegalInvocation);
      throws(() => ar.triggerAsyncId.call(receiver), kIllegalInvocation);
      throws(() => ar.emitDestroy.call(receiver), kIllegalInvocation);
    }
    // Static methods take any receiver.
    strictEqual(typeof AsyncLocalStorage.bind.call(null, () => {}), 'function');
    strictEqual(typeof AsyncLocalStorage.snapshot.call(1), 'function');
    strictEqual(
      typeof AsyncResource.bind.call(undefined, () => {}),
      'function'
    );
  },
};

// A jsg::Function parameter is named 'function', a v8::Local<v8::Function> one
// 'Function'.
export const callbacks = {
  test() {
    const als = new AsyncLocalStorage();
    const resource = new AsyncResource('x');
    for (const value of notFunctions) {
      throws(
        () => als.run(1, value),
        notOfType('AsyncLocalStorage', 'run', 2, 'function')
      );
      throws(
        () => als.exit(value),
        notOfType('AsyncLocalStorage', 'exit', 1, 'function')
      );
      throws(
        () => AsyncLocalStorage.bind(value),
        notOfType('AsyncLocalStorage', 'bind', 1, 'Function')
      );
      throws(() => AsyncLocalStorage.snapshot()(value), {
        name: 'TypeError',
        message: 'The first argument must be a function',
      });
      throws(
        () => AsyncResource.bind(value),
        notOfType('AsyncResource', 'bind', 1, 'Function')
      );
      throws(
        () => resource.bind(value),
        notOfType('AsyncResource', 'bind', 1, 'Function')
      );
      throws(
        () => resource.runInAsyncScope(value),
        notOfType('AsyncResource', 'runInAsyncScope', 1, 'function')
      );
    }
  },
};

// The store is a required v8::Local<v8::Value>: it may be undefined, but not
// left out. It is converted before the callback.
export const missingValues = {
  test() {
    const als = new AsyncLocalStorage();
    throws(() => als.run(), notOfType('AsyncLocalStorage', 'run', 1, 'Value'));
    strictEqual(
      als.run(undefined, () => 'ran'),
      'ran'
    );
    throws(
      () => als.enterWith(),
      notOfType('AsyncLocalStorage', 'enterWith', 1, 'Value')
    );
    throws(() => als.enterWith(undefined), {
      name: 'Error',
      message: 'asyncLocalStorage.enterWith() is not implemented',
    });
    throws(() => als.disable(), {
      name: 'Error',
      message: 'asyncLocalStorage.disable() is not implemented',
    });
  },
};

// The errors are the same, but the stack of one the TypeScript classes throw
// starts in node-internal:async_local_storage rather than at the caller.
export const errorStacks = {
  test() {
    const als = new AsyncLocalStorage();
    let error;
    try {
      als.run(1, 2);
    } catch (e) {
      error = e;
    }
    const firstFrame = error.stack.split('\n')[1];
    strictEqual(
      firstFrame.includes('node-internal:async_local_storage'),
      usingTsImpl,
      firstFrame
    );
  },
};

// The options are a JSG_STRUCT: undefined, null or any object, with the name
// converted to a string.
export const asyncLocalStorageOptions = {
  test() {
    const read = (options) => {
      const als = new AsyncLocalStorage(options);
      return [als.name, als.getStore()];
    };
    deepStrictEqual(read(), ['', undefined]);
    deepStrictEqual(read(undefined), ['', undefined]);
    deepStrictEqual(read(null), ['', undefined]);
    deepStrictEqual(read({}), ['', undefined]);
    deepStrictEqual(read([]), ['', undefined]);
    deepStrictEqual(
      read(() => {}),
      ['', undefined]
    );
    deepStrictEqual(read({ name: 1 }), ['1', undefined]);
    deepStrictEqual(read({ name: null }), ['null', undefined]);
    deepStrictEqual(read({ name: { toString: () => 'T' } }), ['T', undefined]);
    deepStrictEqual(read({ defaultValue: 5 }), ['', 5]);
    deepStrictEqual(read({ defaultValue: undefined }), ['', undefined]);
    for (const options of [1, 'x', true, Symbol('s'), 1n]) {
      throws(
        () => new AsyncLocalStorage(options),
        notOfTypeInConstructor(
          'AsyncLocalStorage',
          1,
          'AsyncLocalStorageOptions'
        )
      );
    }
    throws(() => new AsyncLocalStorage({ name: Symbol('s') }), {
      name: 'TypeError',
      message: 'Cannot convert a Symbol value to a string',
    });
    // The fields are read in declaration order, each once.
    const reads = [];
    new AsyncLocalStorage({
      get name() {
        reads.push('name');
        return 'n';
      },
      get defaultValue() {
        reads.push('defaultValue');
        return 1;
      },
    });
    deepStrictEqual(reads, ['defaultValue', 'name']);
  },
};

export const asyncResourceArguments = {
  test() {
    for (const type of [undefined, 'x', 1, null, {}]) {
      strictEqual(new AsyncResource(type).asyncId(), 0);
    }
    throws(() => new AsyncResource(Symbol('s')), {
      name: 'TypeError',
      message: 'Cannot convert a Symbol value to a string',
    });
    new AsyncResource('x', undefined);
    new AsyncResource('x', null);
    new AsyncResource('x', {});
    new AsyncResource('x', { triggerAsyncId: undefined });
    throws(() => new AsyncResource('x', { triggerAsyncId: 1 }), {
      name: 'Error',
      message: "The 'triggerAsyncId' field on 'Options' is not implemented.",
    });
    for (const options of [1, 'x', true]) {
      throws(
        () => new AsyncResource('x', options),
        notOfTypeInConstructor('AsyncResource', 2, 'Options')
      );
    }
    // The type is converted after the function is checked.
    throws(
      () => AsyncResource.bind(1, Symbol('s')),
      notOfType('AsyncResource', 'bind', 1, 'Function')
    );
    throws(() => AsyncResource.bind(() => {}, Symbol('s')), {
      name: 'TypeError',
      message: 'Cannot convert a Symbol value to a string',
    });
  },
};
