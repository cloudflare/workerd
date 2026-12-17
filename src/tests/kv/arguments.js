// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// How each parameter is converted: which values are accepted and what they
// become on the wire, which are rejected and with what error, whether the
// error is thrown or returned as a rejection, and the order in which
// conversions run user code (toString, getters, toJSON). Every argument is
// converted before anything else happens; options are read in the order the
// fields are declared, not the order they were defined in.
//
// Each parameter gets one value of each class its conversion treats apart:
// for a string, a number, null, undefined, a symbol, an object with
// toString() and one whose toString() throws; for an integer, NaN, Infinity,
// a fraction, a value outside int32 and a numeric string; for options, the
// non-object values and the special objects. Key encoding is in get.js and
// key validation in errors.js.
//
// Current behaviour, pinned on purpose:
// - Keys and string values are converted with String(), so `undefined` and
//   `null` become "undefined" and "null", put(key, undefined) stores
//   "undefined", and an array hole in a bulk get becomes the key
//   "undefined". Only real arrays select bulk get; array-likes are
//   stringified.
// - `{ type: null }` asks for the type "null", an unknown type. A boxed
//   String as options is an options object, so its value is ignored.
// - Integer options go through JSG's int conversion: NaN, Infinity and
//   non-numeric strings become 0 (and null too, which is sent), fractions
//   are truncated, and a value out of the int32 range throws synchronously,
//   even from get().
// - list() leaves a limit of 0 or less out of the query, and a null prefix
//   or cursor too.
// - Metadata is JSON.stringify()ed, so a toJSON() returning undefined or a
//   function sends the header value "undefined"; null and undefined send no
//   header.
// - A string value with a lone surrogate is sent as the surrogate's
//   three-byte generalized UTF-8 form (ED A0 80), not as U+FFFD; bulk get
//   keys do get U+FFFD (see bulk.js).

import {
  call,
  KV,
  pinner,
  rejected,
  resolved,
  runVectors,
  threw,
} from 'harness';

const JSON_BODY = [{ body: '{"v":1}' }];

const throwingToString = {
  toString() {
    throw new RangeError('toString threw');
  },
};

// The values every key parameter gets.
const KEYS = {
  number: 1.5,
  null: null,
  undefined: undefined,
  symbol: Symbol('s'),
  'object with toString': { toString: () => 'obj' },
  'toString throws': throwingToString,
};

function keyVectors(method, keys, extraArgs, responses) {
  return Object.entries(keys).map(([label, key]) => ({
    name: `${method} key ${label}`,
    run: () => KV[method](key, ...extraArgs),
    responses,
  }));
}

// What selects a bulk get, and how array elements are converted.
const BULK_KEYS = {
  'empty array': [],
  // eslint-disable-next-line no-sparse-arrays
  'array with hole, number and null': [, 'a', 1, null],
  'array with symbol': ['a', Symbol('s')],
  'nested array': [['a', 'b']],
  'array-like': { length: 1, 0: 'a' },
};

export const getKeyConversion = {
  async test() {
    await runVectors(EXPECTED, 'getKeyConversion', [
      ...keyVectors('get', { ...KEYS, ...BULK_KEYS }, [], JSON_BODY),
      { name: 'get no arguments', run: () => KV.get() },
    ]);
  },
};

// getWithMetadata() throws where get() does, but its parameter is declared
// as `Array or string`, which shows in the message.
export const getWithMetadataKeyConversion = {
  async test() {
    const keys = {
      null: KEYS.null,
      symbol: KEYS.symbol,
      'toString throws': KEYS['toString throws'],
      'empty array': BULK_KEYS['empty array'],
      'array with symbol': BULK_KEYS['array with symbol'],
      'array-like': BULK_KEYS['array-like'],
    };
    await runVectors(EXPECTED, 'getWithMetadataKeyConversion', [
      ...keyVectors('getWithMetadata', keys, [], JSON_BODY),
      {
        name: 'getWithMetadata no arguments',
        run: () => KV.getWithMetadata(),
      },
    ]);
  },
};

// An array is a string key here, so an empty one is an empty key.
const STRING_KEYS = {
  ...KEYS,
  array: ['a', 1, null, undefined],
  'empty array': [],
};

export const putKeyConversion = {
  async test() {
    await runVectors(
      EXPECTED,
      'putKeyConversion',
      keyVectors('put', STRING_KEYS, ['v'], [])
    );
  },
};

export const deleteKeyConversion = {
  async test() {
    await runVectors(EXPECTED, 'deleteKeyConversion', [
      ...keyVectors('delete', STRING_KEYS, [], []),
      { name: 'delete no arguments', run: () => KV.delete() },
    ]);
  },
};

