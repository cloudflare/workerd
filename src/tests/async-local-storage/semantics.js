// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// What run(), exit(), getStore(), bind(), snapshot() and AsyncResource do
// synchronously: which store is current, the receiver and arguments callbacks
// get, and the shape of the functions bind() and snapshot() return.
import { AsyncLocalStorage, AsyncResource } from 'node:async_hooks';
import { deepStrictEqual, strictEqual, throws } from 'node:assert';

export const runAndGetStore = {
  test() {
    const als = new AsyncLocalStorage();
    const other = new AsyncLocalStorage();
    strictEqual(als.getStore(), undefined);
    const store = {};
    strictEqual(
      als.run(store, () => {
        strictEqual(als.getStore(), store);
        strictEqual(other.getStore(), undefined);
        return other.run(2, () => [als.getStore(), other.getStore()]);
      })[1],
      2
    );
    strictEqual(als.getStore(), undefined);
    strictEqual(
      als.run(1, () => als.run(2, () => als.getStore())),
      2
    );
    // Many stores in one frame, beyond the frame's inline slots.
    const many = Array.from({ length: 5 }, () => new AsyncLocalStorage());
    const nest = (i) =>
      i === many.length
        ? many.map((s) => s.getStore())
        : many[i].run(i, () => nest(i + 1));
    deepStrictEqual(nest(0), [0, 1, 2, 3, 4]);
  },
};

export const callbackReceiverAndArguments = {
  test() {
    const als = new AsyncLocalStorage();
    strictEqual(
      als.run(1, function () {
        return this;
      }),
      globalThis
    );
    deepStrictEqual(
      als.run(1, (...args) => args, 1, 2, 3),
      [1, 2, 3]
    );
    strictEqual(
      als.run(1, (...args) => args.length),
      0
    );
    strictEqual(
      als.exit(function () {
        return this;
      }),
      globalThis
    );
    deepStrictEqual(
      als.exit((...args) => args, 'a'),
      ['a']
    );
  },
};

// The prior store is current again after the callback, whether it returns or
// throws.
export const throwsRestore = {
  test() {
    const als = new AsyncLocalStorage();
    als.run('outer', () => {
      throws(
        () =>
          als.run('inner', () => {
            throw new RangeError('x');
          }),
        RangeError
      );
      strictEqual(als.getStore(), 'outer');
      throws(
        () =>
          als.exit(() => {
            throw new RangeError('y');
          }),
        RangeError
      );
      strictEqual(als.getStore(), 'outer');
    });
    strictEqual(als.getStore(), undefined);
  },
};

// exit() stores undefined, which hides the default value too.
export const exitAndDefaults = {
  test() {
    const als = new AsyncLocalStorage({ defaultValue: 'default' });
    strictEqual(als.getStore(), 'default');
    strictEqual(
      als.run(undefined, () => als.getStore()),
      undefined
    );
    strictEqual(
      als.run(1, () => als.exit(() => als.getStore())),
      undefined
    );
    strictEqual(
      als.exit(() => als.getStore()),
      undefined
    );
    strictEqual(
      als.run(1, () => als.exit(() => als.run(2, () => als.getStore()))),
      2
    );
  },
};

export const boundFunctions = {
  test() {
    const als = new AsyncLocalStorage();
    const bound = als.run(9, () =>
      AsyncLocalStorage.bind(function (a, b) {
        return [this, als.getStore(), a, b];
      })
    );
    strictEqual(bound.name, '');
    strictEqual(bound.length, 0);
    deepStrictEqual(Object.keys(bound), []);
    deepStrictEqual(bound.call({}, 1, 2), [globalThis, 9, 1, 2]);
    strictEqual(als.getStore(), undefined);
    // They are constructible, and `new` makes an object of their own prototype.
    const constructible = AsyncLocalStorage.bind(function () {});
    const made = new constructible();
    strictEqual(Object.getPrototypeOf(made), constructible.prototype);
    deepStrictEqual(Reflect.ownKeys(made), []);

    const rootBound = AsyncLocalStorage.bind(() => als.getStore());
    strictEqual(als.run(1, rootBound), undefined);
  },
};

