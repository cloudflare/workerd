// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Byte-stream construction: type/strategy validation and defaults.

import { deepStrictEqual, strictEqual, throws } from 'node:assert';
import { tsSpec } from 'which-impl';

const outOfIntRange = {
  name: 'TypeError',
  message:
    'Value out of range. Must be between -2147483648 and 2147483647 (inclusive).',
};

// DIVERGENCE (the WPT general.any seed): a size() in the strategy of a
// byte stream is rejected by TypeScript with spec_compliant_streams
// (spec: RangeError) but silently accepted — and ignored — by C++ and by
// TypeScript without the flag. The spec rejects it before checking
// highWaterMark; C++ converts an invalid highWaterMark to an integer
// first and throws TypeError.
export const sizeStrategyForBytes = {
  test() {
    for (const highWaterMark of [4, -1]) {
      const construct = () =>
        new ReadableStream(
          { type: 'bytes' },
          {
            size() {
              return 1;
            },
            highWaterMark,
          }
        );
      if (tsSpec) {
        throws(construct, {
          name: 'RangeError',
          message: 'The strategy for a byte stream cannot have a size function',
        });
      } else if (highWaterMark < 0) {
        throws(construct, {
          name: 'TypeError',
          message:
            'The value cannot be converted because it is negative and this API expects a positive bigint.',
        });
      } else {
        construct();
      }
    }
  },
};

// DIVERGENCE: autoAllocateChunkSize conversion. Zero, a negative number,
// NaN, a non-numeric string and ±Infinity throw TypeError on both sides
// (different messages), and a fraction truncates in both, so -0.5 is zero
// (and fractionalAutoAllocateChunkSize). C++, and TypeScript without
// spec_compliant_streams, convert the member as an int, so 2 ** 31 and up
// throw. With the flag, TypeScript converts it as the spec's
// [EnforceRange] unsigned long long and then rejects zero, so it accepts
// up to 2 ** 53 - 1 and throws from 2 ** 53.
export const autoAllocateChunkSizeValidated = {
  test() {
    const notZero = 'autoAllocateChunkSize cannot be zero';
    const outOfRange =
      'autoAllocateChunkSize must be a finite number from 0 to 2^53 - 1';
    for (const [bad, message] of [
      [0, notZero],
      [-0.5, notZero],
      [-1, outOfRange],
      [NaN, outOfRange],
      ['a', outOfRange],
      [Infinity, outOfRange],
      [-Infinity, outOfRange],
    ]) {
      throws(
        () => new ReadableStream({ type: 'bytes', autoAllocateChunkSize: bad }),
        {
          name: 'TypeError',
          message: tsSpec
            ? message
            : 'The autoAllocateChunkSize option cannot be zero.',
        }
      );
    }
    new ReadableStream({ type: 'bytes', autoAllocateChunkSize: 2 ** 31 - 1 });
    for (const big of [2 ** 31, 2 ** 53 - 1]) {
      const construct = () =>
        new ReadableStream({ type: 'bytes', autoAllocateChunkSize: big });
      if (tsSpec) {
        construct();
      } else {
        throws(construct, outOfIntRange);
      }
    }
    for (const big of [2 ** 53, 2 ** 64]) {
      throws(
        () => new ReadableStream({ type: 'bytes', autoAllocateChunkSize: big }),
        tsSpec ? { name: 'TypeError', message: outOfRange } : outOfIntRange
      );
    }
  },
};

// (no divergence) A fractional autoAllocateChunkSize truncates, as the
// spec's [EnforceRange] conversion does: 1.5 and 3.9 give a default
// read's byobRequest 1- and 3-byte views.
export const fractionalAutoAllocateChunkSize = {
  async test() {
    for (const [autoAllocateChunkSize, viewSize] of [
      [1.5, 1],
      [3.9, 3],
    ]) {
      let seen;
      const rs = new ReadableStream({
        type: 'bytes',
        autoAllocateChunkSize,
        pull(c) {
          const { view } = c.byobRequest;
          seen = view.byteLength;
          view[0] = 7;
          c.byobRequest.respond(1);
        },
      });
      const { value } = await rs.getReader().read();
      strictEqual(seen, viewSize);
      deepStrictEqual([...value], [7]);
    }
  },
};

// DIVERGENCE: argument conversion order on a byte source, every member
// logged (the readable suite's argumentConversionOrder, ledger #2, for a
// default source). The spec (TypeScript with spec_compliant_streams)
// converts the strategy first (highWaterMark and its ToNumber, then
// size), then the source; C++ converts the source first, then the
// strategy in the same order. Both
// read every member of the source: C++ in its own order, TypeScript in
// the spec's lexicographic order.
export const argumentConversionOrder = {
  test() {
    const order = [];
    const source = {};
    for (const name of [
      'type',
      'autoAllocateChunkSize',
      'start',
      'pull',
      'cancel',
      'expectedLength',
    ]) {
      Object.defineProperty(source, name, {
        get() {
          order.push(`source.${name}`);
          return name === 'type' ? 'bytes' : undefined;
        },
      });
    }
    new ReadableStream(source, {
      get highWaterMark() {
        order.push('strategy.hwm');
        return {
          valueOf() {
            order.push('hwm.valueOf');
            return 0;
          },
        };
      },
      get size() {
        order.push('strategy.size');
        return undefined;
      },
    });
    const strategy = ['strategy.hwm', 'hwm.valueOf', 'strategy.size'];
    deepStrictEqual(
      order,
      tsSpec
        ? [
            ...strategy,
            'source.autoAllocateChunkSize',
            'source.cancel',
            'source.expectedLength',
            'source.pull',
            'source.start',
            'source.type',
          ]
        : [
            'source.type',
            'source.autoAllocateChunkSize',
            'source.start',
            'source.pull',
            'source.cancel',
            'source.expectedLength',
            ...strategy,
          ]
    );
  },
};

