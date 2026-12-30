// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// The chain Worker, whose default entrypoint makes one trace, and its
// module syntax tail Workers, one named entrypoint per way a handler can be
// exported. The `chain` and `relays` services both run this module; the
// suite tails `relays`, so what each relay's handler logs and throws, and
// the error the runtime raises when there is no handler, reach the suite as
// a trace with tail event info, keyed `<entrypoint> tail`.

import { DurableObject, WorkerEntrypoint } from 'cloudflare:workers';

export default {
  fetch() {
    console.log('chain');
    return new Response('ok');
  },
};

// Logs what the handler is given. NAME is a binding of the `relays`
// Worker.
function logArguments(name, events, env, ctx, argumentCount) {
  console.log(name, {
    isArray: Array.isArray(events),
    length: events.length,
    argumentCount,
    env: env.NAME,
    waitUntil: typeof ctx.waitUntil,
  });
}

export const TailOnly = {
  tail(events, env, ctx) {
    logArguments('tail', events, env, ctx, arguments.length);
  },
};

export const TraceOnly = {
  trace(events, env, ctx) {
    logArguments('trace', events, env, ctx, arguments.length);
  },
};

// A class-based handler, which has env and ctx on `this`.
export class ClassTail extends WorkerEntrypoint {
  tail(events) {
    logArguments('class', events, this.env, this.ctx, arguments.length);
  }
}

// A Durable Object as a tail, which a dynamic Worker can name (harness.js).
export class TailActor extends DurableObject {
  tail(events) {
    logArguments('actor', events, this.env, this.ctx, arguments.length);
  }
}

// What console.log() records of an item.
export const LogsItem = {
  tail(events) {
    console.log(events[0]);
  },
};

// tail() is called, and trace() is not.
export const TailAndTrace = {
  tail() {
    console.log('tail');
  },
  trace() {
    console.log('trace');
  },
};

// Two relays without a handler, in one isolate: the runtime warns only
// for the first delivery it fails.
export const NoHandler = {
  fetch() {
    return new Response();
  },
};

export const NoHandlerToo = {
  fetch() {
    return new Response();
  },
};

export const Throws = {
  tail() {
    throw new Error('thrown by tail()');
  },
};

export const Rejects = {
  async tail() {
    throw new Error('rejected by tail()');
  },
};

// The handler's promise keeps the delivery open across an asynchronous
// operation. A timer stays pending across a turn of the event loop, so the
// log after it is recorded only if the dispatcher awaits the promise.
export const Awaits = {
  async tail() {
    await scheduler.wait(1);
    console.log('after await');
  },
};

export const WaitUntilRejects = {
  tail(events, env, ctx) {
    ctx.waitUntil(Promise.reject(new Error('rejected in waitUntil()')));
  },
};
