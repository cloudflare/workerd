// Copyright (c) 2017-2023 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0
import * as assert from 'node:assert';
import {
  invocationPromises,
  spans,
  testTailHandler,
} from 'test:instrumentation-tail';

export default testTailHandler;

// The sync KV API does no I/O, so it emits no spans. Only the RPC call into the Durable Object
// that drives the test shows up.
export const test = {
  async test() {
    await Promise.allSettled(invocationPromises);
    const counts = {};
    for (const span of spans.values()) {
      counts[span.name] = (counts[span.name] ?? 0) + 1;
    }
    assert.deepStrictEqual(counts, {
      durable_object_subrequest: 1,
      jsRpcSession: 1,
      // One client-side and one server-side.
      jsRpcCall: 2,
      run: 1,
    });
  },
};
