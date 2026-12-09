// Copyright (c) 2017-2022 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0
//
// Copyright Joyent, Inc. and other Node contributors.
//
// Permission is hereby granted, free of charge, to any person obtaining a
// copy of this software and associated documentation files (the
// "Software"), to deal in the Software without restriction, including
// without limitation the rights to use, copy, modify, merge, publish,
// distribute, sublicense, and/or sell copies of the Software, and to permit
// persons to whom the Software is furnished to do so, subject to the
// following conditions:
//
// The above copyright notice and this permission notice shall be included
// in all copies or substantial portions of the Software.
//
// THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS
// OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF
// MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN
// NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM,
// DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT ORs
// OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE
// USE OR OTHER DEALINGS IN THE SOFTWARE.

import {
  fail,
  ok,
  strictEqual,
  notStrictEqual,
  deepStrictEqual,
  throws,
} from 'node:assert';
import { mock } from 'node:test';
import { once } from 'node:events';
import * as net from 'node:net';
import * as tls from 'node:tls';
import { connectHandler } from 'cloudflare:node';

// Inbound sockets from env.SELF.connect('host:port') are routed to the
// net.Server listening on that port.
export default connectHandler();

// Sends data over a platform socket to the worker's own net.Server on port,
// half-closes, and returns everything read back until the server closes.
async function inbound(env, port, data) {
  const socket = env.SELF.connect(`localhost:${port}`);
  const writer = socket.writable.getWriter();
  if (data !== undefined) await writer.write(new TextEncoder().encode(data));
  await writer.close();
  const decoder = new TextDecoder();
  let out = '';
  for await (const chunk of socket.readable)
    out += decoder.decode(chunk, { stream: true });
  out += decoder.decode();
  await socket.closed;
  return out;
}

async function drain(socket) {
  for await (const chunk of socket.readable) void chunk;
}

export const checkPortsSetCorrectly = {
  test(ctrl, env, ctx) {
    const keys = [
      'SIDECAR_HOSTNAME',
      'SERVER_PORT',
      'ECHO_SERVER_PORT',
      'TIMEOUT_SERVER_PORT',
      'RECONNECT_SERVER_PORT',
    ];
    for (const key of keys) {
      strictEqual(typeof env[key], 'string');
      ok(env[key].length > 0);
    }
  },
};

// test/parallel/test-net-access-byteswritten.js
export const testNetAccessBytesWritten = {
  test() {
    // Check that the bytesWritten getter doesn't crash if object isn't
    // constructed.
    strictEqual(net.Socket.prototype.bytesWritten, undefined);
    strictEqual(
      Object.getPrototypeOf(tls.TLSSocket).prototype.bytesWritten,
      undefined
    );
    strictEqual(tls.TLSSocket.prototype.bytesWritten, undefined);
  },
};

// Tests are taken from:
// https://github.com/nodejs/node/blob/52d95f53e466016120048fb43b3732ff9089ecd7/test/parallel/test-net-buffersize.js
// extended to check writableLength, bytesWritten and pending at the same
// points. bufferSize is undefined once the socket's handle is gone.
export const testNetBufferSize = {
  async test(ctrl, env) {
    function state(socket) {
      return [
        socket.bufferSize,
        socket.writableLength,
        socket.bytesWritten,
        socket.pending,
      ];
    }

    // An assertion that fails in a listener rejects the test's promise.
    function checkWith(reject) {
      return (fn) => () => {
        try {
          fn();
        } catch (err) {
          reject(err);
        }
      };
    }

    {
      const { promise, resolve, reject } = Promise.withResolvers();
      const check = checkWith(reject);
      const client = net.connect(env.ECHO_SERVER_PORT, env.SIDECAR_HOSTNAME);
      deepStrictEqual(state(client), [0, 0, 0, true]);
      for (let i = 1; i < 4; i++) {
        client.write('a');
        deepStrictEqual(state(client), [i, i, i, true]);
      }
      client.on(
        'connect',
        check(() => {
          // Node flushes the queued writes before 'connect'; here they are
          // still in flight.
          strictEqual(client.bufferSize, client.writableLength);
          strictEqual(client.bytesWritten, 3);
          strictEqual(client.pending, false);
        })
      );
      client.on(
        'finish',
        check(() => {
          deepStrictEqual(state(client), [0, 0, 3, false]);
        })
      );
      client.on(
        'close',
        check(() => {
          deepStrictEqual(state(client), [undefined, 0, 3, true]);
          resolve();
        })
      );
      client.resume();
      client.end();
      await promise;
    }

    {
      const { promise, resolve, reject } = Promise.withResolvers();
      const client = net.connect(env.ECHO_SERVER_PORT, env.SIDECAR_HOSTNAME);
      client.write('abc');
      deepStrictEqual(state(client), [3, 3, 3, true]);
      client.destroy();
      deepStrictEqual(state(client), [undefined, 3, 3, true]);
      client.on(
        'close',
        checkWith(reject)(() => {
          deepStrictEqual(state(client), [undefined, 0, 3, true]);
          resolve();
        })
      );
      await promise;
    }
  },
};

// test/parallel/test-net-better-error-messages-port-hostname.js
async function assertHostNotFound(host, message) {
  const { promise, resolve, reject } = Promise.withResolvers();
  const c = net.connect(0, host);
  c.on('connect', () => {
    reject(new Error('should not connect'));
  });
  const lookupFn = mock.fn();
  c.on('lookup', lookupFn);
  c.on('error', resolve);
  const error = await promise;
  // Node reports a host that does not resolve as a getaddrinfo ENOTFOUND.
  // connect() rejects these hosts before any lookup, so its message is kept.
  strictEqual(error.code, 'ENOTFOUND');
  strictEqual(error.errno, -3008);
  strictEqual(error.syscall, 'getaddrinfo');
  strictEqual(error.hostname, host);
  strictEqual(error.message, message);
  strictEqual(lookupFn.mock.callCount(), 1);
  deepStrictEqual(lookupFn.mock.calls[0].arguments, [
    error,
    undefined,
    undefined,
    host,
  ]);
}

export const testNetBetterErrorMessagesPortHostname = {
  async test() {
    // This is intentionally not a completely faithful reproduction of the
    // original test, as we don't have the ability to mock DNS lookups.
    await assertHostNotFound(
      'invalid address',
      'Specified address could not be parsed.'
    );
    await assertHostNotFound(
      'invalid~address',
      'Specified address is empty string, contains unsupported characters or is too long.'
    );
  },
};

// An IP literal is never looked up, so one connect() rejects keeps its error.
export const testNetRejectedIpLiteralIsNotLookup = {
  async test() {
    const { promise, resolve, reject } = Promise.withResolvers();
    const c = net.connect(80, 'fe80::1%eth0');
    c.on('connect', () => {
      reject(new Error('should not connect'));
    });
    const lookupFn = mock.fn();
    c.on('lookup', lookupFn);
    c.on('error', resolve);
    const error = await promise;
    strictEqual(error.name, 'TypeError');
    strictEqual(error.message, 'Specified address could not be parsed.');
    strictEqual(error.code, undefined);
    strictEqual(lookupFn.mock.callCount(), 0);
  },
};

// Node converts a host name to ASCII (punycode) before resolving it. The
// sidecar listens on a loopback IPv4 address, so its full-width form is a
// non-ASCII name that converts back to that address.
export const testNetConnectIdnHost = {
  async test(ctrl, env) {
    const host = env.SIDECAR_HOSTNAME.replace(/[0-9.]/g, (c) =>
      String.fromCharCode(c.charCodeAt(0) + 0xfee0)
    );
    ok(/[\u0080-\uffff]/.test(host));
    const { promise, resolve, reject } = Promise.withResolvers();
    const c = net.connect(env.SERVER_PORT, host);
    c.on('connect', resolve);
    c.on('error', reject);
    await promise;
    strictEqual(c.remoteAddress, host);
    strictEqual(c._host, host);
    c.destroy();

    // A name that does not convert keeps the error connect() reports.
    await assertHostNotFound(
      '\u00e9xample\u3000test',
      'Specified address is empty string, contains unsupported characters or is too long.'
    );
  },
};

// test/parallel/test-net-can-reset-timeout.js
export const testNetCanResetTimeout = {
  async test(ctrl, env, ctx) {
    const { promise, resolve } = Promise.withResolvers();
    const c = net.connect(env.TIMEOUT_SERVER_PORT, env.SIDECAR_HOSTNAME);
    const dataFn = mock.fn(() => {
      c.end();
    });
    c.on('data', dataFn);
    c.on('end', resolve);

    await promise;

    strictEqual(dataFn.mock.callCount(), 1);
  },
};

async function assertAbort(socket, testName) {
  try {
    await once(socket, 'close');
    fail(`close ${testName} should have thrown`);
  } catch (err) {
    strictEqual(err.name, 'AbortError', err.message);
  }
}

// test/parallel/test-net-connect-abort-controller.js
export const testNetConnectAbortControllerPostAbort = {
  async test(ctrl, env, ctx) {
    const ac = new AbortController();
    const { signal } = ac;
    const socket = net.connect({
      host: env.SIDECAR_HOSTNAME,
      port: env.SERVER_PORT,
      signal,
    });
    ac.abort();
    await assertAbort(socket, 'postAbort');
  },
};

export const testNetConnectAbortControllerPreAbort = {
  async test(ctrl, env, ctx) {
    const ac = new AbortController();
    const { signal } = ac;
    ac.abort();
    const socket = net.connect({
      host: env.SIDECAR_HOSTNAME,
      port: env.SERVER_PORT,
      signal,
    });
    await assertAbort(socket, 'preAbort');
  },
};

export const testNetConnectAbortControllerTickAbort = {
  async test(ctrl, env, ctx) {
    const ac = new AbortController();
    const { signal } = ac;
    queueMicrotask(() => ac.abort());
    const socket = net.connect({
      host: env.SIDECAR_HOSTNAME,
      port: env.SERVER_PORT,
      signal,
    });
    await assertAbort(socket, 'tickAbort');
  },
};

export const testNetConnectAbortControllerConstructor = {
  async test() {
    const ac = new AbortController();
    const { signal } = ac;
    ac.abort();
    const socket = new net.Socket({ signal });
    await assertAbort(socket, 'testConstructor');
  },
};

export const testNetConnectAbortControllerConstructorPost = {
  async test() {
    const ac = new AbortController();
    const { signal } = ac;
    const socket = new net.Socket({ signal });
    ac.abort();
    await assertAbort(socket, 'testConstructorPost');
  },
};

export const testNetConnectAbortControllerConstructorPostTick = {
  async test() {
    const ac = new AbortController();
    const { signal } = ac;
    queueMicrotask(() => ac.abort());
    const socket = new net.Socket({ signal });
    await assertAbort(socket, 'testConstructorPostTick');
  },
};

// test/parallel/test-net-connect-after-destroy.js
export const testNetConnectAfterDestroy = {
  async test() {
    // Connect to something that we need to lookup, then delay
    // the lookup so that the connect attempt happens after the
    // destroy
    const lookup = mock.fn((host, options, callback) => {
      setTimeout(() => callback(null, 'localhost'), 100);
    });
    const c = net.connect({
      port: 80,
      host: 'example.org',
      lookup,
    });
    c.on('connect', () => {
      throw new Error('should not connect');
    });
    c.destroy();
    strictEqual(c.destroyed, true);
    strictEqual(lookup.mock.callCount(), 1);
  },
};

