// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// The binding while user code has polluted the built-in prototypes. An
// option inherited from Object.prototype counts where a dictionary is read
// (an empty object's), and nowhere else; patched Function.prototype methods
// and Reflect are never called.
//
// Each case pollutes, makes its calls synchronously with no harness code
// that could itself be affected, and restores in a finally block before
// anything is pinned, so nothing leaks into other tests in the isolate.

import { NS, describe, describeError, pinner } from 'harness';

function attempt(fn) {
  try {
    return { returned: describe(fn()) };
  } catch (e) {
    return { threw: describeError(e) };
  }
}

// Sets `key` on `target` for the duration of `run`, then puts back what was
// there.
function withProperty(target, key, value, run) {
  const saved = Object.getOwnPropertyDescriptor(target, key);
  Object.defineProperty(target, key, {
    value,
    writable: true,
    configurable: true,
  });
  try {
    return run();
  } finally {
    if (saved === undefined) Reflect.deleteProperty(target, key);
    else Object.defineProperty(target, key, saved);
  }
}

export const pollutedPrototypes = {
  test(ctrl, env, ctx) {
    const pin = pinner(EXPECTED, 'pollutedPrototypes');
    const id = NS.idFromName('a');
    const results = {};

    withProperty(Object.prototype, 'routingMode', 'any', () => {
      results['routingMode: get(id)'] = attempt(() => NS.get(id));
      results['routingMode: get(id, undefined)'] = attempt(() =>
        NS.get(id, undefined)
      );
      results['routingMode: get(id, null)'] = attempt(() => NS.get(id, null));
      results['routingMode: get(id, {})'] = attempt(() => NS.get(id, {}));
      results['routingMode: getByName(a, {})'] = attempt(() =>
        NS.getByName('a', {})
      );
    });
    withProperty(Object.prototype, 'retry', { maxRetries: 11 }, () => {
      results['retry: get(id, {})'] = attempt(() => NS.get(id, {}));
    });
    withProperty(Object.prototype, 'jurisdiction', 'eu', () => {
      results['jurisdiction: newUniqueId()'] = attempt(
        () => NS.newUniqueId().name
      );
      results['jurisdiction: newUniqueId({})'] = attempt(
        () => NS.newUniqueId({}).name
      );
    });
    withProperty(Object.prototype, 'props', 5, () => {
      results['props: loopback(undefined)'] = attempt(
        () => typeof ctx.exports.Counter(undefined)
      );
      results['props: loopback({})'] = attempt(
        () => typeof ctx.exports.Counter({})
      );
    });
    withProperty(Array.prototype, 1, { routingMode: 'any' }, () => {
      results['Array.prototype[1]: get(id)'] = attempt(() => NS.get(id));
    });
    const thrower = () => {
      throw new Error('patched');
    };
    withProperty(Function.prototype, 'call', thrower, () =>
      withProperty(Function.prototype, 'apply', thrower, () =>
        withProperty(Function.prototype, 'bind', thrower, () =>
          withProperty(Reflect, 'apply', thrower, () => {
            results['patched call: idFromName'] = attempt(
              () => NS.idFromName('a').toString() === id.toString()
            );
            results['patched call: get'] = attempt(() => NS.get(id));
            results['patched call: equals'] = attempt(() => id.equals(id));
            results['patched call: loopback'] = attempt(
              () => typeof ctx.exports.Counter({})
            );
          })
        )
      )
    );
    withProperty(String.prototype, 'toString', thrower, () => {
      results['String.prototype.toString patched: idFromName'] = attempt(
        () => NS.idFromName('a').name
      );
    });

    for (const [label, value] of Object.entries(results)) pin(label, value);
    pin.done();
  },
};

const EXPECTED = {
  pollutedPrototypes: {
    'routingMode: get(id)': {
      returned: {
        stub: {
          id: {
            string:
              'e4aaa1f3726b0a06520504dcc29836e3962fd21f96048c26b2e8ec890f8c029f',
            name: 'a',
            jurisdiction: '<undefined>',
          },
          name: 'a',
        },
      },
    },
    'routingMode: get(id, undefined)': {
      returned: {
        stub: {
          id: {
            string:
              'e4aaa1f3726b0a06520504dcc29836e3962fd21f96048c26b2e8ec890f8c029f',
            name: 'a',
            jurisdiction: '<undefined>',
          },
          name: 'a',
        },
      },
    },
    'routingMode: get(id, null)': {
      returned: {
        stub: {
          id: {
            string:
              'e4aaa1f3726b0a06520504dcc29836e3962fd21f96048c26b2e8ec890f8c029f',
            name: 'a',
            jurisdiction: '<undefined>',
          },
          name: 'a',
        },
      },
    },
    'routingMode: get(id, {})': {
      threw: 'RangeError: unknown routingMode: any',
    },
    'routingMode: getByName(a, {})': {
      threw: 'RangeError: unknown routingMode: any',
    },
    'retry: get(id, {})': {
      threw: 'RangeError: retry.maxRetries must be an integer between 0 and 10',
    },
    'jurisdiction: newUniqueId()': { returned: '<undefined>' },
    'jurisdiction: newUniqueId({})': {
      threw: 'Error: Jurisdiction restrictions are not implemented in workerd.',
    },
    'props: loopback(undefined)': { returned: 'object' },
    'props: loopback({})': {
      threw:
        "TypeError: Incorrect type for the 'props' field on 'Options': the provided value is not of type 'Object'.",
    },
    'Array.prototype[1]: get(id)': {
      returned: {
        stub: {
          id: {
            string:
              'e4aaa1f3726b0a06520504dcc29836e3962fd21f96048c26b2e8ec890f8c029f',
            name: 'a',
            jurisdiction: '<undefined>',
          },
          name: 'a',
        },
      },
    },
    'patched call: idFromName': { returned: true },
    'patched call: get': {
      returned: {
        stub: {
          id: {
            string:
              'e4aaa1f3726b0a06520504dcc29836e3962fd21f96048c26b2e8ec890f8c029f',
            name: 'a',
            jurisdiction: '<undefined>',
          },
          name: 'a',
        },
      },
    },
    'patched call: equals': { returned: true },
    'patched call: loopback': { returned: 'object' },
    'String.prototype.toString patched: idFromName': { returned: 'a' },
  },
};
