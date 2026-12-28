// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// BYOB reads on tee() branches of identity streams. Under TypeScript with
// spec_compliant_streams (ledger #23) a branch's BYOB read spans the writes
// already made, like a direct reader's (ledger #22), and a write settles
// once the slowest branch has read its last byte — or once a branch is
// starved (see tee-backpressure.js), so an idle branch never stalls the
// writer. Under C++, and TypeScript without the flag, a branch's read is
// capped by the sizes the first-reading branch requested, and a write
// settles once that branch has read it.

import { deepStrictEqual, strictEqual } from 'node:assert';
import { tsSpec } from 'which-impl';

const tick = () => scheduler.wait(0);

function settleFlags(promises) {
  const flags = promises.map(() => false);
  promises.forEach((p, i) =>
    p.then(
      () => (flags[i] = true),
      () => (flags[i] = 'rejected')
    )
  );
  return flags;
}

// Reads with the given view size, then yields a turn so any write
// settlement triggered by the read runs before callers snapshot `settled`.
async function readStep(reader, size) {
  const promise =
    size === undefined ? reader.read() : reader.read(new Uint8Array(size));
  const result = await promise;
  await tick();
  return result.done ? 'done' : [...result.value].join('');
}

// Runs `steps` ([reader, viewSize or undefined for a default read, label])
// and logs each read's bytes with every write's settlement so far.
async function runSteps(steps, settled, extra = () => []) {
  const log = [];
  for (const [reader, size, label] of steps) {
    log.push([label, await readStep(reader, size), [...settled], ...extra()]);
  }
  return log;
}

export const teeByobBranchesReadDifferentSizes = {
  async test() {
    for (const make of [
      () => new IdentityTransformStream(),
      () => new FixedLengthStream(15),
    ]) {
      const stream = make();
      const writer = stream.writable.getWriter();
      const [a, b] = stream.readable.tee();
      const ra = a.getReader({ mode: 'byob' });
      const rb = b.getReader({ mode: 'byob' });
      const settled = settleFlags([
        writer.write(new Uint8Array(10).fill(1)),
        writer.write(new Uint8Array(5).fill(2)),
      ]);
      const log = await runSteps(
        [
          [ra, 3, 'A3'],
          [rb, 7, 'B7'],
          [ra, 12, 'A12'],
          [rb, 12, 'B12'],
        ],
        settled
      );
      deepStrictEqual(
        log,
        tsSpec
          ? [
              ['A3', '111', [false, false]],
              ['B7', '1111111', [false, false]],
              ['A12', '111111122222', [false, false]],
              ['B12', '11122222', [true, true]],
            ]
          : [
              ['A3', '111', [false, false]],
              ['B7', '111', [false, false]],
              ['A12', '1111111', [true, false]],
              ['B12', '1111111', [true, false]],
            ]
      );
      if (!tsSpec) {
        deepStrictEqual(
          await runSteps(
            [
              [ra, 12, 'A12'],
              [rb, 12, 'B12'],
            ],
            settled
          ),
          [
            ['A12', '22222', [true, true]],
            ['B12', '22222', [true, true]],
          ]
        );
      }
      writer.close();
      deepStrictEqual(
        [await readStep(ra, 4), await readStep(rb, 4)],
        ['done', 'done']
      );
    }
  },
};

// A lagging branch holds the writer's desiredSize: the bytes count until the
// slowest branch has read them (TypeScript with spec_compliant_streams), or
// until the first-reading branch has (C++, and TypeScript without the
// flag).
export const teeLaggingBranchHoldsWriterDesiredSize = {
  async test() {
    const its = new IdentityTransformStream({ highWaterMark: 20 });
    const writer = its.writable.getWriter();
    const [a, b] = its.readable.tee();
    const ra = a.getReader({ mode: 'byob' });
    const rb = b.getReader({ mode: 'byob' });
    const settled = settleFlags([
      writer.write(new Uint8Array(10).fill(1)),
      writer.write(new Uint8Array(5).fill(2)),
    ]);
    deepStrictEqual(writer.desiredSize, 5);
    const log = await runSteps(
      [
        [ra, 20, 'A20'],
        [rb, 4, 'B4'],
        [rb, 20, 'B20'],
      ],
      settled,
      () => [writer.desiredSize]
    );
    deepStrictEqual(
      log,
      tsSpec
        ? [
            ['A20', '1'.repeat(10) + '22222', [false, false], 5],
            ['B4', '1111', [false, false], 5],
            ['B20', '111111' + '22222', [true, true], 20],
          ]
        : [
            ['A20', '1'.repeat(10), [true, false], 15],
            ['B4', '1111', [true, false], 15],
            ['B20', '111111', [true, false], 15],
          ]
    );
    if (!tsSpec) {
      deepStrictEqual(await runSteps([[rb, 20, 'B20']], settled), [
        ['B20', '22222', [true, true]],
      ]);
      deepStrictEqual(writer.desiredSize, 20);
    }
  },
};