// test/parallel/test-net-connect-keepalive.js
// test/parallel/test-net-keepalive.js
// We don't actually support keep alive so this test does
// something different than the original Node.js test
export const testNetConnectKeepAlive = {
  async test() {
    // We are not throwing on truthy keepAlive value for mysql/redis clients.
    // throws(() => new net.Socket({ keepAlive: true }));
    const c = new net.Socket();
    c.setKeepAlive(false);
    c.setKeepAlive(true);
    // throws(() => c.setKeepAlive(true));
  },
};

// test/parallel/test-net-connect-memleak.js
export const testNetConnectMemleak = {
  async test(ctrl, env, ctx) {
    const { promise, resolve } = Promise.withResolvers();
    const connectFn = mock.fn(() => resolve());
    const c = net.connect(env.SERVER_PORT, env.SIDECAR_HOSTNAME, connectFn);
    c.emit('connect');
    await promise;
    strictEqual(connectFn.mock.callCount(), 1);
  },
};

// test/parallel/test-net-connect-no-arg.js
export const testNetConnectNoArg = {
  test() {
    throws(() => net.connect(), {
      code: 'ERR_MISSING_ARGS',
      message: 'The "options" or "port" or "path" argument must be specified',
    });
    throws(() => new net.Socket().connect(), {
      code: 'ERR_MISSING_ARGS',
      message: 'The "options" or "port" or "path" argument must be specified',
    });
    throws(() => net.connect({}), {
      code: 'ERR_MISSING_ARGS',
      message: 'The "options" or "port" or "path" argument must be specified',
    });
    throws(() => new net.Socket().connect({}), {
      code: 'ERR_MISSING_ARGS',
      message: 'The "options" or "port" or "path" argument must be specified',
    });
  },
};

// test/parallel/test-net-connect-options-fd.js
// We do not support the fd option so this test does something different
// than the original Node.js test
export const testNetConnectOptionsFd = {
  async test() {
    throws(() => new net.Socket({ fd: 42 }));
  },
};

// test/parallel/test-net-connect-options-invalid.js
export const testNetConnectOptionsInvalid = {
  test() {
    ['objectMode', 'readableObjectMode', 'writableObjectMode'].forEach(
      (invalidKey) => {
        const option = {
          port: 8080,
          [invalidKey]: true,
        };
        const message = `The property 'options.${invalidKey}' is not supported. Received true`;

        throws(() => net.connect(option), {
          code: 'ERR_INVALID_ARG_VALUE',
          name: 'TypeError',
          message: new RegExp(message),
        });
      }
    );
  },
};

// test/parallel/test-net-connect-options-ipv6.js
// TODO(soon): sidecar-supervisor assigns IPv4 addresses only. IPv6 support should be added.
/*
export const testNetConnectOptionsIpv6 = {
  async test(ctrl, env, ctx) {
    const { promise, resolve } = Promise.withResolvers();
    const c = net.connect({ host: '::1', port: env.SERVER_PORT });
    c.on('connect', () => resolve());
    await promise;
  },
};
*/

// test/parallel/test-net-connect-options-path.js
// We do not support the path option so this test does something different
// than the original Node.js test
export const testNetConnectOptionsPath = {
  async test() {
    throws(() => net.connect({ path: '/tmp/sock' }));
  },
};

// test/parallel/test-net-connect-options-port.js
// TODO(soon): Update this test.
export const testNetConnectOptionsPort = {
  async test() {
    [true, false].forEach((port) => {
      throws(() => net.connect(port), {
        code: 'ERR_INVALID_ARG_TYPE',
        name: 'TypeError',
      });
    });
    [-1, 65537].forEach((port) => {
      throws(() => net.connect(port), {
        code: 'ERR_SOCKET_BAD_PORT',
      });
    });
  },
};

// test/parallel/test-net-connect-paused-connection.js
// The original test is a bit different given that it uses unref to avoid
// the paused connection from keeping the process alive. We don't have unref
// so let's just make sure things clean up okay when the IoContext is destroyed.
export const testNetConnectPausedConnection = {
  test(ctrl, env, ctx) {
    net.connect(env.SERVER_PORT, env.SIDECAR_HOSTNAME).pause();
  },
};

// test/parallel/test-net-connect-reset.js
export const testNetConnectReset = {
  async test() {
    const { promise, resolve } = Promise.withResolvers();
    const socket = new net.Socket();
    socket.resetAndDestroy();
    // Emit error if socket is not connecting/connected
    socket.on('error', (err) => {
      strictEqual(err.code, 'ERR_SOCKET_CLOSED');
      strictEqual(err.name, 'Error');
      resolve();
    });
    await promise;
  },
};

// test/parallel/test-net-dns-custom-lookup.js
// test/parallel/test-net-dns-lookup.js
export const testNetDnsCustomLookup = {
  async test(ctrl, env, ctx) {
    const { promise, resolve } = Promise.withResolvers();
    const lookup = mock.fn((host, options, callback) => {
      strictEqual(host, 'localhost');
      strictEqual(options.family, 4);
      queueMicrotask(() => callback(null, '127.0.0.1', 4));
    });
    const c = net.connect({
      port: env.SERVER_PORT,
      host: 'localhost',
      lookup,
      family: 4,
    });
    c.on('lookup', (err, ip, type) => {
      strictEqual(err, null);
      strictEqual(ip, '127.0.0.1');
      strictEqual(type, 4);
      resolve();
    });
    await promise;
    strictEqual(lookup.mock.callCount(), 1);
  },
};

// test/parallel/test-net-blocklist.js (the lookup answers, without the
// blockList, which isn't implemented)
async function connectWithLookupAnswer(env, addresses) {
  const { promise, resolve } = Promise.withResolvers();
  const events = [];
  const c = net.connect({
    port: env.SERVER_PORT,
    host: 'localhost',
    lookup(host, options, callback) {
      queueMicrotask(() => callback(null, addresses));
    },
    autoSelectFamily: true,
  });
  c.on('lookup', (...args) => events.push(['lookup', ...args]));
  c.on('connect', () => resolve(['connect', c.remoteAddress]));
  c.on('error', (err) => resolve(['error', err]));
  try {
    events.push(await promise);
    return events;
  } finally {
    c.destroy();
  }
}

export const testNetCustomLookupAddressArray = {
  async test(ctrl, env) {
    const ip = env.SIDECAR_HOSTNAME;
    deepStrictEqual(
      await connectWithLookupAnswer(env, [{ address: ip, family: 4 }]),
      [
        ['lookup', null, ip, 4, 'localhost'],
        ['connect', ip],
      ]
    );
    // The first entry is connected to, and every entry is reported.
    deepStrictEqual(
      await connectWithLookupAnswer(env, [
        { address: ip, family: 4 },
        { address: '127.0.0.2', family: 4 },
      ]),
      [
        ['lookup', null, ip, 4, 'localhost'],
        ['lookup', null, '127.0.0.2', 4, 'localhost'],
        ['connect', ip],
      ]
    );
    // Entries that aren't an IP address of family 4 or 6 are skipped.
    deepStrictEqual(
      await connectWithLookupAnswer(env, [
        { address: 'not-an-ip', family: 4 },
        { address: ip, family: 5 },
        { address: ip, family: 4 },
      ]),
      [
        ['lookup', null, 'not-an-ip', 4, 'localhost'],
        ['lookup', null, ip, 5, 'localhost'],
        ['lookup', null, ip, 4, 'localhost'],
        ['connect', ip],
      ]
    );
  },
};

export const testNetCustomLookupEmptyArray = {
  async test(ctrl, env) {
    const events = await connectWithLookupAnswer(env, []);
    const err = events.at(-1)[1];
    deepStrictEqual(events, [
      ['lookup', err, undefined, undefined, 'localhost'],
      ['error', err],
    ]);
    strictEqual(err.code, 'ENOTFOUND');
    strictEqual(err.syscall, 'getaddrinfo');
    strictEqual(err.hostname, 'localhost');
  },
};

export const testNetCustomLookupInvalidArray = {
  async test(ctrl, env) {
    // With no usable entry, the first one is checked as a single answer is.
    for (const [addresses, code] of [
      [[{ address: 'not-an-ip', family: 4 }], 'ERR_INVALID_IP_ADDRESS'],
      [[{ address: '127.0.0.1', family: 5 }], 'ERR_INVALID_ARG_VALUE'],
      [[null], 'ERR_INVALID_IP_ADDRESS'],
    ]) {
      const { promise, resolve } = Promise.withResolvers();
      const c = net.connect({
        port: env.SERVER_PORT,
        host: 'localhost',
        lookup(host, options, callback) {
          try {
            callback(null, addresses);
          } catch (err) {
            resolve(err);
          }
        },
      });
      strictEqual((await promise).code, code);
      c.destroy();
    }
  },
};

// test/parallel/test-net-dns-error.js
export const testNetDnsError = {
  async test() {
    const p1 = Promise.withResolvers();
    const p2 = Promise.withResolvers();
    const host = '*'.repeat(64);
    const socket = net.connect(42, host, () =>
      p1.reject(new Error('Should not have called'))
    );
    socket.on('error', function (err) {
      strictEqual(err.code, 'ENOTFOUND');
      p1.resolve();
    });
    socket.on('lookup', function (err, ip, type) {
      ok(err instanceof Error);
      strictEqual(err.code, 'ENOTFOUND');
      strictEqual(ip, undefined);
      strictEqual(type, undefined);
      p2.resolve();
    });
    await Promise.all([p1.promise, p2.promise]);
  },
};

// test/parallel/test-net-dns-lookup-skip.js
export const testNetDnsLookupSkip = {
  async test(ctrl, env, ctx) {
    const lookup = mock.fn();
    [env.SIDECAR_HOSTNAME, '::1'].forEach((host) => {
      net.connect({ host, port: env.SERVER_PORT, lookup }).destroy();
    });
    strictEqual(lookup.mock.callCount(), 0);
  },
};

// test/parallel/test-net-end-without-connect.js
export const testNetEndWithoutConnect = {
  async test() {
    const { promise, resolve } = Promise.withResolvers();
    const c = new net.Socket();
    const endFn = mock.fn(() => {
      strictEqual(c.writable, false);
      resolve();
    });
    c.end(endFn);
    await promise;
  },
};