export const snapshots = {
  test() {
    const als = new AsyncLocalStorage();
    const snapshot = als.run(9, () => AsyncLocalStorage.snapshot());
    strictEqual(snapshot.name, '');
    strictEqual(snapshot.length, 0);
    deepStrictEqual(Object.keys(snapshot), []);
    deepStrictEqual(
      snapshot(
        function (...args) {
          return [this, als.getStore(), args];
        },
        1,
        2
      ),
      [globalThis, 9, [1, 2]]
    );
    strictEqual(
      als.run(1, () => snapshot(() => als.getStore())),
      9
    );
    strictEqual(als.getStore(), undefined);
  },
};

export const asyncResources = {
  test() {
    const als = new AsyncLocalStorage();
    const resource = als.run(9, () => new AsyncResource('type'));
    deepStrictEqual(
      [resource.asyncId(), resource.triggerAsyncId(), resource.emitDestroy()],
      [0, 0, undefined]
    );
    strictEqual(
      resource.runInAsyncScope(() => als.getStore()),
      9
    );
    strictEqual(
      resource.runInAsyncScope(function () {
        return this;
      }),
      globalThis
    );
    strictEqual(
      resource.runInAsyncScope(function () {
        return this;
      }, null),
      null
    );
    deepStrictEqual(
      resource.runInAsyncScope((...a) => a, undefined, 1, 2),
      [1, 2]
    );
    throws(
      () =>
        resource.runInAsyncScope(() => {
          throw new RangeError('x');
        }),
      RangeError
    );
    strictEqual(als.getStore(), undefined);

    const bound = resource.bind(function (a) {
      return [this, als.getStore(), a];
    });
    strictEqual(bound.name, '');
    strictEqual(bound.length, 0);
    deepStrictEqual(Object.keys(bound), ['asyncResource']);
    deepStrictEqual(Object.getOwnPropertyDescriptor(bound, 'asyncResource'), {
      value: resource,
      writable: true,
      enumerable: true,
      configurable: true,
    });
    deepStrictEqual(bound(1), [globalThis, 9, 1]);
    strictEqual(
      resource.bind(function () {
        return this;
      }, 42)(),
      42
    );

    const staticBound = als.run(7, () =>
      AsyncResource.bind(
        function () {
          return [this, als.getStore()];
        },
        'type',
        42
      )
    );
    deepStrictEqual(staticBound(), [42, 7]);
    strictEqual(
      Object.getPrototypeOf(staticBound.asyncResource),
      AsyncResource.prototype
    );

    // A resource of the root frame runs its callbacks in the root frame.
    const root = new AsyncResource('root');
    strictEqual(
      als.run(1, () => root.runInAsyncScope(() => als.getStore())),
      undefined
    );
  },
};

export const enterWithAndDisable = {
  test() {
    const als = new AsyncLocalStorage({ defaultValue: 'default' });
    const other = new AsyncLocalStorage();

    strictEqual(als.getStore(), 'default');
    als.enterWith(1);
    strictEqual(als.getStore(), 1);
    strictEqual(other.getStore(), undefined);
    als.run(2, () => {
      strictEqual(als.getStore(), 2);
      als.enterWith(3);
      strictEqual(als.getStore(), 3);
    });
    strictEqual(als.getStore(), 1);

    als.exit(() => strictEqual(als.getStore(), undefined));
    strictEqual(als.getStore(), 1);

    strictEqual(als.disable(), als);
    strictEqual(als.getStore(), undefined);
    strictEqual(
      als.run(4, () => als.getStore()),
      undefined
    );
    strictEqual(
      als.exit(() => als.getStore()),
      undefined
    );
    als.enterWith(5);
    strictEqual(als.getStore(), undefined);
  },
};
