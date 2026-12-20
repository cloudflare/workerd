// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// How each namespace method converts and checks its arguments: every JSG
// conversion message in full, the order in which `get()` reads its options,
// and the retry and routingMode checks.
//
// `retry: null` converts to an empty RetryOptions, so the stub gets the
// default retry policy, while `retry: undefined` gives it none. Only C++ can
// see the policy a stub holds, so api/actor-fetch-retry-test.c++ pins that
// difference; here both are pinned as accepted.
//
// What else a stub is made with is invisible to JavaScript too, beyond
// getExisting()'s refusal to create an object and the `persistent` bit
// (loopback.js persistentStubs). DO-1 step 3's C++ do-parity-test must
// compare the GlobalActorOutgoingFactory each implementation gives a stub:
// its mode (including GET_EXISTING), locationHint, routingMode, version
// cohort, retry policy (`retry: null`, the default, against an absent
// one) and persistent bit.
//
// workerd implements no jurisdiction but none, and its get() accepts an ID
// of any jurisdiction (matchesJurisdiction() is always true; idFromString()
// does refuse another namespace's ID). The jurisdiction-mismatch message is
// pinned by src/edgeworker/tests/actors-storage/jurisdiction.storage-ew-test,
// which runs @all-autogates too.

import { NS, OTHER, describeId, pinner, recorder, settle } from 'harness';

const STRINGS = {
  'no argument': [],
  undefined: [undefined],
  null: [null],
  number: [123],
  'empty string': [''],
  symbol: [Symbol('s')],
  object: [{ toString: () => 'from toString' }],
  'lone surrogate': ['\ud800'],
  NUL: ['a\0b'],
  'non-ASCII': ['\u00e9\u6c34\ud83d\ude00'],
  'throwing toString': [
    {
      toString() {
        throw new Error('toString threw');
      },
    },
  ],
};

export const idFromNameConversion = {
  async test() {
    const pin = pinner(EXPECTED, 'idFromNameConversion');
    for (const [label, args] of Object.entries(STRINGS)) {
      pin(label, await settle(() => NS.idFromName(...args)));
    }
    pin('long name', await settle(() => NS.idFromName('x'.repeat(4096))));
    pin.done();
  },
};

export const idFromStringConversion = {
  async test() {
    const pin = pinner(EXPECTED, 'idFromStringConversion');
    for (const [label, args] of Object.entries(STRINGS)) {
      pin(label, await settle(() => NS.idFromString(...args)));
    }
    const valid = NS.idFromName('a').toString();
    pin('valid', await settle(() => NS.idFromString(valid)));
    pin('uppercase', await settle(() => NS.idFromString(valid.toUpperCase())));
    pin('one digit short', await settle(() => NS.idFromString(valid.slice(1))));
    pin('one digit long', await settle(() => NS.idFromString(`${valid}0`)));
    pin(
      'bad MAC',
      await settle(() =>
        NS.idFromString(
          `${valid.slice(0, -1)}${valid.endsWith('0') ? '1' : '0'}`
        )
      )
    );
    pin(
      "another namespace's ID",
      await settle(() => NS.idFromString(OTHER.idFromName('a').toString()))
    );
    pin.done();
  },
};

const unique = (result) => describeId(result, { unique: true });

export const newUniqueIdConversion = {
  async test() {
    const pin = pinner(EXPECTED, 'newUniqueIdConversion');
    const vectors = {
      'no argument': [],
      undefined: [undefined],
      null: [null],
      'empty object': [{}],
      number: [5],
      string: ['eu'],
      'jurisdiction empty string': [{ jurisdiction: '' }],
      'jurisdiction 0': [{ jurisdiction: 0 }],
      'jurisdiction false': [{ jurisdiction: false }],
      'jurisdiction undefined': [{ jurisdiction: undefined }],
      'jurisdiction null': [{ jurisdiction: null }],
      'jurisdiction eu': [{ jurisdiction: 'eu' }],
      'jurisdiction number': [{ jurisdiction: 123 }],
      'jurisdiction symbol': [{ jurisdiction: Symbol('j') }],
    };
    for (const [label, args] of Object.entries(vectors)) {
      pin(label, await settle(() => NS.newUniqueId(...args), unique));
    }
    const a = NS.newUniqueId();
    const b = NS.newUniqueId();
    pin('two are different', a.toString() !== b.toString());
    pin('round trip', NS.idFromString(a.toString()).equals(a));
    pin.done();
  },
};

const ID = NS.idFromName('a');

// Options for get(), getByName() and getExisting(), each a vector of one
// options value.
const OPTIONS = {
  'no options': [],
  undefined: [undefined],
  null: [null],
  'empty object': [{}],
  number: [5],
  string: ['primary-only'],
  function: [() => {}],
  'locationHint enam': [{ locationHint: 'enam' }],
  'locationHint unknown': [{ locationHint: 'mars' }],
  'locationHint offpeak': [{ locationHint: 'offpeak' }],
  'locationHint null': [{ locationHint: null }],
  'locationHint number': [{ locationHint: 5 }],
  'locationHint symbol': [{ locationHint: Symbol('h') }],
  'routingMode primary-only': [{ routingMode: 'primary-only' }],
  'routingMode unknown': [{ routingMode: 'any' }],
  'routingMode null': [{ routingMode: null }],
  'routingMode number': [{ routingMode: 1 }],
  'version cohort': [{ version: { cohort: 'beta' } }],
  'version cohort number': [{ version: { cohort: 5 } }],
  'version number': [{ version: 5 }],
  'version null': [{ version: null }],
  'retry undefined': [{ retry: undefined }],
  'retry null': [{ retry: null }],
  'retry empty': [{ retry: {} }],
  'retry number': [{ retry: 5 }],
  'retry limits low': [{ retry: { maxRetries: 0, timeoutMs: 500 } }],
  'retry limits high': [{ retry: { maxRetries: 10, timeoutMs: 60000 } }],
  'maxRetries null': [{ retry: { maxRetries: null } }],
  'maxRetries string': [{ retry: { maxRetries: '1' } }],
  'maxRetries boolean': [{ retry: { maxRetries: true } }],
  'maxRetries boxed': [{ retry: { maxRetries: new Number(1) } }],
  'maxRetries -1': [{ retry: { maxRetries: -1 } }],
  'maxRetries 0.5': [{ retry: { maxRetries: 0.5 } }],
  'maxRetries 11': [{ retry: { maxRetries: 11 } }],
  'maxRetries NaN': [{ retry: { maxRetries: NaN } }],
  'maxRetries Infinity': [{ retry: { maxRetries: Infinity } }],
  'timeoutMs string': [{ retry: { timeoutMs: '600' } }],
  'timeoutMs 499': [{ retry: { timeoutMs: 499 } }],
  'timeoutMs 500.5': [{ retry: { timeoutMs: 500.5 } }],
  'timeoutMs 60001': [{ retry: { timeoutMs: 60001 } }],
  'timeoutMs NaN': [{ retry: { timeoutMs: NaN } }],
  // The retry range is checked before routingMode.
  'bad retry and routingMode': [
    { retry: { maxRetries: 11 }, routingMode: 'any' },
  ],
  // Conversion fails on the first bad field, in declaration order, before
  // any range check.
  'bad locationHint and retry type': [
    { locationHint: Symbol('h'), retry: { maxRetries: '1' } },
  ],
  'bad retry type and range': [{ retry: { maxRetries: 11, timeoutMs: '1' } }],
};

