// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// The namespace without `experimental`, `durable_object_get_existing` and
// `enable_version_api`: no getExisting(), a `version` option that is
// converted but ignored, and no offpeak location hint. The service has
// `disable_ctx_exports` too.

import { NS, pinner, settle } from 'harness';

export const withoutExperimental = {
  async test(ctrl, env, ctx) {
    const pin = pinner(EXPECTED, 'withoutExperimental');
    const proto = Object.getPrototypeOf(NS);
    pin('prototype keys', Reflect.ownKeys(proto).map(String));
    pin('getExisting in binding', 'getExisting' in NS);
    pin('ctx.exports', typeof ctx.exports);
    const id = NS.idFromName('a');
    for (const [label, options] of Object.entries({
      'version cohort': { version: { cohort: 'beta' } },
      'version number': { version: 5 },
      'locationHint offpeak': { locationHint: 'offpeak' },
      'locationHint enam': { locationHint: 'enam' },
      'locationHint offpeak and routingMode unknown': {
        locationHint: 'offpeak',
        routingMode: 'any',
      },
    })) {
      pin(`get ${label}`, await settle(() => NS.get(id, options)));
    }
    pin('stub works', await NS.get(id, { version: { cohort: 'beta' } }).ping());
    pin.done();
  },
};

// The ID of the name "a" in the test namespace.
const ID_A = 'e4aaa1f3726b0a06520504dcc29836e3962fd21f96048c26b2e8ec890f8c029f';

const EXPECTED = {
  withoutExperimental: {
    'prototype keys': [
      'newUniqueId',
      'idFromName',
      'idFromString',
      'get',
      'getByName',
      'jurisdiction',
      'constructor',
      'Symbol(Symbol.toStringTag)',
      'Symbol(cloudflare:internal-class)',
      'Symbol(kResourceTypeInspect)',
    ],
    'getExisting in binding': false,
    'ctx.exports': 'undefined',
    'get version cohort': {
      returned: {
        stub: {
          id: { string: ID_A, name: 'a', jurisdiction: '<undefined>' },
          name: 'a',
        },
      },
    },
    'get version number': {
      threw:
        "TypeError: Incorrect type for the 'version' field on 'GetDurableObjectOptions': the provided value is not of type 'VersionOptions'.",
    },
    'get locationHint offpeak': {
      threw:
        'TypeError: get called with an unsupported locationHint: "offpeak"',
    },
    'get locationHint enam': {
      returned: {
        stub: {
          id: { string: ID_A, name: 'a', jurisdiction: '<undefined>' },
          name: 'a',
        },
      },
    },
    'get locationHint offpeak and routingMode unknown': {
      threw: 'RangeError: unknown routingMode: any',
    },
    'stub works': 'pong',
  },
  'withoutExperimental:legacy': {
    'prototype keys': [
      'newUniqueId',
      'idFromName',
      'idFromString',
      'get',
      'getByName',
      'jurisdiction',
      'constructor',
      'Symbol(cloudflare:internal-class)',
      'Symbol(kResourceTypeInspect)',
    ],
  },
};
