// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Constructor validation. Complements WPT readable-streams/general.any
// and constructor.any, whose C++ expectedFailures here narrow to
// argument-conversion ORDER and validation types.

import { deepStrictEqual, strictEqual, throws } from 'node:assert';
import { tsSpec } from 'which-impl';

// DIVERGENCE: a null underlyingSource is accepted by C++, which converts
// it as a WebIDL dictionary (no source), and by TypeScript without
// spec_compliant_streams, but rejected with the flag (spec: the argument
// is typed `object`, which null is not). Every other primitive throws
// TypeError, with jsg's text except with the flag, and a function is
// accepted and its members read, in both (spec).
const sourceError = tsSpec
  ? { name: 'TypeError', message: 'underlyingSource must be an object' }
  : {
      name: 'TypeError',
      message:
        "Failed to construct 'ReadableStream': constructor parameter 1 is " +
        "not of type 'UnderlyingSource'.",
    };
export const garbageSourceValidation = {
  test() {
    if (tsSpec) {
      throws(() => new ReadableStream(null), sourceError);
    } else {
      new ReadableStream(null);
    }
    for (const source of [42, 'x', true, 1n, Symbol('s')]) {
      throws(() => new ReadableStream(source), sourceError);
    }
    let started = false;
    new ReadableStream(
      Object.assign(function source() {}, {
        start() {
          started = true;
        },
      })
    );
    strictEqual(started, true);
  },
};

// An invalid underlyingSource.type throws TypeError on both sides, with
// C++'s message except under TypeScript with spec_compliant_streams.
export const invalidTypeValidation = {
  test() {
    throws(() => new ReadableStream({ type: 'potato' }), {
      name: 'TypeError',
      message: tsSpec
        ? 'Invalid underlying source type: potato'
        : '"potato" is not a valid type of ReadableStream.',
    });
    // undefined is valid (default value stream), and so is an empty type
    // except under the spec.
    new ReadableStream({ type: undefined });
    if (tsSpec) {
      throws(() => new ReadableStream({ type: '' }), {
        name: 'TypeError',
        message: 'Invalid underlying source type: ',
      });
    } else {
      new ReadableStream({ type: '' });
    }
  },
};