// Made per test: a stub needs an IoContext.
const ids = () => ({
  'no argument': [],
  undefined: [undefined],
  null: [null],
  string: [ID.toString()],
  'plain object': [{}],
  'object with the ID prototype': [Object.create(Object.getPrototypeOf(ID))],
  stub: [NS.get(ID)],
  "another namespace's ID": [OTHER.idFromName('a')],
});

function methodConversion(id, method) {
  return {
    async test() {
      const pin = pinner(EXPECTED, id);
      if (typeof NS[method] !== 'function') {
        throw new Error(`no ${method}() in this cell`);
      }
      const first = method === 'getByName' ? STRINGS : ids();
      for (const [label, args] of Object.entries(first)) {
        pin(`first ${label}`, await settle(() => NS[method](...args)));
      }
      const name = method === 'getByName' ? 'a' : ID;
      for (const [label, args] of Object.entries(OPTIONS)) {
        pin(label, await settle(() => NS[method](name, ...args)));
      }
      // A bad first argument is reported before any option is read.
      const log = [];
      const outcome = await settle(() =>
        NS[method](
          method === 'getByName' ? Symbol('n') : {},
          recorder(log, 'options', { routingMode: 'any' })
        )
      );
      pin('bad first argument and bad options', { outcome, log });
      pin.done();
    },
  };
}

export const getConversion = methodConversion('getConversion', 'get');
export const getByNameConversion = methodConversion(
  'getByNameConversion',
  'getByName'
);
export const getExistingConversion = methodConversion(
  'getExistingConversion',
  'getExisting'
);

export const jurisdictionConversion = {
  async test() {
    const pin = pinner(EXPECTED, 'jurisdictionConversion');
    const vectors = {
      'no argument': [],
      undefined: [undefined],
      null: [null],
      eu: ['eu'],
      'empty string': [''],
      0: [0],
      false: [false],
      unknown: ['mars'],
      number: [5],
      symbol: [Symbol('j')],
    };
    for (const [label, args] of Object.entries(vectors)) {
      pin(label, await settle(() => NS.jurisdiction(...args)));
    }
    const child = NS.jurisdiction();
    pin('child is a new object', child !== NS);
    pin(
      'child prototype',
      Object.getPrototypeOf(child) === Object.getPrototypeOf(NS)
    );
    pin('child ID', describeId(child.idFromName('a')));
    pin('child ID equals parent ID', child.idFromName('a').equals(ID));
    pin('child get', await settle(() => child.get(ID)));
    pin.done();
  },
};

// Every option a stub accepts still reaches a working object. workerd refuses
// every getExisting() stub, whether or not its object exists.
export const optionsReachStub = {
  async test() {
    const pin = pinner(EXPECTED, 'optionsReachStub');
    const id = NS.idFromName('options');
    for (const [label, options] of Object.entries({
      'locationHint enam': { locationHint: 'enam' },
      'locationHint offpeak': { locationHint: 'offpeak' },
      'routingMode primary-only': { routingMode: 'primary-only' },
      'version cohort': { version: { cohort: 'beta' } },
      'retry null': { retry: null },
      'retry set': { retry: { maxRetries: 0, timeoutMs: 500 } },
      'all of them': {
        locationHint: 'enam',
        routingMode: 'primary-only',
        version: { cohort: 'beta' },
        retry: { maxRetries: 1 },
      },
    })) {
      pin(
        `get ${label}`,
        await settle(() => Promise.resolve(NS.get(id, options).ping()))
      );
    }
    pin(
      'getExisting refused for an object never created',
      await settle(() =>
        Promise.resolve(NS.getExisting(NS.idFromName('never-created')).ping())
      )
    );
    pin(
      'getExisting refused even for a running object',
      await settle(() => Promise.resolve(NS.getExisting(id).ping()))
    );
    pin.done();
  },
};

function fullOptions(log) {
  return recorder(log, 'options', {
    retry: recorder(log, 'retry', { timeoutMs: 1000, maxRetries: 1 }),
    version: recorder(log, 'version', { cohort: 'beta' }),
    routingMode: 'primary-only',
    locationHint: 'enam',
  });
}

export const conversionOrder = {
  async test() {
    const pin = pinner(EXPECTED, 'conversionOrder');
    for (const method of ['get', 'getByName', 'getExisting']) {
      const log = [];
      const name =
        method === 'getByName'
          ? { toString: () => (log.push('name toString'), 'a') }
          : ID;
      const outcome = await settle(() => NS[method](name, fullOptions(log)));
      pin(`${method} reads`, { outcome, log });
    }
    {
      const log = [];
      const outcome = await settle(
        () =>
          NS.newUniqueId(recorder(log, 'options', { jurisdiction: undefined })),
        unique
      );
      pin('newUniqueId reads', { outcome, log });
    }
    // A getter that throws stops conversion; later fields are not read.
    {
      const log = [];
      const options = {
        get locationHint() {
          log.push('locationHint');
          throw new Error('locationHint getter threw');
        },
        get routingMode() {
          log.push('routingMode');
          return 'primary-only';
        },
      };
      pin('throwing getter', {
        outcome: await settle(() => NS.get(ID, options)),
        log,
      });
    }
    // Every field is converted before routingMode is checked.
    {
      const log = [];
      const options = recorder(log, 'options', {
        routingMode: 'any',
        retry: { maxRetries: '1' },
      });
      pin('conversion before routingMode check', {
        outcome: await settle(() => NS.get(ID, options)),
        log,
      });
    }
    pin.done();
  },
};

