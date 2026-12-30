// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// A disposed DigestStream keeps the reason its digest promise rejected with. A reason that points
// back at the stream is garbage once JS drops both, so DigestStream must visit the reason for the
// stream to be collected.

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

export const disposedWithoutCycle = {
  async test() {
    const ok = await collected(async () => {
      const ds = new crypto.DigestStream('SHA-256');
      const rejected = ds.digest.catch(() => {});
      ds[Symbol.dispose]();
      await rejected;
      return ds;
    });
    strictEqual(ok, true);
  },
};

export const disposedWithCycle = {
  async test() {
    const ok = await collected(async () => {
      const ds = new crypto.DigestStream('SHA-256');
      const rejected = ds.digest.catch((e) => {
        e.ds = ds;
      });
      ds[Symbol.dispose]();
      await rejected;
      return ds;
    });
    strictEqual(ok, true);
  },
};

export const closedStillDigests = {
  async test() {
    // A GC while the stream is writable, or after it closes, doesn't affect the digest.
    const ds = new crypto.DigestStream('SHA-256');
    const writer = ds.getWriter();
    await writer.write(new Uint8Array([1, 2, 3]));
    gc();
    await writer.close();
    gc();
    strictEqual((await ds.digest).byteLength, 32);
  },
};