// test/parallel/test-net-isip.js
export const testNetIsIp = {
  test() {
    strictEqual(net.isIP('127.0.0.1'), 4);
    strictEqual(net.isIP('x127.0.0.1'), 0);
    strictEqual(net.isIP('example.com'), 0);
    strictEqual(net.isIP('0000:0000:0000:0000:0000:0000:0000:0000'), 6);
    strictEqual(net.isIP('0000:0000:0000:0000:0000:0000:0000:0000::0000'), 0);
    strictEqual(net.isIP('1050:0:0:0:5:600:300c:326b'), 6);
    strictEqual(net.isIP('2001:252:0:1::2008:6'), 6);
    strictEqual(net.isIP('2001:dead:beef:1::2008:6'), 6);
    strictEqual(net.isIP('2001::'), 6);
    strictEqual(net.isIP('2001:dead::'), 6);
    strictEqual(net.isIP('2001:dead:beef::'), 6);
    strictEqual(net.isIP('2001:dead:beef:1::'), 6);
    strictEqual(net.isIP('ffff:ffff:ffff:ffff:ffff:ffff:ffff:ffff'), 6);
    strictEqual(net.isIP(':2001:252:0:1::2008:6:'), 0);
    strictEqual(net.isIP(':2001:252:0:1::2008:6'), 0);
    strictEqual(net.isIP('2001:252:0:1::2008:6:'), 0);
    strictEqual(net.isIP('2001:252::1::2008:6'), 0);
    strictEqual(net.isIP('::2001:252:1:2008:6'), 6);
    strictEqual(net.isIP('::2001:252:1:1.1.1.1'), 6);
    strictEqual(net.isIP('::2001:252:1:255.255.255.255'), 6);
    strictEqual(net.isIP('::2001:252:1:255.255.255.255.76'), 0);
    strictEqual(net.isIP('fe80::2008%eth0'), 6);
    strictEqual(net.isIP('fe80::2008%eth0.0'), 6);
    strictEqual(net.isIP('fe80::2008%eth0@1'), 0);
    strictEqual(net.isIP('::anything'), 0);
    strictEqual(net.isIP('::1'), 6);
    strictEqual(net.isIP('::'), 6);
    strictEqual(net.isIP('0000:0000:0000:0000:0000:0000:12345:0000'), 0);
    strictEqual(net.isIP('0'), 0);
    strictEqual(net.isIP(), 0);
    strictEqual(net.isIP(''), 0);
    strictEqual(net.isIP(null), 0);
    strictEqual(net.isIP(123), 0);
    strictEqual(net.isIP(true), 0);
    strictEqual(net.isIP({}), 0);
    strictEqual(
      net.isIP({ toString: () => '::2001:252:1:255.255.255.255' }),
      6
    );
    strictEqual(net.isIP({ toString: () => '127.0.0.1' }), 4);
    strictEqual(net.isIP({ toString: () => 'bla' }), 0);

    strictEqual(net.isIPv4('127.0.0.1'), true);
    strictEqual(net.isIPv4('example.com'), false);
    strictEqual(net.isIPv4('2001:252:0:1::2008:6'), false);
    strictEqual(net.isIPv4(), false);
    strictEqual(net.isIPv4(''), false);
    strictEqual(net.isIPv4(null), false);
    strictEqual(net.isIPv4(123), false);
    strictEqual(net.isIPv4(true), false);
    strictEqual(net.isIPv4({}), false);
    strictEqual(
      net.isIPv4({ toString: () => '::2001:252:1:255.255.255.255' }),
      false
    );
    strictEqual(net.isIPv4({ toString: () => '127.0.0.1' }), true);
    strictEqual(net.isIPv4({ toString: () => 'bla' }), false);

    strictEqual(net.isIPv6('127.0.0.1'), false);
    strictEqual(net.isIPv6('example.com'), false);
    strictEqual(net.isIPv6('2001:252:0:1::2008:6'), true);
    strictEqual(net.isIPv6(), false);
    strictEqual(net.isIPv6(''), false);
    strictEqual(net.isIPv6(null), false);
    strictEqual(net.isIPv6(123), false);
    strictEqual(net.isIPv6(true), false);
    strictEqual(net.isIPv6({}), false);
    strictEqual(
      net.isIPv6({ toString: () => '::2001:252:1:255.255.255.255' }),
      true
    );
    strictEqual(net.isIPv6({ toString: () => '127.0.0.1' }), false);
    strictEqual(net.isIPv6({ toString: () => 'bla' }), false);
  },
};

// test/parallel/test-net-isipv4.js
export const testNetIsIpv4 = {
  test() {
    const v4 = [
      '0.0.0.0',
      '8.8.8.8',
      '127.0.0.1',
      '100.100.100.100',
      '192.168.0.1',
      '18.101.25.153',
      '123.23.34.2',
      '172.26.168.134',
      '212.58.241.131',
      '128.0.0.0',
      '23.71.254.72',
      '223.255.255.255',
      '192.0.2.235',
      '99.198.122.146',
      '46.51.197.88',
      '173.194.34.134',
    ];

    const v4not = [
      '.100.100.100.100',
      '100..100.100.100.',
      '100.100.100.100.',
      '999.999.999.999',
      '256.256.256.256',
      '256.100.100.100.100',
      '123.123.123',
      'http://123.123.123',
      '1000.2.3.4',
      '999.2.3.4',
      '0000000192.168.0.200',
      '192.168.0.2000000000',
    ];

    for (const ip of v4) {
      strictEqual(net.isIPv4(ip), true);
    }

    for (const ip of v4not) {
      strictEqual(net.isIPv4(ip), false);
    }
  },
};

// test/parallel/test-net-isipv6.js
export const testNetIsIpv6 = {
  test() {
    const v6 = [
      '::',
      '1::',
      '::1',
      '1::8',
      '1::7:8',
      '1:2:3:4:5:6:7:8',
      '1:2:3:4:5:6::8',
      '1:2:3:4:5:6:7::',
      '1:2:3:4:5::7:8',
      '1:2:3:4:5::8',
      '1:2:3::8',
      '1::4:5:6:7:8',
      '1::6:7:8',
      '1::3:4:5:6:7:8',
      '1:2:3:4::6:7:8',
      '1:2::4:5:6:7:8',
      '::2:3:4:5:6:7:8',
      '1:2::8',
      '2001:0000:1234:0000:0000:C1C0:ABCD:0876',
      '3ffe:0b00:0000:0000:0001:0000:0000:000a',
      'FF02:0000:0000:0000:0000:0000:0000:0001',
      '0000:0000:0000:0000:0000:0000:0000:0001',
      '0000:0000:0000:0000:0000:0000:0000:0000',
      '::ffff:192.168.1.26',
      '2::10',
      'ff02::1',
      'fe80::',
      '2002::',
      '2001:db8::',
      '2001:0db8:1234::',
      '::ffff:0:0',
      '::ffff:192.168.1.1',
      '1:2:3:4::8',
      '1::2:3:4:5:6:7',
      '1::2:3:4:5:6',
      '1::2:3:4:5',
      '1::2:3:4',
      '1::2:3',
      '::2:3:4:5:6:7',
      '::2:3:4:5:6',
      '::2:3:4:5',
      '::2:3:4',
      '::2:3',
      '::8',
      '1:2:3:4:5:6::',
      '1:2:3:4:5::',
      '1:2:3:4::',
      '1:2:3::',
      '1:2::',
      '1:2:3:4::7:8',
      '1:2:3::7:8',
      '1:2::7:8',
      '1:2:3:4:5:6:1.2.3.4',
      '1:2:3:4:5::1.2.3.4',
      '1:2:3:4::1.2.3.4',
      '1:2:3::1.2.3.4',
      '1:2::1.2.3.4',
      '1::1.2.3.4',
      '1:2:3:4::5:1.2.3.4',
      '1:2:3::5:1.2.3.4',
      '1:2::5:1.2.3.4',
      '1::5:1.2.3.4',
      '1::5:11.22.33.44',
      'fe80::217:f2ff:254.7.237.98',
      'fe80::217:f2ff:fe07:ed62',
      '2001:DB8:0:0:8:800:200C:417A',
      'FF01:0:0:0:0:0:0:101',
      '0:0:0:0:0:0:0:1',
      '0:0:0:0:0:0:0:0',
      '2001:DB8::8:800:200C:417A',
      'FF01::101',
      '0:0:0:0:0:0:13.1.68.3',
      '0:0:0:0:0:FFFF:129.144.52.38',
      '::13.1.68.3',
      '::FFFF:129.144.52.38',
      'fe80:0000:0000:0000:0204:61ff:fe9d:f156',
      'fe80:0:0:0:204:61ff:fe9d:f156',
      'fe80::204:61ff:fe9d:f156',
      'fe80:0:0:0:204:61ff:254.157.241.86',
      'fe80::204:61ff:254.157.241.86',
      'fe80::1',
      '2001:0db8:85a3:0000:0000:8a2e:0370:7334',
      '2001:db8:85a3:0:0:8a2e:370:7334',
      '2001:db8:85a3::8a2e:370:7334',
      '2001:0db8:0000:0000:0000:0000:1428:57ab',
      '2001:0db8:0000:0000:0000::1428:57ab',
      '2001:0db8:0:0:0:0:1428:57ab',
      '2001:0db8:0:0::1428:57ab',
      '2001:0db8::1428:57ab',
      '2001:db8::1428:57ab',
      '::ffff:12.34.56.78',
      '::ffff:0c22:384e',
      '2001:0db8:1234:0000:0000:0000:0000:0000',
      '2001:0db8:1234:ffff:ffff:ffff:ffff:ffff',
      '2001:db8:a::123',
      '::ffff:192.0.2.128',
      '::ffff:c000:280',
      'a:b:c:d:e:f:f1:f2',
      'a:b:c::d:e:f:f1',
      'a:b:c::d:e:f',
      'a:b:c::d:e',
      'a:b:c::d',
      '::a',
      '::a:b:c',
      '::a:b:c:d:e:f:f1',
      'a::',
      'a:b:c::',
      'a:b:c:d:e:f:f1::',
      'a:bb:ccc:dddd:000e:00f:0f::',
      '0:a:0:a:0:0:0:a',
      '0:a:0:0:a:0:0:a',
      '2001:db8:1:1:1:1:0:0',
      '2001:db8:1:1:1:0:0:0',
      '2001:db8:1:1:0:0:0:0',
      '2001:db8:1:0:0:0:0:0',
      '2001:db8:0:0:0:0:0:0',
      '2001:0:0:0:0:0:0:0',
      'A:BB:CCC:DDDD:000E:00F:0F::',
      '0:0:0:0:0:0:0:a',
      '0:0:0:0:a:0:0:0',
      '0:0:0:a:0:0:0:0',
      'a:0:0:a:0:0:a:a',
      'a:0:0:a:0:0:0:a',
      'a:0:0:0:a:0:0:a',
      'a:0:0:0:a:0:0:0',
      'a:0:0:0:0:0:0:0',
      'fe80::7:8%eth0',
      'fe80::7:8%1',
    ];

    const v6not = [
      '',
      '1:',
      ':1',
      '11:36:12',
      '02001:0000:1234:0000:0000:C1C0:ABCD:0876',
      '2001:0000:1234:0000:00001:C1C0:ABCD:0876',
      '2001:0000:1234: 0000:0000:C1C0:ABCD:0876',
      '2001:1:1:1:1:1:255Z255X255Y255',
      '3ffe:0b00:0000:0001:0000:0000:000a',
      'FF02:0000:0000:0000:0000:0000:0000:0000:0001',
      '3ffe:b00::1::a',
      '::1111:2222:3333:4444:5555:6666::',
      '1:2:3::4:5::7:8',
      '12345::6:7:8',
      '1::5:400.2.3.4',
      '1::5:260.2.3.4',
      '1::5:256.2.3.4',
      '1::5:1.256.3.4',
      '1::5:1.2.256.4',
      '1::5:1.2.3.256',
      '1::5:300.2.3.4',
      '1::5:1.300.3.4',
      '1::5:1.2.300.4',
      '1::5:1.2.3.300',
      '1::5:900.2.3.4',
      '1::5:1.900.3.4',
      '1::5:1.2.900.4',
      '1::5:1.2.3.900',
      '1::5:300.300.300.300',
      '1::5:3000.30.30.30',
      '1::400.2.3.4',
      '1::260.2.3.4',
      '1::256.2.3.4',
      '1::1.256.3.4',
      '1::1.2.256.4',
      '1::1.2.3.256',
      '1::300.2.3.4',
      '1::1.300.3.4',
      '1::1.2.300.4',
      '1::1.2.3.300',
      '1::900.2.3.4',
      '1::1.900.3.4',
      '1::1.2.900.4',
      '1::1.2.3.900',
      '1::300.300.300.300',
      '1::3000.30.30.30',
      '::400.2.3.4',
      '::260.2.3.4',
      '::256.2.3.4',
      '::1.256.3.4',
      '::1.2.256.4',
      '::1.2.3.256',
      '::300.2.3.4',
      '::1.300.3.4',
      '::1.2.300.4',
      '::1.2.3.300',
      '::900.2.3.4',
      '::1.900.3.4',
      '::1.2.900.4',
      '::1.2.3.900',
      '::300.300.300.300',
      '::3000.30.30.30',
      '2001:DB8:0:0:8:800:200C:417A:221',
      'FF01::101::2',
      '1111:2222:3333:4444::5555:',
      '1111:2222:3333::5555:',
      '1111:2222::5555:',
      '1111::5555:',
      '::5555:',
      ':::',
      '1111:',
      ':',
      ':1111:2222:3333:4444::5555',
      ':1111:2222:3333::5555',
      ':1111:2222::5555',
      ':1111::5555',
      ':::5555',
      '1.2.3.4:1111:2222:3333:4444::5555',
      '1.2.3.4:1111:2222:3333::5555',
      '1.2.3.4:1111:2222::5555',
      '1.2.3.4:1111::5555',
      '1.2.3.4::5555',
      '1.2.3.4::',
      'fe80:0000:0000:0000:0204:61ff:254.157.241.086',
      '123',
      'ldkfj',
      '2001::FFD3::57ab',
      '2001:db8:85a3::8a2e:37023:7334',
      '2001:db8:85a3::8a2e:370k:7334',
      '1:2:3:4:5:6:7:8:9',
      '1::2::3',
      '1:::3:4:5',
      '1:2:3::4:5:6:7:8:9',
      '::ffff:2.3.4',
      '::ffff:257.1.2.3',
      '::ffff:12345678901234567890.1.26',
      '2001:0000:1234:0000:0000:C1C0:ABCD:0876 0',
      '02001:0000:1234:0000:0000:C1C0:ABCD:0876',
    ];

    for (const ip of v6) {
      strictEqual(net.isIPv6(ip), true);
    }

    for (const ip of v6not) {
      strictEqual(net.isIPv6(ip), false);
    }
  },
};