const getOptions = {
  'type json': 'json',
  'type banana': 'banana',
  'type empty string': '',
  'type JSON uppercase': 'JSON',
  null: null,
  undefined: undefined,
  'empty object': {},
  'object type undefined': { type: undefined },
  'object type null': { type: null },
  'cacheTtl 60': { cacheTtl: 60 },
  'cacheTtl string 60': { cacheTtl: '60' },
  'cacheTtl -1.9': { cacheTtl: -1.9 },
  'cacheTtl NaN': { cacheTtl: NaN },
  'cacheTtl abc': { cacheTtl: 'abc' },
  'cacheTtl Infinity': { cacheTtl: Infinity },
  'cacheTtl 2**31': { cacheTtl: 2 ** 31 },
  'cacheTtl null': { cacheTtl: null },
  'cacheTtl bigint': { cacheTtl: 5n },
  'cacheTtl object': { cacheTtl: { valueOf: () => 7 } },
  'number options': 5,
  'symbol options': Symbol('o'),
  'function options': () => {},
  'boxed string options': new String('json'),
};

export const getOptionsConversion = {
  async test() {
    await runVectors(
      EXPECTED,
      'getOptionsConversion',
      Object.entries(getOptions).map(([label, options]) => ({
        name: `get options ${label}`,
        run: () => KV.get('k', options),
        responses: JSON_BODY,
      }))
    );
  },
};

// getWithMetadata() of one key converts the same options as get(), and
// throws where get() does.
export const getWithMetadataOptionsConversion = {
  async test() {
    const options = {
      'type banana': 'banana',
      'cacheTtl 60': { cacheTtl: 60 },
      'cacheTtl 2**31': { cacheTtl: 2 ** 31 },
      'cacheTtl bigint': { cacheTtl: 5n },
      'symbol options': Symbol('o'),
      'getter throws': {
        get type() {
          throw new RangeError('getter threw');
        },
      },
    };
    await runVectors(
      EXPECTED,
      'getWithMetadataOptionsConversion',
      Object.entries(options).map(([label, value]) => ({
        name: `getWithMetadata options ${label}`,
        run: () => KV.getWithMetadata('k', value),
        responses: JSON_BODY,
      }))
    );
  },
};

// Bulk get converts the same options, then puts them in the request body.
export const bulkGetOptionsConversion = {
  async test() {
    const options = {
      'type json': 'json',
      'type banana': 'banana',
      'type empty string': '',
      null: null,
      'cacheTtl 0': { cacheTtl: 0 },
      'cacheTtl -1.9': { cacheTtl: -1.9 },
      'number options': 5,
    };
    await runVectors(
      EXPECTED,
      'bulkGetOptionsConversion',
      Object.entries(options).map(([label, value]) => ({
        name: `bulk get options ${label}`,
        run: () => KV.get(['k'], value),
        responses: [{ body: '{"k":"v"}' }],
      }))
    );
  },
};

export const putValueConversion = {
  async test() {
    const bytes = new Uint8Array([0x61, 0x62, 0x63, 0x64, 0x65]);
    const values = {
      number: 123,
      null: null,
      undefined: undefined,
      symbol: Symbol('v'),
      'object with toString': { toString: () => 'obj' },
      'boxed string': new String('boxed'),
      function: function f() {},
      Blob: new Blob(['blob']),
      ArrayBuffer: bytes.buffer.slice(0),
      'Uint8Array subarray': bytes.subarray(1, 4),
      'DataView with offset': new DataView(bytes.buffer, 2, 2),
      Float32Array: new Float32Array([1]),
      'non-ASCII string with a lone surrogate': 'zß水\u{1f600}a\ud800b',
    };
    const vectors = Object.entries(values).map(([label, value]) => ({
      name: `put value ${label}`,
      run: () => KV.put('k', value),
    }));
    vectors.push({
      name: 'put no value',
      run: () => KV.put('k'),
    });
    await runVectors(EXPECTED, 'putValueConversion', vectors);
  },
};

export const putOptionsConversion = {
  async test() {
    const cyclic = {};
    cyclic.self = cyclic;
    // Both integer options get each value, so that one vector shows both.
    const both = (value) => ({ expiration: value, expirationTtl: value });
    const options = {
      null: null,
      undefined: undefined,
      string: 'str',
      'integers string 10': both('10'),
      'integers 1.5': both(1.5),
      'integers NaN': both(NaN),
      'integers Infinity': both(Infinity),
      'integers null': both(null),
      'expiration 2**31': { expiration: 2 ** 31 },
      'expirationTtl 2**31': { expirationTtl: 2 ** 31 },
      'metadata null': { metadata: null },
      'metadata undefined': { metadata: undefined },
      'metadata object': { metadata: { a: 1, b: [true, null], c: 'x' } },
      'metadata custom toJSON': { metadata: { toJSON: () => ({ custom: 1 }) } },
      'metadata toJSON returning undefined': {
        metadata: { toJSON: () => undefined },
      },
      'metadata toJSON throws': {
        metadata: {
          toJSON() {
            throw new RangeError('toJSON threw');
          },
        },
      },
      'metadata string': { metadata: 'str' },
      'metadata false': { metadata: false },
      'metadata function': { metadata: () => 1 },
      'metadata bigint': { metadata: 10n },
      'metadata cyclic': { metadata: cyclic },
      'metadata non-ASCII': { metadata: { s: 'é\u{1f913}' } },
    };
    await runVectors(
      EXPECTED,
      'putOptionsConversion',
      Object.entries(options).map(([label, value]) => ({
        name: `put options ${label}`,
        run: () => KV.put('k', 'v', value),
      }))
    );
  },
};

