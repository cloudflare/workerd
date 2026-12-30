// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// The Worker whose traces the suite inspects. Each handler produces one
// trace whose contents its route, method, cron or queue name chooses. The
// `producer` service is tailed by the suite (module syntax) and by
// sw-collector.js (Service Workers syntax).

import { DurableObject, WorkerEntrypoint } from 'cloudflare:workers';
import { onHibernate } from 'cloudflare:durable-objects';
import { channel } from 'node:diagnostics_channel';

// A string longer than a trace can hold (256 KiB).
const kOverTraceLimit = 'a'.repeat(300 * 1024);

const routes = {
  basic() {
    return new Response('ok', { status: 201 });
  },
  logs() {
    console.debug('debug');
    console.info('info');
    console.log('log', 1, true, null, { a: [1, 'b'] });
    console.warn('warn');
    console.error('error');
    // What console.log() can't encode as JSON.
    const circular = {};
    circular.self = circular;
    console.log(
      undefined,
      () => {},
      Symbol('s'),
      10n,
      circular,
      new Map([[1, 2]]),
      Promise.resolve(),
      new Date(0),
      { toJSON: () => 'custom' }
    );
    console.log();
    // errorInfo: a slot per argument when any is a native Error.
    console.error('context:', new RangeError('out of range'), { plain: 1 });
    const noStack = new Error('no stack');
    delete noStack.stack;
    console.error(noStack);
    return new Response('ok');
  },
  'throw-error'() {
    throw new TypeError('thrown');
  },
  'throw-string'() {
    throw 'a string';
  },
  'throw-object'() {
    throw { name: 'NotAnError', message: 'object' };
  },
  'throw-custom-name'() {
    const error = new Error('renamed');
    error.name = 'CustomName';
    throw error;
  },
  'reject-in-wait-until'(request, env, ctx) {
    ctx.waitUntil(Promise.reject(new RangeError('rejected')));
    return new Response('ok');
  },
  diagnostics() {
    channel('tail:object').publish({ key: 'value', nested: [1] });
    channel('tail:string').publish('text');
    channel('tail:undefined').publish(undefined);
    channel('tail:not-cloneable').publish({ fn() {} });
    return new Response('ok');
  },
  'diagnostics-over-limit'() {
    channel('tail:first').publish(1);
    channel('tail:big').publish(kOverTraceLimit);
    channel('tail:after').publish(2);
    return new Response('ok');
  },
  'logs-over-limit'() {
    console.log('first');
    console.log(kOverTraceLimit);
    console.log('after');
    return new Response('ok');
  },
  // Each uncaught exception's message is cut to 4 KiB, so it takes many to
  // fill the trace.
  'exceptions-over-limit'(request, env, ctx) {
    const big = 'e'.repeat(4096);
    for (let i = 0; i < 80; ++i) {
      ctx.waitUntil(Promise.reject(new Error(big)));
    }
    ctx.waitUntil(Promise.reject(new Error('after')));
    return new Response('ok');
  },
};

export default {
  fetch(request, env, ctx) {
    const route = new URL(request.url).pathname.split('/')[1];
    return routes[route](request, env, ctx);
  },
  scheduled(controller) {
    if (controller.cron === 'throw') throw new Error('scheduled threw');
  },
  queue(batch) {
    batch.ackAll();
  },
  async connect(socket) {
    await socket.opened;
    await socket.close();
  },
};

// A named entrypoint, which the trace records as `entrypoint`.
export class Named extends WorkerEntrypoint {
  fetch() {
    return new Response('named');
  }
  method() {
    return 'result';
  }
  // Whether workerd test ran `custom`, in this isolate (harness.js).
  customTestRan() {
    return customTestRan;
  }
}

export class Actor extends DurableObject {
  async fetch(request) {
    const route = new URL(request.url).pathname;
    if (route === '/websocket') {
      const pair = new WebSocketPair();
      this.ctx.acceptWebSocket(pair[0]);
      return new Response(null, { status: 101, webSocket: pair[1] });
    }
    if (route === '/alarm') {
      // setAlarm() moves a time in the past up to the runtime's now, which
      // can be ahead of Date.now() here, so return the alarm it stored.
      await this.ctx.storage.setAlarm(Date.now() + 10);
      return new Response(String(await this.ctx.storage.getAlarm()));
    }
    return new Response('actor');
  }
  alarm() {}
  webSocketMessage(ws, message) {
    ws.send(`echo ${message.length}`);
  }
  webSocketClose(ws, code, reason) {
    ws.close(code, reason);
  }
}

// The only class with an onHibernate handler. The runtime runs it whenever
// it shuts an instance down, including after 10 seconds without requests,
// so Actor has none: only the eviction the suite asks for makes this trace.
export class Hibernator extends DurableObject {
  fetch() {
    return new Response('hibernator');
  }
  [onHibernate]() {}
}

// workerd test delivers a test event to this entrypoint, whose trace has
// custom event info. Only an entrypoint named `test` isn't traced.
let customTestRan = false;
export const custom = {
  test() {
    customTestRan = true;
  },
};
