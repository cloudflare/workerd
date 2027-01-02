// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// A Durable Object that holds a WorkerStub from LOADER.get() can still go idle and be evicted:
// the stub's getCode callback holds the actor's IoContext weakly, so it does not keep the
// actor's request open.
import assert from 'node:assert';
import unsafe from 'workerd:unsafe';
import { DurableObject } from 'cloudflare:workers';

export class LoaderHolder extends DurableObject {
  constructor(ctx, env) {
    super(ctx, env);
    this.worker = null;
    this.getCodeCalled = false;
  }

  // Keeps the stub in a field. workerd fetches a dynamic worker's code once, at load, and drops
  // the getCode callback when the worker has started, so getCode() here never resolves: that
  // keeps the callback alive for as long as the stub.
  hold() {
    this.worker = this.env.LOADER.get('child', () => {
      this.getCodeCalled = true;
      return new Promise(() => {});
    });
  }

  holdsWorker() {
    return this.worker !== null;
  }

  // Whether getCode() has been called, so that its promise is pending.
  loading() {
    return this.getCodeCalled;
  }
}

export const evictWhileHoldingWorkerStub = {
  async test(ctrl, env) {
    const stub = env.HOLDER.getByName('holder');
    await stub.hold();
    assert.strictEqual(await stub.holdsWorker(), true);
    assert.strictEqual(await stub.loading(), true);

    await unsafe.evict(stub);

    // The next call reaches a new instance, which holds no stub.
    assert.strictEqual(await stub.holdsWorker(), false);
  },
};