export const listOptionsConversion = {
  async test() {
    const options = {
      'no argument': [],
      undefined: [undefined],
      null: [null],
      string: ['str'],
      'limit -1': [{ limit: -1 }],
      'limit 1.5': [{ limit: 1.5 }],
      'limit string 10': [{ limit: '10' }],
      'limit NaN': [{ limit: NaN }],
      'limit Infinity': [{ limit: Infinity }],
      'limit 2**31': [{ limit: 2 ** 31 }],
      'limit 1001': [{ limit: 1001 }],
      'prefix null': [{ prefix: null }],
      'prefix empty': [{ prefix: '' }],
      'prefix number': [{ prefix: 5 }],
      'prefix special and non-ASCII characters': [
        { prefix: 'a b/c?d&e=f#g%h+ié\u{1f913}' },
      ],
      'prefix symbol': [{ prefix: Symbol('p') }],
      'cursor null': [{ cursor: null }],
      'cursor value': [{ cursor: 'abc==' }],
    };
    await runVectors(
      EXPECTED,
      'listOptionsConversion',
      Object.entries(options).map(([label, args]) => ({
        name: `list options ${label}`,
        run: () => KV.list(...args),
        responses: [{ body: '{"keys":[],"list_complete":true}' }],
      }))
    );
  },
};

// Builds an object whose listed properties are getters that record each
// read in `effects`.
function tracked(effects, label, values) {
  const object = {};
  for (const [key, value] of Object.entries(values)) {
    Object.defineProperty(object, key, {
      enumerable: true,
      get() {
        effects.push(`${label}.${key}`);
        return value;
      },
    });
  }
  return object;
}

function trackedKey(effects, label, value) {
  return {
    toString() {
      effects.push(`${label}.toString`);
      return value;
    },
  };
}

export const conversionOrder = {
  async test() {
    const pin = pinner(EXPECTED, 'conversionOrder');
    const cases = {
      get: (effects) =>
        KV.get(
          trackedKey(effects, 'key', 'k'),
          tracked(effects, 'options', { type: 'json', cacheTtl: 60 })
        ),
      'get invalid key': (effects) =>
        KV.get(
          trackedKey(effects, 'key', ''),
          tracked(effects, 'options', { type: 'json', cacheTtl: 60 })
        ),
      'get bulk': (effects) =>
        KV.get(
          [trackedKey(effects, 'key0', 'a'), trackedKey(effects, 'key1', 'b')],
          tracked(effects, 'options', { type: 'json', cacheTtl: 60 })
        ),
      getWithMetadata: (effects) =>
        KV.getWithMetadata(
          trackedKey(effects, 'key', 'k'),
          tracked(effects, 'options', { cacheTtl: 60, type: 'json' })
        ),
      put: (effects) =>
        KV.put(
          trackedKey(effects, 'key', 'k'),
          'v',
          tracked(effects, 'options', {
            metadata: {
              toJSON() {
                effects.push('metadata.toJSON');
                return 1;
              },
            },
            expirationTtl: 2,
            expiration: 1,
          })
        ),
      'put invalid key': (effects) =>
        KV.put(
          trackedKey(effects, 'key', '.'),
          'v',
          tracked(effects, 'options', {
            metadata: {
              toJSON() {
                effects.push('metadata.toJSON');
                return 1;
              },
            },
          })
        ),
      'put unsupported value': (effects) =>
        KV.put(
          trackedKey(effects, 'key', 'k'),
          {},
          tracked(effects, 'options', {
            metadata: {
              toJSON() {
                effects.push('metadata.toJSON');
                return 1;
              },
            },
          })
        ),
      list: (effects) =>
        KV.list(
          tracked(effects, 'options', {
            cursor: trackedKey(effects, 'cursor', 'c'),
            prefix: trackedKey(effects, 'prefix', 'p'),
            limit: 5,
          })
        ),
      delete: (effects) => KV.delete(trackedKey(effects, 'key', 'k')),
      'getter throws': (effects) =>
        KV.get(
          'k',
          Object.defineProperty({}, 'type', {
            get() {
              effects.push('options.type');
              throw new RangeError('getter threw');
            },
          })
        ),
    };
    for (const [label, fn] of Object.entries(cases)) {
      const effects = [];
      const actual = await call(
        () => fn(effects),
        [{ body: '{"keys":[],"a":1,"b":2}' }]
      );
      pin(`order ${label}`, { ...actual, effects });
    }
    pin.done();
  },
};

const OUT_OF_RANGE =
  'TypeError: Value out of range. Must be between -2147483648 and 2147483647 (inclusive).';
