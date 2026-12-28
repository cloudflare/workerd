// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Constructor validation shapes, migrated from streams-js-test.js
// (the WritableStream half of highWaterMarkValidated).
//
// DIVERGENCE: invalid highWaterMark values throw TypeError from the C++
// jsg integer-conversion boundary ("cannot be converted because it is
// negative"/"not an integer"), as from the TypeScript implementation
// without spec_compliant_streams, but RangeError("Invalid highWaterMark")
// with the flag, which follows the spec's ExtractHighWaterMark. This is the writable-streams/bad-strategies
// WPT failure pair ("We have TypeError, they want RangeError").

import { strictEqual, deepStrictEqual, ok, throws } from 'node:assert';
import { pedanticWpt, tsSpec } from 'which-impl';

// Invalid highWaterMark values are rejected at construction; the error
// type diverges per implementation.
export const highWaterMarkValidated = {
  test() {
    const expected = tsSpec ? RangeError : TypeError;
    [-1, -Infinity, NaN, {}, 'foo'].forEach((highWaterMark) => {
      throws(() => new WritableStream(undefined, { highWaterMark }), expected);
    });
    // Fractional values pass validation in both implementations (their
    // effect on accounting is pinned in backpressure.js and, for the
    // strategy classes, the strategies suite).
    new WritableStream(undefined, { highWaterMark: 0.5 });
    // Coercing objects go through ToNumber in both implementations.
    const ws = new WritableStream(undefined, {
      highWaterMark: {
        valueOf() {
          return 2;
        },
      },
    });
    strictEqual(ws.getWriter().desiredSize, 2);
  },
};

// DIVERGENCE: the spec requires underlyingSink.type to be undefined
// (RangeError otherwise). The TypeScript implementation with
// spec_compliant_streams enforces this; C++, and TypeScript without the
// flag, ignore the property entirely unless pedantic_wpt is set
// (standard.c++ WritableStreamJsController::setup).
export const sinkTypeValidation = {
  test() {
    for (const type of ['bytes', null, '']) {
      if (tsSpec || pedanticWpt) {
        throws(() => new WritableStream({ type }), RangeError);
      } else {
        new WritableStream({ type });
      }
    }
    // undefined is valid everywhere.
    new WritableStream({ type: undefined });
  },
};

// DIVERGENCE: the spec converts the queuingStrategy argument before
// inspecting the underlying sink (the WPT constructor.any "converted
// after queuingStrategy" case), its members in lexicographic order:
// highWaterMark and its ToNumber, then size. TypeScript with
// spec_compliant_streams follows it. C++ converts the sink dictionary
// first, then the strategy in the same order. Every sink member is
// logged: C++ reads them in its own order, the spec in its lexicographic
// order.
export const argumentConversionOrder = {
  test() {
    const order = [];
    const sink = {};
    const strategy = {};
    for (const name of ['type', 'start', 'write', 'abort', 'close']) {
      Object.defineProperty(sink, name, {
        get() {
          order.push(`sink.${name}`);
          return undefined;
        },
      });
    }
    Object.defineProperty(strategy, 'size', {
      get() {
        order.push('strategy.size');
        return undefined;
      },
    });
    Object.defineProperty(strategy, 'highWaterMark', {
      get() {
        order.push('strategy.highWaterMark');
        return {
          valueOf() {
            order.push('hwm.valueOf');
            return 1;
          },
        };
      },
    });
    new WritableStream(sink, strategy);
    if (tsSpec) {
      deepStrictEqual(order, [
        'strategy.highWaterMark',
        'hwm.valueOf',
        'strategy.size',
        'sink.abort',
        'sink.close',
        'sink.start',
        'sink.type',
        'sink.write',
      ]);
    } else {
      deepStrictEqual(order, [
        'sink.type',
        'sink.start',
        'sink.write',
        'sink.abort',
        'sink.close',
        'strategy.highWaterMark',
        'hwm.valueOf',
        'strategy.size',
      ]);
    }
  },
};

// DIVERGENCE: a null underlyingSink is accepted by C++, which converts it
// as a WebIDL dictionary (no sink), and by TypeScript without
// spec_compliant_streams, but rejected with the flag (spec: the argument is
// typed `object`, which null is not). Every other primitive throws
// TypeError, with jsg's text except with the flag, and a function is
// accepted and its members read, in both (spec).
const sinkError = tsSpec
  ? { name: 'TypeError', message: 'underlyingSink must be an object' }
  : {
      name: 'TypeError',
      message:
        "Failed to construct 'WritableStream': constructor parameter 1 is " +
        "not of type 'UnderlyingSink'.",
    };
export const garbageSinkValidation = {
  test() {
    if (tsSpec) {
      throws(() => new WritableStream(null), sinkError);
    } else {
      new WritableStream(null);
    }
    for (const sink of [42, 'x', true, 1n, Symbol('s')]) {
      throws(() => new WritableStream(sink), sinkError);
    }
    let started = false;
    new WritableStream(
      Object.assign(function sink() {}, {
        start() {
          started = true;
        },
      })
    );
    strictEqual(started, true);
  },
};

