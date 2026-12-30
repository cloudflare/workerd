// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// An errored internal stream keeps its error reason. A reason that points back at the stream is
// garbage once JS drops both, so the internal controllers must visit the reason rather than keep
// it strong.

import { strictEqual } from 'node:assert';

async function collected(make) {
  let done = false;
  const registry = new FinalizationRegistry(() => {
    done = true;
  });
  await (async () => {
    registry.register(await make(), 'x');
  })();
  for (let i = 0; i < 20 && !done; i++) {
    gc();
    await scheduler.wait(1);
  }
  return done;
}

export const writableAbortedWithoutCycle = {
  async test() {
    const ok = await collected(async () => {
      const { writable } = new IdentityTransformStream();
      await writable.abort(new Error('x')).catch(() => {});
      return writable;
    });
    strictEqual(ok, true);
  },
};

export const writableAbortedWithCycle = {
  async test() {
    const ok = await collected(async () => {
      const { writable } = new IdentityTransformStream();
      const reason = { writable };
      await writable.abort(reason).catch(() => {});
      // The stream must hold the reason, or there is no cycle to collect.
      const writer = writable.getWriter();
      strictEqual(await writer.closed.catch((e) => e), reason);
      writer.releaseLock();
      return writable;
    });
    strictEqual(ok, true);
  },
};

export const readableErroredWithoutCycle = {
  async test() {
    const ok = await collected(async () => {
      const { readable, writable } = new IdentityTransformStream();
      const reader = readable.getReader();
      const read = reader.read().catch(() => {});
      await writable.abort(new Error('x')).catch(() => {});
      await read;
      reader.releaseLock();
      return readable;
    });
    strictEqual(ok, true);
  },
};

export const readableErroredWithCycle = {
  async test() {
    const ok = await collected(async () => {
      const { readable, writable } = new IdentityTransformStream();
      const reader = readable.getReader();
      let rejected = false;
      const read = reader.read().catch((e) => {
        rejected = true;
        e.readable = readable;
      });
      await writable.abort(new Error('x')).catch(() => {});
      await read;
      // Only a rejected read gives the reason its back-reference.
      strictEqual(rejected, true);
      reader.releaseLock();
      return readable;
    });
    strictEqual(ok, true);
  },
};