const NOT_IMPLEMENTED =
  'Error: Jurisdiction restrictions are not implemented in workerd.';

// The ID of the name "a" in the test namespace.
const ID_A = 'e4aaa1f3726b0a06520504dcc29836e3962fd21f96048c26b2e8ec890f8c029f';

const EXPECTED = {
  conversionOrder: {
    'get reads': {
      outcome: {
        returned: {
          stub: {
            id: { string: ID_A, name: 'a', jurisdiction: '<undefined>' },
            name: 'a',
          },
        },
      },
      log: [
        'options get locationHint',
        'options get routingMode',
        'options get version',
        'version get cohort',
        'options get retry',
        'retry get maxRetries',
        'retry get timeoutMs',
      ],
    },
    'getByName reads': {
      outcome: {
        returned: {
          stub: {
            id: { string: ID_A, name: 'a', jurisdiction: '<undefined>' },
            name: 'a',
          },
        },
      },
      log: [
        'name toString',
        'options get locationHint',
        'options get routingMode',
        'options get version',
        'version get cohort',
        'options get retry',
        'retry get maxRetries',
        'retry get timeoutMs',
      ],
    },
    'getExisting reads': {
      outcome: {
        returned: {
          stub: {
            id: { string: ID_A, name: 'a', jurisdiction: '<undefined>' },
            name: 'a',
          },
        },
      },
      log: [
        'options get locationHint',
        'options get routingMode',
        'options get version',
        'version get cohort',
        'options get retry',
        'retry get maxRetries',
        'retry get timeoutMs',
      ],
    },
    'newUniqueId reads': {
      outcome: {
        returned: {
          string: '<unique>',
          name: '<undefined>',
          jurisdiction: '<undefined>',
        },
      },
      log: ['options get jurisdiction'],
    },
    'throwing getter': {
      outcome: { threw: 'Error: locationHint getter threw' },
      log: ['locationHint'],
    },
    'conversion before routingMode check': {
      outcome: {
        threw:
          "TypeError: Incorrect type for the 'maxRetries' field on 'RetryOptions': the provided value is not of type 'number'.",
      },
      log: [
        'options get locationHint',
        'options get routingMode',
        'options get version',
        'options get retry',
      ],
    },
  },
  getByNameConversion: {
    'first no argument': {
      threw:
        "TypeError: Failed to execute 'getByName' on 'DurableObjectNamespace': parameter 1 is not of type 'string'.",
    },
    'first undefined': {
      returned: {
        stub: {
          id: {
            string:
              'd398a16972896e5c09972747b48fd45522d4870ad2def1fffd1ba9a4e92e5c73',
            name: 'undefined',
            jurisdiction: '<undefined>',
          },
          name: 'undefined',
        },
      },
    },
    'first null': {
      returned: {
        stub: {
          id: {
            string:
              '0804bd13211b1b66d7e5025f964aa2f850043dd685534bcb7a6aaffefc14378d',
            name: 'null',
            jurisdiction: '<undefined>',
          },
          name: 'null',
        },
      },
    },
    'first number': {
      returned: {
        stub: {
          id: {
            string:
              'a9b86b8337d88aac46f6d1d5f3ee6792ddd9efebea0aada2849d3f1863de05d9',
            name: '123',
            jurisdiction: '<undefined>',
          },
          name: '123',
        },
      },
    },
    'first empty string': {
      returned: {
        stub: {
          id: {
            string:
              'e2b7ecbe344ce7c09c47a4306a8a720b3bc528a88dfd185d67bc77a83adf8201',
            name: '',
            jurisdiction: '<undefined>',
          },
          name: '',
        },
      },
    },
    'first symbol': {
      threw: 'TypeError: Cannot convert a Symbol value to a string',
    },
    'first object': {
      returned: {
        stub: {
          id: {
            string:
              '24a0d6f9b078375071db4b1ff91134707c35bb131333a9d37ceaba835f24a144',
            name: 'from toString',
            jurisdiction: '<undefined>',
          },
          name: 'from toString',
        },
      },
    },
    'first lone surrogate': {
      returned: {
        stub: {
          id: {
            string:
              'b9aba7c832648249433dad38cff3a3c2640bb022de09fa0291040ec5ab19b27c',
            name: '���',
            jurisdiction: '<undefined>',
          },
          name: '���',
        },
      },
    },
    'first NUL': {
      returned: {
        stub: {
          id: {
            string:
              '12c4827bbe5fcf8d1a1fe2c91811e8256fba94f1efcc845444d8566b2a454673',
            name: 'a\u0000b',
            jurisdiction: '<undefined>',
          },
          name: 'a\u0000b',
        },
      },
    },
    'first non-ASCII': {
      returned: {
        stub: {
          id: {
            string:
              '0fe77e0a1f6a429e1f73c2ce67e50d2c594a37b3260207969a1b69055c849d9b',
            name: 'é水😀',
            jurisdiction: '<undefined>',
          },
          name: 'é水😀',
        },
      },
    },
    'first throwing toString': { threw: 'Error: toString threw' },
    'no options': {
      returned: {
        stub: {
          id: { string: ID_A, name: 'a', jurisdiction: '<undefined>' },
          name: 'a',
        },
      },
    },
    undefined: {
      returned: {
        stub: {
          id: { string: ID_A, name: 'a', jurisdiction: '<undefined>' },
          name: 'a',
        },
      },
    },
    null: {
      returned: {
        stub: {
          id: { string: ID_A, name: 'a', jurisdiction: '<undefined>' },
          name: 'a',
        },
      },
    },
    'empty object': {
      returned: {
        stub: {
          id: { string: ID_A, name: 'a', jurisdiction: '<undefined>' },
          name: 'a',
        },
      },
    },
    number: {
      threw:
        "TypeError: Failed to execute 'getByName' on 'DurableObjectNamespace': parameter 2 is not of type 'GetDurableObjectOptions'.",
    },
    string: {
      threw:
        "TypeError: Failed to execute 'getByName' on 'DurableObjectNamespace': parameter 2 is not of type 'GetDurableObjectOptions'.",
    },
    function: {
      returned: {
        stub: {
          id: { string: ID_A, name: 'a', jurisdiction: '<undefined>' },
          name: 'a',
        },
      },
    },
    'locationHint enam': {
      returned: {
        stub: {
          id: { string: ID_A, name: 'a', jurisdiction: '<undefined>' },
          name: 'a',
        },
      },
    },
    'locationHint unknown': {
      returned: {
        stub: {
          id: { string: ID_A, name: 'a', jurisdiction: '<undefined>' },
          name: 'a',
        },
      },
    },
    'locationHint offpeak': {
      returned: {
        stub: {
          id: { string: ID_A, name: 'a', jurisdiction: '<undefined>' },
          name: 'a',
        },
      },
    },
    'locationHint null': {
      returned: {
        stub: {
          id: { string: ID_A, name: 'a', jurisdiction: '<undefined>' },
          name: 'a',
        },
      },
    },
    'locationHint number': {
      returned: {
        stub: {
          id: { string: ID_A, name: 'a', jurisdiction: '<undefined>' },
          name: 'a',
        },
      },
    },
    'locationHint symbol': {
      threw: 'TypeError: Cannot convert a Symbol value to a string',
    },
    'routingMode primary-only': {
      returned: {
        stub: {
          id: { string: ID_A, name: 'a', jurisdiction: '<undefined>' },
          name: 'a',
        },
      },
    },
    'routingMode unknown': { threw: 'RangeError: unknown routingMode: any' },
    'routingMode null': { threw: 'RangeError: unknown routingMode: null' },
    'routingMode number': { threw: 'RangeError: unknown routingMode: 1' },
    'version cohort': {
      returned: {
        stub: {
          id: { string: ID_A, name: 'a', jurisdiction: '<undefined>' },
          name: 'a',
        },
      },
    },
    'version cohort number': {
      returned: {
        stub: {
          id: { string: ID_A, name: 'a', jurisdiction: '<undefined>' },
          name: 'a',
        },
      },
    },
    'version number': {
      threw:
        "TypeError: Incorrect type for the 'version' field on 'GetDurableObjectOptions': the provided value is not of type 'VersionOptions'.",
    },
    'version null': {
      returned: {
        stub: {
          id: { string: ID_A, name: 'a', jurisdiction: '<undefined>' },
          name: 'a',
        },
      },
    },
    'retry undefined': {
      returned: {
        stub: {
          id: { string: ID_A, name: 'a', jurisdiction: '<undefined>' },
          name: 'a',
        },
      },
    },
    'retry null': {
      returned: {
        stub: {
          id: { string: ID_A, name: 'a', jurisdiction: '<undefined>' },
          name: 'a',
        },
      },
    },
    'retry empty': {
      returned: {
        stub: {
          id: { string: ID_A, name: 'a', jurisdiction: '<undefined>' },
          name: 'a',
        },
      },
    },
    'retry number': {
      threw:
        "TypeError: Incorrect type for the 'retry' field on 'GetDurableObjectOptions': the provided value is not of type 'RetryOptions'.",
    },
    'retry limits low': {
      returned: {
        stub: {
          id: { string: ID_A, name: 'a', jurisdiction: '<undefined>' },
          name: 'a',
        },
      },
    },
    'retry limits high': {
      returned: {
        stub: {
          id: { string: ID_A, name: 'a', jurisdiction: '<undefined>' },
          name: 'a',
        },
      },
    },
    'maxRetries null': {
      threw:
        "TypeError: Incorrect type for the 'maxRetries' field on 'RetryOptions': the provided value is not of type 'number'.",
    },
    'maxRetries string': {
      threw:
        "TypeError: Incorrect type for the 'maxRetries' field on 'RetryOptions': the provided value is not of type 'number'.",
    },
    'maxRetries boolean': {
      threw:
        "TypeError: Incorrect type for the 'maxRetries' field on 'RetryOptions': the provided value is not of type 'number'.",
    },
    'maxRetries boxed': {
      threw:
        "TypeError: Incorrect type for the 'maxRetries' field on 'RetryOptions': the provided value is not of type 'number'.",
    },
    'maxRetries -1': {
      threw: 'RangeError: retry.maxRetries must be an integer between 0 and 10',
    },
    'maxRetries 0.5': {
      threw: 'RangeError: retry.maxRetries must be an integer between 0 and 10',
    },
    'maxRetries 11': {
      threw: 'RangeError: retry.maxRetries must be an integer between 0 and 10',
    },
    'maxRetries NaN': {
      threw: 'RangeError: retry.maxRetries must be an integer between 0 and 10',
    },
    'maxRetries Infinity': {
      threw: 'RangeError: retry.maxRetries must be an integer between 0 and 10',
    },
    'timeoutMs string': {
      threw:
        "TypeError: Incorrect type for the 'timeoutMs' field on 'RetryOptions': the provided value is not of type 'number'.",
    },
    'timeoutMs 499': {
      threw:
        'RangeError: retry.timeoutMs must be an integer between 500 and 60000',
    },
    'timeoutMs 500.5': {
      threw:
        'RangeError: retry.timeoutMs must be an integer between 500 and 60000',
    },
    'timeoutMs 60001': {
      threw:
        'RangeError: retry.timeoutMs must be an integer between 500 and 60000',
    },
    'timeoutMs NaN': {
      threw:
        'RangeError: retry.timeoutMs must be an integer between 500 and 60000',
    },
    'bad retry and routingMode': {
      threw: 'RangeError: retry.maxRetries must be an integer between 0 and 10',
    },
    'bad locationHint and retry type': {
      threw: 'TypeError: Cannot convert a Symbol value to a string',
    },
    'bad retry type and range': {
      threw:
        "TypeError: Incorrect type for the 'timeoutMs' field on 'RetryOptions': the provided value is not of type 'number'.",
    },
    'bad first argument and bad options': {
      outcome: {
        threw: 'TypeError: Cannot convert a Symbol value to a string',
      },
      log: [],
    },
  },
  getConversion: {
    'first no argument': {
      threw:
        "TypeError: Failed to execute 'get' on 'DurableObjectNamespace': parameter 1 is not of type 'DurableObjectId'.",
    },
    'first undefined': {
      threw:
        "TypeError: Failed to execute 'get' on 'DurableObjectNamespace': parameter 1 is not of type 'DurableObjectId'.",
    },
    'first null': {
      threw:
        "TypeError: Failed to execute 'get' on 'DurableObjectNamespace': parameter 1 is not of type 'DurableObjectId'.",
    },
    'first string': {
      threw:
        "TypeError: Failed to execute 'get' on 'DurableObjectNamespace': parameter 1 is not of type 'DurableObjectId'.",
    },
    'first plain object': {
      threw:
        "TypeError: Failed to execute 'get' on 'DurableObjectNamespace': parameter 1 is not of type 'DurableObjectId'.",
    },
    'first object with the ID prototype': {
      threw:
        "TypeError: Failed to execute 'get' on 'DurableObjectNamespace': parameter 1 is not of type 'DurableObjectId'.",
    },
    'first stub': {
      threw:
        "TypeError: Failed to execute 'get' on 'DurableObjectNamespace': parameter 1 is not of type 'DurableObjectId'.",
    },
    "first another namespace's ID": {
      returned: {
        stub: {
          id: {
            string:
              '8ac16e982ea35b70a988f18d886b61e64327c2968ce37d5a7e887481af47eda1',
            name: 'a',
            jurisdiction: '<undefined>',
          },
          name: 'a',
        },
      },
    },
    'no options': {
      returned: {
        stub: {
          id: { string: ID_A, name: 'a', jurisdiction: '<undefined>' },
          name: 'a',
        },
      },
    },
    undefined: {
      returned: {
        stub: {
          id: { string: ID_A, name: 'a', jurisdiction: '<undefined>' },
          name: 'a',
        },
      },
    },
    null: {
      returned: {
        stub: {
          id: { string: ID_A, name: 'a', jurisdiction: '<undefined>' },
          name: 'a',
        },
      },
    },
    'empty object': {
      returned: {
        stub: {
          id: { string: ID_A, name: 'a', jurisdiction: '<undefined>' },
          name: 'a',
        },
      },
    },
    number: {
      threw:
        "TypeError: Failed to execute 'get' on 'DurableObjectNamespace': parameter 2 is not of type 'GetDurableObjectOptions'.",
    },
    string: {
      threw:
        "TypeError: Failed to execute 'get' on 'DurableObjectNamespace': parameter 2 is not of type 'GetDurableObjectOptions'.",
    },
    function: {
      returned: {
        stub: {
          id: { string: ID_A, name: 'a', jurisdiction: '<undefined>' },
          name: 'a',
        },
      },
    },
    'locationHint enam': {
      returned: {
        stub: {
          id: { string: ID_A, name: 'a', jurisdiction: '<undefined>' },
          name: 'a',
        },
      },
    },
    'locationHint unknown': {
      returned: {
        stub: {
          id: { string: ID_A, name: 'a', jurisdiction: '<undefined>' },
          name: 'a',
        },
      },
    },
    'locationHint offpeak': {
      returned: {
        stub: {
          id: { string: ID_A, name: 'a', jurisdiction: '<undefined>' },
          name: 'a',
        },
      },
    },
    'locationHint null': {
      returned: {
        stub: {
          id: { string: ID_A, name: 'a', jurisdiction: '<undefined>' },
          name: 'a',
        },
      },
    },
    'locationHint number': {
      returned: {
        stub: {
          id: { string: ID_A, name: 'a', jurisdiction: '<undefined>' },
          name: 'a',
        },
      },
    },
    'locationHint symbol': {
      threw: 'TypeError: Cannot convert a Symbol value to a string',
    },
    'routingMode primary-only': {
      returned: {
        stub: {
          id: { string: ID_A, name: 'a', jurisdiction: '<undefined>' },
          name: 'a',
        },
      },
    },
    'routingMode unknown': { threw: 'RangeError: unknown routingMode: any' },
    'routingMode null': { threw: 'RangeError: unknown routingMode: null' },
    'routingMode number': { threw: 'RangeError: unknown routingMode: 1' },
    'version cohort': {
      returned: {
        stub: {
          id: { string: ID_A, name: 'a', jurisdiction: '<undefined>' },
          name: 'a',
        },
      },
    },
    'version cohort number': {
      returned: {
        stub: {
          id: { string: ID_A, name: 'a', jurisdiction: '<undefined>' },
          name: 'a',
        },
      },
    },
    'version number': {
      threw:
        "TypeError: Incorrect type for the 'version' field on 'GetDurableObjectOptions': the provided value is not of type 'VersionOptions'.",
    },
    'version null': {
      returned: {
        stub: {
          id: { string: ID_A, name: 'a', jurisdiction: '<undefined>' },
          name: 'a',
        },
      },
    },
    'retry undefined': {
      returned: {
        stub: {
          id: { string: ID_A, name: 'a', jurisdiction: '<undefined>' },
          name: 'a',
        },
      },
    },
    'retry null': {
      returned: {
        stub: {
          id: { string: ID_A, name: 'a', jurisdiction: '<undefined>' },
          name: 'a',
        },
      },
    },
    'retry empty': {
      returned: {
        stub: {
          id: { string: ID_A, name: 'a', jurisdiction: '<undefined>' },
          name: 'a',
        },
      },
    },
    'retry number': {
      threw:
        "TypeError: Incorrect type for the 'retry' field on 'GetDurableObjectOptions': the provided value is not of type 'RetryOptions'.",
    },
    'retry limits low': {
      returned: {
        stub: {
          id: { string: ID_A, name: 'a', jurisdiction: '<undefined>' },
          name: 'a',
        },
      },
    },
    'retry limits high': {
      returned: {
        stub: {
          id: { string: ID_A, name: 'a', jurisdiction: '<undefined>' },
          name: 'a',
        },
      },
    },
    'maxRetries null': {
      threw:
        "TypeError: Incorrect type for the 'maxRetries' field on 'RetryOptions': the provided value is not of type 'number'.",
    },
    'maxRetries string': {
      threw:
        "TypeError: Incorrect type for the 'maxRetries' field on 'RetryOptions': the provided value is not of type 'number'.",
    },
    'maxRetries boolean': {
      threw:
        "TypeError: Incorrect type for the 'maxRetries' field on 'RetryOptions': the provided value is not of type 'number'.",
    },
    'maxRetries boxed': {
      threw:
        "TypeError: Incorrect type for the 'maxRetries' field on 'RetryOptions': the provided value is not of type 'number'.",
    },
    'maxRetries -1': {
      threw: 'RangeError: retry.maxRetries must be an integer between 0 and 10',
    },
    'maxRetries 0.5': {
      threw: 'RangeError: retry.maxRetries must be an integer between 0 and 10',
    },
    'maxRetries 11': {
      threw: 'RangeError: retry.maxRetries must be an integer between 0 and 10',
    },
    'maxRetries NaN': {
      threw: 'RangeError: retry.maxRetries must be an integer between 0 and 10',
    },
    'maxRetries Infinity': {
      threw: 'RangeError: retry.maxRetries must be an integer between 0 and 10',
    },
    'timeoutMs string': {
      threw:
        "TypeError: Incorrect type for the 'timeoutMs' field on 'RetryOptions': the provided value is not of type 'number'.",
    },
    'timeoutMs 499': {
      threw:
        'RangeError: retry.timeoutMs must be an integer between 500 and 60000',
    },
    'timeoutMs 500.5': {
      threw:
        'RangeError: retry.timeoutMs must be an integer between 500 and 60000',
    },
    'timeoutMs 60001': {
      threw:
        'RangeError: retry.timeoutMs must be an integer between 500 and 60000',
    },
    'timeoutMs NaN': {
      threw:
        'RangeError: retry.timeoutMs must be an integer between 500 and 60000',
    },
    'bad retry and routingMode': {
      threw: 'RangeError: retry.maxRetries must be an integer between 0 and 10',
    },
    'bad locationHint and retry type': {
      threw: 'TypeError: Cannot convert a Symbol value to a string',
    },
    'bad retry type and range': {
      threw:
        "TypeError: Incorrect type for the 'timeoutMs' field on 'RetryOptions': the provided value is not of type 'number'.",
    },
    'bad first argument and bad options': {
      outcome: {
        threw:
          "TypeError: Failed to execute 'get' on 'DurableObjectNamespace': parameter 1 is not of type 'DurableObjectId'.",
      },
      log: [],
    },
  },
  getExistingConversion: {
    'first no argument': {
      threw:
        "TypeError: Failed to execute 'getExisting' on 'DurableObjectNamespace': parameter 1 is not of type 'DurableObjectId'.",
    },
    'first undefined': {
      threw:
        "TypeError: Failed to execute 'getExisting' on 'DurableObjectNamespace': parameter 1 is not of type 'DurableObjectId'.",
    },
    'first null': {
      threw:
        "TypeError: Failed to execute 'getExisting' on 'DurableObjectNamespace': parameter 1 is not of type 'DurableObjectId'.",
    },
    'first string': {
      threw:
        "TypeError: Failed to execute 'getExisting' on 'DurableObjectNamespace': parameter 1 is not of type 'DurableObjectId'.",
    },
    'first plain object': {
      threw:
        "TypeError: Failed to execute 'getExisting' on 'DurableObjectNamespace': parameter 1 is not of type 'DurableObjectId'.",
    },
    'first object with the ID prototype': {
      threw:
        "TypeError: Failed to execute 'getExisting' on 'DurableObjectNamespace': parameter 1 is not of type 'DurableObjectId'.",
    },
    'first stub': {
      threw:
        "TypeError: Failed to execute 'getExisting' on 'DurableObjectNamespace': parameter 1 is not of type 'DurableObjectId'.",
    },
    "first another namespace's ID": {
      returned: {
        stub: {
          id: {
            string:
              '8ac16e982ea35b70a988f18d886b61e64327c2968ce37d5a7e887481af47eda1',
            name: 'a',
            jurisdiction: '<undefined>',
          },
          name: 'a',
        },
      },
    },
    'no options': {
      returned: {
        stub: {
          id: { string: ID_A, name: 'a', jurisdiction: '<undefined>' },
          name: 'a',
        },
      },
    },
    undefined: {
      returned: {
        stub: {
          id: { string: ID_A, name: 'a', jurisdiction: '<undefined>' },
          name: 'a',
        },
      },
    },
    null: {
      returned: {
        stub: {
          id: { string: ID_A, name: 'a', jurisdiction: '<undefined>' },
          name: 'a',
        },
      },
    },
    'empty object': {
      returned: {
        stub: {
          id: { string: ID_A, name: 'a', jurisdiction: '<undefined>' },
          name: 'a',
        },
      },
    },
    number: {
      threw:
        "TypeError: Failed to execute 'getExisting' on 'DurableObjectNamespace': parameter 2 is not of type 'GetDurableObjectOptions'.",
    },
    string: {
      threw:
        "TypeError: Failed to execute 'getExisting' on 'DurableObjectNamespace': parameter 2 is not of type 'GetDurableObjectOptions'.",
    },
    function: {
      returned: {
        stub: {
          id: { string: ID_A, name: 'a', jurisdiction: '<undefined>' },
          name: 'a',
        },
      },
    },
    'locationHint enam': {
      returned: {
        stub: {
          id: { string: ID_A, name: 'a', jurisdiction: '<undefined>' },
          name: 'a',
        },
      },
    },
    'locationHint unknown': {
      returned: {
        stub: {
          id: { string: ID_A, name: 'a', jurisdiction: '<undefined>' },
          name: 'a',
        },
      },
    },
    'locationHint offpeak': {
      returned: {
        stub: {
          id: { string: ID_A, name: 'a', jurisdiction: '<undefined>' },
          name: 'a',
        },
      },
    },
    'locationHint null': {
      returned: {
        stub: {
          id: { string: ID_A, name: 'a', jurisdiction: '<undefined>' },
          name: 'a',
        },
      },
    },
    'locationHint number': {
      returned: {
        stub: {
          id: { string: ID_A, name: 'a', jurisdiction: '<undefined>' },
          name: 'a',
        },
      },
    },
    'locationHint symbol': {
      threw: 'TypeError: Cannot convert a Symbol value to a string',
    },
    'routingMode primary-only': {
      returned: {
        stub: {
          id: { string: ID_A, name: 'a', jurisdiction: '<undefined>' },
          name: 'a',
        },
      },
    },
    'routingMode unknown': { threw: 'RangeError: unknown routingMode: any' },
    'routingMode null': { threw: 'RangeError: unknown routingMode: null' },
    'routingMode number': { threw: 'RangeError: unknown routingMode: 1' },
    'version cohort': {
      returned: {
        stub: {
          id: { string: ID_A, name: 'a', jurisdiction: '<undefined>' },
          name: 'a',
        },
      },
    },
    'version cohort number': {
      returned: {
        stub: {
          id: { string: ID_A, name: 'a', jurisdiction: '<undefined>' },
          name: 'a',
        },
      },
    },
    'version number': {
      threw:
        "TypeError: Incorrect type for the 'version' field on 'GetDurableObjectOptions': the provided value is not of type 'VersionOptions'.",
    },
    'version null': {
      returned: {
        stub: {
          id: { string: ID_A, name: 'a', jurisdiction: '<undefined>' },
          name: 'a',
        },
      },
    },
    'retry undefined': {
      returned: {
        stub: {
          id: { string: ID_A, name: 'a', jurisdiction: '<undefined>' },
          name: 'a',
        },
      },
    },
    'retry null': {
      returned: {
        stub: {
          id: { string: ID_A, name: 'a', jurisdiction: '<undefined>' },
          name: 'a',
        },
      },
    },
    'retry empty': {
      returned: {
        stub: {
          id: { string: ID_A, name: 'a', jurisdiction: '<undefined>' },
          name: 'a',
        },
      },
    },
    'retry number': {
      threw:
        "TypeError: Incorrect type for the 'retry' field on 'GetDurableObjectOptions': the provided value is not of type 'RetryOptions'.",
    },
    'retry limits low': {
      returned: {
        stub: {
          id: { string: ID_A, name: 'a', jurisdiction: '<undefined>' },
          name: 'a',
        },
      },
    },
    'retry limits high': {
      returned: {
        stub: {
          id: { string: ID_A, name: 'a', jurisdiction: '<undefined>' },
          name: 'a',
        },
      },
    },
    'maxRetries null': {
      threw:
        "TypeError: Incorrect type for the 'maxRetries' field on 'RetryOptions': the provided value is not of type 'number'.",
    },
    'maxRetries string': {
      threw:
        "TypeError: Incorrect type for the 'maxRetries' field on 'RetryOptions': the provided value is not of type 'number'.",
    },
    'maxRetries boolean': {
      threw:
        "TypeError: Incorrect type for the 'maxRetries' field on 'RetryOptions': the provided value is not of type 'number'.",
    },
    'maxRetries boxed': {
      threw:
        "TypeError: Incorrect type for the 'maxRetries' field on 'RetryOptions': the provided value is not of type 'number'.",
    },
    'maxRetries -1': {
      threw: 'RangeError: retry.maxRetries must be an integer between 0 and 10',
    },
    'maxRetries 0.5': {
      threw: 'RangeError: retry.maxRetries must be an integer between 0 and 10',
    },
    'maxRetries 11': {
      threw: 'RangeError: retry.maxRetries must be an integer between 0 and 10',
    },
    'maxRetries NaN': {
      threw: 'RangeError: retry.maxRetries must be an integer between 0 and 10',
    },
    'maxRetries Infinity': {
      threw: 'RangeError: retry.maxRetries must be an integer between 0 and 10',
    },
    'timeoutMs string': {
      threw:
        "TypeError: Incorrect type for the 'timeoutMs' field on 'RetryOptions': the provided value is not of type 'number'.",
    },
    'timeoutMs 499': {
      threw:
        'RangeError: retry.timeoutMs must be an integer between 500 and 60000',
    },
    'timeoutMs 500.5': {
      threw:
        'RangeError: retry.timeoutMs must be an integer between 500 and 60000',
    },
    'timeoutMs 60001': {
      threw:
        'RangeError: retry.timeoutMs must be an integer between 500 and 60000',
    },
    'timeoutMs NaN': {
      threw:
        'RangeError: retry.timeoutMs must be an integer between 500 and 60000',
    },
    'bad retry and routingMode': {
      threw: 'RangeError: retry.maxRetries must be an integer between 0 and 10',
    },
    'bad locationHint and retry type': {
      threw: 'TypeError: Cannot convert a Symbol value to a string',
    },
    'bad retry type and range': {
      threw:
        "TypeError: Incorrect type for the 'timeoutMs' field on 'RetryOptions': the provided value is not of type 'number'.",
    },
    'bad first argument and bad options': {
      outcome: {
        threw:
          "TypeError: Failed to execute 'getExisting' on 'DurableObjectNamespace': parameter 1 is not of type 'DurableObjectId'.",
      },
      log: [],
    },
  },
  idFromNameConversion: {
    'no argument': {
      threw:
        "TypeError: Failed to execute 'idFromName' on 'DurableObjectNamespace': parameter 1 is not of type 'string'.",
    },
    undefined: {
      returned: {
        DurableObjectId: {
          string:
            'd398a16972896e5c09972747b48fd45522d4870ad2def1fffd1ba9a4e92e5c73',
          name: 'undefined',
          jurisdiction: '<undefined>',
        },
      },
    },
    null: {
      returned: {
        DurableObjectId: {
          string:
            '0804bd13211b1b66d7e5025f964aa2f850043dd685534bcb7a6aaffefc14378d',
          name: 'null',
          jurisdiction: '<undefined>',
        },
      },
    },
    number: {
      returned: {
        DurableObjectId: {
          string:
            'a9b86b8337d88aac46f6d1d5f3ee6792ddd9efebea0aada2849d3f1863de05d9',
          name: '123',
          jurisdiction: '<undefined>',
        },
      },
    },
    'empty string': {
      returned: {
        DurableObjectId: {
          string:
            'e2b7ecbe344ce7c09c47a4306a8a720b3bc528a88dfd185d67bc77a83adf8201',
          name: '',
          jurisdiction: '<undefined>',
        },
      },
    },
    symbol: { threw: 'TypeError: Cannot convert a Symbol value to a string' },
    object: {
      returned: {
        DurableObjectId: {
          string:
            '24a0d6f9b078375071db4b1ff91134707c35bb131333a9d37ceaba835f24a144',
          name: 'from toString',
          jurisdiction: '<undefined>',
        },
      },
    },
    'lone surrogate': {
      returned: {
        DurableObjectId: {
          string:
            'b9aba7c832648249433dad38cff3a3c2640bb022de09fa0291040ec5ab19b27c',
          name: '���',
          jurisdiction: '<undefined>',
        },
      },
    },
    NUL: {
      returned: {
        DurableObjectId: {
          string:
            '12c4827bbe5fcf8d1a1fe2c91811e8256fba94f1efcc845444d8566b2a454673',
          name: 'a\u0000b',
          jurisdiction: '<undefined>',
        },
      },
    },
    'non-ASCII': {
      returned: {
        DurableObjectId: {
          string:
            '0fe77e0a1f6a429e1f73c2ce67e50d2c594a37b3260207969a1b69055c849d9b',
          name: 'é水😀',
          jurisdiction: '<undefined>',
        },
      },
    },
    'throwing toString': { threw: 'Error: toString threw' },
    'long name': {
      returned: {
        DurableObjectId: {
          string:
            'a8e2df2120a36b7e71dc4894a7b5fe50717384cdd4c85c05a8bd583b17e7d2f2',
          name: 'xxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxx',
          jurisdiction: '<undefined>',
        },
      },
    },
  },
  idFromStringConversion: {
    'no argument': {
      threw:
        "TypeError: Failed to execute 'idFromString' on 'DurableObjectNamespace': parameter 1 is not of type 'string'.",
    },
    undefined: {
      threw: 'TypeError: Invalid Durable Object ID: must be 64 hex digits',
    },
    null: {
      threw: 'TypeError: Invalid Durable Object ID: must be 64 hex digits',
    },
    number: {
      threw: 'TypeError: Invalid Durable Object ID: must be 64 hex digits',
    },
    'empty string': {
      threw: 'TypeError: Invalid Durable Object ID: must be 64 hex digits',
    },
    symbol: { threw: 'TypeError: Cannot convert a Symbol value to a string' },
    object: {
      threw: 'TypeError: Invalid Durable Object ID: must be 64 hex digits',
    },
    'lone surrogate': {
      threw: 'TypeError: Invalid Durable Object ID: must be 64 hex digits',
    },
    NUL: {
      threw: 'TypeError: Invalid Durable Object ID: must be 64 hex digits',
    },
    'non-ASCII': {
      threw: 'TypeError: Invalid Durable Object ID: must be 64 hex digits',
    },
    'throwing toString': { threw: 'Error: toString threw' },
    valid: {
      returned: {
        DurableObjectId: {
          string: ID_A,
          name: '<undefined>',
          jurisdiction: '<undefined>',
        },
      },
    },
    uppercase: {
      returned: {
        DurableObjectId: {
          string: ID_A,
          name: '<undefined>',
          jurisdiction: '<undefined>',
        },
      },
    },
    'one digit short': {
      threw: 'TypeError: Invalid Durable Object ID: must be 64 hex digits',
    },
    'one digit long': {
      threw: 'TypeError: Invalid Durable Object ID: must be 64 hex digits',
    },
    'bad MAC': {
      threw: 'TypeError: Durable Object ID is not valid for this namespace.',
    },
    "another namespace's ID": {
      threw: 'TypeError: Durable Object ID is not valid for this namespace.',
    },
  },
  jurisdictionConversion: {
    0: { threw: NOT_IMPLEMENTED },
    'no argument': {
      returned: { object: 'DurableObjectNamespace', typeof: 'object' },
    },
    undefined: {
      returned: { object: 'DurableObjectNamespace', typeof: 'object' },
    },
    null: { returned: { object: 'DurableObjectNamespace', typeof: 'object' } },
    eu: { threw: NOT_IMPLEMENTED },
    'empty string': { threw: NOT_IMPLEMENTED },
    false: { threw: NOT_IMPLEMENTED },
    unknown: { threw: NOT_IMPLEMENTED },
    number: { threw: NOT_IMPLEMENTED },
    symbol: { threw: 'TypeError: Cannot convert a Symbol value to a string' },
    'child is a new object': true,
    'child prototype': true,
    'child ID': { string: ID_A, name: 'a', jurisdiction: '<undefined>' },
    'child ID equals parent ID': true,
    'child get': {
      returned: {
        stub: {
          id: { string: ID_A, name: 'a', jurisdiction: '<undefined>' },
          name: 'a',
        },
      },
    },
  },
  newUniqueIdConversion: {
    'no argument': {
      returned: {
        string: '<unique>',
        name: '<undefined>',
        jurisdiction: '<undefined>',
      },
    },
    undefined: {
      returned: {
        string: '<unique>',
        name: '<undefined>',
        jurisdiction: '<undefined>',
      },
    },
    null: {
      returned: {
        string: '<unique>',
        name: '<undefined>',
        jurisdiction: '<undefined>',
      },
    },
    'empty object': {
      returned: {
        string: '<unique>',
        name: '<undefined>',
        jurisdiction: '<undefined>',
      },
    },
    number: {
      threw:
        "TypeError: Failed to execute 'newUniqueId' on 'DurableObjectNamespace': parameter 1 is not of type 'NewUniqueIdOptions'.",
    },
    string: {
      threw:
        "TypeError: Failed to execute 'newUniqueId' on 'DurableObjectNamespace': parameter 1 is not of type 'NewUniqueIdOptions'.",
    },
    'jurisdiction empty string': { threw: NOT_IMPLEMENTED },
    'jurisdiction 0': { threw: NOT_IMPLEMENTED },
    'jurisdiction false': { threw: NOT_IMPLEMENTED },
    'jurisdiction undefined': {
      returned: {
        string: '<unique>',
        name: '<undefined>',
        jurisdiction: '<undefined>',
      },
    },
    'jurisdiction null': {
      returned: {
        string: '<unique>',
        name: '<undefined>',
        jurisdiction: '<undefined>',
      },
    },
    'jurisdiction eu': { threw: NOT_IMPLEMENTED },
    'jurisdiction number': { threw: NOT_IMPLEMENTED },
    'jurisdiction symbol': {
      threw: 'TypeError: Cannot convert a Symbol value to a string',
    },
    'two are different': true,
    'round trip': true,
  },
  optionsReachStub: {
    'get locationHint enam': { resolved: 'pong' },
    'get locationHint offpeak': { resolved: 'pong' },
    'get routingMode primary-only': { resolved: 'pong' },
    'get version cohort': { resolved: 'pong' },
    'get retry null': { resolved: 'pong' },
    'get retry set': { resolved: 'pong' },
    'get all of them': { resolved: 'pong' },
    'getExisting refused for an object never created': {
      rejected:
        'Error: workerd only supports GET_OR_CREATE mode for getting actor stubs',
    },
    'getExisting refused even for a running object': {
      rejected:
        'Error: workerd only supports GET_OR_CREATE mode for getting actor stubs',
    },
  },
};
