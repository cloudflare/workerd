// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// An own on<type> data property shadows the prototype's event handler
// attribute. Until the attribute is assigned, dispatch reads that property
// as it reads a plain EventTarget's (see event-target's on-property.js) and
// calls the function it holds with the global as receiver. Once the
// attribute manages the type, dispatch reads no property.

import { deepStrictEqual } from 'node:assert';

function openPair() {
  const [a, b] = Object.values(new WebSocketPair());
  a.accept();
  b.accept();
  return [a, b];
}

function defineOwn(ws, value) {
  Object.defineProperty(ws, 'onmessage', {
    value,
    writable: true,
    configurable: true,
  });
}

export const ownOnPropertyIsCalled = {
  async test() {
    const [a, b] = openPair();
    const log = [];
    const { promise, resolve } = Promise.withResolvers();
    defineOwn(a, function (event) {
      log.push([this === globalThis, event.data]);
    });
    a.addEventListener('message', resolve);
    b.send('x');
    await promise;
    a.close();
    b.close();
    deepStrictEqual(log, [[true, 'x']]);
  },
};

export const managedTypeReadsNoProperty = {
  async test() {
    const [a, b] = openPair();
    const log = [];
    const { promise, resolve } = Promise.withResolvers();
    const { set } = Object.getOwnPropertyDescriptor(
      WebSocket.prototype,
      'onmessage'
    );
    set.call(a, () => log.push('attribute'));
    defineOwn(a, () => log.push('property'));
    a.addEventListener('message', resolve);
    b.send('x');
    await promise;
    a.close();
    b.close();
    deepStrictEqual(log, ['attribute']);
  },
};