// DIVERGENCE: which error wins when two are possible on a byte source
// (the readable suite's conversionErrorPrecedence). Both convert every
// member of the source before they check the strategy or a zero
// autoAllocateChunkSize (spec), so a non-callable pull (TypeError,
// messages differ) beats an invalid highWaterMark, a size function and a
// zero autoAllocateChunkSize. A negative autoAllocateChunkSize beats a
// non-callable pull under the spec (TypeScript with spec_compliant_streams),
// where autoAllocateChunkSize converts first; C++'s int accepts -1 and
// checks its range later, so pull's TypeError wins. Both check a zero
// autoAllocateChunkSize after the highWaterMark (spec), whose error
// wins: TypeError in C++, RangeError under the spec, as for any invalid
// highWaterMark.
export const conversionErrorPrecedence = {
  test() {
    const pullError = {
      name: 'TypeError',
      message: tsSpec
        ? 'underlyingSource.pull must be a function'
        : "Incorrect type for the 'pull' field on 'UnderlyingSource': the provided value is not of type 'function'.",
    };
    const highWaterMarkError = tsSpec
      ? { name: 'RangeError', message: 'Invalid highWaterMark' }
      : {
          name: 'TypeError',
          message:
            'The value cannot be converted because it is negative and this API expects a positive bigint.',
        };
    throws(
      () =>
        new ReadableStream({ type: 'bytes', pull: 1 }, { highWaterMark: -1 }),
      pullError
    );
    throws(
      () => new ReadableStream({ type: 'bytes', pull: 1 }, { size() {} }),
      pullError
    );
    throws(
      () =>
        new ReadableStream({
          type: 'bytes',
          autoAllocateChunkSize: 0,
          pull: 1,
        }),
      pullError
    );
    throws(
      () =>
        new ReadableStream({
          type: 'bytes',
          autoAllocateChunkSize: -1,
          pull: 1,
        }),
      tsSpec
        ? {
            name: 'TypeError',
            message:
              'autoAllocateChunkSize must be a finite number from 0 to 2^53 - 1',
          }
        : pullError
    );
    throws(
      () =>
        new ReadableStream(
          { type: 'bytes', autoAllocateChunkSize: 0 },
          { highWaterMark: -1 }
        ),
      highWaterMarkError
    );
  },
};

// A byte stream's default high-water mark is 0: desiredSize is 0 inside
// start() and — unlike a value stream's default hwm 1 — NO automatic
// pull follows (parity; the byte half of streams-js-test.js hwmDefault).
export const byteHwmDefaultIsZero = {
  async test() {
    let pulled = 0;
    let seen;
    new ReadableStream({
      type: 'bytes',
      start(c) {
        seen = c.desiredSize;
      },
      pull() {
        pulled++;
      },
    });
    strictEqual(seen, 0);
    await scheduler.wait(10);
    strictEqual(pulled, 0);
  },
};

// DIVERGENCE (readable suite ledger #6 mirrored): a synchronously
// throwing start() escapes the constructor under TypeScript (spec) but
// is captured by C++, and by TypeScript without spec_compliant_streams —
// construction succeeds and the stream is errored.
export const syncStartThrow = {
  async test() {
    const err = new Error('start-throw');
    if (tsSpec) {
      let caught;
      try {
        new ReadableStream({
          type: 'bytes',
          start() {
            throw err;
          },
        });
      } catch (e) {
        caught = e;
      }
      strictEqual(caught, err);
    } else {
      const rs = new ReadableStream({
        type: 'bytes',
        start() {
          throw err;
        },
      });
      let readErr;
      await rs
        .getReader()
        .read()
        .catch((e) => (readErr = e));
      strictEqual(readErr, err);
    }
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

// DIVERGENCE (ledger #50): a byte controller's desiredSize narrows through
// int as the readable suite's #44 describes, and C++ decides with it
// whether to pull.
export const byteDesiredSizeNarrowsToInt = {
  async test() {
    const wide = await desiredSizeAndPulls(2 ** 31, 'bytes');
    strictEqual(wide.desiredSize, tsSpec ? 2 ** 31 : -(2 ** 31));
    strictEqual(wide.pulls, tsSpec ? 1 : 0);
    const wrapped = await desiredSizeAndPulls(2 ** 32 + 5, 'bytes');
    strictEqual(wrapped.desiredSize, tsSpec ? 2 ** 32 + 5 : 5);
    strictEqual(wrapped.pulls, 1);
  },
};
