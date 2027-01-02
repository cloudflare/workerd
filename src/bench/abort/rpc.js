// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Sending signals over JS RPC to another Worker (target.js), which reads
// them. A live signal carries the subscription through which the sender
// aborts the receiver's clone; an aborted one carries only its reason. The
// call without a signal is the baseline.

const READS = 256;

export const rpc = {
  bench(b, env) {
    b.run('RPC call without a signal', async () => {
      if ((await env.rpc.ping()) !== true) throw new Error('result');
    });
    b.run('RPC call with a live signal', async () => {
      const controller = new AbortController();
      if ((await env.rpc.isAborted(controller.signal)) !== false) {
        throw new Error('result');
      }
    });
    b.run('RPC call with an aborted signal', async () => {
      if ((await env.rpc.isAborted(AbortSignal.abort('why'))) !== true) {
        throw new Error('result');
      }
    });
    b.run(
      `RPC call reading aborted x${READS} on a received signal`,
      async () => {
        const controller = new AbortController();
        const count = await env.rpc.countNotAborted(controller.signal, READS);
        if (count !== READS) throw new Error('result');
      }
    );
  },
};
