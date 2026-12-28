// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Transformer hook errors: how sync throws and async rejections from
// start/transform/flush fan out across pending writes, close, and the
// readable side, plus controller.error() surfacing on the reader.
// Migrated from transform-streams-test.js and
// streams-error-edge-cases-test.js.

import { strictEqual, ok, throws, rejects } from 'node:assert';
import { tsSpec } from 'which-impl';
import { consume } from 'helpers';

// DIVERGENCE (same family as the writable suite's ledger #5): a sync
// start() throw escapes `new TransformStream()` under TypeScript (spec;
// the WPT errors.any "constructor should throw when start does" case)
// but is captured by C++, and by TypeScript without
// spec_compliant_streams, which error both sides so writes and close
// reject with the thrown error.
export const syncErrorDuringStart = {
  async test() {
    if (tsSpec) {
      throws(
        () =>
          new TransformStream({
            start() {
              throw new Error('boom');
            },
          }),
        { message: 'boom' }
      );
      return;
    }

    const transform = new TransformStream({
      start() {
        throw new Error('boom');
      },
    });
    ok(!(transform instanceof IdentityTransformStream));

    const { readable, writable } = transform;

    const writer = writable.getWriter();

    const res = await Promise.allSettled([
      writer.write('hello'),
      writer.write('there'),
      writer.close(),
      consume(readable),
    ]);

    strictEqual(res[0].status, 'rejected');
    strictEqual(res[1].status, 'rejected');
    strictEqual(res[2].status, 'rejected');
    strictEqual(res[0].reason.message, 'boom');
    strictEqual(res[1].reason.message, 'boom');
    strictEqual(res[2].reason.message, 'boom');
  },
};

// An async start() rejection dooms writes, close, AND the readable.
export const asyncErrorDuringStart = {
  async test() {
    const transform = new TransformStream({
      async start() {
        throw new Error('boom');
      },
    });
    ok(!(transform instanceof IdentityTransformStream));

    const { readable, writable } = transform;

    const writer = writable.getWriter();

    const res = await Promise.allSettled([
      writer.write('hello'),
      writer.write('there'),
      writer.close(),
      consume(readable),
    ]);

    strictEqual(res[0].status, 'rejected');
    strictEqual(res[1].status, 'rejected');
    strictEqual(res[2].status, 'rejected');
    strictEqual(res[3].status, 'rejected');
    strictEqual(res[0].reason.message, 'boom');
    strictEqual(res[1].reason.message, 'boom');
    strictEqual(res[2].reason.message, 'boom');
    strictEqual(res[3].reason.message, 'boom');
  },
};

// A sync transform() throw dooms everything including the readable.
export const syncErrorDuringTransform = {
  async test() {
    const transform = new TransformStream({
      transform() {
        throw new Error('boom');
      },
    });
    ok(!(transform instanceof IdentityTransformStream));

    const { readable, writable } = transform;

    const writer = writable.getWriter();

    const res = await Promise.allSettled([
      writer.write('hello'),
      writer.write('there'),
      writer.close(),
      consume(readable),
    ]);

    strictEqual(res[0].status, 'rejected');
    strictEqual(res[1].status, 'rejected');
    strictEqual(res[2].status, 'rejected');
    strictEqual(res[3].status, 'rejected');
    strictEqual(res[0].reason.message, 'boom');
    strictEqual(res[1].reason.message, 'boom');
    strictEqual(res[2].reason.message, 'boom');
    strictEqual(res[3].reason.message, 'boom');
  },
};

// An async transform() rejection dooms everything.
export const asyncErrorDuringTransform = {
  async test() {
    const transform = new TransformStream({
      async transform() {
        await scheduler.wait(1);
        throw new Error('boom');
      },
    });
    ok(!(transform instanceof IdentityTransformStream));

    const { readable, writable } = transform;

    const writer = writable.getWriter();

    const res = await Promise.allSettled([
      writer.write('hello'),
      writer.write('there'),
      writer.close(),
      consume(readable),
    ]);

    strictEqual(res[0].status, 'rejected');
    strictEqual(res[1].status, 'rejected');
    strictEqual(res[2].status, 'rejected');
    strictEqual(res[3].status, 'rejected');
    strictEqual(res[0].reason.message, 'boom');
    strictEqual(res[1].reason.message, 'boom');
    strictEqual(res[2].reason.message, 'boom');
    strictEqual(res[3].reason.message, 'boom');
  },
};

// A sync flush() throw: the writes succeed, close and the readable fail.
export const syncErrorDuringFlush = {
  async test() {
    const transform = new TransformStream({
      flush() {
        throw new Error('boom');
      },
    });
    ok(!(transform instanceof IdentityTransformStream));

    const { readable, writable } = transform;

    const writer = writable.getWriter();

    const res = await Promise.allSettled([
      writer.write('hello'),
      writer.write('there'),
      writer.close(),
      consume(readable),
    ]);

    // The two writes will succeed.
    strictEqual(res[0].status, 'fulfilled');
    strictEqual(res[1].status, 'fulfilled');

    // The close and the consume will reject.
    strictEqual(res[2].status, 'rejected');
    strictEqual(res[3].status, 'rejected');
    strictEqual(res[2].reason.message, 'boom');
    strictEqual(res[3].reason.message, 'boom');
  },
};