// DIVERGENCE: argument conversion order (the WPT constructor.any seed),
// every member of a default source logged. The spec (TypeScript with
// spec_compliant_streams) converts the queuingStrategy FIRST
// (highWaterMark and its ToNumber, then size), then the source; C++
// converts the source first, then the strategy in the same order. Both
// read every member of the source: C++ in its own order, the spec in its
// lexicographic order (a byte source: the readable-byte suite's
// argumentConversionOrder).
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
          return undefined;
        },
      });
    }
    new ReadableStream(source, {
      get size() {
        order.push('strategy.size');
        return undefined;
      },
      get highWaterMark() {
        order.push('strategy.hwm');
        return {
          valueOf() {
            order.push('hwm.valueOf');
            return 1;
          },
        };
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

// A source, sink or strategy that is a Proxy sees only the reads of its
// dictionary members, by name (parity): recognizing a native source or
// sink reads a V8-private property, which reaches no trap.
export const proxyArgumentsSeeOnlyMemberReads = {
  test() {
    const keys = [];
    const trapped = () =>
      new Proxy(
        {},
        {
          get(target, key, receiver) {
            keys.push(key);
            return Reflect.get(target, key, receiver);
          },
          has(target, key) {
            keys.push(key);
            return Reflect.has(target, key);
          },
          getOwnPropertyDescriptor(target, key) {
            keys.push(key);
            return Reflect.getOwnPropertyDescriptor(target, key);
          },
        }
      );
    new ReadableStream(trapped(), trapped());
    new WritableStream(trapped(), trapped());
    new ReadableStream(new Proxy({ type: 'bytes' }, {}), trapped());
    for (const key of keys) strictEqual(typeof key, 'string', String(key));
    for (const name of ['start', 'pull', 'write', 'highWaterMark']) {
      strictEqual(keys.includes(name), true, name);
    }
  },
};

// Nor does any other trap of such a Proxy run: one whose getPrototypeOf
// trap throws is a source, sink or transformer like any other (parity).
export const proxyArgumentsRunNoPrototypeTrap = {
  test() {
    const untouchable = () =>
      new Proxy(
        {},
        {
          getPrototypeOf() {
            throw new Error('the getPrototypeOf trap ran');
          },
        }
      );
    new ReadableStream(untouchable());
    new WritableStream(untouchable());
    new TransformStream(untouchable());
  },
};

// The strategy argument converts as a WebIDL dictionary in both (spec):
// null means no strategy, a function's members are read, and every other
// primitive throws TypeError, with jsg's text except under TypeScript with
// spec_compliant_streams.
export const strategyArgumentShapes = {
  test() {
    const desiredSize = (strategy) => {
      let seen;
      new ReadableStream(
        {
          start(c) {
            seen = c.desiredSize;
          },
        },
        strategy
      );
      return seen;
    };
    strictEqual(desiredSize(null), 1);
    for (const strategy of [5, 'x', true, 1n, Symbol('s')]) {
      throws(() => desiredSize(strategy), {
        name: 'TypeError',
        message: tsSpec
          ? 'The queuing strategy must be an object.'
          : "Failed to construct 'ReadableStream': constructor parameter 2 " +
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
// primitive source before reading the strategy, so its TypeError beats a
// throwing strategy getter (spec). An invalid type and a non-callable
// size beat an invalid highWaterMark under the spec (TypeScript with
// spec_compliant_streams), as its ExtractHighWaterMark range check comes
// after both; C++ converts highWaterMark to an integer before validating
// anything else, so its TypeError wins. Both convert every member of the source before they
// check the type or the highWaterMark (spec), so a non-callable pull
// (TypeError, messages differ) or a throwing pull getter beats an
// invalid type, and a non-callable pull beats an invalid highWaterMark.
export const conversionErrorPrecedence = {
  test() {
    const boom = new Error('boom');
    const pullError = {
      name: 'TypeError',
      message: tsSpec
        ? 'underlyingSource.pull must be a function'
        : "Incorrect type for the 'pull' field on 'UnderlyingSource': the provided value is not of type 'function'.",
    };
    throws(
      () =>
        new ReadableStream(42, {
          get highWaterMark() {
            throw boom;
          },
        }),
      sourceError
    );
    throws(
      () => new ReadableStream({ type: 'potato' }, { highWaterMark: -1 }),
      {
        name: 'TypeError',
        message: tsSpec
          ? 'Invalid underlying source type: potato'
          : 'The value cannot be converted because it is negative and this API expects a positive bigint.',
      }
    );
    throws(() => new ReadableStream({}, { size: 'x', highWaterMark: NaN }), {
      name: 'TypeError',
      message: tsSpec
        ? 'strategy.size must be a function'
        : 'The value cannot be converted because it is not an integer.',
    });
    throws(() => new ReadableStream({ type: 'potato', pull: 1 }), pullError);
    throws(
      () =>
        new ReadableStream({
          type: 'potato',
          get pull() {
            throw boom;
          },
        }),
      (e) => e === boom
    );
    throws(
      () => new ReadableStream({ pull: 1 }, { highWaterMark: -1 }),
      pullError
    );
  },
};

// DIVERGENCE: autoAllocateChunkSize on a default source, which does not
// use it (its expectedLength becomes a body's Content-Length, as a byte
// source's does; see integration-body.js). Both convert the two on every
// source, as on a byte source but with no zero check (spec):
// expectedLength as a uint64, so 'abc' and -1 throw TypeError (messages
// differ; the readable-byte suite's ledger #35), and
// autoAllocateChunkSize as a number whose fraction truncates, so 0, 1.5
// and 2 ** 31 - 1 are accepted. C++, and TypeScript without
// spec_compliant_streams, convert autoAllocateChunkSize as an int: they
// accept -1, 'abc', NaN and Infinity, and throw from 2 ** 31. With the
// flag, TypeScript converts it as the spec's [EnforceRange] unsigned long
// long: it throws for those, and accepts up to 2 ** 53 - 1.
export const byteMembersOnDefaultSource = {
  test() {
    const outOfRange = {
      name: 'TypeError',
      message:
        'autoAllocateChunkSize must be a finite number from 0 to 2^53 - 1',
    };
    const outOfIntRange = {
      name: 'TypeError',
      message:
        'Value out of range. Must be between -2147483648 and 2147483647 (inclusive).',
    };
    for (const autoAllocateChunkSize of [0, 1.5, 2 ** 31 - 1]) {
      new ReadableStream({ autoAllocateChunkSize });
    }
    for (const autoAllocateChunkSize of [-1, 'abc', NaN, Infinity]) {
      const construct = () => new ReadableStream({ autoAllocateChunkSize });
      if (tsSpec) {
        throws(construct, outOfRange);
      } else {
        construct();
      }
    }
    const beyondInt = () =>
      new ReadableStream({ autoAllocateChunkSize: 2 ** 31 });
    if (tsSpec) {
      beyondInt();
    } else {
      throws(beyondInt, outOfIntRange);
    }
    throws(
      () => new ReadableStream({ autoAllocateChunkSize: 2 ** 53 }),
      tsSpec ? outOfRange : outOfIntRange
    );
    for (const [expectedLength, message] of [
      ['abc', 'The value cannot be converted because it is not an integer.'],
      [
        -1,
        'The value cannot be converted because it is negative and this API expects a positive bigint.',
      ],
    ]) {
      throws(() => new ReadableStream({ expectedLength }), {
        name: 'TypeError',
        message: tsSpec
          ? 'expectedLength must be a non-negative number that fits in a uint64'
          : message,
      });
    }
    new ReadableStream({ expectedLength: 1.5 });
  },
};

// DIVERGENCE (the transform suite's ledger #6/#9 mirrored onto
// ReadableStream): invalid highWaterMark values throw RangeError under
// TypeScript with spec_compliant_streams and TypeError under C++, and
// Infinity — valid per spec — is accepted there but rejected by the C++
// integer conversion.
export const highWaterMarkValidated = {
  test() {
    for (const hwm of [-1, NaN]) {
      throws(() => new ReadableStream({}, { highWaterMark: hwm }), {
        name: tsSpec ? 'RangeError' : 'TypeError',
      });
    }
    if (tsSpec) {
      new ReadableStream({}, { highWaterMark: Infinity });
    } else {
      throws(() => new ReadableStream({}, { highWaterMark: Infinity }), {
        name: 'TypeError',
        message: 'The value cannot be converted because it is not an integer.',
      });
    }
  },
};

// The default strategy for a value stream is highWaterMark 1: desiredSize
// is 1 inside start() and exactly one pull follows (migrated from
// streams-js-test.js hwmDefault; the byte-stream half lives in the
// readable-byte suite).
export const hwmDefaultIsOne = {
  async test() {
    let pulled = 0;
    let seen;
    new ReadableStream({
      start(c) {
        seen = c.desiredSize;
      },
      pull() {
        pulled++;
      },
    });
    strictEqual(seen, 1);
    await scheduler.wait(10);
    strictEqual(pulled, 1);
  },
};
