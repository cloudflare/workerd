// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// What a writer of an internal stream (an identity or compression stream's
// writable) reports once the stream has ended, and across releaseLock()
// (ledger #25, #26).

import { strictEqual, rejects } from 'node:assert';
import { tsSpec } from 'which-impl';

const kReleased = tsSpec
  ? 'This writer has been released'
  : 'This WritableStream writer has been released.';

const internalStreams = [
  () => new IdentityTransformStream(),
  () => new CompressionStream('gzip'),
];

// #25
export const internalCloseAfterEnd = {
  async test() {
    for (const make of internalStreams) {
      {
        const { writable } = make();
        const reason = new Error('boom');
        await writable.abort(reason);
        await rejects(
          writable.close(),
          tsSpec ? { name: 'TypeError' } : { message: 'boom' }
        );
      }
      {
        const { readable, writable } = make();
        const drained = readable.pipeTo(new WritableStream());
        await writable.close();
        await drained;
        if (tsSpec) {
          await rejects(writable.close(), { name: 'TypeError' });
        } else {
          strictEqual(await writable.close(), undefined);
        }
      }
    }
  },
};

// #26
export const internalReadyAcrossRelease = {
  async test() {
    // Released while open: closed rejects, and ready is left as it was.
    {
      const { writable } = new IdentityTransformStream();
      const writer = writable.getWriter();
      await writer.ready;
      writer.releaseLock();
      await rejects(writer.closed, { name: 'TypeError', message: kReleased });
      if (tsSpec) {
        await rejects(writer.ready, { message: kReleased });
      } else {
        strictEqual(await writer.ready, undefined);
      }
    }
    // Released once closed or errored: a settled closed is left too, for a
    // standard stream as well.
    for (const internal of [true, false]) {
      const make = () =>
        internal
          ? new IdentityTransformStream().writable
          : new WritableStream();
      const writer = make().getWriter();
      await writer.abort(new Error('boom'));
      await rejects(writer.closed, { message: 'boom' });
      writer.releaseLock();
      await rejects(writer.closed, { message: tsSpec ? kReleased : 'boom' });
      if (internal && !tsSpec) {
        strictEqual(await writer.ready, undefined);
      } else {
        await rejects(writer.ready, { message: kReleased });
      }
    }
    // A new writer of a stream under backpressure.
    {
      const { readable, writable } = new IdentityTransformStream({
        highWaterMark: 2,
      });
      const first = writable.getWriter();
      const write = first.write(new Uint8Array(8));
      first.releaseLock();
      const writer = writable.getWriter();
      strictEqual(writer.desiredSize, -6);
      let ready = false;
      writer.ready.then(() => (ready = true));
      await scheduler.wait(0);
      strictEqual(ready, !tsSpec);
      await readable.getReader().read();
      await write;
      await writer.ready;
    }
  },
};
