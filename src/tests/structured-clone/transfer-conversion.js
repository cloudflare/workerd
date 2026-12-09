// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Conversion of the transfer member, as a WebIDL sequence<object>: any
// iterable, read through its iterator.

import { deepStrictEqual, strictEqual, throws } from 'node:assert';

const BAD_TRANSFER =
  "Incorrect type for the 'transfer' field on 'StructuredCloneOptions': " +
  "the provided value is not of type 'sequence<object>'.";
const BAD_ITEM =
  "Incorrect type for an element of the 'transfer' field on " +
  "'StructuredCloneOptions': the provided value is not of type 'object'.";

function transferred(transfer, buffer) {
  const clone = structuredClone(buffer, { transfer });
  return [buffer.byteLength, clone.byteLength];
}

export const arrayTransfers = {
  test() {
    const buffer = new ArrayBuffer(4);
    deepStrictEqual(transferred([buffer], buffer), [0, 4]);
  },
};

export const nonObjectMemberRejected = {
  test() {
    for (const transfer of [null, 1, 'ab', true, Symbol('s')]) {
      throws(() => structuredClone(1, { transfer }), {
        name: 'TypeError',
        message: BAD_TRANSFER,
      });
    }
  },
};

export const nonIterableObjectRejected = {
  test() {
    const buffer = new ArrayBuffer(4);
    for (const transfer of [{}, { length: 1, 0: buffer }, () => {}]) {
      throws(() => structuredClone(buffer, { transfer }), {
        name: 'TypeError',
        message: BAD_TRANSFER,
      });
      strictEqual(buffer.byteLength, 4);
    }
  },
};

export const iterablesOtherThanArrays = {
  test() {
    const makers = [
      (b) => new Set([b]),
      (b) =>
        (function* () {
          yield b;
        })(),
      (b) => new Proxy([b], {}),
    ];
    for (const make of makers) {
      const buffer = new ArrayBuffer(4);
      deepStrictEqual(transferred(make(buffer), buffer), [0, 4]);
    }
  },
};

export const nonObjectElementsRejected = {
  test() {
    // eslint-disable-next-line no-sparse-arrays
    for (const transfer of [[1], [null], [undefined], ['s'], [, 1]]) {
      throws(() => structuredClone(1, { transfer }), {
        name: 'TypeError',
        message: BAD_ITEM,
      });
    }
  },
};

export const nonTransferableObjectsRejected = {
  test() {
    // Object elements pass the conversion and reach the native serializer,
    // which transfers only ArrayBuffers.
    for (const item of [{}, [], () => {}, new Map()]) {
      throws(() => structuredClone(1, { transfer: [item] }), {
        name: 'DataCloneError',
        message: 'Object is not transferable.',
      });
    }
  },
};

export const arrayIteratorUse = {
  test() {
    const saved = Array.prototype[Symbol.iterator];
    let calls = 0;
    Array.prototype[Symbol.iterator] = function () {
      calls++;
      return saved.call(this);
    };
    const buffer = new ArrayBuffer(4);
    let clone;
    try {
      clone = structuredClone(buffer, { transfer: [buffer] });
    } finally {
      Array.prototype[Symbol.iterator] = saved;
    }
    // WebIDL iterates the sequence, through the user's iterator by contract.
    strictEqual(calls, 1);
    deepStrictEqual([buffer.byteLength, clone.byteLength], [0, 4]);
  },
};

export const elementGetters = {
  test() {
    // Each element is read once.
    const buffer = new ArrayBuffer(4);
    let reads = 0;
    const transfer = [];
    Object.defineProperty(transfer, 0, {
      get() {
        reads++;
        return buffer;
      },
    });
    deepStrictEqual(transferred(transfer, buffer), [0, 4]);
    strictEqual(reads, 1);
  },
};

// The remaining tests pin how an iterable is read, which follows WebIDL's
// "create a sequence from an iterable" rather than for...of.

export const iteratorMethodReadOnce = {
  test() {
    const buffer = new ArrayBuffer(4);
    let reads = 0;
    const transfer = {
      get [Symbol.iterator]() {
        reads++;
        return () => [buffer].values();
      },
    };
    deepStrictEqual(transferred(transfer, buffer), [0, 4]);
    strictEqual(reads, 1);
  },
};

export const nextReadOnce = {
  test() {
    const buffer = new ArrayBuffer(4);
    const other = new ArrayBuffer(4);
    let reads = 0;
    const transfer = {
      [Symbol.iterator]() {
        const inner = [buffer, other].values();
        return {
          get next() {
            reads++;
            return () => inner.next();
          },
        };
      },
    };
    deepStrictEqual(transferred(transfer, buffer), [0, 4]);
    strictEqual(other.byteLength, 0);
    strictEqual(reads, 1);
  },
};

export const iteratorNotClosedOnRejectedElement = {
  test() {
    const buffer = new ArrayBuffer(4);
    let returns = 0;
    const transfer = {
      [Symbol.iterator]() {
        return {
          next: () => ({ done: false, value: 1 }),
          return() {
            returns++;
            return {};
          },
        };
      },
    };
    throws(() => structuredClone(buffer, { transfer }), {
      name: 'TypeError',
      message: BAD_ITEM,
    });
    strictEqual(buffer.byteLength, 4);
    strictEqual(returns, 0);
  },
};

export const nonObjectIteratorRejected = {
  test() {
    const buffer = new ArrayBuffer(4);
    const transfer = { [Symbol.iterator]: () => 1 };
    throws(() => structuredClone(buffer, { transfer }), {
      name: 'TypeError',
      message: 'Result of the Symbol.iterator method is not an object',
    });
    strictEqual(buffer.byteLength, 4);
  },
};

export const nonObjectIteratorResultRejected = {
  test() {
    const buffer = new ArrayBuffer(4);
    const transfer = {
      [Symbol.iterator]: () => ({ next: () => 1 }),
    };
    throws(() => structuredClone(buffer, { transfer }), {
      name: 'TypeError',
      message: 'Iterator result is not an object',
    });
    strictEqual(buffer.byteLength, 4);
  },
};
