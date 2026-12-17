// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// A KV binding cannot be serialized, neither by structuredClone() nor as an
// RPC argument or return value.
//
// Both implementations throw the same message: the TypeScript binding is
// marked uncloneable with the C++ class's. Cloning the prototype fails on its
// first method, whose source text the message embeds.

import { KV, MOCK, matching, pinner, settle } from 'harness';

export const serialization = {
  async test() {
    const pin = pinner(EXPECTED, 'serialization');
    pin('structuredClone', await settle(() => structuredClone(KV)));
    pin(
      'structuredClone nested',
      await settle(() => structuredClone({ a: [KV] }))
    );
    pin(
      'structuredClone prototype',
      await settle(() => structuredClone(Object.getPrototypeOf(KV)))
    );
    pin('RPC argument', await settle(() => MOCK.echo(KV)));
    pin('RPC nested argument', await settle(() => MOCK.echo({ kv: KV })));
    pin('Response.json', await settle(() => Response.json(KV).text()));
    pin.done();
  },
};

const UNSERIALIZABLE =
  'DOMException DataCloneError: A KV namespace binding cannot be serialized.';

const EXPECTED = {
  serialization: {
    structuredClone: {
      threw: UNSERIALIZABLE,
    },
    'structuredClone nested': {
      threw: UNSERIALIZABLE,
    },
    'structuredClone prototype': {
      threw:
        'DOMException DataCloneError: function get() { [native code] } could not be cloned.',
    },
    'RPC argument': {
      notAPromise: true,
      rejected: UNSERIALIZABLE,
    },
    'RPC nested argument': {
      notAPromise: true,
      rejected: UNSERIALIZABLE,
    },
    'Response.json': {
      resolved: '{}',
    },
  },
  // The prototype's message embeds the method's source text, which is not
  // pinned for TypeScript.
  'serialization:ts': {
    'structuredClone prototype': {
      threw: matching(
        'a DataCloneError for a method',
        (v) =>
          typeof v === 'string' &&
          v.startsWith('DOMException DataCloneError: ') &&
          v.endsWith(' could not be cloned.')
      ),
    },
  },
};
