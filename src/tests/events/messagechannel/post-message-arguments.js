// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// postMessage()'s second argument converts as JSG converts
// `optional (sequence<any> or PostMessageOptions)`. The list's ArrayBuffers
// are transferred, as structuredClone() transfers them, but a port is
// refused, since transferring one is unsupported: the source port with the
// spec's DataCloneError, any other with an Error. Unlike JSG, which converts
// a proxy for an array as a PostMessageOptions dictionary, the conversion
// recognizes it as an array (Array.isArray()), and the options' `transfer`
// may be any iterable, as WebIDL allows, where JSG took only an array.

import { deepStrictEqual, strictEqual, throws } from 'node:assert';

const kBadOptions =
  "Failed to execute 'postMessage' on 'MessagePort': parameter 2 is not " +
  "of type 'Array or PostMessageOptions'.";
const kBadTransfer =
  "Incorrect type for the 'transfer' field on 'PostMessageOptions': the " +
  "provided value is not of type 'Array'.";
const kTransferUnsupported = {
  name: 'Error',
  message: 'Transfer list is not supported',
};
const kDataCloneError = { name: 'DataCloneError', code: 25 };
// The ways postMessage() takes a list holding one object to transfer.
const kTransferForms = [
  (object) => [object],
  (object) => ({ transfer: [object] }),
  (object) => ({ transfer: new Set([object]) }),
];

export const primitiveOptionsAreRejected = {
  test() {
    const { port1 } = new MessageChannel();
    for (const options of [5, 'x', true, Symbol(), 1n]) {
      throws(() => port1.postMessage(1, options), {
        name: 'TypeError',
        message: kBadOptions,
      });
    }
  },
};

export const emptyTransferListsAreAccepted = {
  async test() {
    const { port1, port2 } = new MessageChannel();
    const accepted = [
      undefined,
      null,
      [],
      {},
      { transfer: undefined },
      { transfer: [] },
      () => {},
      new Set(),
      { transfer: { *[Symbol.iterator]() {} } },
      { transfer: new Set() },
      { transfer: (function* () {})() },
      {
        transfer: {
          [Symbol.iterator]: () => ({ next: () => ({ done: true }) }),
        },
      },
      { transfer: Object.assign(() => {}, { *[Symbol.iterator]() {} }) },
    ];
    const { promise, resolve } = Promise.withResolvers();
    let received = 0;
    port2.onmessage = () => {
      if (++received === accepted.length) resolve();
    };
    for (const options of accepted) {
      port1.postMessage(1, options);
    }
    await promise;
    port1.close();
  },
};

export const transferMustBeIterable = {
  test() {
    const { port1 } = new MessageChannel();
    for (const transfer of [
      5,
      null,
      'x',
      {},
      { [Symbol.iterator]: 1 },
      () => {},
    ]) {
      throws(() => port1.postMessage(1, { transfer }), {
        name: 'TypeError',
        message: kBadTransfer,
      });
    }
  },
};

export const transferIterableErrorsPropagate = {
  test() {
    const { port1 } = new MessageChannel();
    const error = new Error('iterator');
    const throwing = [
      {
        [Symbol.iterator]() {
          throw error;
        },
      },
      {
        [Symbol.iterator]: () => ({
          next() {
            throw error;
          },
        }),
      },
    ];
    for (const transfer of throwing) {
      throws(() => port1.postMessage(1, { transfer }), error);
    }
    throws(
      () => port1.postMessage(1, { transfer: { [Symbol.iterator]: () => 1 } }),
      {
        name: 'TypeError',
        message: 'Result of the Symbol.iterator method is not an object',
      }
    );
    throws(
      () =>
        port1.postMessage(1, {
          transfer: { [Symbol.iterator]: () => ({ next: () => 1 }) },
        }),
      { name: 'TypeError', message: 'Iterator result is not an object' }
    );
    throws(
      () =>
        port1.postMessage(1, {
          transfer: { [Symbol.iterator]: () => ({ next: 1 }) },
        }),
      { name: 'TypeError', message: "Iterator's next method is not a function" }
    );
    // An iterator and a step result may be functions: any Object will do.
    const done = Object.assign(() => {}, { done: true });
    const iterator = Object.assign(() => {}, { next: () => done });
    port1.postMessage(1, { transfer: { [Symbol.iterator]: () => iterator } });
  },
};