const SYMBOL_TO_STRING = 'TypeError: Cannot convert a Symbol value to a string';
const TO_STRING_THREW = 'RangeError: toString threw';
const UNKNOWN_TYPE =
  'TypeError: Unknown response type. Possible types are "text", "arrayBuffer", "json", and "stream".';
const UNSUPPORTED_VALUE =
  'TypeError: KV put() accepts only strings, ArrayBuffers, ArrayBufferViews, and ReadableStreams as values.';
const EMPTY_KEY = 'TypeError: Key name cannot be empty.';

// JSG's messages for an argument it cannot convert.
const GET_KEY_NOT_OF_TYPE =
  "TypeError: Failed to execute 'get' on 'KvNamespace': parameter 1 is not of type 'string or Array'.";
const GET_WITH_METADATA_KEY_NOT_OF_TYPE =
  "TypeError: Failed to execute 'getWithMetadata' on 'KvNamespace': parameter 1 is not of type 'Array or string'.";
const DELETE_KEY_NOT_OF_TYPE =
  "TypeError: Failed to execute 'delete' on 'KvNamespace': parameter 1 is not of type 'string'.";
const PUT_VALUE_NOT_OF_TYPE =
  "TypeError: Failed to execute 'put' on 'KvNamespace': parameter 2 is not of type 'string or Object'.";
const PUT_OPTIONS_NOT_OF_TYPE =
  "TypeError: Failed to execute 'put' on 'KvNamespace': parameter 3 is not of type 'PutOptions'.";
const LIST_OPTIONS_NOT_OF_TYPE =
  "TypeError: Failed to execute 'list' on 'KvNamespace': parameter 1 is not of type 'ListOptions'.";

