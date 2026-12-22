// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Lookup on a plain object (one whose prototype is Object.prototype): a
// functional entrypoint (an exported object), an object wrapped in an
// RpcStub, and an object returned by a call and pipelined on. Only own
// properties are reachable, whatever their value.

import { RpcStub } from 'cloudflare:workers';
import {
  checkTable,
  notAFunction,
  notImplemented,
  reserved,
  rowsFor,
  stub,
  value,
} from 'helpers';
import { kEntrypointReserved, kTransientReserved, makePlain } from 'fixtures';

// A functional entrypoint's methods take exactly one argument from the
// caller, so every call passes one.
function plainRows(reservedNames) {
  const allowed = kEntrypointReserved.filter(
    (name) => !reservedNames.includes(name)
  );
  return [
    [['method'], 'call', value('method')],
    [['method'], 'get', stub],
    [['data'], 'get', value('own data')],
    [['data'], 'call', notAFunction('data')],
    [['nullValue'], 'get', value(null)],
    // Unlike on a class instance, an own property holding undefined, or an
    // accessor giving undefined, is found.
    [['undefinedValue'], 'get', value(undefined)],
    [['undefinedValue'], 'call', notAFunction('undefinedValue')],
    [['getter'], 'get', value('getter value')],
    [['getterUndefined'], 'get', value(undefined)],
    [['onlySetter'], 'get', value(undefined)],
    [['nested', 'fn'], 'call', value('nested.fn')],
    [[''], 'call', value('empty name')],
    [['a.b'], 'call', value('dotted name')],
    [['missing'], 'call', notImplemented('missing')],
    [['missing'], 'get', notImplemented('missing')],
    // An own property shadowing Object.prototype's is found; inherited ones
    // are not.
    [['hasOwnProperty'], 'call', value('own hasOwnProperty')],
    ...rowsFor(
      [
        'toString',
        'valueOf',
        'isPrototypeOf',
        'propertyIsEnumerable',
        'toLocaleString',
        '__defineGetter__',
        '__lookupGetter__',
      ],
      'call',
      notImplemented
    ),
    [['nested', 'toString'], 'call', notImplemented('toString')],
    // Reserved names are refused even as own properties.
    ...rowsFor(reservedNames, 'call', reserved),
    ...rowsFor(reservedNames, 'get', reserved),
    ...allowed.map((name) => [[name], 'call', value(name)]),
  ].map(([path, op, expected]) => [path, op, expected, ['arg']]);
}

export const kFunctionalRows = plainRows(kEntrypointReserved);
export const kPlainRows = plainRows(kTransientReserved);

// A functional entrypoint's method must declare at most (arg, env, ctx): a
// `length` of 0 to 3 is accepted (functionalArguments in invocation.js), 4 to
// 255 is refused, and anything else is refused as unreasonable. The length is
// checked before the number of arguments the caller sent.
const kCannotCallHandler =
  'TypeError: Cannot call handler function "fourParams" over RPC because it ' +
  'has the wrong number of arguments. A simple function handler can only be ' +
  'called over RPC if it has exactly the arguments (arg, env, ctx), where ' +
  'only the first argument comes from the client. To support multi-argument ' +
  'RPC functions, use class-based syntax (extending WorkerEntrypoint) instead.';

export const functionalEntrypoint = {
  async test(controller, env) {
    await checkTable('functional entrypoint', () => env.FUNCTIONAL, [
      ...kFunctionalRows,
      [['fourParams'], 'call', kCannotCallHandler, ['arg']],
      [['fourParams'], 'call', kCannotCallHandler, ['a', 'b']],
      [
        ['longLength'],
        'call',
        'TypeError: RPC function has unreasonable length attribute: 1000',
        ['arg'],
      ],
      [
        ['negativeLength'],
        'call',
        'TypeError: RPC function has unreasonable length attribute: -1',
        ['arg'],
      ],
    ]);
  },
};

export const plainObjectStub = {
  async test() {
    await checkTable(
      'new RpcStub(plain)',
      () => new RpcStub(makePlain()),
      kPlainRows
    );
  },
};

export const pipelinedPlainObject = {
  async test(controller, env) {
    await checkTable(
      'pipelined plain result',
      () => env.FACTORY.plain(),
      kPlainRows
    );
  },
};