// test/parallel/test-net-local-address-port.js
// The local endpoint is autobound in the isolate's virtual port table; the
// transport does not honor it.
export const testNetLocalAddressPort = {
  async test(ctrl, env, ctx) {
    {
      const { promise, resolve } = Promise.withResolvers();
      const c = net.connect(env.SERVER_PORT, env.SIDECAR_HOSTNAME);
      // The wildcard bind resolves to the namespace's synthetic host address
      // at connect, as connect(2) resolves it to the interface used.
      strictEqual(c.localAddress, '240.1.0.1');
      c.on('connect', () => {
        strictEqual(c.localAddress, '240.1.0.1');
        strictEqual(c.localFamily, 'IPv4');
        ok(c.localPort >= 49152 && c.localPort <= 65535);
        resolve();
      });
      await promise;
    }

    // localAddress/localPort are reserved when given; a conflict is reported
    // via 'error'.
    {
      const { promise, resolve } = Promise.withResolvers();
      const c = net.connect({
        port: env.SERVER_PORT,
        host: env.SIDECAR_HOSTNAME,
        localAddress: '127.0.0.1',
        localPort: 50000,
      });
      strictEqual(c.localAddress, '127.0.0.1');
      strictEqual(c.localPort, 50000);
      const c2 = net.connect({
        port: env.SERVER_PORT,
        host: env.SIDECAR_HOSTNAME,
        localPort: 50000,
      });
      c2.on('error', (err) => {
        strictEqual(err.code, 'EADDRINUSE');
        strictEqual(err.syscall, 'bind');
        resolve();
      });
      await promise;
      c.destroy();
      await once(c, 'close');
      // Released on destroy.
      new net.BoundSocket({ port: 50000 }).close();
    }

    // An autobound port is a label, not a reservation: it skips reserved ports
    // but can itself be reserved while the socket is live, so sockets that are
    // never destroyed do not exhaust the table.
    {
      const reserved = new net.BoundSocket({ port: 0 });
      const c = net.connect(env.SERVER_PORT, env.SIDECAR_HOSTNAME);
      const c2 = net.connect(env.SERVER_PORT, env.SIDECAR_HOSTNAME);
      notStrictEqual(c.localPort, reserved.address().port);
      notStrictEqual(c2.localPort, reserved.address().port);
      notStrictEqual(c.localPort, c2.localPort);
      new net.BoundSocket({ port: c.localPort }).close();
      reserved.close();
      c.destroy();
      c2.destroy();
      await Promise.all([once(c, 'close'), once(c2, 'close')]);
    }

    // localAddress alone, or localPort 0, is not a reservation: the address is
    // reported but the port is an autobound label.
    {
      const c = net.connect({
        port: env.SERVER_PORT,
        host: env.SIDECAR_HOSTNAME,
        localAddress: '127.0.0.1',
        localPort: 0,
      });
      strictEqual(c.localAddress, '127.0.0.1');
      ok(c.localPort >= 49152);
      new net.BoundSocket({ port: c.localPort }).close();
      const c2 = net.connect({
        port: env.SERVER_PORT,
        host: env.SIDECAR_HOSTNAME,
        localAddress: null,
        localPort: null,
      });
      strictEqual(c2.localAddress, '240.1.0.1');
      c.destroy();
      c2.destroy();
      await Promise.all([once(c, 'close'), once(c2, 'close')]);
    }

    // A reconnect drops the previous local endpoint, so localPort may be given.
    {
      const c = net.connect(Number(env.ECHO_SERVER_PORT), env.SIDECAR_HOSTNAME);
      await once(c, 'connect');
      c.connect({
        port: Number(env.ECHO_SERVER_PORT),
        host: env.SIDECAR_HOSTNAME,
        localPort: 50001,
      });
      await once(c, 'connect');
      strictEqual(c.localPort, 50001);
      // The reconnected socket is fully usable: the old handle's EOF did not
      // end it.
      c.setEncoding('utf8');
      c.write('again');
      const [echoed] = await once(c, 'data');
      strictEqual(echoed, 'again');
      c.destroy();
      await once(c, 'close');
      new net.BoundSocket({ port: 50001 }).close();
    }
  },
};

// test/parallel/test-net-localerror.js
export const testNetLocalError = {
  async test() {
    const connect = (opts, code, type) => {
      throws(() => net.connect(opts), { code, name: type.name });
    };

    connect(
      {
        host: 'localhost',
        port: 0,
        localAddress: 'foobar',
      },
      'ERR_INVALID_IP_ADDRESS',
      TypeError
    );

    connect(
      {
        host: 'localhost',
        port: 0,
        localPort: 'foobar',
      },
      'ERR_INVALID_ARG_TYPE',
      TypeError
    );
  },
};

// test/parallel/test-net-boundsocket.js
// Ports are reserved in the isolate's virtual port table; the transport does
// not honor the local binding.
export const testNetBoundSocket = {
  test() {
    const isEphemeral = (port) => port >= 49152 && port <= 65535;

    {
      const bound = new net.BoundSocket({ host: '127.0.0.1', port: 8080 });
      deepStrictEqual(bound.address(), {
        address: '127.0.0.1',
        family: 'IPv4',
        port: 8080,
      });
      strictEqual(bound.fd(), -1);
      bound.close();
      throws(() => bound.address(), { code: 'ERR_SOCKET_HANDLE_ADOPTED' });
      throws(() => bound.fd(), { code: 'ERR_SOCKET_HANDLE_ADOPTED' });
      throws(() => bound.close(), { code: 'ERR_SOCKET_HANDLE_ADOPTED' });
    }

    // Defaults: IPv4 wildcard, ephemeral port; ports are distinct while held.
    {
      const a = new net.BoundSocket({ port: 0 });
      const b = new net.BoundSocket();
      strictEqual(a.address().address, '0.0.0.0');
      strictEqual(a.address().family, 'IPv4');
      ok(isEphemeral(a.address().port));
      ok(isEphemeral(b.address().port));
      ok(a.address().port !== b.address().port);
      a.close();
      b.close();
    }

    // EADDRINUSE on an explicit port that is held; released on close().
    {
      const bound = new net.BoundSocket({ host: '127.0.0.1', port: 8081 });
      throws(() => new net.BoundSocket({ host: '127.0.0.1', port: 8081 }), {
        code: 'EADDRINUSE',
        syscall: 'bind',
        address: '127.0.0.1',
        port: 8081,
      });
      bound.close();
      const again = new net.BoundSocket({ host: '127.0.0.1', port: 8081 });
      strictEqual(again.address().port, 8081);
      again.close();
    }

    // IPv6 binds and ipv6Only default host.
    {
      const bound = new net.BoundSocket({ host: '::1', port: 0 });
      strictEqual(bound.address().address, '::1');
      strictEqual(bound.address().family, 'IPv6');
      ok(isEphemeral(bound.address().port));
      bound.close();
    }
    {
      const bound = new net.BoundSocket({ ipv6Only: true, port: 0 });
      strictEqual(bound.address().address, '::');
      strictEqual(bound.address().family, 'IPv6');
      bound.close();
    }
    {
      const bound = new net.BoundSocket({ host: '::', port: 0 });
      strictEqual(bound.address().family, 'IPv6');
      bound.close();
    }

    // reusePort permits sharing a port only when all binders set it.
    {
      const first = new net.BoundSocket({ port: 8082, reusePort: true });
      const second = new net.BoundSocket({ port: 8082, reusePort: true });
      throws(() => new net.BoundSocket({ port: 8082 }), {
        code: 'EADDRINUSE',
      });
      first.close();
      throws(() => new net.BoundSocket({ port: 8082 }), {
        code: 'EADDRINUSE',
      });
      second.close();
      new net.BoundSocket({ port: 8082 }).close();
      throws(() => new net.BoundSocket({ reusePort: 'yes' }), {
        code: 'ERR_INVALID_ARG_TYPE',
      });
      throws(() => new net.BoundSocket({ ipv6Only: 1 }), {
        code: 'ERR_INVALID_ARG_TYPE',
      });
    }

    // Non-numeric host (no DNS resolution), non-string host, bad options.
    throws(() => new net.BoundSocket({ host: 'localhost', port: 0 }), {
      code: 'ERR_INVALID_ARG_VALUE',
      name: 'TypeError',
    });
    throws(() => new net.BoundSocket({ host: 1234 }), {
      code: 'ERR_INVALID_ARG_TYPE',
    });
    throws(() => new net.BoundSocket(0), { code: 'ERR_INVALID_ARG_TYPE' });
    throws(() => new net.BoundSocket({ port: 65536 }), {
      code: 'ERR_SOCKET_BAD_PORT',
    });
    // Pipes are not supported; rejected rather than silently binding TCP.
    throws(() => new net.BoundSocket({ path: '/tmp/sock' }), {
      code: 'ERR_INVALID_ARG_VALUE',
    });

    // Symbol.dispose closes an un-adopted handle and is a no-op afterwards.
    {
      const bound = new net.BoundSocket({ port: 8083 });
      bound[Symbol.dispose]();
      bound[Symbol.dispose]();
      throws(() => bound.address(), { code: 'ERR_SOCKET_HANDLE_ADOPTED' });
      new net.BoundSocket({ port: 8083 }).close();
    }
    {
      const bound = new net.BoundSocket();
      bound.close();
      bound[Symbol.dispose]();
    }
  },
};

