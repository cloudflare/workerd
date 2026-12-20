// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Every namespace method called while the module is evaluated, outside any
// request. Each call is made at the top level and its outcome checked later,
// from a test. Also which of the classes are globals.

import { env } from 'cloudflare:workers';
import { describe, describeError, describeId, pinner } from 'harness';

function attempt(fn, describeResult = describe) {
  try {
    return { returned: describeResult(fn()) };
  } catch (e) {
    return { threw: describeError(e) };
  }
}

const ns = env.NS;
const attempts = {
  'binding present': { returned: typeof ns },
  idFromName: attempt(() => ns.idFromName('a'), describeId),
  'idFromString of a forged ID': attempt(
    () => ns.idFromString('0'.repeat(64)),
    (id) => describeId(id)
  ),
  'idFromString invalid': attempt(() => ns.idFromString('x')),
  newUniqueId: attempt(
    () => ns.newUniqueId(),
    (id) => describeId(id, { unique: true })
  ),
  get: attempt(() => ns.get(ns.idFromName('a'))),
  'get with a bad option': attempt(() =>
    ns.get(ns.idFromName('a'), { routingMode: 'nope' })
  ),
  getByName: attempt(() => ns.getByName('a')),
  getExisting: attempt(() => ns.getExisting(ns.idFromName('a'))),
  jurisdiction: attempt(() => ns.jurisdiction('eu')),
  'jurisdiction()': attempt(() => ns.jurisdiction()),
  'jurisdiction(null)': attempt(() => ns.jurisdiction(null)),
};

export const outsideRequest = {
  test() {
    const pin = pinner(EXPECTED, 'outsideRequest');
    for (const [label, outcome] of Object.entries(attempts)) {
      pin(`global scope ${label}`, outcome);
    }
    pin.done();
  },
};

export const globals = {
  test() {
    const pin = pinner(EXPECTED, 'globals');
    for (const name of [
      'DurableObjectNamespace',
      'DurableObjectId',
      'DurableObject',
      'DurableObjectState',
      'LoopbackDurableObjectNamespace',
      'LoopbackDurableObjectClass',
      'DurableObjectClass',
    ]) {
      pin(name, typeof globalThis[name]);
    }
    pin.done();
  },
};

const NOT_IMPLEMENTED =
  'Error: Jurisdiction restrictions are not implemented in workerd.';
const DISALLOWED =
  'Error: Disallowed operation called within global scope. Asynchronous I/O (ex: fetch() or connect()), setting a timeout, and generating random values are not allowed within global scope. To fix this error, perform this operation within a handler. https://developers.cloudflare.com/workers/runtime-apis/handlers/';

// The ID of the name "a" in the test namespace.
const ID_A = 'e4aaa1f3726b0a06520504dcc29836e3962fd21f96048c26b2e8ec890f8c029f';

const EXPECTED = {
  globals: {
    DurableObjectNamespace: 'undefined',
    DurableObjectId: 'undefined',
    DurableObject: 'undefined',
    DurableObjectState: 'undefined',
    LoopbackDurableObjectNamespace: 'undefined',
    LoopbackDurableObjectClass: 'undefined',
    DurableObjectClass: 'undefined',
  },
  outsideRequest: {
    'global scope binding present': { returned: 'object' },
    'global scope idFromName': {
      returned: { string: ID_A, name: 'a', jurisdiction: '<undefined>' },
    },
    'global scope idFromString of a forged ID': {
      threw: 'TypeError: Durable Object ID is not valid for this namespace.',
    },
    'global scope idFromString invalid': {
      threw: 'TypeError: Invalid Durable Object ID: must be 64 hex digits',
    },
    'global scope newUniqueId': {
      returned: {
        string: '<unique>',
        name: '<undefined>',
        jurisdiction: '<undefined>',
      },
    },
    'global scope get': { threw: DISALLOWED },
    'global scope get with a bad option': {
      threw: 'RangeError: unknown routingMode: nope',
    },
    'global scope getByName': { threw: DISALLOWED },
    'global scope getExisting': { threw: DISALLOWED },
    'global scope jurisdiction': { threw: NOT_IMPLEMENTED },
    'global scope jurisdiction()': {
      returned: { object: 'DurableObjectNamespace', typeof: 'object' },
    },
    'global scope jurisdiction(null)': {
      returned: { object: 'DurableObjectNamespace', typeof: 'object' },
    },
  },
};
