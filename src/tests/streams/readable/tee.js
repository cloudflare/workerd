// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// ReadableStream.tee(): branch independence, cancellation composition,
// and error propagation. The value-stream halves of
// streams-tee-edge-cases-test.js live here (the byte-stream tee tests
// belong to the readable-byte suite); the WPT tee.any C++
// expectedFailures narrow mostly to the cancel-reason composite and
// pull-timing bookkeeping.

import { strictEqual, ok, deepStrictEqual } from 'node:assert';
import { tsSpec, usingTsImpl } from 'which-impl';
import { drainToArray } from 'helpers';

// Consuming one branch fully does not disturb the other; both see every
// chunk (parity; migrated).
export const teeConsumeOneBranchFully = {
  async test() {
    let pullCount = 0;
    const rs = new ReadableStream({
      pull(controller) {
        pullCount++;
        if (pullCount <= 5) controller.enqueue(pullCount);
        else controller.close();
      },
    });
    const [branch1, branch2] = rs.tee();
    deepStrictEqual(await drainToArray(branch1), [1, 2, 3, 4, 5]);
    ok(!branch2.locked);
    deepStrictEqual(await drainToArray(branch2), [1, 2, 3, 4, 5]);
  },
};

// Asymmetric read rates: both branches still see every chunk in order
// (parity; migrated).
export const teeDifferentReadRates = {
  async test() {
    let counter = 0;
    const rs = new ReadableStream({
      pull(controller) {
        counter++;
        if (counter <= 10) controller.enqueue(counter);
        else controller.close();
      },
    });
    const [branch1, branch2] = rs.tee();
    const reader1 = branch1.getReader();
    const reader2 = branch2.getReader();
    const results1 = [];
    const results2 = [];
    for (let i = 0; i < 10; i++) {
      results1.push((await reader1.read()).value);
      if (i % 2 === 1) results2.push((await reader2.read()).value);
    }
    for (;;) {
      const { value, done } = await reader2.read();
      if (done) break;
      results2.push(value);
    }
    for (;;) {
      const { value, done } = await reader1.read();
      if (done) break;
      results1.push(value);
    }
    deepStrictEqual(results1, [1, 2, 3, 4, 5, 6, 7, 8, 9, 10]);
    deepStrictEqual(results2, [1, 2, 3, 4, 5, 6, 7, 8, 9, 10]);
  },
};

// Canceling one branch keeps the source alive for the other (parity;
// migrated).
export const teeCancelSlowBranch = {
  async test() {
    let counter = 0;
    let sourceCancelled = false;
    const rs = new ReadableStream({
      pull(controller) {
        counter++;
        if (counter <= 20) controller.enqueue(counter);
        else controller.close();
      },
      cancel() {
        sourceCancelled = true;
      },
    });
    const [branch1, branch2] = rs.tee();
    const reader1 = branch1.getReader();
    const reader2 = branch2.getReader();
    for (let i = 0; i < 5; i++) {
      await reader1.read();
      await reader2.read();
    }
    // A lone branch's cancel promise stays pending until the OTHER branch
    // cancels under TypeScript (spec; pinned in teeCancelReasonComposite),
    // so it must not be awaited here.
    const cancel2 = reader2.cancel('No longer needed');
    if (!usingTsImpl) await cancel2;
    await scheduler.wait(10);
    ok(!sourceCancelled);
    const remaining = [];
    for (;;) {
      const { value, done } = await reader1.read();
      if (done) break;
      remaining.push(value);
    }
    strictEqual(remaining.length, 15);
    strictEqual(remaining[0], 6);
    strictEqual(remaining[14], 20);
  },
};

// High chunk counts flow through both branches intact (parity;
// migrated).
export const teeLargeChunkCount = {
  async test() {
    const CHUNK_COUNT = 1000;
    let counter = 0;
    const rs = new ReadableStream({
      pull(controller) {
        if (counter < CHUNK_COUNT) controller.enqueue(counter++);
        else controller.close();
      },
    });
    const [branch1, branch2] = rs.tee();
    async function consumeBranch(branch) {
      let count = 0;
      let sum = 0;
      for (const value of await drainToArray(branch)) {
        count++;
        sum += value;
      }
      return { count, sum };
    }
    const [result1, result2] = await Promise.all([
      consumeBranch(branch1),
      consumeBranch(branch2),
    ]);
    strictEqual(result1.count, CHUNK_COUNT);
    strictEqual(result2.count, CHUNK_COUNT);
    strictEqual(result1.sum, 499500);
    strictEqual(result2.sum, 499500);
  },
};