// Cancelling the slower branch settles what the survivor has read.
export const teeCancelSlowerBranchSettlesWrites = {
  async test() {
    const its = new IdentityTransformStream();
    const writer = its.writable.getWriter();
    const [a, b] = its.readable.tee();
    const ra = a.getReader({ mode: 'byob' });
    const write = writer.write(new Uint8Array([1, 2, 3]));
    const settled = settleFlags([write]);
    deepStrictEqual(await runSteps([[ra, 8, 'A8']], settled), [
      ['A8', '123', [!tsSpec]],
    ]);
    // Not awaited: under TypeScript with spec_compliant_streams one
    // branch's cancel promise settles only once both branches have
    // cancelled (tee-backpressure.js).
    b.cancel(new Error('b done'));
    await write;
    deepStrictEqual(settled, [true]);
  },
};

// A BYOB branch spans writes (TypeScript with spec_compliant_streams) while
// a default-reader branch still takes one write per read.
export const teeMixedByobAndDefaultReaders = {
  async test() {
    const its = new IdentityTransformStream();
    const writer = its.writable.getWriter();
    const [a, b] = its.readable.tee();
    const ra = a.getReader({ mode: 'byob' });
    const rb = b.getReader();
    const settled = settleFlags([
      writer.write(new Uint8Array([1, 1, 1, 1])),
      writer.write(new Uint8Array([2, 2, 2, 2])),
    ]);
    const log = await runSteps(
      [
        [ra, 8, 'A8'],
        [rb, undefined, 'B'],
        [rb, undefined, 'B'],
      ],
      settled
    );
    deepStrictEqual(
      log,
      tsSpec
        ? [
            ['A8', '11112222', [false, false]],
            ['B', '1111', [true, false]],
            ['B', '2222', [true, true]],
          ]
        : [
            ['A8', '1111', [true, false]],
            ['B', '1111', [true, false]],
            ['B', '2222', [true, true]],
          ]
    );
  },
};

// A branch's BYOB read can take part of a write, leaving the rest for later
// reads. The other branch's chunks have buffers of their own: transferring
// one leaves the rest of the write intact for both branches. Copying the
// part consults neither the ArrayBuffer nor the %TypedArray% species.
export const teePartialByobReadLeavesRestIntact = {
  async test() {
    const TypedArray = Object.getPrototypeOf(Uint8Array);
    const saved = [ArrayBuffer, TypedArray].map((ctor) => [
      ctor,
      Object.getOwnPropertyDescriptor(ctor, Symbol.species),
    ]);
    let calls = 0;
    for (const [ctor] of saved) {
      Object.defineProperty(ctor, Symbol.species, {
        get() {
          calls++;
          return ctor;
        },
        configurable: true,
      });
    }
    const aBytes = [];
    const bBytes = [];
    let written;
    try {
      const its = new IdentityTransformStream();
      const writer = its.writable.getWriter();
      const [a, b] = its.readable.tee();
      const ra = a.getReader({ mode: 'byob' });
      const rb = b.getReader();
      written = writer.write(new Uint8Array([1, 2, 3, 4, 5, 6]));
      const first = await ra.read(new Uint8Array(2));
      deepStrictEqual([...first.value], [1, 2]);
      const other = await rb.read();
      aBytes.push(...first.value);
      bBytes.push(...other.value);
      other.value.buffer.transfer();
      while (aBytes.length < 6) {
        const { value } = await ra.read(new Uint8Array(6));
        aBytes.push(...value);
      }
      while (bBytes.length < 6) {
        const { value } = await rb.read();
        bBytes.push(...value);
      }
    } finally {
      for (const [ctor, desc] of saved) {
        Object.defineProperty(ctor, Symbol.species, desc);
      }
    }
    strictEqual(calls, 0);
    deepStrictEqual(aBytes, [1, 2, 3, 4, 5, 6]);
    deepStrictEqual(bBytes, [1, 2, 3, 4, 5, 6]);
    await written;
  },
};

// Nested tees: every leaf reads the whole content with its own view size,
// and the writes and close settle once all leaves have read everything.
export const nestedTeeByobLeavesReadDifferentSizes = {
  async test() {
    const its = new IdentityTransformStream();
    const writer = its.writable.getWriter();
    const [a, b] = its.readable.tee();
    const [c, d] = a.tee();
    const writes = [
      writer.write(new TextEncoder().encode('nested ')),
      writer.write(new TextEncoder().encode('byob ')),
      writer.write(new TextEncoder().encode('tee')),
      writer.close(),
    ];
    const readAll = async (branch, size) => {
      const reader = branch.getReader({ mode: 'byob' });
      const dec = new TextDecoder();
      let text = '';
      for (;;) {
        const { value, done } = await reader.read(new Uint8Array(size));
        if (done) return text + dec.decode();
        text += dec.decode(value, { stream: true });
      }
    };
    deepStrictEqual(
      await Promise.all([readAll(b, 2), readAll(c, 5), readAll(d, 16)]),
      ['nested byob tee', 'nested byob tee', 'nested byob tee']
    );
    await Promise.all(writes);
  },
};
