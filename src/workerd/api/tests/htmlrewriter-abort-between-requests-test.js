// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// A Durable Object's IoContext outlives its requests, so a body it transforms in one request can
// fail after that request has responded and be read in a later one. Reading it then rejects with
// what the source failed with.

import assert from 'node:assert';
import { DurableObject } from 'cloudflare:workers';

// The test, the source and the Holder run in one isolate, so they share this module's state. The
// source publishes a function that makes its body fail and a promise that settles once it has.
const control = {};

// Responds with a body that fails when the test says so, once the request that fetched it is over.
export const source = {
  async fetch() {
    const fail = Promise.withResolvers();
    const failed = Promise.withResolvers();
    control.failSource = fail.resolve;
    control.sourceFailed = failed.promise;
    return new Response(
      new ReadableStream({
        async pull(controller) {
          await fail.promise;
          controller.error(new Error('the source failed'));
          failed.resolve();
        },
      })
    );
  },
};

export class Holder extends DurableObject {
  #body;

  async fetch(request) {
    if (new URL(request.url).pathname === '/start') {
      const response = await this.env.SOURCE.fetch('http://source/');
      this.#body = new HTMLRewriter()
        .on('p', { element() {} })
        .transform(response).body;
      return new Response('started');
    }
    try {
      return new Response(`read: ${await new Response(this.#body).text()}`);
    } catch (error) {
      return new Response(`rejected: ${error.message}`);
    }
  }
}

export const abortBetweenRequests = {
  async test(controller, env) {
    const stub = env.HOLDER.get(env.HOLDER.idFromName('holder'));
    assert.strictEqual(
      await (await stub.fetch('http://holder/start')).text(),
      'started'
    );
    // The source's fetch handler has run by now, so the test can fail its body.
    control.failSource();
    await control.sourceFailed;
    const result = await (await stub.fetch('http://holder/read')).text();
    assert.strictEqual(result, 'rejected: the source failed');
  },
};
