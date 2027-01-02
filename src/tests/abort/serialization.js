// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Serializing a signal or a controller outside RPC throws a DataCloneError,
// whose message says whether enable_abortsignal_rpc lets the signal be sent
// over RPC. abortsignal-rpc-test (api/tests) covers RPC.

import { strictEqual, throws } from 'node:assert';
import { abortSignalRpc } from 'which-impl';

function dataCloneError(message) {
  return { name: 'DataCloneError', code: 25, message };
}

export const signalIsNotCloneable = {
  test() {
    const error = dataCloneError(
      abortSignalRpc
        ? 'AbortSignal can only be serialized for RPC.'
        : 'AbortSignal serialization is not enabled.'
    );
    for (const signal of [
      new AbortController().signal,
      AbortSignal.abort('why'),
      AbortSignal.any([]),
      AbortSignal.any([new AbortController().signal]),
      AbortSignal.timeout(1e9),
    ]) {
      throws(() => structuredClone(signal), error);
      throws(() => structuredClone({ nested: [signal] }), error);
    }
  },
};

export const controllerIsNotCloneable = {
  test() {
    throws(
      () => structuredClone(new AbortController()),
      dataCloneError(
        'Could not serialize object of type "AbortController". This type ' +
          'does not support serialization.'
      )
    );
  },
};

// An object that inherits from a signal is an ordinary object to the
// serializer, with the own properties it has.
export const objectInheritingFromASignalIsCloned = {
  test() {
    const object = Object.create(new AbortController().signal);
    object.own = 1;
    const clone = structuredClone(object);
    strictEqual(Object.getPrototypeOf(clone), Object.prototype);
    strictEqual(clone.own, 1);
  },
};