// tee() after a partial read resumes from the current position on both
// branches (parity; migrated).
export const teeAfterPartialRead = {
  async test() {
    let counter = 0;
    const rs = new ReadableStream({
      pull(controller) {
        counter++;
        if (counter <= 10) controller.enqueue(counter);
        else controller.close();
      },
    });
    const originalReader = rs.getReader();
    strictEqual((await originalReader.read()).value, 1);
    originalReader.releaseLock();
    const [branch1, branch2] = rs.tee();
    strictEqual((await branch1.getReader().read()).value, 2);
    strictEqual((await branch2.getReader().read()).value, 2);
  },
};

// Erroring the source propagates the very error object to pending reads
// on BOTH branches (parity; the WPT tee.any seed fails on recording
// bookkeeping, not the propagation itself).
export const teeErrorPropagatesBothBranches = {
  async test() {
    const err = new Error('src-err');
    let controller;
    const rs = new ReadableStream({
      start(c) {
        controller = c;
      },
    });
    const [b1, b2] = rs.tee();
    const read1 = b1.getReader().read();
    const read2 = b2.getReader().read();
    controller.error(err);
    let e1, e2;
    await read1.catch((e) => (e1 = e));
    await read2.catch((e) => (e2 = e));
    strictEqual(e1, err);
    strictEqual(e2, err);
  },
};

// DIVERGENCE (the WPT tee.any cancel-aggregation seeds, including the
// two tests that HANG the TypeScript WPT run): when both branches
// cancel, the spec passes the source an ARRAY [reason1, reason2].
// TypeScript intentionally passes an AggregateError carrying both
// reasons (in the order the branches cancelled, by identity), and the
// FIRST branch's cancel promise stays pending until the second branch
// cancels. C++, like TypeScript without spec_compliant_streams, runs the
// source cancel with only the reason of whichever branch completed the
// pair, and the first branch's cancel promise fulfills immediately.
export const teeCancelReasonComposite = {
  async test() {
    const r1 = { branch: 1 };
    const r2 = { branch: 2 };
    let cancelReason = 'not-called';
    const rs = new ReadableStream({
      cancel(reason) {
        cancelReason = reason;
      },
    });
    const [b1, b2] = rs.tee();

    let c1State = 'pending';
    const c1 = b1.cancel(r1).then(() => (c1State = 'fulfilled'));
    await scheduler.wait(10);
    strictEqual(cancelReason, 'not-called');
    strictEqual(c1State, tsSpec ? 'pending' : 'fulfilled');

    await b2.cancel(r2);
    await c1;
    strictEqual(c1State, 'fulfilled');
    if (tsSpec) {
      ok(cancelReason instanceof AggregateError);
      strictEqual(cancelReason.errors.length, 2);
      strictEqual(cancelReason.errors[0], r1);
      strictEqual(cancelReason.errors[1], r2);
    } else {
      strictEqual(cancelReason, r2);
    }
  },
};

// Both behaviors are order-dependent: under C++ whichever branch completes
// the pair supplies the reason; TypeScript aggregates the reasons in the
// order the branches cancelled (reversed order pinned here).
export const teeCancelReverseOrder = {
  async test() {
    const r1 = { branch: 1 };
    const r2 = { branch: 2 };
    let cancelReason = 'not-called';
    const rs = new ReadableStream({
      cancel(reason) {
        cancelReason = reason;
      },
    });
    const [b1, b2] = rs.tee();
    b2.cancel(r2);
    await b1.cancel(r1);
    await scheduler.wait(10);
    if (tsSpec) {
      ok(cancelReason instanceof AggregateError);
      strictEqual(cancelReason.errors.length, 2);
      strictEqual(cancelReason.errors[0], r2);
      strictEqual(cancelReason.errors[1], r1);
    } else {
      strictEqual(cancelReason, r1);
    }
  },
};

// Reading one branch drives exactly one pull per read while the other
// branch's queue buffers (parity on this shape).
export const teePullPerRead = {
  async test() {
    let pulls = 0;
    const rs = new ReadableStream(
      {
        pull(c) {
          pulls++;
          c.enqueue(pulls);
        },
      },
      { highWaterMark: 0 }
    );
    const [b1] = rs.tee();
    await scheduler.wait(10);
    strictEqual(pulls, 0);
    const reader1 = b1.getReader();
    for (let i = 1; i <= 3; i++) {
      strictEqual((await reader1.read()).value, i);
    }
    await scheduler.wait(10);
    strictEqual(pulls, 3);
  },
};

