// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// A call that arrives on a stub runs in the async context the stub was made in, and that context
// carries the trace scopes and the active span of the code that made the stub. This checks that
// the arriving call is still traced under its own span. The tail worker verifies that a call the
// callback makes nests under the callback's dispatch, not under whatever was current where the
// callback was made, and that the callback's active span is its dispatch.

import assert from 'node:assert';
import { WorkerEntrypoint, tracing } from 'cloudflare:workers';

export class Service extends WorkerEntrypoint {
  async invoke(callback) {
    return await callback();
  }

  ping() {
    return 'pong';
  }
}

export default {
  async test(controller, env) {
    assert.ok(Cloudflare.compatibilityFlags['rpc_stubs_capture_async_context']);

    // The callback becomes a stub where invoke() is called, while `makerSpan` is the active span.
    await tracing.startActiveSpan('stub-maker', async (makerSpan) => {
      const callback = async () => {
        const activeSpan = tracing.getActiveSpan();
        activeSpan.setAttribute('test.active_span_of', 'callback');
        return {
          makerSpanIsActive: activeSpan === makerSpan,
          pong: await env.Service.ping(),
        };
      };
      assert.strictEqual(tracing.getActiveSpan(), makerSpan);
      assert.deepStrictEqual(await env.Service.invoke(callback), {
        makerSpanIsActive: false,
        pong: 'pong',
      });
    });
  },
};