const EXPECTED = {
  bulkGetOptionsConversion: {
    'bulk get options type json': resolved(
      { Map: [['k', 'v']] },
      'POST https://fake-host/bulk/get body="{\\"keys\\":[\\"k\\"],\\"type\\":\\"json\\"}"'
    ),
    'bulk get options type banana': resolved(
      { Map: [['k', 'v']] },
      'POST https://fake-host/bulk/get body="{\\"keys\\":[\\"k\\"],\\"type\\":\\"banana\\"}"'
    ),
    'bulk get options type empty string': resolved(
      { Map: [['k', 'v']] },
      'POST https://fake-host/bulk/get body="{\\"keys\\":[\\"k\\"]}"'
    ),
    'bulk get options null': resolved(
      { Map: [['k', 'v']] },
      'POST https://fake-host/bulk/get body="{\\"keys\\":[\\"k\\"]}"'
    ),
    'bulk get options cacheTtl 0': resolved(
      { Map: [['k', 'v']] },
      'POST https://fake-host/bulk/get body="{\\"keys\\":[\\"k\\"],\\"cacheTtl\\":\\"0\\"}"'
    ),
    'bulk get options cacheTtl -1.9': resolved(
      { Map: [['k', 'v']] },
      'POST https://fake-host/bulk/get body="{\\"keys\\":[\\"k\\"],\\"cacheTtl\\":\\"-1\\"}"'
    ),
    'bulk get options number options': resolved(
      { Map: [['k', 'v']] },
      'POST https://fake-host/bulk/get body="{\\"keys\\":[\\"k\\"],\\"type\\":\\"5\\"}"'
    ),
  },
  conversionOrder: {
    'order get': {
      resolved: { keys: [], a: 1, b: 2 },
      requests: [
        'GET https://fake-host/k?urlencoded=true&cache_ttl=60 body=""',
      ],
      effects: ['key.toString', 'options.type', 'options.cacheTtl'],
    },
    'order get invalid key': {
      rejected: EMPTY_KEY,
      requests: [],
      unusedResponses: 1,
      effects: ['key.toString', 'options.type', 'options.cacheTtl'],
    },
    'order get bulk': {
      resolved: {
        Map: [
          ['keys', []],
          ['a', 1],
          ['b', 2],
        ],
      },
      requests: [
        'POST https://fake-host/bulk/get body="{\\"keys\\":[\\"a\\",\\"b\\"],\\"type\\":\\"json\\",\\"cacheTtl\\":\\"60\\"}"',
      ],
      effects: [
        'key0.toString',
        'key1.toString',
        'options.type',
        'options.cacheTtl',
      ],
    },
    'order getWithMetadata': {
      resolved: {
        value: { keys: [], a: 1, b: 2 },
        metadata: null,
        cacheStatus: null,
      },
      requests: [
        'GET https://fake-host/k?urlencoded=true&cache_ttl=60 body=""',
      ],
      effects: ['key.toString', 'options.type', 'options.cacheTtl'],
    },
    'order put': {
      resolved: '<undefined>',
      requests: [
        'PUT https://fake-host/k?urlencoded=true&expiration=1&expiration_ttl=2 [cf-kv-metadata: 1] body="v"',
      ],
      effects: [
        'key.toString',
        'options.expiration',
        'options.expirationTtl',
        'options.metadata',
        'metadata.toJSON',
      ],
    },
    'order put invalid key': {
      rejected: 'TypeError: "." is not allowed as a key name.',
      requests: [],
      unusedResponses: 1,
      effects: ['key.toString', 'options.metadata'],
    },
    'order put unsupported value': {
      rejected: UNSUPPORTED_VALUE,
      requests: [],
      unusedResponses: 1,
      effects: ['key.toString', 'options.metadata', 'metadata.toJSON'],
    },
    'order list': {
      resolved: { keys: [], a: 1, b: 2, cacheStatus: null },
      requests: [
        'GET https://fake-host?key_count_limit=5&prefix=p&cursor=c body=""',
      ],
      effects: [
        'options.limit',
        'options.prefix',
        'prefix.toString',
        'options.cursor',
        'cursor.toString',
      ],
    },
    'order delete': {
      resolved: '<undefined>',
      requests: ['DELETE https://fake-host/k?urlencoded=true body=""'],
      effects: ['key.toString'],
    },
    'order getter throws': {
      threw: 'RangeError: getter threw',
      requests: [],
      unusedResponses: 1,
      effects: ['options.type'],
    },
  },
  deleteKeyConversion: {
    'delete key number': resolved(
      '<undefined>',
      'DELETE https://fake-host/1.5?urlencoded=true body=""'
    ),
    'delete key null': resolved(
      '<undefined>',
      'DELETE https://fake-host/null?urlencoded=true body=""'
    ),
    'delete key undefined': resolved(
      '<undefined>',
      'DELETE https://fake-host/undefined?urlencoded=true body=""'
    ),
    'delete key symbol': rejected(SYMBOL_TO_STRING),
    'delete key object with toString': resolved(
      '<undefined>',
      'DELETE https://fake-host/obj?urlencoded=true body=""'
    ),
    'delete key toString throws': rejected(TO_STRING_THREW),
    'delete key array': resolved(
      '<undefined>',
      'DELETE https://fake-host/a%2C1%2C%2C?urlencoded=true body=""'
    ),
    'delete key empty array': rejected(EMPTY_KEY),
    'delete no arguments': rejected(DELETE_KEY_NOT_OF_TYPE),
  },
  getKeyConversion: {
    'get key number': resolved(
      '{"v":1}',
      'GET https://fake-host/1.5?urlencoded=true body=""'
    ),
    'get key null': resolved(
      '{"v":1}',
      'GET https://fake-host/null?urlencoded=true body=""'
    ),
    'get key undefined': resolved(
      '{"v":1}',
      'GET https://fake-host/undefined?urlencoded=true body=""'
    ),
    'get key symbol': { ...threw(SYMBOL_TO_STRING), unusedResponses: 1 },
    'get key object with toString': resolved(
      '{"v":1}',
      'GET https://fake-host/obj?urlencoded=true body=""'
    ),
    'get key toString throws': {
      ...threw(TO_STRING_THREW),
      unusedResponses: 1,
    },
    'get key empty array': resolved(
      { Map: [['v', 1]] },
      'POST https://fake-host/bulk/get body="{\\"keys\\":[]}"'
    ),
    'get key array with hole, number and null': resolved(
      { Map: [['v', 1]] },
      'POST https://fake-host/bulk/get body="{\\"keys\\":[\\"undefined\\",\\"a\\",\\"1\\",\\"null\\"]}"'
    ),
    'get key array with symbol': {
      ...threw(SYMBOL_TO_STRING),
      unusedResponses: 1,
    },
    'get key nested array': resolved(
      { Map: [['v', 1]] },
      'POST https://fake-host/bulk/get body="{\\"keys\\":[\\"a,b\\"]}"'
    ),
    'get key array-like': resolved(
      '{"v":1}',
      'GET https://fake-host/[object%20Object]?urlencoded=true body=""'
    ),
    'get no arguments': threw(GET_KEY_NOT_OF_TYPE),
  },
  getOptionsConversion: {
    'get options type json': resolved(
      { v: 1 },
      'GET https://fake-host/k?urlencoded=true body=""'
    ),
    'get options type banana': rejected(
      UNKNOWN_TYPE,
      'GET https://fake-host/k?urlencoded=true body=""'
    ),
    'get options type empty string': rejected(
      UNKNOWN_TYPE,
      'GET https://fake-host/k?urlencoded=true body=""'
    ),
    'get options type JSON uppercase': rejected(
      UNKNOWN_TYPE,
      'GET https://fake-host/k?urlencoded=true body=""'
    ),
    'get options null': resolved(
      '{"v":1}',
      'GET https://fake-host/k?urlencoded=true body=""'
    ),
    'get options undefined': resolved(
      '{"v":1}',
      'GET https://fake-host/k?urlencoded=true body=""'
    ),
    'get options empty object': resolved(
      '{"v":1}',
      'GET https://fake-host/k?urlencoded=true body=""'
    ),
    'get options object type undefined': resolved(
      '{"v":1}',
      'GET https://fake-host/k?urlencoded=true body=""'
    ),
    'get options object type null': rejected(
      UNKNOWN_TYPE,
      'GET https://fake-host/k?urlencoded=true body=""'
    ),
    'get options cacheTtl 60': resolved(
      '{"v":1}',
      'GET https://fake-host/k?urlencoded=true&cache_ttl=60 body=""'
    ),
    'get options cacheTtl string 60': resolved(
      '{"v":1}',
      'GET https://fake-host/k?urlencoded=true&cache_ttl=60 body=""'
    ),
    'get options cacheTtl -1.9': resolved(
      '{"v":1}',
      'GET https://fake-host/k?urlencoded=true&cache_ttl=-1 body=""'
    ),
    'get options cacheTtl NaN': resolved(
      '{"v":1}',
      'GET https://fake-host/k?urlencoded=true&cache_ttl=0 body=""'
    ),
    'get options cacheTtl abc': resolved(
      '{"v":1}',
      'GET https://fake-host/k?urlencoded=true&cache_ttl=0 body=""'
    ),
    'get options cacheTtl Infinity': resolved(
      '{"v":1}',
      'GET https://fake-host/k?urlencoded=true&cache_ttl=0 body=""'
    ),
    'get options cacheTtl 2**31': {
      ...threw(OUT_OF_RANGE),
      unusedResponses: 1,
    },
    'get options cacheTtl null': resolved(
      '{"v":1}',
      'GET https://fake-host/k?urlencoded=true&cache_ttl=0 body=""'
    ),
    'get options cacheTtl bigint': {
      ...threw('TypeError: Cannot convert a BigInt value to a number'),
      unusedResponses: 1,
    },
    'get options cacheTtl object': resolved(
      '{"v":1}',
      'GET https://fake-host/k?urlencoded=true&cache_ttl=7 body=""'
    ),
    'get options number options': rejected(
      UNKNOWN_TYPE,
      'GET https://fake-host/k?urlencoded=true body=""'
    ),
    'get options symbol options': {
      ...threw(SYMBOL_TO_STRING),
      unusedResponses: 1,
    },
    'get options function options': resolved(
      '{"v":1}',
      'GET https://fake-host/k?urlencoded=true body=""'
    ),
    'get options boxed string options': resolved(
      '{"v":1}',
      'GET https://fake-host/k?urlencoded=true body=""'
    ),
  },
  getWithMetadataKeyConversion: {
    'getWithMetadata key null': resolved(
      { value: '{"v":1}', metadata: null, cacheStatus: null },
      'GET https://fake-host/null?urlencoded=true body=""'
    ),
    'getWithMetadata key symbol': {
      ...threw(SYMBOL_TO_STRING),
      unusedResponses: 1,
    },
    'getWithMetadata key toString throws': {
      ...threw(TO_STRING_THREW),
      unusedResponses: 1,
    },
    'getWithMetadata key empty array': resolved(
      { Map: [['v', 1]] },
      'POST https://fake-host/bulk/get body="{\\"keys\\":[],\\"withMetadata\\":true}"'
    ),
    'getWithMetadata key array with symbol': {
      ...threw(SYMBOL_TO_STRING),
      unusedResponses: 1,
    },
    'getWithMetadata key array-like': resolved(
      { value: '{"v":1}', metadata: null, cacheStatus: null },
      'GET https://fake-host/[object%20Object]?urlencoded=true body=""'
    ),
    'getWithMetadata no arguments': threw(GET_WITH_METADATA_KEY_NOT_OF_TYPE),
  },
  getWithMetadataOptionsConversion: {
    'getWithMetadata options type banana': rejected(
      UNKNOWN_TYPE,
      'GET https://fake-host/k?urlencoded=true body=""'
    ),
    'getWithMetadata options cacheTtl 60': resolved(
      { value: '{"v":1}', metadata: null, cacheStatus: null },
      'GET https://fake-host/k?urlencoded=true&cache_ttl=60 body=""'
    ),
    'getWithMetadata options cacheTtl 2**31': {
      ...threw(OUT_OF_RANGE),
      unusedResponses: 1,
    },
    'getWithMetadata options cacheTtl bigint': {
      ...threw('TypeError: Cannot convert a BigInt value to a number'),
      unusedResponses: 1,
    },
    'getWithMetadata options symbol options': {
      ...threw(SYMBOL_TO_STRING),
      unusedResponses: 1,
    },
    'getWithMetadata options getter throws': {
      ...threw('RangeError: getter threw'),
      unusedResponses: 1,
    },
  },
  listOptionsConversion: {
    'list options no argument': resolved(
      { keys: [], list_complete: true, cacheStatus: null },
      'GET https://fake-host body=""'
    ),
    'list options undefined': resolved(
      { keys: [], list_complete: true, cacheStatus: null },
      'GET https://fake-host body=""'
    ),
    'list options null': resolved(
      { keys: [], list_complete: true, cacheStatus: null },
      'GET https://fake-host body=""'
    ),
    'list options string': {
      ...rejected(LIST_OPTIONS_NOT_OF_TYPE),
      unusedResponses: 1,
    },
    'list options limit -1': resolved(
      { keys: [], list_complete: true, cacheStatus: null },
      'GET https://fake-host body=""'
    ),
    'list options limit 1.5': resolved(
      { keys: [], list_complete: true, cacheStatus: null },
      'GET https://fake-host?key_count_limit=1 body=""'
    ),
    'list options limit string 10': resolved(
      { keys: [], list_complete: true, cacheStatus: null },
      'GET https://fake-host?key_count_limit=10 body=""'
    ),
    'list options limit NaN': resolved(
      { keys: [], list_complete: true, cacheStatus: null },
      'GET https://fake-host body=""'
    ),
    'list options limit Infinity': resolved(
      { keys: [], list_complete: true, cacheStatus: null },
      'GET https://fake-host body=""'
    ),
    'list options limit 2**31': {
      ...rejected(OUT_OF_RANGE),
      unusedResponses: 1,
    },
    'list options limit 1001': resolved(
      { keys: [], list_complete: true, cacheStatus: null },
      'GET https://fake-host?key_count_limit=1001 body=""'
    ),
    'list options prefix null': resolved(
      { keys: [], list_complete: true, cacheStatus: null },
      'GET https://fake-host body=""'
    ),
    'list options prefix empty': resolved(
      { keys: [], list_complete: true, cacheStatus: null },
      'GET https://fake-host?prefix= body=""'
    ),
    'list options prefix number': resolved(
      { keys: [], list_complete: true, cacheStatus: null },
      'GET https://fake-host?prefix=5 body=""'
    ),
    'list options prefix special and non-ASCII characters': resolved(
      { keys: [], list_complete: true, cacheStatus: null },
      'GET https://fake-host?prefix=a+b%2Fc%3Fd%26e%3Df%23g%25h%2Bi%C3%A9%F0%9F%A4%93 body=""'
    ),
    'list options prefix symbol': {
      ...rejected(SYMBOL_TO_STRING),
      unusedResponses: 1,
    },
    'list options cursor null': resolved(
      { keys: [], list_complete: true, cacheStatus: null },
      'GET https://fake-host body=""'
    ),
    'list options cursor value': resolved(
      { keys: [], list_complete: true, cacheStatus: null },
      'GET https://fake-host?cursor=abc%3D%3D body=""'
    ),
  },
  putKeyConversion: {
    'put key number': resolved(
      '<undefined>',
      'PUT https://fake-host/1.5?urlencoded=true body="v"'
    ),
    'put key null': resolved(
      '<undefined>',
      'PUT https://fake-host/null?urlencoded=true body="v"'
    ),
    'put key undefined': resolved(
      '<undefined>',
      'PUT https://fake-host/undefined?urlencoded=true body="v"'
    ),
    'put key symbol': rejected(SYMBOL_TO_STRING),
    'put key object with toString': resolved(
      '<undefined>',
      'PUT https://fake-host/obj?urlencoded=true body="v"'
    ),
    'put key toString throws': rejected(TO_STRING_THREW),
    'put key array': resolved(
      '<undefined>',
      'PUT https://fake-host/a,1,,?urlencoded=true body="v"'
    ),
    'put key empty array': rejected(EMPTY_KEY),
  },
  putOptionsConversion: {
    'put options null': resolved(
      '<undefined>',
      'PUT https://fake-host/k?urlencoded=true body="v"'
    ),
    'put options undefined': resolved(
      '<undefined>',
      'PUT https://fake-host/k?urlencoded=true body="v"'
    ),
    'put options string': rejected(PUT_OPTIONS_NOT_OF_TYPE),
    'put options integers string 10': resolved(
      '<undefined>',
      'PUT https://fake-host/k?urlencoded=true&expiration=10&expiration_ttl=10 body="v"'
    ),
    'put options integers 1.5': resolved(
      '<undefined>',
      'PUT https://fake-host/k?urlencoded=true&expiration=1&expiration_ttl=1 body="v"'
    ),
    'put options integers NaN': resolved(
      '<undefined>',
      'PUT https://fake-host/k?urlencoded=true&expiration=0&expiration_ttl=0 body="v"'
    ),
    'put options integers Infinity': resolved(
      '<undefined>',
      'PUT https://fake-host/k?urlencoded=true&expiration=0&expiration_ttl=0 body="v"'
    ),
    'put options integers null': resolved(
      '<undefined>',
      'PUT https://fake-host/k?urlencoded=true&expiration=0&expiration_ttl=0 body="v"'
    ),
    'put options expiration 2**31': rejected(OUT_OF_RANGE),
    'put options expirationTtl 2**31': rejected(OUT_OF_RANGE),
    'put options metadata null': resolved(
      '<undefined>',
      'PUT https://fake-host/k?urlencoded=true body="v"'
    ),
    'put options metadata undefined': resolved(
      '<undefined>',
      'PUT https://fake-host/k?urlencoded=true body="v"'
    ),
    'put options metadata object': resolved(
      '<undefined>',
      'PUT https://fake-host/k?urlencoded=true [cf-kv-metadata: {"a":1,"b":[true,null],"c":"x"}] body="v"'
    ),
    'put options metadata custom toJSON': resolved(
      '<undefined>',
      'PUT https://fake-host/k?urlencoded=true [cf-kv-metadata: {"custom":1}] body="v"'
    ),
    'put options metadata toJSON returning undefined': resolved(
      '<undefined>',
      'PUT https://fake-host/k?urlencoded=true [cf-kv-metadata: undefined] body="v"'
    ),
    'put options metadata toJSON throws': rejected('RangeError: toJSON threw'),
    'put options metadata string': resolved(
      '<undefined>',
      'PUT https://fake-host/k?urlencoded=true [cf-kv-metadata: "str"] body="v"'
    ),
    'put options metadata false': resolved(
      '<undefined>',
      'PUT https://fake-host/k?urlencoded=true [cf-kv-metadata: false] body="v"'
    ),
    'put options metadata function': resolved(
      '<undefined>',
      'PUT https://fake-host/k?urlencoded=true [cf-kv-metadata: undefined] body="v"'
    ),
    'put options metadata bigint': rejected(
      'TypeError: Do not know how to serialize a BigInt'
    ),
    'put options metadata cyclic': rejected(
      "TypeError: Converting circular structure to JSON\n    --> starting at object with constructor 'Object'\n    --- property 'self' closes the circle"
    ),
    'put options metadata non-ASCII': resolved(
      '<undefined>',
      'PUT https://fake-host/k?urlencoded=true [cf-kv-metadata: {"s":"é🤓"}] body="v"'
    ),
  },
  putValueConversion: {
    'put value number': resolved(
      '<undefined>',
      'PUT https://fake-host/k?urlencoded=true body="123"'
    ),
    'put value null': resolved(
      '<undefined>',
      'PUT https://fake-host/k?urlencoded=true body="null"'
    ),
    'put value undefined': resolved(
      '<undefined>',
      'PUT https://fake-host/k?urlencoded=true body="undefined"'
    ),
    'put value symbol': rejected(SYMBOL_TO_STRING),
    'put value object with toString': rejected(UNSUPPORTED_VALUE),
    'put value boxed string': rejected(UNSUPPORTED_VALUE),
    'put value function': rejected(UNSUPPORTED_VALUE),
    'put value Blob': rejected(UNSUPPORTED_VALUE),
    'put value ArrayBuffer': resolved(
      '<undefined>',
      'PUT https://fake-host/k?urlencoded=true body="abcde"'
    ),
    'put value Uint8Array subarray': resolved(
      '<undefined>',
      'PUT https://fake-host/k?urlencoded=true body="bcd"'
    ),
    'put value DataView with offset': resolved(
      '<undefined>',
      'PUT https://fake-host/k?urlencoded=true body="cd"'
    ),
    'put value Float32Array': resolved(
      '<undefined>',
      'PUT https://fake-host/k?urlencoded=true bodyHex=0000803f'
    ),
    'put value non-ASCII string with a lone surrogate': resolved(
      '<undefined>',
      'PUT https://fake-host/k?urlencoded=true bodyHex=7ac39fe6b0b4f09f988061eda08062'
    ),
    'put no value': rejected(PUT_VALUE_NOT_OF_TYPE),
  },
  'deleteKeyConversion:legacy': {
    'delete key symbol': threw(SYMBOL_TO_STRING),
    'delete key toString throws': threw(TO_STRING_THREW),
    'delete no arguments': threw(DELETE_KEY_NOT_OF_TYPE),
  },
  'listOptionsConversion:legacy': {
    'list options string': {
      ...threw(LIST_OPTIONS_NOT_OF_TYPE),
      unusedResponses: 1,
    },
    'list options limit 2**31': { ...threw(OUT_OF_RANGE), unusedResponses: 1 },
    'list options prefix symbol': {
      ...threw(SYMBOL_TO_STRING),
      unusedResponses: 1,
    },
  },
  'putKeyConversion:legacy': {
    'put key symbol': threw(SYMBOL_TO_STRING),
    'put key toString throws': threw(TO_STRING_THREW),
  },
  'putOptionsConversion:legacy': {
    'put options string': threw(PUT_OPTIONS_NOT_OF_TYPE),
    'put options expiration 2**31': threw(OUT_OF_RANGE),
    'put options expirationTtl 2**31': threw(OUT_OF_RANGE),
  },
  'putValueConversion:legacy': {
    'put value symbol': threw(SYMBOL_TO_STRING),
    'put no value': threw(PUT_VALUE_NOT_OF_TYPE),
  },
};
