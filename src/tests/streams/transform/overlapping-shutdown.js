// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Writes and a close still queued when the pair errors (ledger #29), and
// abort(), cancel() and close() that overlap (#30).

import { deepStrictEqual, strictEqual } from 'node:assert';
import { pedanticWpt, tsSpec } from 'which-impl';

// With pedantic_wpt, C++ runs only the write already in flight, and shares
// the hooks as the spec does.
const cppShutdown = !tsSpec && !pedanticWpt;

function outcomes(promises) {
  return Promise.allSettled(promises).then((results) =>
    results.map((r) => (r.status === 'fulfilled' ? 'ok' : r.reason.message))
  );
}

const kUnreadable =
  'The readable side of this TransformStream is no longer readable.';

export const queuedWritesAfterPairErrors = {
  async test() {
    // The readable is cancelled with two writes and a close queued.
    {
      const { readable, writable } = new TransformStream();
      const writer = writable.getWriter();
      await writer.ready;
      const queued = [writer.write('a'), writer.write('b'), writer.close()];
      const cancel = readable.cancel(new Error('stop'));
      deepStrictEqual(
        await outcomes([...queued, writer.closed, cancel]),
        cppShutdown
          ? [kUnreadable, kUnreadable, kUnreadable, 'stop', 'ok']
          : [tsSpec ? 'stop' : kUnreadable, 'stop', 'stop', 'stop', 'ok']
      );
    }
    // Releasing the writer then leaves the queued writes to run. With
    // pedantic_wpt, C++'s stream is still erroring, and the release cancels
    // the write behind the one in flight.
    {
      const { readable, writable } = new TransformStream();
      const writer = writable.getWriter();
      await writer.ready;
      const queued = [writer.write('a'), writer.write('b')];
      const cancel = readable.cancel(new Error('stop'));
      writer.releaseLock();
      deepStrictEqual(
        await outcomes([...queued, cancel]),
        cppShutdown
          ? [kUnreadable, kUnreadable, 'ok']
          : tsSpec
            ? ['stop', 'stop', 'ok']
            : [
                kUnreadable,
                'This WritableStream writer has been released.',
                'ok',
              ]
      );
    }
    // The controller errors the pair.
    {
      let controller;
      const { writable } = new TransformStream(
        {
          start(c) {
            controller = c;
          },
          transform() {},
        },
        { highWaterMark: 5 }
      );
      const writer = writable.getWriter();
      await writer.ready;
      await scheduler.wait(0);
      const queued = [writer.write(1), writer.write(2), writer.close()];
      controller.error(new Error('failed'));
      deepStrictEqual(
        await outcomes([...queued, writer.closed]),
        cppShutdown
          ? [kUnreadable, kUnreadable, kUnreadable, 'failed']
          : [tsSpec ? 'failed' : kUnreadable, 'failed', 'failed', 'failed']
      );
    }
    // A close whose flush() errors the pair still completes in C++, which
    // with pedantic_wpt leaves closed fulfilled too.
    {
      const { writable } = new TransformStream({
        flush(c) {
          c.error(new Error('failed'));
        },
      });
      const writer = writable.getWriter();
      deepStrictEqual(await outcomes([writer.close(), writer.closed]), [
        tsSpec ? 'failed' : 'ok',
        !tsSpec && pedanticWpt ? 'ok' : 'failed',
      ]);
    }
  },
};

export const overlappingFinishHooks = {
  async test() {
    function pair() {
      const calls = [];
      let finish;
      const hook = new Promise((resolve) => (finish = resolve));
      const { readable, writable } = new TransformStream({
        cancel(reason) {
          calls.push(`cancel ${reason}`);
          return hook;
        },
        flush() {
          calls.push('flush');
          return hook;
        },
      });
      return { readable, writable, calls, finish };
    }
    // An abort, then a cancel: C++ runs the hook for each.
    {
      const { readable, writable, calls, finish } = pair();
      await scheduler.wait(0);
      const abort = writable.abort('a');
      const cancel = readable.cancel('c');
      finish();
      strictEqual(await abort, undefined);
      strictEqual(await cancel, undefined);
      deepStrictEqual(
        calls,
        cppShutdown ? ['cancel a', 'cancel c'] : ['cancel a']
      );
    }
    // A close whose flush() is pending, then a cancel.
    {
      const { readable, writable, calls, finish } = pair();
      const writer = writable.getWriter();
      await scheduler.wait(0);
      const close = writer.close();
      await scheduler.wait(0);
      let cancelled = false;
      const cancel = readable.cancel('c').then(() => (cancelled = true));
      deepStrictEqual(calls, cppShutdown ? ['flush', 'cancel c'] : ['flush']);
      strictEqual(cancelled, false);
      finish();
      await cancel;
      await close;
    }
    // A cancel whose hook is pending, then a close.
    {
      const { readable, writable, calls, finish } = pair();
      const writer = writable.getWriter();
      await scheduler.wait(0);
      const cancel = readable.cancel('c');
      const close = writer.close();
      finish();
      await cancel;
      await close;
      deepStrictEqual(
        calls,
        cppShutdown ? ['cancel c', 'flush'] : ['cancel c']
      );
    }
  },
};