// test/parallel/test-net-server-listen-*.js, test-net-boundsocket.js
export const testNetServerListen = {
  async test(ctrl, env) {
    // listen(port) reserves the port and emits 'listening'.
    {
      const server = net.createServer();
      strictEqual(server.listening, false);
      strictEqual(server.address(), null);
      const listening = once(server, 'listening');
      strictEqual(
        server.listen(8090, () => {}),
        server
      );
      await listening;
      ok(server.listening);
      deepStrictEqual(server.address(), {
        address: '0.0.0.0',
        family: 'IPv4',
        port: 8090,
      });
      throws(() => new net.BoundSocket({ port: 8090 }), {
        code: 'EADDRINUSE',
      });
      throws(() => server.listen(8091), { code: 'ERR_SERVER_ALREADY_LISTEN' });
      const closed = once(server, 'close');
      server.close();
      await closed;
      strictEqual(server.listening, false);
      new net.BoundSocket({ port: 8090 }).close();
    }

    // listen() / listen(0) take an ephemeral port; host and ipv6Only are
    // reflected in address().
    {
      const a = net.createServer().listen();
      const b = net.createServer().listen(0, '::1');
      const c = net.createServer().listen({ port: 0, ipv6Only: true });
      const d = net.createServer().listen(0, 'localhost');
      ok(a.address().port >= 49152);
      notStrictEqual(a.address().port, b.address().port);
      deepStrictEqual(b.address(), {
        address: '::1',
        family: 'IPv6',
        port: b.address().port,
      });
      strictEqual(c.address().address, '::');
      strictEqual(d.address().address, '127.0.0.1');
      a.close();
      b.close();
      c.close();
      d.close();
    }

    // An in-use port is reported via 'error', as in Node.
    {
      const bound = new net.BoundSocket({ port: 8092 });
      const server = net.createServer();
      const listeningFn = mock.fn();
      server.on('listening', listeningFn);
      server.listen(8092);
      const [err] = await once(server, 'error');
      strictEqual(err.code, 'EADDRINUSE');
      strictEqual(err.message, 'bind EADDRINUSE 0.0.0.0:8092');
      strictEqual(server.listening, false);
      strictEqual(listeningFn.mock.callCount(), 0);
      bound.close();
    }

    // reusePort shares a port between servers.
    {
      const a = net.createServer().listen({ port: 8093, reusePort: true });
      const b = net.createServer().listen({ port: 8093, reusePort: true });
      strictEqual(a.address().port, 8093);
      strictEqual(b.address().port, 8093);
      a.close();
      b.close();
    }

    // Server options are validated as in Node.
    {
      strictEqual(
        net.createServer({ keepAliveInitialDelay: -5 }).keepAliveInitialDelay,
        0
      );
      strictEqual(
        net.createServer({ keepAliveInitialDelay: 2500 }).keepAliveInitialDelay,
        2
      );
      throws(() => net.createServer({ keepAliveInitialDelay: 'x' }), {
        code: 'ERR_INVALID_ARG_TYPE',
      });
      throws(() => net.createServer(1), { code: 'ERR_INVALID_ARG_TYPE' });
    }

    // Pipes and foreign handles are rejected.
    {
      const server = net.createServer();
      throws(() => server.listen('/tmp/sock'), {
        code: 'ERR_INVALID_ARG_VALUE',
      });
      throws(() => server.listen({ path: '/tmp/sock' }), {
        code: 'ERR_INVALID_ARG_VALUE',
      });
      throws(() => server.listen({ fd: 3 }), { code: 'ERR_INVALID_ARG_VALUE' });
      throws(() => server.listen({ port: 65536 }), {
        code: 'ERR_SOCKET_BAD_PORT',
      });
      strictEqual(server.listening, false);
    }

    // close() on a server that is not listening passes ERR_SERVER_NOT_RUNNING
    // to its callback, as in Node.
    {
      const server = net.createServer();
      const { promise: callbackError, resolve } = Promise.withResolvers();
      server.close(resolve);
      const err = await callbackError;
      strictEqual(err.code, 'ERR_SERVER_NOT_RUNNING');
    }

    // 'close' is not emitted while listening: a listen() before draining
    // connections cancels the pending close.
    {
      const server = net.createServer((s) => s.on('data', () => {})).listen(0);
      const a = env.SELF.connect(`localhost:${server.address().port}`);
      await a.opened;
      await scheduler.wait(10);
      let closeEvents = 0;
      server.on('close', () => closeEvents++);
      server.close();
      strictEqual(server.listening, false);
      server.listen(0);
      strictEqual(server.listening, true);
      await a.writable.close();
      await drain(a);
      await scheduler.wait(20);
      strictEqual(closeEvents, 0);
      strictEqual(server.listening, true);
      server.close();
      await scheduler.wait(0);
      strictEqual(closeEvents, 1);
    }

    // Explicit resource management.
    {
      let port;
      {
        await using server = net.createServer().listen();
        port = server.address().port;
      }
      new net.BoundSocket({ port }).close();
    }
  },
};

// Server adoption: server.listen(boundSocket) and listen({ handle }) consume
// the bound socket, which can no longer be used.
export const testNetServerListenBoundSocket = {
  async test() {
    {
      const bound = new net.BoundSocket({ host: '127.0.0.1', port: 8094 });
      const server = net.createServer();
      const listening = once(server, 'listening');
      server.listen(bound);
      await listening;
      deepStrictEqual(server.address(), {
        address: '127.0.0.1',
        family: 'IPv4',
        port: 8094,
      });
      throws(() => bound.address(), { code: 'ERR_SOCKET_HANDLE_ADOPTED' });
      throws(() => bound.fd(), { code: 'ERR_SOCKET_HANDLE_ADOPTED' });
      throws(() => bound.close(), { code: 'ERR_SOCKET_HANDLE_ADOPTED' });
      throws(() => net.createServer().listen(bound), {
        code: 'ERR_SOCKET_HANDLE_ADOPTED',
      });
      throws(() => new net.BoundSocket({ port: 8094 }), {
        code: 'EADDRINUSE',
      });
      server.close();
      await once(server, 'close');
      new net.BoundSocket({ port: 8094 }).close();
    }
    {
      const bound = new net.BoundSocket({ port: 0 });
      const { port } = bound.address();
      const server = net.createServer().listen({ handle: bound });
      strictEqual(server.address().port, port);
      server.close();
    }
  },
};

// Inbound connections are wrapped as net.Sockets and round-trip through the
// server; the connection keeps the inbound request alive until it closes.
export const testNetServerConnection = {
  async test(ctrl, env) {
    // With allowHalfOpen the reply may follow the peer's FIN.
    const peerPorts = [];
    const server = net.createServer({ allowHalfOpen: true }, (socket) => {
      ok(socket instanceof net.Socket);
      strictEqual(socket.server, server);
      strictEqual(socket.connecting, false);
      // The local endpoint is the server's wildcard bind resolved to the
      // namespace's host address, not the CONNECT authority that routed the
      // connection here.
      strictEqual(socket.localAddress, '240.1.0.1');
      strictEqual(socket.localPort, server.address().port);
      strictEqual(socket.localFamily, 'IPv4');
      // A service binding reports no peer: it appears behind the gateway
      // address with a port of its own.
      strictEqual(socket.remoteAddress, '240.1.255.254');
      ok(socket.remotePort >= 49152);
      strictEqual(socket.remoteFamily, 'IPv4');
      peerPorts.push(socket.remotePort);
      socket.setEncoding('utf8');
      let data = '';
      socket.on('data', (chunk) => (data += chunk));
      socket.on('end', () => socket.end(data.toUpperCase()));
    });
    server.listen(0);
    await once(server, 'listening');
    const { port } = server.address();

    strictEqual(await inbound(env, port, 'ping'), 'PING');
    strictEqual(await inbound(env, port, 'pong'), 'PONG');
    // Distinct peers have distinct (address, port) tuples.
    strictEqual(peerPorts.length, 2);
    notStrictEqual(peerPorts[0], peerPorts[1]);

    // Two concurrent connections are tracked and released; close() waits for
    // them to finish before emitting 'close'.
    const s2 = net.createServer((socket) => {
      socket.on('data', () => {});
    });
    s2.listen(0);
    const p2 = s2.address().port;
    const a = env.SELF.connect(`localhost:${p2}`);
    const b = env.SELF.connect(`localhost:${p2}`);
    await Promise.all([a.opened, b.opened]);
    await scheduler.wait(10);
    const counts = [];
    s2.getConnections((err, count) => counts.push(count));
    await scheduler.wait(0);
    deepStrictEqual(counts, [2]);
    let closedEarly = false;
    const s2Closed = once(s2, 'close').then(() => (closedEarly = true));
    s2.close();
    strictEqual(s2.listening, false);
    await scheduler.wait(10);
    strictEqual(closedEarly, false);
    await a.writable.close();
    await b.writable.close();
    await Promise.all([drain(a), drain(b)]);
    await s2Closed;
    s2.getConnections((err, count) => counts.push(count));
    await scheduler.wait(0);
    deepStrictEqual(counts, [2, 0]);
    server.close();
  },
};

// reusePort servers share inbound connections round-robin, and closing one
// leaves the other routable.
export const testNetServerReusePortRouting = {
  async test(ctrl, env) {
    const a = net
      .createServer((s) => s.end('a'))
      .listen({ port: 8095, reusePort: true });
    const b = net
      .createServer((s) => s.end('b'))
      .listen({ port: 8095, reusePort: true });
    const seen = new Set();
    for (let i = 0; i < 4; i++) seen.add(await inbound(env, 8095, undefined));
    deepStrictEqual([...seen].sort(), ['a', 'b']);
    // close() unroutes synchronously; 'close' itself fires from the last
    // connection's request context, so it is not awaited here.
    b.close();
    strictEqual(await inbound(env, 8095, undefined), 'a');
    strictEqual(await inbound(env, 8095, undefined), 'a');
    a.close();
  },
};

// pauseOnConnect defers reading until resume().
export const testNetServerPauseOnConnect = {
  async test(ctrl, env) {
    const server = net.createServer({ pauseOnConnect: true }, (socket) => {
      strictEqual(socket.isPaused(), true);
      setTimeout(() => {
        socket.on('data', (d) => socket.end(d));
        socket.resume();
      }, 10);
    });
    server.listen(0);
    strictEqual(await inbound(env, server.address().port, 'later'), 'later');
    server.close();
  },
};

// maxConnections drops extra connections with a 'drop' event.
export const testNetServerMaxConnections = {
  async test(ctrl, env) {
    {
      const server = net.createServer((socket) => {
        socket.on('data', () => {});
      });
      server.maxConnections = 1;
      server.listen(0);
      const { port } = server.address();
      // 'drop' fires in the dropped connection's own request context, so it is
      // recorded rather than awaited from here.
      const drops = [];
      server.on('drop', (data) => drops.push(data));
      const first = env.SELF.connect(`localhost:${port}`);
      await first.opened;
      await scheduler.wait(10);
      const second = env.SELF.connect(`localhost:${port}`);
      await drain(second);
      strictEqual(drops.length, 1);
      strictEqual(drops[0].localPort, port);
      await first.writable.close();
      await drain(first);
      server.close();
    }
  },
};

