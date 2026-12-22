// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// A Proxy as the target, or on the path. Its traps are user code that the
// lookup runs; these pin which traps run, in which order, and the `this` of
// the method.

import { deepStrictEqual, strictEqual } from 'node:assert';
import { RpcStub } from 'cloudflare:workers';
import { checkTable, notImplemented, value } from 'helpers';
import { Target, record, takeSeen } from 'fixtures';

// A Proxy of `object` whose traps log their name and key.
function logged(object, log) {
  return new Proxy(object, {
    getPrototypeOf(t) {
      log.push('getPrototypeOf');
      return Reflect.getPrototypeOf(t);
    },
    getOwnPropertyDescriptor(t, key) {
      log.push(`getOwnPropertyDescriptor ${String(key)}`);
      return Reflect.getOwnPropertyDescriptor(t, key);
    },
    has(t, key) {
      log.push(`has ${String(key)}`);
      return Reflect.has(t, key);
    },
    get(t, key, receiver) {
      log.push(`get ${String(key)}`);
      return Reflect.get(t, key, receiver);
    },
  });
}

export const proxyOfPlainObject = {
  async test() {
    const log = [];
    const proxy = logged(
      {
        fn() {
          record('fn', this, arguments);
          return 'fn';
        },
      },
      log
    );
    const stub = new RpcStub(proxy);
    log.length = 0;
    takeSeen();
    strictEqual(await stub.fn(), 'fn');
    deepStrictEqual(log, ['getOwnPropertyDescriptor fn', 'get fn']);
    strictEqual(takeSeen()[0].self, proxy);

    log.length = 0;
    await checkTable('Proxy of a plain object', () => stub.dup(), [
      [['toString'], 'call', notImplemented('toString')],
    ]);
    deepStrictEqual(log, ['getOwnPropertyDescriptor toString']);
    stub[Symbol.dispose]();
  },
};

export const proxyOfRpcTarget = {
  async test() {
    const log = [];
    const target = new Target();
    const proxy = logged(target, log);
    const stub = new RpcStub(proxy);
    log.length = 0;
    strictEqual(await stub.method(), 'method');
    deepStrictEqual(log, ['getOwnPropertyDescriptor method', 'get method']);

    log.length = 0;
    await checkTable('Proxy of an RpcTarget', () => stub.dup(), [
      [['ownFn'], 'call', notImplemented('ownFn')],
      [['valueOf'], 'call', notImplemented('valueOf')],
    ]);
    deepStrictEqual(log, [
      'getOwnPropertyDescriptor ownFn',
      'getOwnPropertyDescriptor valueOf',
      'get valueOf',
    ]);
    stub[Symbol.dispose]();
  },
};

// A Proxy on the path is classified by its prototype chain, which the lookup
// walks through the getPrototypeOf trap.
export const proxyOnThePath = {
  async test() {
    const log = [];
    const holder = {
      plain: logged({ fn: () => 'plain.fn' }, log),
      target: logged(new Target(), log),
    };
    const stub = new RpcStub(holder);
    log.length = 0;
    await checkTable('Proxy of a plain object on the path', () => stub.dup(), [
      [['plain', 'fn'], 'call', value('plain.fn')],
    ]);
    deepStrictEqual(log, [
      'getPrototypeOf',
      'getPrototypeOf',
      'getOwnPropertyDescriptor fn',
      'get fn',
    ]);

    log.length = 0;
    await checkTable('Proxy of an RpcTarget on the path', () => stub.dup(), [
      [['target', 'method'], 'call', value('method')],
    ]);
    deepStrictEqual(log, [
      'getPrototypeOf',
      'getPrototypeOf',
      'getOwnPropertyDescriptor method',
      'get method',
    ]);
    stub[Symbol.dispose]();
  },
};

// A Proxy's getPrototypeOf trap decides which rule applies, as the target and
// on the path, whatever object it wraps: a plain object behind a Proxy that
// claims RpcTarget.prototype gets the prototype rule, so its own `fn` is
// refused, and an RpcTarget behind a Proxy that claims Object.prototype gets
// the own rule, so its own `ownFn` is found and its prototype's `method` is
// not.
export const proxyFakingItsPrototype = {
  async test() {
    const claimsRpcTarget = () =>
      new Proxy({ fn: () => 'fn' }, { getPrototypeOf: () => Target.prototype });
    const claimsPlain = () =>
      new Proxy(new Target(), { getPrototypeOf: () => Object.prototype });

    await checkTable(
      'Proxy of a plain object claiming RpcTarget',
      () => new RpcStub(claimsRpcTarget()),
      [[['fn'], 'call', notImplemented('fn')]]
    );
    await checkTable(
      'Proxy of an RpcTarget claiming a plain object',
      () => new RpcStub(claimsPlain()),
      [
        [['ownFn'], 'call', value('own function')],
        [['method'], 'call', notImplemented('method')],
      ]
    );
    await checkTable(
      'such Proxies on the path',
      () =>
        new RpcStub({
          claimsRpcTarget: claimsRpcTarget(),
          claimsPlain: claimsPlain(),
        }),
      [
        [['claimsRpcTarget', 'fn'], 'call', notImplemented('fn')],
        [['claimsPlain', 'ownFn'], 'call', value('own function')],
        [['claimsPlain', 'method'], 'call', notImplemented('method')],
      ]
    );
  },
};
