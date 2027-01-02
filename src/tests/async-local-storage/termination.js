// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// A Durable Object's abort() terminates execution inside run(), so no
// `finally` runs there. The next request must still start without the store.
import { AsyncLocalStorage } from 'node:async_hooks';
import { DurableObject, env } from 'cloudflare:workers';
import { strictEqual, rejects } from 'node:assert';

export const als = new AsyncLocalStorage();

export class Terminator extends DurableObject {
  abortInsideRun() {
    als.run('terminated', () => this.ctx.abort('stop'));
  }

  getStore() {
    return als.getStore() ?? 'none';
  }
}

export const terminationInsideRun = {
  async test() {
    const id = env.TERMINATOR.idFromName('t');
    await rejects(env.TERMINATOR.get(id).abortInsideRun(), /stop/);
    strictEqual(await env.TERMINATOR.get(id).getStore(), 'none');
    strictEqual(
      await (await env.SELF.fetch('http://als/store')).text(),
      'none'
    );
    strictEqual(als.getStore(), undefined);
  },
};

// The same for a stateless request, which enters no frame of its own, both
// in its handler and in a promise continuation.
export const statelessTerminationInsideRun = {
  async test() {
    for (const path of ['abort-inside-run', 'abort-inside-run-after-await']) {
      await rejects(env.SELF.fetch(`http://als/${path}`), /stop/);
      strictEqual(
        await (await env.SELF.fetch('http://als/store')).text(),
        'none',
        path
      );
    }
  },
};