// Client adoption: new net.Socket({ handle: boundSocket }) consumes the bound
// socket and exposes its address as the local address before and after
// connect().
export const testNetBoundSocketClientAdoption = {
  async test(ctrl, env, ctx) {
    const bound = new net.BoundSocket({ host: '127.0.0.1', port: 4321 });
    const client = new net.Socket({ handle: bound });

    throws(() => bound.address(), { code: 'ERR_SOCKET_HANDLE_ADOPTED' });
    throws(() => bound.close(), { code: 'ERR_SOCKET_HANDLE_ADOPTED' });
    throws(() => new net.Socket({ handle: bound }), {
      code: 'ERR_SOCKET_HANDLE_ADOPTED',
    });
    bound[Symbol.dispose]();

    strictEqual(client.localAddress, '127.0.0.1');
    strictEqual(client.localPort, 4321);
    strictEqual(client.localFamily, 'IPv4');
    deepStrictEqual(client.address(), {
      address: '127.0.0.1',
      family: 'IPv4',
      port: 4321,
    });

    const { promise, resolve } = Promise.withResolvers();
    client.connect(Number(env.ECHO_SERVER_PORT), env.SIDECAR_HOSTNAME, () => {
      client.end('ping');
    });

    // Available synchronously after connect() returns.
    strictEqual(client.localAddress, '127.0.0.1');
    strictEqual(client.localPort, 4321);

    let response = '';
    client.setEncoding('utf8');
    client.on('data', (data) => (response += data));
    client.on('connect', () => {
      strictEqual(client.localAddress, '127.0.0.1');
      strictEqual(client.localPort, 4321);
    });
    client.on('close', resolve);
    await promise;
    strictEqual(response, 'ping');

    // The adopted port is released when the socket is destroyed.
    new net.BoundSocket({ host: '127.0.0.1', port: 4321 }).close();

    // Adoption transfers a reusePort share to the socket, which releases it
    // exactly once on destroy: the other holder keeps the port.
    {
      const a = new net.BoundSocket({ port: 4322, reusePort: true });
      const b = new net.BoundSocket({ port: 4322, reusePort: true });
      const s = new net.Socket({ handle: a });
      throws(() => a.close(), { code: 'ERR_SOCKET_HANDLE_ADOPTED' });
      const closed = once(s, 'close');
      s.destroy();
      await closed;
      throws(() => new net.BoundSocket({ port: 4322 }), {
        code: 'EADDRINUSE',
      });
      new net.BoundSocket({ port: 4322, reusePort: true }).close();
      b.close();
      new net.BoundSocket({ port: 4322 }).close();
    }
  },
};

// net.connect({ handle }) adopts through the options path.
export const testNetBoundSocketConnectOptions = {
  async test(ctrl, env, ctx) {
    const bound = new net.BoundSocket({ host: '::1', port: 0 });
    const { port: localPort } = bound.address();
    const { promise, resolve } = Promise.withResolvers();
    const client = net.connect({
      handle: bound,
      host: env.SIDECAR_HOSTNAME,
      port: Number(env.ECHO_SERVER_PORT),
    });
    throws(() => bound.address(), { code: 'ERR_SOCKET_HANDLE_ADOPTED' });
    strictEqual(client.localAddress, '::1');
    strictEqual(client.localFamily, 'IPv6');
    strictEqual(client.localPort, localPort);
    client.on('connect', () => client.end());
    client.resume();
    client.on('close', resolve);
    await promise;
  },
};

// connect() rejects localAddress/localPort when adopting a bound socket.
export const testNetBoundSocketLocalAddressConflict = {
  test() {
    {
      const bound = new net.BoundSocket({ host: '127.0.0.1', port: 0 });
      const client = new net.Socket({ handle: bound });
      throws(
        () => client.connect({ host: '127.0.0.1', port: 1, localPort: 0 }),
        { code: 'ERR_INVALID_ARG_VALUE' }
      );
      client.destroy();
    }
    {
      const bound = new net.BoundSocket({ host: '127.0.0.1', port: 0 });
      const client = new net.Socket({ handle: bound });
      throws(
        () =>
          client.connect({
            host: '127.0.0.1',
            port: 1,
            localAddress: '127.0.0.1',
          }),
        { code: 'ERR_INVALID_ARG_VALUE' }
      );
      client.destroy();
    }
  },
};

// A refused connection is reported as Node's errno error, so code that switches
// on err.code (such as the Emscripten node sockets backend, which maps it to an
// errno) sees ECONNREFUSED rather than a generic failure.
export const testNetConnectRefused = {
  async test() {
    const events = [];
    const { promise, resolve } = Promise.withResolvers();
    const socket = net.connect({ host: '127.0.0.1', port: 1 });
    socket.on('connectionAttemptFailed', (host, port, family, err) =>
      events.push(['connectionAttemptFailed', host, port, family, err.code])
    );
    socket.on('connect', () => events.push(['connect']));
    socket.on('error', (err) => events.push(['error', err]));
    socket.on('close', (hadError) => {
      events.push(['close', hadError]);
      resolve();
    });
    await promise;

    deepStrictEqual(
      events.map((e) => e[0]),
      ['connectionAttemptFailed', 'error', 'close']
    );
    deepStrictEqual(events[0], [
      'connectionAttemptFailed',
      '127.0.0.1',
      1,
      4,
      'ECONNREFUSED',
    ]);
    const err = events[1][1];
    ok(err instanceof Error);
    strictEqual(err.name, 'Error');
    strictEqual(String(err), 'Error: connect ECONNREFUSED 127.0.0.1:1');
    strictEqual(err.message, 'connect ECONNREFUSED 127.0.0.1:1');
    strictEqual(err.code, 'ECONNREFUSED');
    strictEqual(err.errno, -111);
    strictEqual(err.syscall, 'connect');
    strictEqual(err.address, '127.0.0.1');
    strictEqual(err.port, 1);
    deepStrictEqual(events[2], ['close', true]);
    strictEqual(socket.connecting, false);
    strictEqual(socket.destroyed, true);
  },
};

// A refused connection to a host name, which the platform resolves itself,
// reports the attempt once its outcome shows one was made.
export const testNetConnectRefusedHostname = {
  async test() {
    const events = [];
    const { promise, resolve } = Promise.withResolvers();
    const socket = net.connect({ host: 'localhost', port: 1 });
    for (const name of [
      'connectionAttempt',
      'connectionAttemptFailed',
      'lookup',
    ]) {
      socket.on(name, () => events.push(name));
    }
    socket.on('error', (err) => {
      events.push('error');
      resolve(err);
    });
    const err = await promise;
    deepStrictEqual(events, [
      'connectionAttempt',
      'connectionAttemptFailed',
      'error',
    ]);
    strictEqual(err.code, 'ECONNREFUSED');
    strictEqual(err.address, 'localhost');
    strictEqual(err.port, 1);
  },
};

// A connection the peer resets is reported as Node's read ECONNRESET rather
// than a generic failure or a clean end.
export const testNetConnectionReset = {
  async test(_, env) {
    const socket = net.connect({
      host: env.SIDECAR_HOSTNAME,
      port: env.RESET_SERVER_PORT,
    });
    await once(socket, 'connect');
    const events = [];
    const { promise, resolve } = Promise.withResolvers();
    socket.on('end', () => events.push(['end']));
    socket.on('error', (err) => events.push(['error', err]));
    socket.on('close', (hadError) => {
      events.push(['close', hadError]);
      resolve();
    });
    socket.resume();
    socket.write('x');
    await promise;
    deepStrictEqual(
      events.map((e) => e[0]),
      ['error', 'close']
    );
    const err = events[0][1];
    ok(err instanceof Error);
    strictEqual(String(err), 'Error: read ECONNRESET');
    strictEqual(err.code, 'ECONNRESET');
    strictEqual(err.errno, -104);
    strictEqual(err.syscall, 'read');
    deepStrictEqual(events[1], ['close', true]);
  },
};

// A write to a connection the peer has reset fails as Node's write error.
export const testNetConnectionResetWrite = {
  async test(_, env) {
    const socket = net.connect({
      host: env.SIDECAR_HOSTNAME,
      port: env.RESET_SERVER_PORT,
      allowHalfOpen: true,
    });
    // Paused before it connects, the socket never starts reading, so only the
    // write can observe the reset.
    socket.pause();
    await once(socket, 'connect');
    let err;
    socket.on('error', (e) => (err ??= e));
    // Keep writing until one observes the reset, however long it takes to
    // arrive.
    while (err === undefined) {
      socket.write('x');
      await scheduler.wait(10);
    }
    ok(['ECONNRESET', 'EPIPE'].includes(err.code), String(err));
    strictEqual(String(err), `Error: write ${err.code}`);
    strictEqual(err.syscall, 'write');
  },
};

// A host that does not resolve is reported as Node's getaddrinfo error:
// ENOTFOUND from a resolver, EAI_AGAIN where the sandbox has no resolver.
export const testNetConnectNotFound = {
  async test() {
    const { promise, resolve } = Promise.withResolvers();
    const socket = net.connect({ host: 'something.invalid', port: 80 });
    const events = [];
    for (const name of [
      'connectionAttempt',
      'connectionAttemptFailed',
      'lookup',
      'error',
    ]) {
      socket.on(name, () => events.push(name));
    }
    const lookupFn = mock.fn();
    socket.on('lookup', lookupFn);
    socket.on('error', resolve);
    const err = await promise;
    deepStrictEqual(events, ['lookup', 'error']);
    ok(['ENOTFOUND', 'EAI_AGAIN'].includes(err.code), err.message);
    strictEqual(
      String(err),
      `Error: getaddrinfo ${err.code} something.invalid`
    );
    strictEqual(err.message, `getaddrinfo ${err.code} something.invalid`);
    strictEqual(err.errno, err.code === 'ENOTFOUND' ? -3008 : -3001);
    strictEqual(err.syscall, 'getaddrinfo');
    strictEqual(err.hostname, 'something.invalid');
    strictEqual(lookupFn.mock.callCount(), 1);
    deepStrictEqual(lookupFn.mock.calls[0].arguments, [
      err,
      undefined,
      undefined,
      'something.invalid',
    ]);
  },
};

export const testNetReconnect = {
  async test(ctrl, env) {
    const { promise, resolve } = Promise.withResolvers();
    const N = 50;
    const client = net.connect(env.RECONNECT_SERVER_PORT, env.SIDECAR_HOSTNAME);

    client.setEncoding('UTF8');

    const onDataFn = mock.fn((chunk) => {
      strictEqual(chunk, 'hello\r\n');
      client.end();
    });
    client.on('data', onDataFn);

    const endFn = mock.fn(() => {});
    client.on('end', endFn);

    const closeFn = mock.fn((had_error) => {
      strictEqual(had_error, false);
      if (closeFn.mock.callCount() < N) {
        client.connect(env.RECONNECT_SERVER_PORT, env.SIDECAR_HOSTNAME); // reconnect
      } else {
        resolve();
      }
    });
    client.on('close', closeFn);

    await promise;
    strictEqual(closeFn.mock.callCount(), N + 1);
    strictEqual(onDataFn.mock.callCount(), N + 1);
    strictEqual(endFn.mock.callCount(), N + 1);
  },
};

