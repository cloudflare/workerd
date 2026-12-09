// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Methods called on something other than a KV binding, and whether the
// receiver check runs before any argument is converted.

import { strictEqual } from 'node:assert';
import { KV, MOCK, pinner, settle } from 'harness';

const proto = Object.getPrototypeOf(KV);

const receivers = {
  object: {},
  null: null,
  undefined: undefined,
  number: 42,
  prototype: proto,
  derived: Object.create(proto),
};

const methodArgs = {
  get: ['k'],
  getWithMetadata: ['k'],
  list: [],
  put: ['k', 'v'],
  delete: ['k'],
  deleteBulk: ['k'],
};

// None of these calls reaches the mock, which is checked once for all of
// them.
export const wrongReceivers = {
  async test() {
    const pin = pinner(EXPECTED, 'wrongReceivers');
    await MOCK.reset([]);
    for (const [method, args] of Object.entries(methodArgs)) {
      for (const [label, receiver] of Object.entries(receivers)) {
        pin(
          `${method} on ${label}`,
          await settle(() => proto[method].apply(receiver, args))
        );
      }
    }
    const { requests } = await MOCK.takeLog();
    pin('requests', requests);
    pin.done();
  },
};

export const receiverCheckedBeforeArguments = {
  async test() {
    const pin = pinner(EXPECTED, 'receiverCheckedBeforeArguments');
    for (const [method, args] of Object.entries(methodArgs)) {
      const reads = [];
      // Records every property read, whatever the parameter's type.
      const arg = new Proxy(
        {},
        {
          get(target, property) {
            reads.push(String(property));
            return Reflect.get(target, property);
          },
        }
      );
      const outcome = await settle(() =>
        proto[method].call({}, arg, ...args.slice(1))
      );
      pin(`${method} outcome`, outcome);
      strictEqual(reads.length, 0, `${method} read its argument`);
    }
    pin.done();
  },
};

export const detachedMethods = {
  async test() {
    // A method taken off the binding needs the binding as its receiver.
    const { get } = KV;
    const pin = pinner(EXPECTED, 'detachedMethods');
    pin('detached get', await settle(() => get('k')));
    pin.done();
  },
};

const ILLEGAL_INVOCATION =
  'TypeError: Illegal invocation: function called with incorrect `this` reference. See https://developers.cloudflare.com/workers/observability/errors/#illegal-invocation-errors for details.';

function eachMethod(entry) {
  return Object.fromEntries(
    Object.keys(methodArgs).flatMap((method) => Object.entries(entry(method)))
  );
}

const EXPECTED = {
  detachedMethods: {
    'detached get': { threw: ILLEGAL_INVOCATION },
  },
  receiverCheckedBeforeArguments: eachMethod((method) => ({
    [`${method} outcome`]: { threw: ILLEGAL_INVOCATION },
  })),
  wrongReceivers: {
    ...eachMethod((method) =>
      Object.fromEntries(
        Object.keys(receivers).map((label) => [
          `${method} on ${label}`,
          { threw: ILLEGAL_INVOCATION },
        ])
      )
    ),
    requests: [],
  },
};
