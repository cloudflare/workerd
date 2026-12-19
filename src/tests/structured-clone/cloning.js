// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// The clone itself, which structuredClone() leaves to the native
// serializer.

import {
  deepStrictEqual,
  notStrictEqual,
  ok,
  strictEqual,
  throws,
} from 'node:assert';

export const plainValues = {
  test() {
    for (const value of [undefined, null, true, 0, -0, NaN, 1n, 'str']) {
      ok(Object.is(structuredClone(value), value));
    }
    const value = {
      a: [1, { b: new Map([[1, new Set([2])]]) }],
      d: new Date(0),
    };
    value.self = value;
    const clone = structuredClone(value);
    notStrictEqual(clone, value);
    strictEqual(clone.self, clone);
    deepStrictEqual(clone.a[1].b, new Map([[1, new Set([2])]]));
    strictEqual(clone.d.getTime(), 0);
  },
};

export const hostObjects = {
  test() {
    const headers = new Headers({ a: '1' });
    const clone = structuredClone(headers);
    ok(clone instanceof Headers);
    notStrictEqual(clone, headers);
    strictEqual(clone.get('a'), '1');
  },
};

export const uncloneableValues = {
  test() {
    for (const [value, text] of [
      [() => {}, '() => {} could not be cloned.'],
      [Symbol('s'), 'Symbol(s) could not be cloned.'],
      [new WeakMap(), '#<WeakMap> could not be cloned.'],
    ]) {
      throws(
        () => structuredClone(value),
        (e) => {
          ok(e instanceof DOMException);
          strictEqual(e.name, 'DataCloneError');
          strictEqual(e.code, 25);
          strictEqual(e.message, text);
          return true;
        }
      );
    }
  },
};

export const valueGetterThrows = {
  test() {
    const error = new RangeError('inner');
    throws(
      () =>
        structuredClone({
          get x() {
            throw error;
          },
        }),
      (e) => e === error
    );
  },
};

export const transferSemantics = {
  async test() {
    {
      // A view transfers its buffer.
      const view = new Uint8Array([1, 2, 3]);
      const clone = structuredClone(view, { transfer: [view] });
      strictEqual(view.byteLength, 0);
      deepStrictEqual([...clone], [1, 2, 3]);
    }
    {
      // Duplicates and an already-detached buffer are accepted.
      const buffer = new ArrayBuffer(4);
      structuredClone(buffer, { transfer: [buffer, buffer] });
      strictEqual(buffer.byteLength, 0);
      structuredClone(buffer, { transfer: [buffer] });
    }
    {
      // Duplicate views must not shift the transfer IDs of later buffers.
      const first = new Uint8Array([42]);
      const second = new Uint8Array([7, 8]);
      const clone = structuredClone([second, first, first.buffer], {
        transfer: [first, new Int8Array(first.buffer), first.buffer, second],
      });
      strictEqual(first.buffer.byteLength, 0);
      strictEqual(second.buffer.byteLength, 0);
      deepStrictEqual([...clone[0]], [7, 8]);
      deepStrictEqual([...clone[1]], [42]);
      strictEqual(clone[1].buffer, clone[2]);
    }
    {
      // A transferred buffer is detached only after the value is written.
      const buffer = new ArrayBuffer(4);
      const value = {
        get size() {
          return buffer.byteLength;
        },
      };
      strictEqual(structuredClone(value, { transfer: [buffer] }).size, 4);
      strictEqual(buffer.byteLength, 0);
    }
    {
      // Shared memory is not transferable: a SharedArrayBuffer is not an
      // ArrayBuffer, and a view over one has a buffer that cannot be detached.
      const shared = new SharedArrayBuffer(4);
      throws(() => structuredClone(shared, { transfer: [shared] }), {
        name: 'DataCloneError',
        message: 'Object is not transferable.',
      });
      const view = new Uint8Array(shared);
      throws(
        () => structuredClone(view, { transfer: [view] }),
        (e) =>
          e instanceof DOMException &&
          e.name === 'DataCloneError' &&
          e.message === 'Object is not transferable.'
      );
    }
    {
      // A getter that transfers a ResizableArrayBuffer during serialization
      // moves its BackingStore to the new buffer; the clone must not alias it.
      const rab = new ArrayBuffer(4096, { maxByteLength: 1048576 });
      new Uint8Array(rab)[0] = 99;
      let stolen;
      const clone = structuredClone(
        {
          ab: rab,
          get steal() {
            stolen = rab.transfer();
            return 1;
          },
        },
        { transfer: [rab] }
      );
      strictEqual(clone.ab.byteLength, 0);
      stolen.resize(0);
      throws(() => new Uint8Array(clone.ab, 0, 1)[0], RangeError);
      throws(() => {
        new Int8Array(clone.ab, 0, 1)[0] = 1;
      }, RangeError);
      throws(() => new Uint8ClampedArray(clone.ab, 0, 1)[0], RangeError);
    }
    if (typeof MessageChannel === 'function') {
      // Same re-entrant transfer path through MessagePort.postMessage().
      const { port1, port2 } = new MessageChannel();
      const rab = new ArrayBuffer(4096, { maxByteLength: 1048576 });
      let stolen;
      const receivedPromise = new Promise((resolve) => {
        port2.onmessage = (ev) => resolve(ev.data);
      });
      port1.postMessage(
        {
          ab: rab,
          get steal() {
            stolen = rab.transfer();
            return 1;
          },
        },
        [rab]
      );
      stolen.resize(0);
      const received = await receivedPromise;
      port1.close();
      port2.close();
      strictEqual(received.ab.byteLength, 0);
      throws(() => new Uint8Array(received.ab, 0, 1)[0], RangeError);
    }
  },
};
