// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// GC interactions for BYOB machinery. The heavier collection-pressure
// regressions live in api/tests/streams-internal-read-buffer-gc-test.js
// and the autovuln suites; these are the suite-local liveness pins.
// Requires --expose-gc (set in all cell configs).

import { strictEqual, ok, throws } from 'node:assert';
import { tsSpec, usingTsImpl } from 'which-impl';
import { rejectionOf } from 'helpers';

async function collectGarbage() {
  for (let i = 0; i < 3; i++) {
    gc();
    await scheduler.wait(5);
  }
}

// A byte controller whose stream was teed with both branches left
// unreachable.
function makeTeedAway(source = {}, highWaterMark = 4) {
  let controller;
  const rs = new ReadableStream(
    {
      ...source,
      type: 'bytes',
      start(c) {
        controller = c;
      },
    },
    { highWaterMark }
  );
  (() => {
    rs.tee();
  })();
  return controller;
}

// Both tee branches collected while the source still holds the controller.
// A parity pin of the observable surface only: enqueue() accepts each
// chunk, desiredSize stays at the high-water mark, no byobRequest is
// minted, and close() then a late enqueue() behave as ever. Whether the
// dropped chunks are retained is checked in the readable suite's gc.js;
// a byte stream cannot express it, since enqueue() transfers the chunk's
// buffer and leaves nothing to hold a WeakRef to.
export const teeBranchesCollected = {
  async test() {
    const controller = makeTeedAway();
    await collectGarbage();
    strictEqual(controller.desiredSize, 4);
    for (let i = 0; i < 16; i++) {
      controller.enqueue(new Uint8Array(1024));
    }
    strictEqual(controller.desiredSize, 4);
    strictEqual(controller.byobRequest, null);
    controller.close();
    strictEqual(controller.desiredSize, 0);
    throws(() => controller.enqueue(new Uint8Array(1)), TypeError);
  },
};

// Collects the branch teeSurvivorBranchCollected leaves behind, as the
// readable suite's collectTeeSurvivor() does: a synchronous gc() under
// TypeScript, whose branch is a V8 heap object, so in the caller's job.
// Under C++ the GC runs from a V8 task, queued before yielding so that it
// runs before this test resumes: a synchronous gc() scans the native stack
// conservatively for C++ heap objects, so a stale stack slot can keep the
// C++ branch alive.
async function collectTeeSurvivor() {
  if (usingTsImpl) {
    gc();
    return;
  }
  const collected = gc({ type: 'major', execution: 'async' });
  await scheduler.wait(0);
  await collected;
}

// One branch cancelled, the other collected: the controller's own queries
// notice the collected consumer, under TypeScript in the same job as the
// gc(), before any finalization callback can run (the readable suite's
// teeSurvivorBranchCollected). Either branch may be the survivor. enqueue()
// drops, desiredSize stays at the high-water mark, no byobRequest is minted.
export const teeSurvivorBranchCollected = {
  async test() {
    for (const cancelFirst of [true, false]) {
      let controller;
      const rs = new ReadableStream(
        {
          type: 'bytes',
          start(c) {
            controller = c;
          },
        },
        { highWaterMark: 4 }
      );
      (() => {
        const [a, b] = rs.tee();
        // A lone branch's cancel promise pends under TypeScript (ledger #14).
        (cancelFirst ? a : b).cancel('bye');
      })();
      await scheduler.wait(1);
      await collectTeeSurvivor();
      strictEqual(controller.desiredSize, 4, `cancelFirst=${cancelFirst}`);
      for (let i = 0; i < 16; i++) controller.enqueue(new Uint8Array(1024));
      strictEqual(controller.desiredSize, 4, `cancelFirst=${cancelFirst}`);
      strictEqual(controller.byobRequest, null, `cancelFirst=${cancelFirst}`);
    }
  },
};

// A pull source with both branches collected (ledger #26, the readable
// suite's #20). TypeScript releases the source: pull() is never called
// again. C++ keeps pulling for consumers that no longer exist, so a source
// that enqueues on every pull runs until the stream closes.
export const teeBranchesCollectedPullStops = {
  async test() {
    let pulls = 0;
    const controller = makeTeedAway(
      {
        async pull(c) {
          pulls++;
          await scheduler.wait(1);
          // Bound the C++ side's loop so it does not outlive the test.
          if (pulls >= 200) c.close();
          else c.enqueue(new Uint8Array(1));
        },
      },
      1
    );
    await collectGarbage();
    strictEqual(controller.desiredSize, 1);
    const pullsAfterCollection = pulls;
    // An enqueue is what restarts the C++ loop once the consumers are gone.
    controller.enqueue(new Uint8Array(1));
    await scheduler.wait(50);
    if (usingTsImpl) {
      strictEqual(pulls, pullsAfterCollection);
    } else {
      ok(pulls > pullsAfterCollection, `C++ keeps pulling (${pulls})`);
    }
  },
};

