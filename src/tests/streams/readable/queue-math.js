// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Queue total-size arithmetic (the WPT floating-point-total-queue-size
// seeds). DIVERGENCE throughout: the spec requires the queue total to be
// tracked in double-precision floating point (TypeScript matches every
// WPT expectation); the C++ queue tracks integer-ish sizes — fractional
// contributions vanish and large totals saturate. Each C++ value below
// is pinned exactly as observed. TypeScript without spec_compliant_streams
// truncates each size as C++ does, but keeps the totals in doubles, and
// reads every chunk, a zero-size one included. Its desiredSize narrows
// through int as C++'s does (ledger #44), but past 2 ** 53 from a total
// that has lost precision.

import { strictEqual } from 'node:assert';
import { tsSpec, usingTsImpl } from 'which-impl';

function setup() {
  let controller;
  const rs = new ReadableStream(
    {
      start(c) {
        controller = c;
      },
    },
    {
      size(x) {
        return x;
      },
      highWaterMark: 0,
    }
  );
  return { reader: rs.getReader(), controller };
}

export const queueMathNearMaxSafeInteger = {
  async test() {
    const { reader, controller } = setup();
    controller.enqueue(2);
    strictEqual(controller.desiredSize, -2);
    controller.enqueue(Number.MAX_SAFE_INTEGER);
    const narrowed = usingTsImpl ? [0, 2] : [-1, 1];
    strictEqual(
      controller.desiredSize,
      tsSpec ? 0 - Number.MAX_SAFE_INTEGER - 2 : narrowed[0]
    );
    await reader.read();
    strictEqual(
      controller.desiredSize,
      tsSpec ? 0 - Number.MAX_SAFE_INTEGER - 2 + 2 : narrowed[1]
    );
    await reader.read();
    strictEqual(controller.desiredSize, 0);
  },
};

// The two near-zero WPT shapes use FRACTIONAL chunk sizes. KNOWN DEFECT
// on the C++ side (same family as bad-strategies' invalid-size hang): a
// fractional size truncates to zero in the queue total, and a read() of
// such a chunk spins the isolate synchronously — so on C++ only the
// synchronous enqueue-time desiredSize values are asserted (truncation
// pinned exactly) and no read is attempted. TypeScript runs the full
// WPT double-math shapes.
export const queueMathNearZeroClamped = {
  async test() {
    const { reader, controller } = setup();
    controller.enqueue(1e-16);
    strictEqual(controller.desiredSize, tsSpec ? -1e-16 : 0);
    controller.enqueue(1);
    strictEqual(controller.desiredSize, tsSpec ? 0 - 1e-16 - 1 : -1);
    if (!usingTsImpl) return;
    await reader.read();
    // Spec: subtracting the first chunk leaves the double-math residue.
    strictEqual(controller.desiredSize, tsSpec ? 0 - 1e-16 - 1 + 1e-16 : -1);
    await reader.read();
    strictEqual(controller.desiredSize, 0);
  },
};

// Spec DequeueValue clamps a total that rounding has taken below 0 to 0, so
// the residue does not carry into later enqueues (Node agrees). Here
// 1e-16 + 1 rounds to 1, and reading both chunks leaves about -1.1e-16.
export const queueMathResidueClampedAtDequeue = {
  async test() {
    const { reader, controller } = setup();
    controller.enqueue(1e-16);
    controller.enqueue(1);
    strictEqual(controller.desiredSize, -1);
    if (!usingTsImpl) return;
    await reader.read();
    await reader.read();
    strictEqual(controller.desiredSize, 0);
    controller.enqueue(1);
    strictEqual(controller.desiredSize, -1);
    controller.enqueue(2);
    strictEqual(controller.desiredSize, -3);
    await reader.read();
    strictEqual(controller.desiredSize, -2);
  },
};

// A residue above 0 is not clamped: it stays in the total (spec; Node
// agrees) until an enqueue's rounding absorbs it.
export const queueMathPositiveResidueKept = {
  async test() {
    const { reader, controller } = setup();
    controller.enqueue(0.1);
    controller.enqueue(0.2);
    strictEqual(controller.desiredSize, tsSpec ? 0 - (0.1 + 0.2) : 0);
    if (!usingTsImpl) return;
    await reader.read();
    await reader.read();
    strictEqual(
      controller.desiredSize,
      tsSpec ? 0 - (0.1 + 0.2 - 0.1 - 0.2) : 0
    );
    controller.enqueue(1);
    strictEqual(controller.desiredSize, -1);
  },
};

// Each tee branch's total is clamped as it reads (one queue, one total per
// branch; see the queued tee model in src/per_isolate/webstreams/AGENTS.md).
export const queueMathResidueClampedPerTeeBranch = {
  async test() {
    let controller;
    const rs = new ReadableStream(
      {
        start(c) {
          controller = c;
        },
      },
      { size: (x) => x, highWaterMark: 0 }
    );
    const [b1, b2] = rs.tee();
    const r1 = b1.getReader();
    const r2 = b2.getReader();
    controller.enqueue(1e-16);
    controller.enqueue(1);
    strictEqual(controller.desiredSize, -1);
    if (!usingTsImpl) return;
    await r1.read();
    await r1.read();
    await r2.read();
    // b2 still holds the 1.
    strictEqual(controller.desiredSize, tsSpec ? 0 - 1 + 1e-16 : -1);
    await r2.read();
    strictEqual(controller.desiredSize, 0);
    controller.enqueue(1);
    strictEqual(controller.desiredSize, -1);
  },
};

export const queueMathNearZeroEndsZero = {
  async test() {
    const { reader, controller } = setup();
    controller.enqueue(2e-16);
    strictEqual(controller.desiredSize, tsSpec ? -2e-16 : 0);
    controller.enqueue(1);
    strictEqual(controller.desiredSize, tsSpec ? 0 - 2e-16 - 1 : -1);
    if (!usingTsImpl) return;
    await reader.read();
    strictEqual(controller.desiredSize, tsSpec ? 0 - 2e-16 - 1 + 2e-16 : -1);
    await reader.read();
    strictEqual(controller.desiredSize, 0);
  },
};

// Reads desiredSize in start() and counts the pulls a stream with the given
// highWaterMark makes with no read pending, its pull enqueuing nothing.
async function desiredSizeAndPulls(highWaterMark, type) {
  let desiredSize;
  let pulls = 0;
  new ReadableStream(
    {
      type,
      start(c) {
        desiredSize = c.desiredSize;
      },
      pull() {
        pulls++;
      },
    },
    { highWaterMark }
  );
  await scheduler.wait(1);
  return { desiredSize, pulls };
}

// DIVERGENCE (ledger #44): C++ returns the controller's desiredSize as an
// int, which narrows as ToInt32 does, and decides with it whether to pull:
// a highWaterMark of 2 ** 31 reads as -2147483648 and pulls nothing, one of
// 2 ** 32 + 5 as 5. TypeScript without spec_compliant_streams narrows as
// C++ does; with the flag the desired size is the double difference.
export const desiredSizeNarrowsToInt = {
  async test() {
    const wide = await desiredSizeAndPulls(2 ** 31);
    strictEqual(wide.desiredSize, tsSpec ? 2 ** 31 : -(2 ** 31));
    strictEqual(wide.pulls, tsSpec ? 1 : 0);
    const wrapped = await desiredSizeAndPulls(2 ** 32 + 5);
    strictEqual(wrapped.desiredSize, tsSpec ? 2 ** 32 + 5 : 5);
    strictEqual(wrapped.pulls, 1);
  },
};