// test/parallel/test-net-remote-address-port.js
// test/parallel/test-net-remote-address.js
export const testNetRemoteAddress = {
  async test(ctrl, env, ctx) {
    const { promise, resolve } = Promise.withResolvers();
    const c = net.connect(env.SERVER_PORT, env.SIDECAR_HOSTNAME);
    c.on('connect', () => {
      strictEqual(c.remoteAddress, env.SIDECAR_HOSTNAME);
      strictEqual(c.remotePort, parseInt(env.SERVER_PORT));
      resolve();
    });
    await promise;
  },
};

// test/parallel/test-net-socket-connect-invalid-autoselectfamily.js
export const testSocketConnectInvalidAutoselectFamily = {
  async test() {
    throws(
      () => {
        net.connect({ port: 8080, autoSelectFamily: 'INVALID' });
      },
      { code: 'ERR_INVALID_ARG_TYPE' }
    );
  },
};

// test/parallel/test-net-socket-connect-invalid-autoselectfamilyattempttimeout.js
export const testSocketConnectInvalidAutoselectFamilyTimeout = {
  async test() {
    for (const autoSelectFamilyAttemptTimeout of [-10, 0]) {
      throws(
        () => {
          net.connect({
            port: 8080,
            autoSelectFamily: true,
            autoSelectFamilyAttemptTimeout,
          });
        },
        { code: 'ERR_OUT_OF_RANGE' }
      );

      throws(
        () => {
          net.setDefaultAutoSelectFamilyAttemptTimeout(
            autoSelectFamilyAttemptTimeout
          );
        },
        { code: 'ERR_OUT_OF_RANGE' }
      );
    }

    // Check the default value of autoSelectFamilyAttemptTimeout is 10
    // if passed number is less than 10
    for (const autoSelectFamilyAttemptTimeout of [1, 9]) {
      net.setDefaultAutoSelectFamilyAttemptTimeout(
        autoSelectFamilyAttemptTimeout
      );
      strictEqual(net.getDefaultAutoSelectFamilyAttemptTimeout(), 10);
    }
  },
};

// test/parallel/test-net-socket-connect-without-cb.js
export const testNetSocketConnectWithoutCb = {
  async test(ctrl, env) {
    const { promise, resolve } = Promise.withResolvers();
    const client = new net.Socket();
    client.on('connect', resolve);
    client.connect(env.SERVER_PORT, env.SIDECAR_HOSTNAME);
    await promise;
  },
};

// test/parallel/test-net-socket-connecting.js
export const testNetSocketConnecting = {
  async test(ctrl, env) {
    const { promise, resolve } = Promise.withResolvers();
    const client = net.connect(env.SERVER_PORT, env.SIDECAR_HOSTNAME, () => {
      strictEqual(client.connecting, false);

      // Legacy getter
      strictEqual(client._connecting, false);
      resolve();
    });
    strictEqual(client.connecting, true);

    // Legacy getter
    strictEqual(client._connecting, true);
    await promise;
  },
};

// test/parallel/test-net-socket-ready-without-cb.js
export const testNetSocketReadyWithoutCb = {
  async test(ctrl, env) {
    const { promise, resolve } = Promise.withResolvers();
    const client = new net.Socket();
    client.on('ready', resolve);
    client.connect(env.SERVER_PORT, env.SIDECAR_HOSTNAME);
    await promise;
  },
};

// test/parallel/test-net-socket-reset-send.js
export const testNetSocketResetSend = {
  async test(ctrl, env) {
    const { promise, resolve, reject } = Promise.withResolvers();
    const conn = net.createConnection(env.SERVER_PORT, env.SIDECAR_HOSTNAME);
    conn.on('connect', () => {
      strictEqual(conn, conn.resetAndDestroy().destroy());
      conn.on('error', reject);

      conn.write(Buffer.from('fzfzfzfzfz'), (err) => {
        strictEqual(err.code, 'ERR_STREAM_DESTROYED');
        strictEqual(err.name, 'Error');
        strictEqual(
          err.message,
          'Cannot call write after a stream was destroyed'
        );
        resolve();
      });
    });
    await promise;
  },
};

// test/parallel/test-net-socket-timeout.js
export const testNetSocketTimeout = {
  async test(ctrl, env) {
    // Verify that invalid delays throw
    const s = new net.Socket();
    const nonNumericDelays = [
      '100',
      true,
      false,
      undefined,
      null,
      '',
      {},
      () => {},
      [],
    ];
    const badRangeDelays = [-0.001, -1, -Infinity, Infinity, NaN];
    const validDelays = [0, 0.001, 1, 1e6];
    const invalidCallbacks = [
      1,
      '100',
      true,
      false,
      null,
      {},
      [],
      Symbol('test'),
    ];

    for (let i = 0; i < nonNumericDelays.length; i++) {
      throws(
        () => {
          s.setTimeout(nonNumericDelays[i], () => {});
        },
        { code: 'ERR_INVALID_ARG_TYPE' },
        nonNumericDelays[i]
      );
    }

    for (let i = 0; i < badRangeDelays.length; i++) {
      throws(
        () => {
          s.setTimeout(badRangeDelays[i], () => {});
        },
        { code: 'ERR_OUT_OF_RANGE' },
        badRangeDelays[i]
      );
    }

    for (let i = 0; i < validDelays.length; i++) {
      s.setTimeout(validDelays[i], () => {});
    }

    for (let i = 0; i < invalidCallbacks.length; i++) {
      [0, 1].forEach((msec) =>
        throws(() => s.setTimeout(msec, invalidCallbacks[i]), {
          code: 'ERR_INVALID_ARG_TYPE',
          name: 'TypeError',
        })
      );
    }

    {
      const { promise, resolve, reject } = Promise.withResolvers();
      // A peer that stays silent: the idle timer must fire before anything
      // else (such as the peer's EOF) settles the socket.
      const socket = net.createConnection(
        env.ECHO_SERVER_PORT,
        env.SIDECAR_HOSTNAME
      );
      strictEqual(
        socket.setTimeout(1, () => {
          socket.destroy();
          strictEqual(
            socket.setTimeout(1, () =>
              reject(new Error('Should not have called setTimeout callback'))
            ),
            socket
          );
          resolve();
        }),
        socket
      );
      await promise;
    }
  },
};

// test/parallel/test-net-timeout-no-handle.js
export const testNetTimeoutNoHandle = {
  async test() {
    const { promise, resolve, reject } = Promise.withResolvers();
    const socket = new net.Socket();
    socket.setTimeout(50);

    socket.on('timeout', () => {
      strictEqual(socket._handle, null);
      resolve();
    });

    socket.on('connect', reject);

    // Since the timeout is unrefed, the code will exit without this
    setTimeout(() => {}, 200);
    await promise;
  },
};

// test/parallel/test-net-write-arguments.js
export const testNetWriteArguments = {
  async test() {
    const socket = net.Stream({ highWaterMark: 0 });

    throws(
      () => {
        socket.write(null);
      },
      {
        code: 'ERR_STREAM_NULL_VALUES',
        name: 'TypeError',
        message: 'May not write null values to stream',
      }
    );

    [true, false, undefined, 1, 1.0, +Infinity, -Infinity, [], {}].forEach(
      (value) => {
        const socket = net.Stream({ highWaterMark: 0 });
        // We need to check the callback since 'error' will only
        // be emitted once per instance.
        throws(
          () => {
            socket.write(value);
          },
          {
            code: 'ERR_INVALID_ARG_TYPE',
            name: 'TypeError',
          }
        );
      }
    );
  },
};

export const testSocketAddress = {
  test() {
    // Test constructor with default options
    const addr1 = new net.SocketAddress();
    strictEqual(addr1.address, '127.0.0.1');
    strictEqual(addr1.port, 0);
    strictEqual(addr1.family, 'ipv4');
    strictEqual(addr1.flowlabel, 0);

    // Test constructor with IPv4 options
    const addr2 = new net.SocketAddress({
      address: '192.168.1.1',
      port: 8080,
      family: 'ipv4',
    });
    strictEqual(addr2.address, '192.168.1.1');
    strictEqual(addr2.port, 8080);
    strictEqual(addr2.family, 'ipv4');
    strictEqual(addr2.flowlabel, 0);

    // Test constructor with IPv6 options
    const addr3 = new net.SocketAddress({
      address: '::1',
      port: 3000,
      family: 'ipv6',
      flowlabel: 123,
    });
    strictEqual(addr3.address, '::1');
    strictEqual(addr3.port, 3000);
    strictEqual(addr3.family, 'ipv6');
    strictEqual(addr3.flowlabel, 123);

    // Test default IPv6 address
    const addr4 = new net.SocketAddress({ family: 'ipv6' });
    strictEqual(addr4.address, '::');
    strictEqual(addr4.family, 'ipv6');

    // Test toJSON method
    const addr5 = new net.SocketAddress({
      address: '10.0.0.1',
      port: 9000,
      family: 'ipv4',
    });
    const json = addr5.toJSON();
    strictEqual(json.address, '10.0.0.1');
    strictEqual(json.port, 9000);
    strictEqual(json.family, 'ipv4');
    strictEqual(json.flowlabel, 0);

    // Test isSocketAddress static method
    ok(net.SocketAddress.isSocketAddress(addr1));
    ok(net.SocketAddress.isSocketAddress(addr2));
    ok(!net.SocketAddress.isSocketAddress({}));
    ok(!net.SocketAddress.isSocketAddress(null));
    ok(!net.SocketAddress.isSocketAddress('string'));

    // Test parse static method with IPv4
    const parsed1 = net.SocketAddress.parse('192.168.1.100:8080');
    ok(parsed1);
    strictEqual(parsed1.address, '192.168.1.100');
    strictEqual(parsed1.port, 8080);
    strictEqual(parsed1.family, 'ipv4');

    // Test parse static method with IPv6
    const parsed2 = net.SocketAddress.parse('[::1]:3000');
    ok(parsed2);
    strictEqual(parsed2.address, '::1');
    strictEqual(parsed2.port, 3000);
    strictEqual(parsed2.family, 'ipv6');

    // Test parse with invalid input
    strictEqual(net.SocketAddress.parse('invalid'), undefined);
    strictEqual(net.SocketAddress.parse(''), undefined);

    // Test constructor validation - invalid family
    throws(() => new net.SocketAddress({ family: 'invalid' }), {
      code: 'ERR_INVALID_ARG_VALUE',
    });

    // Test constructor validation - invalid IPv4 address
    throws(
      () =>
        new net.SocketAddress({
          address: '300.300.300.300',
          family: 'ipv4',
        }),
      {
        code: 'ERR_INVALID_ADDRESS',
      }
    );

    // Test constructor validation - invalid IPv6 address
    throws(
      () =>
        new net.SocketAddress({
          address: 'invalid::ipv6',
          family: 'ipv6',
        }),
      {
        code: 'ERR_INVALID_ADDRESS',
      }
    );

    // Test constructor validation - invalid port
    throws(() => new net.SocketAddress({ port: -1 }), {
      code: 'ERR_SOCKET_BAD_PORT',
    });

    throws(() => new net.SocketAddress({ port: 65536 }), {
      code: 'ERR_SOCKET_BAD_PORT',
    });

    // Test family case insensitive
    const addr6 = new net.SocketAddress({ family: 'IPv4' });
    strictEqual(addr6.family, 'ipv4');

    const addr7 = new net.SocketAddress({ family: 'IPv6' });
    strictEqual(addr7.family, 'ipv6');

    // Test port type coercion
    const addr8 = new net.SocketAddress({ port: '8080' });
    console.log(typeof addr8.port);
    strictEqual(addr8.port, 8080);
  },
};