// Backpressure follows the SLOWEST branch (parity; a deliberate spec
// divergence of the queued tee model). A push source that enqueues only
// while desiredSize > 0 stalls the reading branch once the idle branch's
// backlog reaches the high-water mark; the spec's per-branch queues would
// keep it flowing. Reading the idle branch, or cancelling it, resumes the
// flow. The pull trigger is unaffected: a pending read on any branch
// triggers a pull regardless of desiredSize.
export const teeBackpressureFollowsSlowestBranch = {
  async test() {
    let controller;
    let next = 0;
    const pump = () => {
      while (controller.desiredSize > 0) controller.enqueue(next++);
    };
    const rs = new ReadableStream(
      {
        start(c) {
          controller = c;
        },
      },
      { highWaterMark: 4 }
    );
    const [b1, b2] = rs.tee();
    pump();
    const reader1 = b1.getReader();
    for (let i = 0; i < 4; i++) {
      strictEqual((await reader1.read()).value, i);
    }
    pump();
    strictEqual(next, 4);
    strictEqual(controller.desiredSize, 0);
    const stalled = reader1.read();
    const outcome = await Promise.race([
      stalled.then(() => 'settled'),
      scheduler.wait(20).then(() => 'pending'),
    ]);
    strictEqual(outcome, 'pending');

    const reader2 = b2.getReader();
    strictEqual((await reader2.read()).value, 0);
    pump();
    strictEqual((await stalled).value, 4);

    // The idle branch's backlog is back at the high-water mark; leaving
    // lifts the stall. Its cancel is not awaited alone: under the TS
    // implementation a lone branch cancel pends until the other branch
    // cancels (ledger #11).
    strictEqual(controller.desiredSize, 0);
    const stalledAgain = reader1.read();
    const cancel2 = reader2.cancel();
    pump();
    strictEqual((await stalledAgain).value, 5);
    await Promise.all([reader1.cancel(), cancel2]);
  },
};

const PENDING = Symbol('pending');
async function settledValue(promise) {
  return Promise.race([promise, scheduler.wait(50).then(() => PENDING)]);
}

// Once close is requested, a branch that cancels while every other branch
// has drained to the close gets its cancel settled with undefined, and the
// source is not cancelled: the source has closed (parity; Node agrees).
export const teeCancelAfterSiblingDrainedToClose = {
  async test() {
    let controller;
    const cancels = [];
    const rs = new ReadableStream({
      start(c) {
        controller = c;
      },
      cancel(reason) {
        cancels.push(reason);
      },
    });
    const [b1, b2] = rs.tee();
    const r1 = b1.getReader();
    const r2 = b2.getReader();
    controller.enqueue('x');
    strictEqual((await r1.read()).value, 'x');
    controller.close();
    strictEqual(await settledValue(r1.closed), undefined);
    // b2 still holds 'x'.
    strictEqual(await settledValue(r2.cancel('bye')), undefined);
    deepStrictEqual(cancels, []);
  },
};

// The same when the branch leaves by being errored through the Node.js
// interop hook (TypeScript only: C++ has no hook). Three consumers: a
// branch cancelled before the close waits for the source's end, which
// comes once the errored branch has left and the third has drained.
// Without spec_compliant_streams it settles at once, as in C++.
export const teeCancelSettlesWhenErroredBranchLeavesAfterClose = {
  async test() {
    if (!usingTsImpl) return;
    const kErrorHook = Symbol.for('nodejs.webstream.controllerErrorFunction');
    let controller;
    const cancels = [];
    const rs = new ReadableStream({
      start(c) {
        controller = c;
      },
      cancel(reason) {
        cancels.push(reason);
      },
    });
    const [a, b] = rs.tee();
    const [b1, b2] = b.tee();
    const ra = a.getReader();
    const r1 = b1.getReader();
    controller.enqueue('x');
    const cancelA = ra.cancel('a');
    strictEqual((await r1.read()).value, 'x');
    controller.close();
    strictEqual(await settledValue(r1.closed), undefined);
    strictEqual(await settledValue(cancelA), tsSpec ? PENDING : undefined);
    // b2 still holds 'x'.
    b2[kErrorHook](new Error('boom'));
    strictEqual(await settledValue(cancelA), undefined);
    deepStrictEqual(cancels, []);
  },
};
