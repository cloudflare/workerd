// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// A function as the target: calling the stub itself sends an empty path,
// which calls the function. Its own properties are reachable, including
// `name`, `length` and `prototype`, but not Function.prototype's.

import { RpcStub } from 'cloudflare:workers';
import {
  checkTable,
  notImplemented,
  outcomeOf,
  reserved,
  rowsFor,
  value,
} from 'helpers';
import { makeFunction } from 'fixtures';
import { strictEqual } from 'node:assert';

export const functionStub = {
  async test() {
    const target = () => new RpcStub(makeFunction());
    strictEqual(await outcomeOf(() => target()(1, 2)), value('fnWithProps'));
    await checkTable('new RpcStub(function)', target, [
      [['extra'], 'call', value('extra')],
      [['data'], 'get', value('function data')],
      [['name'], 'get', value('fnWithProps')],
      [['length'], 'get', value(2)],
      [['prototype'], 'get', value({})],
      [['missing'], 'call', notImplemented('missing')],
      ...rowsFor(['call', 'apply', 'bind', 'toString'], 'call', notImplemented),
      ...rowsFor(['constructor', 'dup'], 'call', reserved),
      [['fetch'], 'call', notImplemented('fetch')],
    ]);
  },
};
