// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// A Durable Object whose onHibernate handler outlasts its budget, in a worker
// of its own because the handler needs the experimental compatibility flag,
// and workerd:unsafe with it.
//   /on-hibernate/start    Starts the object.
//   /on-hibernate/evict    Evicts the object, which runs its handler.
//   /on-hibernate/increment?name=N
//                          Increments object N's count: {count}.
//   /on-hibernate/abort-then-increment?name=N
//                          Aborts every object, then in the same turn
//                          increments object N's count: {count}.

import { DurableObject } from 'cloudflare:workers';
import { onHibernate } from 'cloudflare:durable-objects';
import unsafe from 'workerd:unsafe';

export class Sleeper extends DurableObject {
  fetch() {
    return new Response('running');
  }

  async increment() {
    const count = ((await this.ctx.storage.get('count')) ?? 0) + 1;
    await this.ctx.storage.put('count', count);
    return count;
  }

  async [onHibernate]() {
    console.error('onHibernate started');
    await scheduler.wait(60_000);
  }
}

export default {
  async fetch(request, env) {
    const url = new URL(request.url);
    const stub = env.SLEEPER.getByName(
      url.searchParams.get('name') ?? 'sleeper'
    );
    switch (url.pathname) {
      case '/on-hibernate/start':
        return stub.fetch(request);
      case '/on-hibernate/evict':
        try {
          await unsafe.evict(stub);
          return new Response('evicted');
        } catch (err) {
          return new Response(String(err), { status: 500 });
        }
      case '/on-hibernate/increment':
        return Response.json({ count: await stub.increment() });
      case '/on-hibernate/abort-then-increment': {
        const aborted = unsafe.abortAllDurableObjects();
        const count = stub.increment();
        await aborted;
        return Response.json({ count: await count });
      }
    }
    return new Response('Not found', { status: 404 });
  },
};