// The strategy argument converts as a WebIDL dictionary in both (spec):
// null means no strategy, a function's members are read, and every other
// primitive throws TypeError, with jsg's text except under TypeScript with
// spec_compliant_streams.
export const strategyArgumentShapes = {
  test() {
    const desiredSize = (strategy) =>
      new WritableStream({}, strategy).getWriter().desiredSize;
    strictEqual(desiredSize(null), 1);
    for (const strategy of [5, 'x', true, 1n, Symbol('s')]) {
      throws(() => desiredSize(strategy), {
        name: 'TypeError',
        message: tsSpec
          ? 'The queuing strategy must be an object.'
          : "Failed to construct 'WritableStream': constructor parameter 2 " +
            "is not of type 'StreamQueuingStrategy'.",
      });
    }
    const strategy = Object.assign(function strategy() {}, {
      highWaterMark: 3,
    });
    strictEqual(desiredSize(strategy), 3);
  },
};

// DIVERGENCE: which error wins when two are possible. Both reject a
// primitive sink before reading the strategy, so its TypeError beats a
// throwing strategy getter (spec). The spec (TypeScript with
// spec_compliant_streams) checks the sink's type before the
// highWaterMark's range, so an invalid sink type's RangeError beats an
// invalid highWaterMark's; C++ converts highWaterMark to an integer before
// the sink's type is checked (pedantic_wpt included), so its TypeError
// wins. Both convert every sink member
// before they check the type or the highWaterMark (spec), so a
// non-callable write (TypeError, messages differ) or a throwing write
// getter beats an invalid type, and a non-callable write beats an
// invalid highWaterMark.
export const conversionErrorPrecedence = {
  test() {
    const boom = new Error('boom');
    const writeError = {
      name: 'TypeError',
      message: tsSpec
        ? 'underlyingSink.write must be a function'
        : "Incorrect type for the 'write' field on 'UnderlyingSink': the provided value is not of type 'function'.",
    };
    throws(
      () =>
        new WritableStream(42, {
          get highWaterMark() {
            throw boom;
          },
        }),
      sinkError
    );
    throws(
      () => new WritableStream({ type: 'bytes' }, { highWaterMark: -1 }),
      tsSpec
        ? { name: 'RangeError', message: 'Invalid underlying sink type' }
        : {
            name: 'TypeError',
            message:
              'The value cannot be converted because it is negative and this API expects a positive bigint.',
          }
    );
    throws(() => new WritableStream({ type: 'bytes', write: 1 }), writeError);
    throws(
      () =>
        new WritableStream({
          type: 'bytes',
          get write() {
            throw boom;
          },
        }),
      (e) => e === boom
    );
    throws(
      () => new WritableStream({ write: 1 }, { highWaterMark: -1 }),
      writeError
    );
  },
};

// DIVERGENCE: with no backpressure the spec starts the stream with an
// already-resolved ready promise (the WPT constructor.any "ready should
// fulfill immediately" case). TypeScript's ready with
// spec_compliant_streams is fulfilled within a microtask of construction;
// C++ returns a promise derived from it, which settles a microtask later.
// Both report desiredSize 1 immediately.
export const readyFulfillTiming = {
  async test() {
    const ws = new WritableStream();
    const writer = ws.getWriter();
    strictEqual(writer.desiredSize, 1);
    let state = 'pending';
    writer.ready.then(
      () => (state = 'fulfilled'),
      () => (state = 'rejected')
    );
    await Promise.resolve();
    strictEqual(state, tsSpec ? 'fulfilled' : 'pending');
    // Both eventually fulfill.
    await writer.ready;
    ok(true);
  },
};

// A non-callable strategy.size throws TypeError at construction in both
// implementations, with the jsg dictionary boundary's message except under
// TypeScript with spec_compliant_streams.
export const nonCallableSizeThrows = {
  test() {
    for (const size of [42, 'x']) {
      throws(() => new WritableStream(undefined, { size, highWaterMark: 1 }), {
        name: 'TypeError',
        message: tsSpec
          ? 'strategy.size must be a function'
          : "Incorrect type for the 'size' field on 'StreamQueuingStrategy': the provided value is not of type 'function'.",
      });
    }
  },
};

// A JS-backed WritableStream can be created and consumed at the global scope
const globalPipe = (async () => {
  const chunks = [];
  const rs = new ReadableStream({
    start(c) {
      c.enqueue('hello');
      c.close();
    },
  });
  const ws = new WritableStream({
    write(c) {
      chunks.push(c);
    },
  });
  await rs.pipeTo(ws);
  return chunks.join('');
})();

export const globalScopePipe = {
  async test() {
    strictEqual(await globalPipe, 'hello');
  },
};

// A strategy dictionary whose members count their reads.
function countingStrategy(highWaterMark) {
  const reads = { highWaterMark: 0, size: 0 };
  const strategy = {
    get highWaterMark() {
      reads.highWaterMark++;
      return highWaterMark;
    },
    get size() {
      reads.size++;
      return undefined;
    },
  };
  return { reads, strategy };
}

// The strategy dictionary's members are each read once, as WebIDL dictionary
// conversion does (parity).
export const strategyMembersReadOnce = {
  test() {
    const { reads, strategy } = countingStrategy(2);
    const ws = new WritableStream({}, strategy);
    deepStrictEqual(reads, { highWaterMark: 1, size: 1 });
    strictEqual(ws.getWriter().desiredSize, 2);
  },
};