// A byobRequest the source holds across tee() (ledger #25), with both
// branches collected: no consumer is left to read what a respond() would
// deliver. TypeScript retires the request once the controller's queries
// notice the collected branches, and mints none over the held read
// again. C++ keeps the request.
export const teeHeldByobRequestBranchesCollected = {
  async test() {
    let controller;
    const rs = new ReadableStream({
      type: 'bytes',
      start(c) {
        controller = c;
      },
    });
    const reader = rs.getReader({ mode: 'byob' });
    const read = reader.read(new Uint8Array(4));
    await scheduler.wait(5);
    const request = controller.byobRequest;
    reader.releaseLock();
    await rejectionOf(read);
    (() => {
      rs.tee();
    })();
    // Ledger #47: null with spec_compliant_streams, though still held.
    strictEqual(controller.byobRequest, tsSpec ? null : request);
    await collectGarbage();
    strictEqual(controller.desiredSize, 0);
    if (usingTsImpl) {
      strictEqual(request.view, null);
      strictEqual(controller.byobRequest, null);
    } else {
      strictEqual(request.view.byteLength, 4);
      strictEqual(controller.byobRequest, request);
    }
  },
};

// A pending BYOB read whose stream and reader references are dropped
// still completes when the controller responds.
export const pendingByobReadSurvivesGc = {
  async test() {
    let controller;
    let read;
    {
      let reader;
      {
        const rs = new ReadableStream({
          type: 'bytes',
          start(c) {
            controller = c;
          },
        });
        reader = rs.getReader({ mode: 'byob' });
      }
      await scheduler.wait(10);
      gc();
      read = reader.read(new Uint8Array(4));
      reader = undefined;
    }
    await scheduler.wait(10);
    gc();
    const req = controller.byobRequest;
    ok(req !== null);
    req.view[0] = 42;
    req.respond(1);
    controller = undefined;
    const { value, done } = await read;
    strictEqual(done, false);
    strictEqual(value.byteLength, 1);
    strictEqual(value[0], 42);
  },
};

// A byobRequest held across gc() with the stream reference dropped
// remains usable.
export const byobRequestSurvivesGc = {
  async test() {
    let req;
    let read;
    {
      let controller;
      const rs = new ReadableStream({
        type: 'bytes',
        start(c) {
          controller = c;
        },
      });
      const reader = rs.getReader({ mode: 'byob' });
      read = reader.read(new Uint8Array(2));
      await scheduler.wait(5);
      req = controller.byobRequest;
      ok(req !== null);
    }
    await scheduler.wait(10);
    gc();
    req.view[0] = 7;
    req.respond(1);
    const { value } = await read;
    strictEqual(value[0], 7);
  },
};

// A byte stream that has closed, been cancelled or errored releases its
// underlying source (the readable suite's sourceReleasedOnceEnded), while
// the stream and its controller stay reachable; a stream still open keeps
// it, unless the source has only start(), which leaves no algorithm to
// keep it by (parity).
export const sourceReleasedOnceEnded = {
  async test() {
    for (const startOnly of [false, true]) {
      for (const end of ['open', 'close', 'cancel', 'error']) {
        const label = startOnly ? `${end}, start only` : end;
        let controller;
        let ref;
        const stream = (() => {
          const source = {
            type: 'bytes',
            start(c) {
              controller = c;
            },
            ...(startOnly ? {} : { pull() {}, cancel() {} }),
          };
          ref = new WeakRef(source);
          return new ReadableStream(source, { highWaterMark: 4 });
        })();
        await scheduler.wait(1);
        if (end === 'close') controller.close();
        if (end === 'cancel') await stream.cancel();
        if (end === 'error') controller.error(new Error('boom'));
        await collectGarbage();
        strictEqual(
          ref.deref() !== undefined,
          end === 'open' && !startOnly,
          label
        );
        strictEqual(
          controller.desiredSize,
          { open: 4, close: 0, cancel: 0, error: null }[end],
          label
        );
        strictEqual(stream.locked, false, label);
      }
    }
  },
};

// Starts a BYOB read on a byte stream whose only references the caller
// keeps are the controller, the reader and the read promise. The read
// stays pending across gc().
function pendingByobReadOnDroppedStream() {
  let controller;
  let cancelReason;
  const reader = new ReadableStream({
    type: 'bytes',
    start(c) {
      controller = c;
    },
    cancel(reason) {
      cancelReason = reason;
    },
  }).getReader({ mode: 'byob' });
  return {
    controller,
    reader,
    read: reader.read(new Uint8Array(8)),
    cancelReason: () => cancelReason,
  };
}

// A pending BYOB read collected over, then errored by the held controller,
// rejects with the error (parity).
export const pendingByobReadRejectsOnErrorAfterGc = {
  async test() {
    const { controller, read } = pendingByobReadOnDroppedStream();
    await collectGarbage();
    const boom = new Error('boom');
    controller.error(boom);
    strictEqual(await rejectionOf(read), boom);
  },
};

// A pending BYOB read collected over, then canceled through the reader,
// resolves done, and the source sees the reason. The value is undefined
// under TypeScript with spec_compliant_streams, and an empty view under
// C++ and TypeScript without the flag (ledger #22).
export const pendingByobReadSettlesOnCancelAfterGc = {
  async test() {
    const { reader, read, cancelReason } = pendingByobReadOnDroppedStream();
    await collectGarbage();
    await reader.cancel('bye');
    const { value, done } = await read;
    ok(done);
    if (tsSpec) {
      strictEqual(value, undefined);
    } else {
      strictEqual(value.byteLength, 0);
    }
    strictEqual(cancelReason(), 'bye');
  },
};