export const testBlockList = {
  test() {
    // Test BlockList constructor and static methods
    const bl = new net.BlockList();
    ok(net.BlockList.isBlockList(bl));
    ok(!net.BlockList.isBlockList({}));
    ok(!net.BlockList.isBlockList(null));

    // Test addAddress with IPv4
    bl.addAddress('192.168.1.1');
    bl.addAddress('10.0.0.1', 'ipv4');

    // Test check method with IPv4 addresses
    ok(bl.check('192.168.1.1'));
    ok(bl.check('10.0.0.1', 'ipv4'));
    ok(!bl.check('192.168.1.2'));
    ok(!bl.check('192.168.1.1', 'ipv6'));

    // Test addAddress with IPv6
    bl.addAddress('2001:db8::1', 'ipv6');
    ok(bl.check('2001:db8::1', 'ipv6'));
    ok(!bl.check('2001:db8::2', 'ipv6'));

    // Test addAddress with SocketAddress
    const addr1 = new net.SocketAddress({ address: '172.16.0.1', port: 80 });
    bl.addAddress(addr1);
    ok(bl.check(addr1));
    ok(bl.check('172.16.0.1'));

    // Test addRange with IPv4
    bl.addRange('192.168.2.1', '192.168.2.10');
    ok(bl.check('192.168.2.1'));
    ok(bl.check('192.168.2.5'));
    ok(bl.check('192.168.2.10'));
    ok(!bl.check('192.168.2.11'));
    ok(!bl.check('192.168.1.255'));

    // Test addRange with IPv6
    bl.addRange('2001:db8::10', '2001:db8::20', 'ipv6');
    ok(bl.check('2001:db8::15', 'ipv6'));
    ok(bl.check('2001:db8::10', 'ipv6'));
    ok(bl.check('2001:db8::20', 'ipv6'));
    ok(!bl.check('2001:db8::21', 'ipv6'));

    // Test addRange with SocketAddress
    const startAddr = new net.SocketAddress({
      address: '172.16.1.1',
      port: 80,
    });
    const endAddr = new net.SocketAddress({ address: '172.16.1.5', port: 80 });
    bl.addRange(startAddr, endAddr);
    ok(bl.check('172.16.1.3'));
    ok(!bl.check('172.16.1.6'));

    // Test addSubnet with IPv4
    bl.addSubnet('10.1.0.0', 24);
    ok(bl.check('10.1.0.1'));
    ok(bl.check('10.1.0.255'));
    ok(!bl.check('10.1.1.1'));

    // Test addSubnet with IPv6
    bl.addSubnet('2001:db8::', 32, 'ipv6');
    ok(bl.check('2001:db8::1', 'ipv6'));
    ok(bl.check('2001:db8:ffff::1', 'ipv6'));
    ok(!bl.check('2001:db9::1', 'ipv6'));

    // Test addSubnet with SocketAddress
    const subnetAddr = new net.SocketAddress({
      address: '172.17.0.0',
      port: 80,
    });
    bl.addSubnet(subnetAddr, 16);
    ok(bl.check('172.17.1.1'));
    ok(bl.check('172.17.255.255'));
    ok(!bl.check('172.18.0.1'));

    // Test rules getter
    const rules = bl.rules;
    ok(Array.isArray(rules));
    ok(rules.length > 0);
    ok(rules.some((rule) => rule.includes('Address: IPv4 192.168.1.1')));
    ok(
      rules.some((rule) =>
        rule.includes('Range: IPv4 192.168.2.1-192.168.2.10')
      )
    );
    ok(rules.some((rule) => rule.includes('Subnet: IPv4 10.1.0.0/24')));

    // Test toJSON
    const json = bl.toJSON();
    ok(Array.isArray(json));
    deepStrictEqual(json, rules);

    // Test fromJSON
    const bl2 = new net.BlockList();
    bl2.fromJSON(['Address: IPv4 203.0.113.1', 'Subnet: IPv4 198.51.100.0/24']);
    ok(bl2.check('203.0.113.1'));
    ok(bl2.check('198.51.100.100'));
    ok(!bl2.check('203.0.113.2'));

    // Test error cases
    throws(() => bl.addAddress(123), {
      code: 'ERR_INVALID_ARG_TYPE',
    });

    throws(() => bl.addAddress('invalid.ip'), {
      code: 'ERR_INVALID_IP_ADDRESS',
    });

    throws(() => bl.addAddress('192.168.1.1', 'invalid'), {
      code: 'ERR_INVALID_ARG_VALUE',
    });

    throws(() => bl.addRange('192.168.1.10', '192.168.1.1'), {
      code: 'ERR_INVALID_ARG_VALUE',
    });

    throws(() => bl.addSubnet('192.168.1.0', 33), {
      code: 'ERR_OUT_OF_RANGE',
    });

    throws(() => bl.addSubnet('192.168.1.0', -1), {
      code: 'ERR_OUT_OF_RANGE',
    });

    // Test IPv4-mapped IPv6 addresses
    bl.addAddress('192.168.10.1');
    ok(bl.check('::ffff:192.168.10.1', 'ipv6'));

    bl.addRange('192.168.11.1', '192.168.11.10');
    ok(bl.check('::ffff:192.168.11.5', 'ipv6'));

    bl.addSubnet('192.168.12.0', 24);
    ok(bl.check('::ffff:192.168.12.100', 'ipv6'));
  },
};

// Addresses are compared by value, not by spelling.
export const testBlockListAddressComparison = {
  test() {
    // IPv4 addresses at or above 128.0.0.0 order correctly.
    const v4 = new net.BlockList();
    v4.addRange('10.0.0.0', '200.0.0.0');
    ok(v4.check('10.0.0.0'));
    ok(v4.check('150.0.0.0'));
    ok(v4.check('200.0.0.0'));
    ok(!v4.check('9.255.255.255'));
    ok(!v4.check('200.0.0.1'));
    ok(!v4.check('255.255.255.255'));
    throws(() => v4.addRange('200.0.0.0', '10.0.0.0'), {
      code: 'ERR_INVALID_ARG_VALUE',
    });
    v4.addSubnet('224.0.0.0', 4);
    ok(v4.check('239.255.255.255'));
    ok(!v4.check('240.0.0.0'));

    // A /0 covers everything, a /32 or /128 exactly one address.
    const all = new net.BlockList();
    all.addSubnet('0.0.0.0', 0);
    all.addSubnet('::', 0, 'ipv6');
    ok(all.check('255.255.255.255'));
    ok(all.check('ffff::', 'ipv6'));
    const one = new net.BlockList();
    one.addSubnet('10.0.0.1', 32);
    one.addSubnet('2001:db8::1', 128, 'ipv6');
    ok(one.check('10.0.0.1'));
    ok(!one.check('10.0.0.0'));
    ok(one.check('2001:db8::1', 'ipv6'));
    ok(!one.check('2001:db8::2', 'ipv6'));

    // Equivalent IPv6 spellings match, while the rule keeps its spelling.
    const v6 = new net.BlockList();
    v6.addAddress('2001:DB8::1', 'ipv6');
    ok(v6.check('2001:db8:0:0:0:0:0:1', 'ipv6'));
    ok(v6.check('2001:0db8::0001', 'ipv6'));
    ok(!v6.check('2001:db8::2', 'ipv6'));
    deepStrictEqual(v6.rules, ['Address: IPv6 2001:DB8::1']);

    // IPv4 rules match an IPv4-mapped IPv6 address however it is written.
    const mapped = new net.BlockList();
    mapped.addAddress('192.168.10.1');
    mapped.addRange('192.168.11.1', '192.168.11.10');
    mapped.addSubnet('192.168.12.0', 24);
    ok(mapped.check('::FFFF:192.168.10.1', 'ipv6'));
    ok(mapped.check('::ffff:c0a8:a01', 'ipv6'));
    ok(mapped.check('0:0:0:0:0:ffff:192.168.11.5', 'ipv6'));
    ok(mapped.check('::ffff:c0a8:c64', 'ipv6'));
    ok(!mapped.check('::ffff:192.168.10.2', 'ipv6'));
    // An embedded IPv4 address that is not IPv4-mapped is not an IPv4 address.
    ok(!mapped.check('64:ff9b::192.168.10.1', 'ipv6'));
    ok(!mapped.check('::192.168.10.1', 'ipv6'));

    // IPv6 rules accept and match embedded dotted-quad notation.
    const embedded = new net.BlockList();
    embedded.addAddress('64:ff9b::192.168.10.1', 'ipv6');
    embedded.addSubnet('::ffff:10.0.0.0', 104, 'ipv6');
    ok(embedded.check('64:ff9b::c0a8:a01', 'ipv6'));
    ok(embedded.check('::ffff:10.1.2.3', 'ipv6'));
    ok(embedded.check('::ffff:a01:203', 'ipv6'));
    ok(!embedded.check('::ffff:11.0.0.0', 'ipv6'));
    deepStrictEqual(embedded.rules, [
      'Address: IPv6 64:ff9b::192.168.10.1',
      'Subnet: IPv6 ::ffff:10.0.0.0/104',
    ]);

    // Rules survive a round trip through toJSON/fromJSON.
    const copy = new net.BlockList();
    copy.fromJSON(embedded.toJSON());
    deepStrictEqual(copy.rules, embedded.rules);
    const copy2 = new net.BlockList();
    copy2.fromJSON([
      'Range: IPv6 ::ffff:10.0.0.1-::ffff:10.0.0.9',
      'Address: IPv6 ffff:ffff:ffff:ffff:ffff:ffff:255.255.255.255',
    ]);
    ok(copy2.check('::ffff:10.0.0.5', 'ipv6'));
    ok(!copy2.check('::ffff:10.0.0.10', 'ipv6'));
    ok(copy2.check('ffff:ffff:ffff:ffff:ffff:ffff:ffff:ffff', 'ipv6'));

    // A zone takes no part in matching, so appending one cannot evade a rule.
    const zoned = new net.BlockList();
    zoned.addAddress('fe80::1', 'ipv6');
    zoned.addSubnet('fe80:1::', 32, 'ipv6');
    zoned.addRange('fe80:2::1', 'fe80:2::9', 'ipv6');
    zoned.addAddress('10.0.0.1');
    ok(zoned.check('fe80::1%eth0', 'ipv6'));
    ok(!zoned.check('fe80::%eth0', 'ipv6'));
    ok(zoned.check('fe80:1::5%eth0', 'ipv6'));
    ok(zoned.check('fe80:2::5%eth0', 'ipv6'));
    ok(zoned.check('::ffff:10.0.0.1%eth0.1', 'ipv6'));
    ok(!zoned.check('::ffff:10.0.0.2%10.0.0.1', 'ipv6'));
    zoned.addAddress('fe80::2%eth0', 'ipv6');
    ok(zoned.check('fe80::2', 'ipv6'));
    ok(zoned.check('fe80::2%eth1', 'ipv6'));
    deepStrictEqual(zoned.rules.at(-1), 'Address: IPv6 fe80::2%eth0');
  },
};