export const transferringPortsIsUnsupported = {
  test() {
    const { port1, port2 } = new MessageChannel();
    const other = new MessageChannel().port1;
    for (const port of [port2, other]) {
      for (const form of kTransferForms) {
        throws(() => port1.postMessage(1, form(port)), kTransferUnsupported);
      }
    }
    // A port is refused even beside a buffer, which is left attached.
    const buffer = new ArrayBuffer(1);
    throws(() => port1.postMessage(1, [buffer, other]), kTransferUnsupported);
    strictEqual(buffer.byteLength, 1);
  },
};

export const transferringTheSourcePortIsADataCloneError = {
  test() {
    const { port1 } = new MessageChannel();
    const other = new MessageChannel().port1;
    for (const form of kTransferForms) {
      throws(() => port1.postMessage(1, form(port1)), kDataCloneError);
    }
    // Checked before any other port is refused.
    throws(() => port1.postMessage(1, [other, port1]), kDataCloneError);
    // Even on a closed port.
    port1.close();
    throws(() => port1.postMessage(1, [port1]), kDataCloneError);
  },
};

export const arrayBuffersAreTransferred = {
  async test() {
    const { port1, port2 } = new MessageChannel();
    const received = [];
    const { promise, resolve } = Promise.withResolvers();
    port2.onmessage = ({ data }) => {
      received.push(data);
      if (received.length === 4) resolve();
    };

    for (const [i, form] of kTransferForms.entries()) {
      const buffer = new Uint8Array([i, 7]).buffer;
      port1.postMessage({ buffer }, form(buffer));
      strictEqual(buffer.byteLength, 0);
      strictEqual(buffer.detached, true);
    }
    // A view's buffer is transferred, and the view sent along with it.
    const view = new Uint8Array([3, 7]);
    port1.postMessage(view, [view.buffer]);
    strictEqual(view.byteLength, 0);

    await promise;
    for (const [i, data] of received.slice(0, 3).entries()) {
      deepStrictEqual([...new Uint8Array(data.buffer)], [i, 7]);
    }
    deepStrictEqual([...received[3]], [3, 7]);
    port1.close();
  },
};

export const failedTransfersLeaveBuffersAttached = {
  test() {
    const { port1 } = new MessageChannel();
    const buffer = new ArrayBuffer(1);
    // Anything else in the list is refused as structuredClone() refuses it.
    throws(() => port1.postMessage(1, [buffer, {}]), kDataCloneError);
    throws(() => port1.postMessage(1, [buffer, 1]), { name: 'TypeError' });
    throws(
      () => port1.postMessage(1, [new SharedArrayBuffer(1)]),
      kDataCloneError
    );
    // So is a message that cannot be cloned, or one holding a
    // SharedArrayBuffer.
    throws(() => port1.postMessage(() => {}, [buffer]), kDataCloneError);
    throws(
      () => port1.postMessage({ shared: new SharedArrayBuffer(1) }, [buffer]),
      { name: 'TypeError' }
    );
    strictEqual(buffer.byteLength, 1);
  },
};

// The options and every transfer list element are read before the list is
// refused, and the message is not read at all.
export const conversionReadsBeforeRefusing = {
  test() {
    const { port1 } = new MessageChannel();
    const other = new MessageChannel().port1;
    const reads = [];
    const list = [];
    for (const index of [0, 1]) {
      Object.defineProperty(list, index, {
        get() {
          reads.push(`element${index}`);
          return other;
        },
      });
    }
    const data = {
      get value() {
        reads.push('data');
        return 1;
      },
    };
    throws(
      () =>
        port1.postMessage(data, {
          get transfer() {
            reads.push('transfer');
            return list;
          },
        }),
      kTransferUnsupported
    );
    deepStrictEqual(reads, ['transfer', 'element0', 'element1']);

    // An iterable that is not an array is stepped to the end.
    reads.length = 0;
    function* transfer() {
      for (const value of [0, 1]) {
        reads.push(`yield${value}`);
        yield other;
      }
      reads.push('done');
    }
    throws(
      () => port1.postMessage(data, { transfer: transfer() }),
      kTransferUnsupported
    );
    deepStrictEqual(reads, ['yield0', 'yield1', 'done']);

    throws(
      () =>
        port1.postMessage(1, {
          get transfer() {
            throw new Error('getter');
          },
        }),
      { name: 'Error', message: 'getter' }
    );
  },
};

export const proxiedArrayOptions = {
  test() {
    const { port1 } = new MessageChannel();
    const options = new Proxy([new MessageChannel().port1], {});
    throws(() => port1.postMessage(1, options), kTransferUnsupported);
  },
};
