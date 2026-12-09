// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0
import { DurableObject, RpcTarget, WorkerEntrypoint } from 'cloudflare:workers';

class Counter extends RpcTarget {
  #value = 0;
  #onDispose;

  constructor(onDispose) {
    super();
    this.#onDispose = onDispose;
  }

  increment() {
    return ++this.#value;
  }

  [Symbol.dispose]() {
    this.#onDispose();
  }
}

export class Source extends DurableObject {
  #disposed = false;
  #counterDisposed = false;

  getPlain() {
    return { key: 'plain' };
  }

  getWithStub() {
    return {
      counter: new Counter(() => {
        this.#counterDisposed = true;
      }),
    };
  }

  getWithDisposer() {
    return {
      key: 'disposable',
      [Symbol.dispose]: () => {
        this.#disposed = true;
      },
    };
  }

  wasDisposed() {
    return this.#disposed;
  }

  wasCounterDisposed() {
    return this.#counterDisposed;
  }
}

// Each method returns, as it is, the result of an RPC call to the Source actor.
export class Forwarder extends WorkerEntrypoint {
  #source(name) {
    return this.env.SOURCE.getByName(name);
  }

  async forwardPlain(name) {
    return await this.#source(name).getPlain();
  }

  // Returns the call's promise rather than awaiting it.
  forwardPlainPromise(name) {
    return this.#source(name).getPlain();
  }

  async forwardWithStub(name) {
    return await this.#source(name).getWithStub();
  }

  async forwardWithDisposer(name) {
    return await this.#source(name).getWithDisposer();
  }
}

export default {};
