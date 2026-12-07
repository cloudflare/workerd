// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Every method called while the module is evaluated, outside any request.
// Each call is made at the top level and its outcome checked later, from a
// test.

import { env } from 'cloudflare:workers';
import { describeError, pinner } from 'harness';

function attempt(fn) {
  try {
    const returned = fn();
    if (returned instanceof Promise) {
      const pending = { kind: 'promise' };
      pending.settled = returned.then(
        (value) => ({ resolved: value }),
        (e) => ({ rejected: describeError(e) })
      );
      return pending;
    }
    return { kind: 'returned', value: returned };
  } catch (e) {
    return { kind: 'threw', error: describeError(e) };
  }
}

const kv = env.KV;
const attempts = {
  'binding present': { kind: 'returned', value: typeof kv },
  get: attempt(() => kv.get('k')),
  'get invalid key': attempt(() => kv.get('')),
  'get bulk': attempt(() => kv.get(['k'])),
  getWithMetadata: attempt(() => kv.getWithMetadata('k')),
  'getWithMetadata invalid key': attempt(() => kv.getWithMetadata('')),
  list: attempt(() => kv.list()),
  put: attempt(() => kv.put('k', 'v')),
  'put invalid key': attempt(() => kv.put('', 'v')),
  'put unsupported value': attempt(() => kv.put('k', {})),
  delete: attempt(() => kv.delete('k')),
  'delete invalid key': attempt(() => kv.delete('')),
  deleteBulk: attempt(() => kv.deleteBulk('k')),
};

export const outsideRequest = {
  async test() {
    const pin = pinner(EXPECTED, 'outsideRequest');
    for (const [label, a] of Object.entries(attempts)) {
      const outcome = a.kind === 'promise' ? { promise: await a.settled } : a;
      pin(`global scope ${label}`, outcome);
    }
    pin.done();
  },
};

const DISALLOWED =
  'Error: Disallowed operation called within global scope. Asynchronous I/O (ex: fetch() or connect()), setting a timeout, and generating random values are not allowed within global scope. To fix this error, perform this operation within a handler. https://developers.cloudflare.com/workers/runtime-apis/handlers/';

const threw = { kind: 'threw', error: DISALLOWED };
const rejected = { promise: { rejected: DISALLOWED } };

// The IoContext check comes first for every method, except that put() and
// delete() validate the key before it.
const EXPECTED = {
  outsideRequest: {
    'global scope binding present': { kind: 'returned', value: 'object' },
    'global scope get': threw,
    'global scope get invalid key': threw,
    'global scope get bulk': threw,
    'global scope getWithMetadata': threw,
    'global scope getWithMetadata invalid key': threw,
    'global scope list': rejected,
    'global scope put': rejected,
    'global scope put invalid key': {
      promise: { rejected: 'TypeError: Key name cannot be empty.' },
    },
    'global scope put unsupported value': rejected,
    'global scope delete': rejected,
    'global scope delete invalid key': {
      promise: { rejected: 'TypeError: Key name cannot be empty.' },
    },
    'global scope deleteBulk': threw,
  },
};
