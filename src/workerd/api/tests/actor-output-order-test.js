// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// What a Durable Object's fetch() and JS RPC calls do with the ACTOR_OUTPUT_IN_CALL_ORDER
// autogate on. Each test has a Caller object make calls on a Recorder object of its own.
//
// The order in which a fetch() and a JS RPC call are sent can't be told apart here. The Recorder
// runs in this process, where the handler of a fetch starts before that of a JS RPC call
// whichever was sent first (https://github.com/cloudflare/workerd/issues/6561).
// jsrpc-session-order-test.c++ checks the order in which they are sent. The tests here that
// expect an order check that every call arrives, with calls waiting for different locks.

import { DurableObject } from 'cloudflare:workers';
import assert from 'node:assert';

export class Recorder extends DurableObject {
  arrivals = [];

  record(label) {
    this.arrivals.push(label);
  }

  async fetch(request) {
    const label = new URL(request.url).pathname.slice(1);
    this.arrivals.push(label);
    const body = await request.text();
    return Response.json({ header: request.headers.get('x-when'), body });
  }

  getArrivals() {
    return this.arrivals;
  }
}

export class Caller extends DurableObject {
  // Runs the method of this class named `name`, with a stub of a Recorder that has just started.
  async run(name) {
    const stub = this.env.recorders.get(this.env.recorders.idFromName(name));
    await stub.getArrivals();
    return await this[name](stub);
  }

  async callsAroundWrite(stub) {
    // A write closes the output gate until it is confirmed. The calls after the second write
    // wait for a lock that the first call does not.
    this.ctx.storage.put('key', 1);
    const first = stub.fetch('http://recorder/first');
    this.ctx.storage.put('key', 2);
    await Promise.all([
      first,
      stub.fetch('http://recorder/second'),
      stub.record('third'),
    ]);
    return await stub.getArrivals();
  }

  async fetchesThatTakeNoTurn(stub) {
    const invalid = stub.fetch('http://recorder/invalid', { method: 'GET', body: 'x' });
    await Promise.all([
      stub.fetch('http://recorder/first'),
      assert.rejects(invalid, TypeError),
      fetch('data:text/plain,x'),
      stub.record('second'),
    ]);
    return await stub.getArrivals();
  }

  async abortedFetchThenCriticalSection(stub) {
    const controller = new AbortController();
    const aborted = stub.fetch('http://recorder/aborted', { signal: controller.signal });
    controller.abort();
    // The aborted fetch is not settled until this object runs JavaScript outside the critical
    // section. The fetch inside it has to get its turn before that.
    await this.ctx.blockConcurrencyWhile(async () => {
      await stub.fetch('http://recorder/inside');
    });
    await assert.rejects(aborted, { name: 'AbortError' });
    return await stub.getArrivals();
  }

  async fetchBeforeCriticalSection(stub) {
    const before = stub.fetch('http://recorder/before');
    let arrivalsInside;
    await this.ctx.blockConcurrencyWhile(async () => {
      arrivalsInside = await stub.getArrivals();
    });
    await before;
    return arrivalsInside;
  }

  async argumentsReadAtCall(stub) {
    const request = new Request('http://recorder/arguments', {
      method: 'POST',
      body: 'body',
      headers: { 'x-when': 'before the call' },
    });
    const response = stub.fetch(request);
    const bodyUsedAfterCall = request.bodyUsed;
    request.headers.set('x-when', 'after the call');
    return { bodyUsedAfterCall, received: await (await response).json() };
  }
}

function run(env, name) {
  return env.callers.get(env.callers.idFromName(name)).run(name);
}

export const callsAroundWrite = {
  async test(ctrl, env) {
    assert.deepStrictEqual(await run(env, 'callsAroundWrite'), ['first', 'second', 'third']);
  },
};

// A fetch() of an invalid request and one of a data: URL make no request, and the calls around
// them still arrive.
export const fetchesThatTakeNoTurn = {
  async test(ctrl, env) {
    assert.deepStrictEqual(await run(env, 'fetchesThatTakeNoTurn'), ['first', 'second']);
  },
};

// A fetch() that is aborted before it is sent gives its turn up at once. If it kept the turn
// until its promise settled, the critical section would wait for it, and it for the critical
// section.
export const abortedFetchThenCriticalSection = {
  async test(ctrl, env) {
    assert.deepStrictEqual(await run(env, 'abortedFetchThenCriticalSection'), ['inside']);
  },
};

// A fetch() made before a critical section is sent while the section runs, as a JS RPC call is.
export const fetchBeforeCriticalSection = {
  async test(ctrl, env) {
    assert.deepStrictEqual(await run(env, 'fetchBeforeCriticalSection'), ['before']);
  },
};

// fetch() reads its arguments when it is called, as it does outside a Durable Object.
export const argumentsReadAtCall = {
  async test(ctrl, env) {
    assert.deepStrictEqual(await run(env, 'argumentsReadAtCall'), {
      bodyUsedAfterCall: true,
      received: { header: 'before the call', body: 'body' },
    });
  },
};
