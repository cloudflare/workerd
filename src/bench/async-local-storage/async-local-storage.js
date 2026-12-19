// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// node:async_hooks' AsyncLocalStorage and AsyncResource: async-local-storage-cpp.wd-bench times
// the C++ classes and async-local-storage-ts.wd-bench the TypeScript ones
// (TS_ASYNC_LOCAL_STORAGE).
import { AsyncLocalStorage, AsyncResource } from 'node:async_hooks';

const noop = () => {};

export default {
  bench(b) {
    const als = new AsyncLocalStorage();
    const withDefault = new AsyncLocalStorage({ defaultValue: 1 });
    const other = new AsyncLocalStorage();
    const store = { v: 1 };

    b.run('new AsyncLocalStorage()', () => b.blackBox(new AsyncLocalStorage()));
    b.run('getStore() outside run()', () => b.blackBox(als.getStore()));
    b.run('getStore() with defaultValue, outside run()', () =>
      b.blackBox(withDefault.getStore())
    );
    als.run(store, () => {
      b.run('getStore() inside run()', () => b.blackBox(als.getStore()));
    });
    other.run(1, () =>
      als.run(store, () => {
        b.run('getStore() inside run(), 2 stores in the frame', () =>
          b.blackBox(als.getStore())
        );
      })
    );
    b.run('run(store, noop)', () => b.blackBox(als.run(store, noop)));
    b.run('run(store, fn, 3 args)', () =>
      b.blackBox(als.run(store, (a, c, d) => a + c + d, 1, 2, 3))
    );
    b.run('run() nested 10 deep', () => {
      const step = (n) => (n === 0 ? als.getStore() : als.run(n, step, n - 1));
      b.blackBox(step(10));
    });
    b.run('exit(noop)', () => b.blackBox(als.exit(noop)));
    b.run('run() + await + getStore()', () =>
      als.run(store, async () => {
        await null;
        b.blackBox(als.getStore());
      })
    );

    const bound = als.run(store, () =>
      AsyncLocalStorage.bind(() => als.getStore())
    );
    b.run('AsyncLocalStorage.bind(fn)', () =>
      b.blackBox(AsyncLocalStorage.bind(noop))
    );
    b.run('call a bound function', () => b.blackBox(bound()));
    const snap = als.run(store, () => AsyncLocalStorage.snapshot());
    b.run('AsyncLocalStorage.snapshot()', () =>
      b.blackBox(AsyncLocalStorage.snapshot())
    );
    b.run('call a snapshot', () => b.blackBox(snap(noop)));

    const resource = als.run(store, () => new AsyncResource('bench'));
    b.run('new AsyncResource()', () => b.blackBox(new AsyncResource('bench')));
    b.run('runInAsyncScope(noop)', () =>
      b.blackBox(resource.runInAsyncScope(noop))
    );
    b.run('AsyncResource.bind(fn)', () => b.blackBox(AsyncResource.bind(noop)));
    const rbound = resource.bind(() => als.getStore());
    b.run('call an AsyncResource-bound function', () => b.blackBox(rbound()));
  },
};