// An async flush() rejection: same fan-out as the sync case.
export const asyncErrorDuringFlush = {
  async test() {
    const transform = new TransformStream({
      async flush() {
        await scheduler.wait(1);
        throw new Error('boom');
      },
    });
    ok(!(transform instanceof IdentityTransformStream));

    const { readable, writable } = transform;

    const writer = writable.getWriter();

    const res = await Promise.allSettled([
      writer.write('hello'),
      writer.write('there'),
      writer.close(),
      consume(readable),
    ]);

    // The two writes will succeed.
    strictEqual(res[0].status, 'fulfilled');
    strictEqual(res[1].status, 'fulfilled');

    // The close and the consume will reject.
    strictEqual(res[2].status, 'rejected');
    strictEqual(res[3].status, 'rejected');
    strictEqual(res[2].reason.message, 'boom');
    strictEqual(res[3].reason.message, 'boom');
  },
};

// controller.error() from outside any hook rejects pending reads.
// Migrated from streams-error-edge-cases-test.js.
export const errorInTransformFlush = {
  async test() {
    let transformController;

    const ts = new TransformStream({
      start(controller) {
        transformController = controller;
      },
      transform(chunk, controller) {
        controller.enqueue(chunk);
      },
    });

    const reader = ts.readable.getReader();

    transformController.error(new Error('Transform error'));

    await rejects(
      async () => {
        await reader.read();
      },
      { message: 'Transform error' }
    );
  },
};

// controller.error() is a no-op after a transformer hook has thrown
// (parity, including error identity): the write, subsequent reads, and
// both closed promises stay rejected with the ORIGINAL thrown error.
// The readable strategy pins highWaterMark 1 so the first write is not
// held by default-hwm-0 backpressure (in which case transform would
// never run; that latch shape is pinned in backpressure.js).
export const errorNoopAfterTransformThrow = {
  async test() {
    const thrown = new Error('thrown-from-transform');
    const late = new Error('late-error');
    let controller;
    const ts = new TransformStream(
      {
        start(c) {
          controller = c;
        },
        transform() {
          throw thrown;
        },
      },
      undefined,
      { highWaterMark: 1 }
    );
    const writer = ts.writable.getWriter();

    let writeErr;
    await writer.write('a').catch((e) => (writeErr = e));
    strictEqual(writeErr, thrown);

    // A later error() must not replace the error (and must not throw).
    controller.error(late);

    let readErr;
    await ts.readable
      .getReader()
      .read()
      .catch((e) => (readErr = e));
    strictEqual(readErr, thrown);
    let closedErr;
    await writer.closed.catch((e) => (closedErr = e));
    strictEqual(closedErr, thrown);
  },
};

// controller.enqueue() once the readable's close is requested but its
// queue still holds a chunk: flush() has settled, so the transform has
// closed the readable, and the writable's close is still in flight for a
// few microtasks. The enqueue throws a TypeError and leaves the writable
// alone (spec TransformStreamDefaultControllerEnqueue step 4, Node
// agrees): its desiredSize is unchanged and ready does not reject. The
// enqueue is retried at successive microtasks to cover that window
// whatever its length (parity; C++ keeps it open longer).
export const enqueueAfterCloseRequestedLeavesWritable = {
  async test() {
    let threwInWindow = false;
    for (let n = 0; n <= 4; n++) {
      let thrown;
      let before;
      let after;
      let writer;
      const ts = new TransformStream(
        {
          flush(controller) {
            // Stays queued: no reader yet, readable hwm 0.
            controller.enqueue('a');
            let p = Promise.resolve();
            for (let i = 0; i < n; i++) p = p.then(() => {});
            p.then(() => {
              before = writer.desiredSize;
              try {
                controller.enqueue('b');
                thrown = null;
              } catch (e) {
                thrown = e;
              }
              after = writer.desiredSize;
            });
          },
        },
        undefined,
        { highWaterMark: 0 }
      );
      writer = ts.writable.getWriter();
      const close = writer.close();
      await scheduler.wait(0);
      const data = await consume(ts.readable);
      strictEqual(await close, undefined);
      strictEqual(await writer.closed, undefined);
      strictEqual(await writer.ready, undefined);
      if (n === 0) {
        // Before flush() settles: the enqueue is accepted.
        strictEqual(thrown, null);
        strictEqual(data, 'ab');
        continue;
      }
      ok(thrown instanceof TypeError, `tick ${n}`);
      strictEqual(data, 'a', `tick ${n}`);
      strictEqual(after, before, `tick ${n}`);
      if (before !== 0) threwInWindow = true;
    }
    // At least one retry landed while the writable's close was still in
    // flight (desiredSize not yet 0).
    ok(threwInWindow);
  },
};
