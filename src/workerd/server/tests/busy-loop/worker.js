// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0
import { DurableObject } from 'cloudflare:workers';

export class Counter extends DurableObject {
  get() {
    return 0;
  }
}

// The reads of the current or last `/until-ready` loop, and the `/ready` requests served.
let reads = 0;
let readies = 0;

export default {
  async fetch(request, env) {
    const { pathname } = new URL(request.url);
    // An RPC to an object in the same process never leaves the event loop: the call, the object's
    // turn and the reply that resumes this loop are all queued events, so the queue never drains.
    const stub = env.COUNTER.getByName('a');
    switch (pathname) {
      case '/until-timer': {
        let fired = false;
        setTimeout(() => (fired = true), 10);
        let timerReads = 0;
        while (!fired) {
          await stub.get();
          timerReads++;
        }
        return Response.json({ reads: timerReads });
      }
      case '/until-ready': {
        reads = 0;
        const seen = readies;
        while (readies === seen) {
          await stub.get();
          reads++;
        }
        return Response.json({ reads });
      }
      case '/reads':
        return Response.json({ reads });
      case '/ready':
        readies++;
        return new Response('ok');
      default:
        return new Response('not found', { status: 404 });
    }
  },
};
