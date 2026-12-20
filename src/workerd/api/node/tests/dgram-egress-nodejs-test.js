// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Comprehensive Node.js `node:dgram` test suite (modelled on Node.js
// test/parallel/test-dgram-*.js) exercising real UDP sockets behind
// the `udp_egress` compatibility flag.

import {
  ok,
  strictEqual,
  notStrictEqual,
  deepStrictEqual,
  throws,
  doesNotThrow,
} from 'node:assert';
import { Buffer } from 'node:buffer';
import dc from 'node:diagnostics_channel';
import dgram, { Socket, createSocket } from 'node:dgram';
import dns from 'node:dns';
import { EventEmitter, once } from 'node:events';
import { BlockList } from 'node:net';

function waitForClose(socket) {
  return new Promise((resolve) => {
    socket.close(resolve);
  });
}

function sendAsync(socket, ...args) {
  return new Promise((resolve, reject) => {
    socket.send(...args, (err, bytes) => {
      if (err) reject(err);
      else resolve(bytes);
    });
  });
}

function sendAndReceive(socket, msg, port, host) {
  const recv = once(socket, 'message');
  const sent = sendAsync(socket, msg, port, host);
  return Promise.all([sent, recv]).then(([bytes, [data, rinfo]]) => ({
    bytes,
    data,
    rinfo,
  }));
}

// Modelled on test-dgram-create-socket-type, test-dgram-diagnostics-channel.
export const testCreateSocketAndDiagnostics = {
  async test() {
    strictEqual(dgram.Socket, Socket);
    strictEqual(dgram.createSocket, createSocket);

    const published = [];
    const onPublish = (message) => published.push(message);
    dc.subscribe('udp.socket', onPublish);
    try {
      const s4 = createSocket('udp4');
      ok(s4 instanceof Socket);
      ok(s4 instanceof EventEmitter);
      strictEqual(published.length, 1);
      strictEqual(published[0].socket, s4);
      await waitForClose(s4);

      const s6 = createSocket({ type: 'udp6' });
      ok(s6 instanceof Socket);
      strictEqual(published.length, 2);
      strictEqual(published[1].socket, s6);
      await waitForClose(s6);

      // Direct `new Socket(...)` and subclassing.
      class CustomSocket extends Socket {}
      const custom = new CustomSocket('udp4');
      ok(custom instanceof CustomSocket);
      ok(custom instanceof Socket);
      await waitForClose(custom);

      // Message listener passed to createSocket.
      const listener = () => {
        // listener callback
      };
      const withListener = createSocket('udp4', listener);
      strictEqual(withListener.listenerCount('message'), 1);
      await waitForClose(withListener);

      // Non-function 2nd arg is ignored in Node.js.
      const ignoredListener = createSocket('udp4', 'not-a-function');
      strictEqual(ignoredListener.listenerCount('message'), 0);
      await waitForClose(ignoredListener);
    } finally {
      dc.unsubscribe('udp.socket', onPublish);
    }

    // Bad socket types -> ERR_SOCKET_BAD_TYPE.
    for (const badType of [
      undefined,
      null,
      '',
      'udp',
      'udp5',
      'tcp4',
      123,
      {},
      { type: 'invalid' },
      { type: 4 },
    ]) {
      throws(() => createSocket(badType), { code: 'ERR_SOCKET_BAD_TYPE' });
      throws(() => new Socket(badType), { code: 'ERR_SOCKET_BAD_TYPE' });
    }

    // Invalid option values.
    throws(() => createSocket({ type: 'udp4', lookup: 'not-a-fn' }), {
      code: 'ERR_INVALID_ARG_TYPE',
    });
    throws(() => createSocket({ type: 'udp4', signal: {} }), {
      code: 'ERR_INVALID_ARG_TYPE',
    });
    throws(() => createSocket({ type: 'udp4', recvBufferSize: '1024' }), {
      code: 'ERR_INVALID_ARG_TYPE',
    });
    throws(() => createSocket({ type: 'udp4', sendBufferSize: 1.5 }), {
      code: 'ERR_OUT_OF_RANGE',
    });
    throws(() => createSocket({ type: 'udp4', recvBufferSize: -1 }), {
      code: 'ERR_OUT_OF_RANGE',
    });
    throws(() => createSocket({ type: 'udp4', sendBlockList: {} }), {
      code: 'ERR_INVALID_ARG_TYPE',
    });
    throws(() => createSocket({ type: 'udp4', receiveBlockList: {} }), {
      code: 'ERR_INVALID_ARG_TYPE',
    });
  },
};

// Modelled on test-dgram-bind, test-dgram-bind-default-address,
// test-dgram-bind-shared-ports, test-dgram-bind-error-repeat, test-dgram-address.
export const testBindAndAddress = {
  async test() {
    // address() before bind throws EBADF.
    const unbound = createSocket('udp4');
    throws(() => unbound.address(), {
      code: 'EBADF',
      syscall: 'getsockname',
    });

    // bind() with no args defaults to 0.0.0.0 for udp4.
    const listeningP = once(unbound, 'listening');
    strictEqual(unbound.bind(), unbound);
    await listeningP;
    const addr4 = unbound.address();
    strictEqual(addr4.address, '0.0.0.0');
    strictEqual(addr4.family, 'IPv4');
    ok(typeof addr4.port === 'number' && addr4.port > 0);

    // Calling bind() twice throws ERR_SOCKET_ALREADY_BOUND.
    throws(() => unbound.bind(), { code: 'ERR_SOCKET_ALREADY_BOUND' });
    await waitForClose(unbound);

    // address() / bind() after close throws ERR_SOCKET_DGRAM_NOT_RUNNING.
    throws(() => unbound.address(), { code: 'ERR_SOCKET_DGRAM_NOT_RUNNING' });
    throws(() => unbound.bind(), { code: 'ERR_SOCKET_DGRAM_NOT_RUNNING' });

    // Default bind address for udp6 is '::'.
    const s6 = createSocket('udp6');
    await new Promise((resolve) => s6.bind(resolve));
    const addr6 = s6.address();
    strictEqual(addr6.address, '::');
    strictEqual(addr6.family, 'IPv6');
    ok(addr6.port > 0);
    await waitForClose(s6);

    // Bind with options object and callback.
    const sOpt = createSocket('udp4');
    await new Promise((resolve) =>
      sOpt.bind({ port: 0, address: '127.0.0.1' }, resolve)
    );
    strictEqual(sOpt.address().address, '127.0.0.1');
    strictEqual(sOpt.address().family, 'IPv4');
    ok(sOpt.address().port > 0);

    // Bind conflict without reusePort -> EADDRINUSE; then re-bind succeeds
    // (test-dgram-bind-error-repeat).
    const conflict = createSocket('udp4');
    const conflictErrP = once(conflict, 'error');
    conflict.bind(sOpt.address().port, '127.0.0.1');
    const [conflictErr] = await conflictErrP;
    strictEqual(conflictErr.code, 'EADDRINUSE');
    strictEqual(conflictErr.syscall, 'bind');
    strictEqual(conflictErr.port, sOpt.address().port);

    // Socket can still bind to another port after failed bind!
    await new Promise((resolve) => conflict.bind(0, '127.0.0.1', resolve));
    notStrictEqual(conflict.address().port, sOpt.address().port);
    await waitForClose(conflict);
    await waitForClose(sOpt);

    // reusePort: true allows two sockets to share the same port.
    const shared1 = createSocket({ type: 'udp4', reusePort: true });
    const shared2 = createSocket({ type: 'udp4', reusePort: true });
    await new Promise((resolve) => shared1.bind(0, '127.0.0.1', resolve));
    const sharedPort = shared1.address().port;
    await new Promise((resolve) =>
      shared2.bind(sharedPort, '127.0.0.1', resolve)
    );
    strictEqual(shared2.address().port, sharedPort);
    await waitForClose(shared1);
    await waitForClose(shared2);

    // Family mismatch on bind emits EINVAL and resets state for re-bind.
    const mismatch4 = createSocket('udp4');
    const err4P = once(mismatch4, 'error');
    mismatch4.bind(0, '::1');
    const [err4] = await err4P;
    strictEqual(err4.code, 'EINVAL');
    strictEqual(err4.syscall, 'bind');
    await new Promise((resolve) => mismatch4.bind(0, '127.0.0.1', resolve));
    strictEqual(mismatch4.address().address, '127.0.0.1');
    await waitForClose(mismatch4);

    const mismatch6 = createSocket('udp6');
    const err6P = once(mismatch6, 'error');
    mismatch6.bind(0, '127.0.0.1');
    const [err6] = await err6P;
    strictEqual(err6.code, 'EINVAL');
    await waitForClose(mismatch6);

    // Non-local bind addresses emit EADDRNOTAVAIL with undefined port
    // (modelled on test-dgram-error-message-address).
    const nonLocal4 = createSocket('udp4');
    const nlErr4P = once(nonLocal4, 'error');
    nonLocal4.bind(0, '1.1.1.1');
    const [nlErr4] = await nlErr4P;
    strictEqual(nlErr4.code, 'EADDRNOTAVAIL');
    strictEqual(nlErr4.address, '1.1.1.1');
    strictEqual(nlErr4.port, undefined);
    strictEqual(nlErr4.message, 'bind EADDRNOTAVAIL 1.1.1.1');
    await waitForClose(nonLocal4);

    const nonLocal6 = createSocket('udp6');
    const nlErr6P = once(nonLocal6, 'error');
    nonLocal6.bind(0, '111::1');
    const [nlErr6] = await nlErr6P;
    strictEqual(nlErr6.code, 'EADDRNOTAVAIL');
    strictEqual(nlErr6.address, '111::1');
    strictEqual(nlErr6.port, undefined);
    strictEqual(nlErr6.message, 'bind EADDRNOTAVAIL 111::1');
    await waitForClose(nonLocal6);

    // bind({ fd }) throws ERR_INVALID_FD_TYPE; bad address types throw ERR_INVALID_ARG_TYPE.
    const sFd = createSocket('udp4');
    throws(() => sFd.bind({ fd: 1 }), { code: 'ERR_INVALID_FD_TYPE' });
    throws(() => sFd.bind({ address: 123 }), { code: 'ERR_INVALID_ARG_TYPE' });
    throws(() => sFd.bind(0, 123), { code: 'ERR_INVALID_ARG_TYPE' });
    // Node wraps bind port via uint16 (65536 -> 0 = ephemeral).
    await new Promise((resolve) => sFd.bind({ port: 65536 }, resolve));
    ok(sFd.address().port > 0);
    await waitForClose(sFd);
  },
};

// Modelled on test-dgram-close, test-dgram-close-in-listening,
// test-dgram-close-is-not-callback, test-dgram-close-during-bind,
// test-dgram-close-signal, test-dgram-async-dispose.
export const testCloseSignalAndAsyncDispose = {
  async test() {
    // close() emits 'close' asynchronously and invokes callback.
    const s1 = createSocket('udp4');
    const order = [];
    s1.on('close', () => order.push('close-event'));
    const closedP = new Promise((resolve) => {
      strictEqual(
        s1.close(() => {
          order.push('close-cb');
          resolve();
        }),
        s1
      );
    });
    order.push('after-close-call');
    // Double close throws ERR_SOCKET_DGRAM_NOT_RUNNING.
    throws(() => s1.close(), { code: 'ERR_SOCKET_DGRAM_NOT_RUNNING' });
    await closedP;
    deepStrictEqual(order, ['after-close-call', 'close-event', 'close-cb']);

    // close() with non-function arg ignores it (test-dgram-close-is-not-callback).
    const s2 = createSocket('udp4');
    const s2Close = once(s2, 'close');
    doesNotThrow(() => s2.close('not-a-callback'));
    await s2Close;

    // close() inside 'listening' callback (test-dgram-close-in-listening).
    const s3 = createSocket('udp4');
    const s3Done = new Promise((resolve) => {
      s3.on('listening', () => {
        s3.close(resolve);
      });
    });
    s3.bind();
    await s3Done;

    // close() while async custom lookup bind is pending: must not emit 'listening'.
    let lookupCb;
    let listeningFired = false;
    const s4 = createSocket({
      type: 'udp4',
      lookup(_host, _family, cb) {
        lookupCb = cb;
      },
    });
    s4.on('listening', () => {
      listeningFired = true;
    });
    s4.bind(0, 'example.invalid');
    const s4Closed = once(s4, 'close');
    s4.close();
    await s4Closed;
    // Resolve lookup after close: must be ignored.
    lookupCb(null, '127.0.0.1', 4);
    await new Promise((resolve) => queueMicrotask(resolve));
    strictEqual(listeningFired, false);

    // AbortSignal: pre-aborted signal closes socket immediately.
    const preAborted = AbortSignal.abort();
    const s5 = createSocket({ type: 'udp4', signal: preAborted });
    await once(s5, 'close');
    throws(() => s5.close(), { code: 'ERR_SOCKET_DGRAM_NOT_RUNNING' });

    // AbortSignal: aborting later closes socket.
    const ac1 = new AbortController();
    const s6 = createSocket({ type: 'udp4', signal: ac1.signal });
    await new Promise((resolve) => s6.bind(resolve));
    const s6Closed = once(s6, 'close');
    ac1.abort();
    await s6Closed;

    // AbortSignal: closing before abort detaches listener cleanly.
    const ac2 = new AbortController();
    const s7 = createSocket({ type: 'udp4', signal: ac2.signal });
    await waitForClose(s7);
    doesNotThrow(() => ac2.abort());

    // Symbol.asyncDispose (test-dgram-async-dispose).
    const s8 = createSocket('udp4');
    let disposedClosed = false;
    s8.on('close', () => {
      disposedClosed = true;
    });
    await new Promise((resolve) => s8.bind(resolve));
    await s8[Symbol.asyncDispose]();
    strictEqual(disposedClosed, true);
    // Calling asyncDispose again on already-closed socket resolves cleanly.
    await s8[Symbol.asyncDispose]();
  },
};

// Modelled on test-dgram-bytes-length, test-dgram-empty-packet,
// test-dgram-msg-multi-buffer, test-dgram-send-typed-array,
// test-dgram-send-multi-buffer-copy, test-dgram-send-multi-string-array,
// test-dgram-send-empty-array, test-dgram-send-empty-buffer,
// test-dgram-send-offset-length, test-dgram-sendto.
export const testSendOverloadsAndDataTypes = {
  async test(_ctrl, env) {
    const host = env.SIDECAR_HOSTNAME;
    const port = Number(env.ECHO_IPV4_PORT);
    const socket = createSocket('udp4');

    try {
      // 1. ASCII string.
      const r1 = await sendAndReceive(socket, 'hello world', port, host);
      strictEqual(r1.bytes, 11);
      ok(Buffer.isBuffer(r1.data));
      strictEqual(r1.data.toString(), 'hello world');
      strictEqual(r1.rinfo.address, host);
      strictEqual(r1.rinfo.family, 'IPv4');
      strictEqual(r1.rinfo.port, port);
      strictEqual(r1.rinfo.size, 11);

      // 2. Multi-byte UTF-8 string (byte length != string length).
      const utf8 = 'héllo 🌍';
      const utf8Bytes = Buffer.byteLength(utf8);
      notStrictEqual(utf8Bytes, utf8.length);
      const r2 = await sendAndReceive(socket, utf8, port, host);
      strictEqual(r2.bytes, utf8Bytes);
      strictEqual(r2.data.toString('utf8'), utf8);
      strictEqual(r2.rinfo.size, utf8Bytes);

      // 3. Buffer with offset and length slicing.
      const sliceBuf = Buffer.from('0123456789abcdef');
      const recv3 = once(socket, 'message');
      const bytes3 = await sendAsync(socket, sliceBuf, 4, 6, port, host);
      const [data3] = await recv3;
      strictEqual(bytes3, 6);
      strictEqual(data3.toString(), '456789');

      // 4. String with offset and length slicing.
      const recv4 = once(socket, 'message');
      const bytes4 = await sendAsync(socket, 'abcdefghij', 2, 5, port, host);
      const [data4] = await recv4;
      strictEqual(bytes4, 5);
      strictEqual(data4.toString(), 'cdefg');

      // 5. TypedArrays (Uint8Array, Uint16Array, Int32Array, Float64Array)
      // and DataView with non-zero byteOffset.
      const backing = new ArrayBuffer(32);
      const fullView = new Uint8Array(backing);
      for (let i = 0; i < 32; i++) fullView[i] = i;

      const u8Sub = new Uint8Array(backing, 5, 7);
      const rU8 = await sendAndReceive(socket, u8Sub, port, host);
      strictEqual(rU8.bytes, 7);
      deepStrictEqual([...rU8.data], [5, 6, 7, 8, 9, 10, 11]);

      const i32Sub = new Int32Array(backing, 8, 3);
      const rI32 = await sendAndReceive(socket, i32Sub, port, host);
      strictEqual(rI32.bytes, 12);
      deepStrictEqual(
        [...rI32.data],
        [8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19]
      );

      const dvSub = new DataView(backing, 3, 5);
      const rDv = await sendAndReceive(socket, dvSub, port, host);
      strictEqual(rDv.bytes, 5);
      deepStrictEqual([...rDv.data], [3, 4, 5, 6, 7]);

      // TypedArray with explicit offset/length.
      const recv5 = once(socket, 'message');
      const bytes5 = await sendAsync(socket, dvSub, 1, 3, port, host);
      const [data5] = await recv5;
      strictEqual(bytes5, 3);
      deepStrictEqual([...data5], [4, 5, 6]);

      // 6. Multi-buffer array & multi-string array & mutating array immediately.
      const parts = [
        Buffer.from('foo-'),
        'bar-',
        new Uint8Array([98, 97, 122]), // 'baz'
      ];
      const recv6 = once(socket, 'message');
      const send6 = sendAsync(socket, parts, port, host);
      // Mutate caller's array immediately after send() returns.
      parts.length = 0;
      const [bytes6, [data6]] = await Promise.all([send6, recv6]);
      strictEqual(bytes6, 11);
      strictEqual(data6.toString(), 'foo-bar-baz');

      // 7. Empty datagrams: Buffer.alloc(0), '', [], slice of length 0.
      for (const emptyMsg of [Buffer.alloc(0), '', [], new Uint8Array(0)]) {
        const rEmpty = await sendAndReceive(socket, emptyMsg, port, host);
        strictEqual(rEmpty.bytes, 0);
        strictEqual(rEmpty.data.length, 0);
        strictEqual(rEmpty.rinfo.size, 0);
      }

      const recvEmptySlice = once(socket, 'message');
      const emptySliceBytes = await sendAsync(
        socket,
        Buffer.from('abc'),
        3,
        0,
        port,
        host
      );
      const [emptySliceData] = await recvEmptySlice;
      strictEqual(emptySliceBytes, 0);
      strictEqual(emptySliceData.length, 0);

      // 8. Legacy sendto(buf, offset, length, port, address, callback).
      const recvSendto = once(socket, 'message');
      const sendtoBytes = await new Promise((resolve, reject) => {
        socket.sendto(
          Buffer.from('__sendto__'),
          2,
          6,
          port,
          host,
          (err, bytes) => {
            if (err) reject(err);
            else resolve(bytes);
          }
        );
      });
      const [sendtoData] = await recvSendto;
      strictEqual(sendtoBytes, 6);
      strictEqual(sendtoData.toString(), 'sendto');
    } finally {
      await waitForClose(socket);
    }
  },
};

// Modelled on test-dgram-send-bad-arguments, test-dgram-send-invalid-msg-type,
// test-dgram-oob-buffer.
export const testSendValidationErrors = {
  async test(_ctrl, env) {
    const host = env.SIDECAR_HOSTNAME;
    const port = Number(env.ECHO_IPV4_PORT);
    const socket = createSocket('udp4');
    await new Promise((resolve) => socket.bind(resolve));

    try {
      // Invalid message types.
      for (const badMsg of [null, undefined, 123, true, {}, Symbol('x')]) {
        throws(() => socket.send(badMsg, port, host), {
          code: 'ERR_INVALID_ARG_TYPE',
        });
      }
      // Invalid element inside array.
      throws(() => socket.send([Buffer.from('ok'), 42], port, host), {
        code: 'ERR_INVALID_ARG_TYPE',
      });

      // Invalid ports (including 0 and '0'!) throw RangeError [ERR_SOCKET_BAD_PORT].
      for (const badPort of [0, '0', -1, 65536, 'abc', NaN, null, {}]) {
        throws(() => socket.send('hi', badPort, host), {
          name: 'RangeError',
          code: 'ERR_SOCKET_BAD_PORT',
        });
      }

      // Invalid address type.
      throws(() => socket.send('hi', port, 12345), {
        code: 'ERR_INVALID_ARG_TYPE',
      });

      // 4-arg send with non-function 4th arg is parsed as (buf, offset, len, port)
      // and fails offset bounds check (matching Node.js).
      throws(() => socket.send('hi', port, host, 'not-a-fn'), {
        code: 'ERR_BUFFER_OUT_OF_BOUNDS',
      });

      // Out-of-bounds offset / length.
      const buf = Buffer.from('abcd');
      throws(() => socket.send(buf, -1, 2, port, host), {
        code: 'ERR_BUFFER_OUT_OF_BOUNDS',
      });
      throws(() => socket.send(buf, 5, 1, port, host), {
        code: 'ERR_BUFFER_OUT_OF_BOUNDS',
      });
      throws(() => socket.send(buf, 2, 3, port, host), {
        code: 'ERR_BUFFER_OUT_OF_BOUNDS',
      });
      throws(() => socket.send(buf, 0, -1, port, host), {
        code: 'ERR_BUFFER_OUT_OF_BOUNDS',
      });
      // Non-function 6th callback is ignored in Node.js (matches test-dgram-send-bad-arguments).
      doesNotThrow(() =>
        socket.send(buf, 0, 2, Number(env.BLACKHOLE_PORT), host, 'not-a-fn')
      );

      // sendto validation.
      throws(() => socket.sendto(123, 0, 1, port, host), {
        code: 'ERR_INVALID_ARG_TYPE',
      });
      throws(() => socket.sendto(buf, 'bad', 1, port, host), {
        code: 'ERR_INVALID_ARG_TYPE',
      });
      throws(() => socket.sendto(buf, 0, 'bad', port, host), {
        code: 'ERR_INVALID_ARG_TYPE',
      });
      throws(() => socket.sendto(buf, 0, 2, 0, host), {
        code: 'ERR_SOCKET_BAD_PORT',
      });
      throws(() => socket.sendto(buf, 0, 2, port, 123), {
        code: 'ERR_INVALID_ARG_TYPE',
      });
    } finally {
      await waitForClose(socket);
    }

    // send() after close throws ERR_SOCKET_DGRAM_NOT_RUNNING.
    throws(() => socket.send('hi', port, host), {
      code: 'ERR_SOCKET_DGRAM_NOT_RUNNING',
    });
  },
};

// Modelled on test-dgram-implicit-bind, test-dgram-send-callback-recursive,
// test-dgram-send-queue.
export const testImplicitBindQueueAndRecursiveSend = {
  async test(_ctrl, env) {
    const host = env.SIDECAR_HOSTNAME;
    const port = Number(env.ECHO_IPV4_PORT);
    const blackholePort = Number(env.BLACKHOLE_PORT);

    // Implicit bind on send() emits 'listening' and flushes multiple queued sends.
    const socket = createSocket('udp4');
    let listeningCount = 0;
    socket.on('listening', () => {
      listeningCount++;
    });

    const received = [];
    const allReceived = new Promise((resolve) => {
      socket.on('message', (msg) => {
        received.push(msg.toString());
        if (received.length === 3) resolve();
      });
    });

    const s1 = sendAsync(socket, 'one', port, host);
    const s2 = sendAsync(socket, 'two', port, host);
    const s3 = sendAsync(socket, 'three', port, host);
    await Promise.all([s1, s2, s3, allReceived]);

    strictEqual(listeningCount, 1);
    deepStrictEqual([...received].sort(), ['one', 'three', 'two']);

    // Recursive send inside send callback (test-dgram-send-callback-recursive).
    const recReceived = [];
    const recDone = new Promise((resolve) => {
      socket.on('message', (msg) => {
        recReceived.push(msg.toString());
        if (recReceived.length === 4) resolve();
      });
    });
    let remaining = 4;
    function sendNext() {
      if (remaining === 0) return;
      const n = remaining--;
      socket.send(`rec-${n}`, port, host, (err) => {
        strictEqual(err, null);
        sendNext();
      });
    }
    sendNext();
    await recDone;
    strictEqual(recReceived.length, 4);

    // sendQueueSize / sendQueueCount track in-flight sends and drain to 0.
    const payload = Buffer.alloc(256, 0x41);
    const pending = [
      sendAsync(socket, payload, blackholePort, host),
      sendAsync(socket, payload, blackholePort, host),
    ];
    ok(socket.getSendQueueCount() >= 0);
    ok(socket.getSendQueueSize() >= 0);
    await Promise.all(pending);
    strictEqual(socket.getSendQueueCount(), 0);
    strictEqual(socket.getSendQueueSize(), 0);

    await waitForClose(socket);
  },
};

// Multi-peer unconnected socket, LRU flow caching (consistent source port),
// and multi-reply datagram stream.
export const testMultiPeerFlowCachingAndMultiReply = {
  async test(_ctrl, env) {
    const host = env.SIDECAR_HOSTNAME;
    const echo1 = Number(env.ECHO_IPV4_PORT);
    const echo2 = Number(env.ECHO_IPV4_2_PORT);
    const tagPort = Number(env.REPLY_TAG_PORT);
    const multiPort = Number(env.MULTI_REPLY_PORT);

    const socket = createSocket('udp4');
    try {
      // Talk to three different peers on one unconnected socket.
      const r1 = await sendAndReceive(socket, 'alpha', echo1, host);
      strictEqual(r1.data.toString(), 'alpha');
      strictEqual(r1.rinfo.port, echo1);

      const r2 = await sendAndReceive(socket, 'beta', echo2, host);
      strictEqual(r2.data.toString(), 's2:beta');
      strictEqual(r2.rinfo.port, echo2);

      const r3 = await sendAndReceive(socket, 'gamma', tagPort, host);
      strictEqual(r3.data.toString(), 'tag:gamma');
      strictEqual(r3.rinfo.port, tagPort);

      // Repeated sends to the same peer reuse the cached flow, preserving source port.
      const who1 = await sendAndReceive(socket, 'WHOAMI', tagPort, host);
      const who2 = await sendAndReceive(socket, 'WHOAMI', tagPort, host);
      ok(who1.data.toString().startsWith('PORT:'));
      strictEqual(who2.data.toString(), who1.data.toString());

      // One send to MULTI_REPLY_PORT yields 3 separate 'message' events.
      const replies = [];
      const gotAllThree = new Promise((resolve) => {
        const onMsg = (msg, rinfo) => {
          strictEqual(rinfo.port, multiPort);
          replies.push(msg.toString());
          if (replies.length === 3) {
            socket.off('message', onMsg);
            resolve();
          }
        };
        socket.on('message', onMsg);
      });
      await sendAsync(socket, 'burst', multiPort, host);
      await gotAllThree;
      deepStrictEqual([...replies].sort(), [
        'p1:burst',
        'p2:burst',
        'p3:burst',
      ]);
    } finally {
      await waitForClose(socket);
    }
  },
};

// Modelled on test-dgram-connect, test-dgram-connect-send-callback-buffer,
// test-dgram-connect-send-callback-buffer-length,
// test-dgram-connect-send-callback-multi-buffer,
// test-dgram-connect-send-empty-buffer, test-dgram-connect-send-empty-packet,
// test-dgram-connect-send-multi-string-array.
export const testConnectDisconnectAndReconnect = {
  async test(_ctrl, env) {
    const host = env.SIDECAR_HOSTNAME;
    const echo1 = Number(env.ECHO_IPV4_PORT);
    const echo2 = Number(env.ECHO_IPV4_2_PORT);

    const socket = createSocket('udp4');
    try {
      // remoteAddress / disconnect before connect throw ERR_SOCKET_DGRAM_NOT_CONNECTED.
      throws(() => socket.remoteAddress(), {
        code: 'ERR_SOCKET_DGRAM_NOT_CONNECTED',
      });
      throws(() => socket.disconnect(), {
        code: 'ERR_SOCKET_DGRAM_NOT_CONNECTED',
      });

      // Invalid connect arguments.
      for (const badPort of [0, '0', -1, 65536, 'bad', NaN]) {
        throws(() => socket.connect(badPort, host), {
          name: 'RangeError',
          code: 'ERR_SOCKET_BAD_PORT',
        });
      }
      throws(() => socket.connect(echo1, 123), {
        code: 'ERR_INVALID_ARG_TYPE',
      });

      // Connect emits 'listening' -> 'connect' -> callback with 0 args.
      const events = [];
      socket.on('listening', () => events.push('listening'));
      socket.on('connect', () => events.push('connect'));

      await new Promise((resolve, reject) => {
        socket.connect(echo1, host, (...args) => {
          if (args.length > 0 && args[0] instanceof Error) {
            reject(args[0]);
            return;
          }
          strictEqual(args.length, 0);
          events.push('cb');
          resolve();
        });
        // Calling connect again while connecting throws ERR_SOCKET_DGRAM_IS_CONNECTED.
        throws(() => socket.connect(echo2, host), {
          code: 'ERR_SOCKET_DGRAM_IS_CONNECTED',
        });
      });
      deepStrictEqual(events, ['listening', 'connect', 'cb']);

      // remoteAddress() returns connected peer.
      deepStrictEqual(socket.remoteAddress(), {
        address: host,
        family: 'IPv4',
        port: echo1,
      });

      // Calling connect again while connected throws.
      throws(() => socket.connect(echo2, host), {
        code: 'ERR_SOCKET_DGRAM_IS_CONNECTED',
      });

      // Passing port/address to send() while connected throws ERR_SOCKET_DGRAM_IS_CONNECTED.
      throws(() => socket.send('hi', 0, 2, echo1, host), {
        code: 'ERR_SOCKET_DGRAM_IS_CONNECTED',
      });
      throws(() => socket.send('hi', echo1, host, () => {}), {
        code: 'ERR_SOCKET_DGRAM_IS_CONNECTED',
      });

      // Connected send(buf, cb).
      const recv1 = once(socket, 'message');
      const b1 = await sendAsync(socket, Buffer.from('conn-buf'));
      const [d1, ri1] = await recv1;
      strictEqual(b1, 8);
      strictEqual(d1.toString(), 'conn-buf');
      strictEqual(ri1.address, host);
      strictEqual(ri1.port, echo1);

      // Connected send(buf, offset, length, cb).
      const recv2 = once(socket, 'message');
      const b2 = await sendAsync(socket, Buffer.from('__slice__'), 2, 5);
      const [d2] = await recv2;
      strictEqual(b2, 5);
      strictEqual(d2.toString(), 'slice');

      // Connected send([str1, buf2], cb).
      const recv3 = once(socket, 'message');
      const b3 = await sendAsync(socket, ['hello ', Buffer.from('multi')]);
      const [d3] = await recv3;
      strictEqual(b3, 11);
      strictEqual(d3.toString(), 'hello multi');

      // Connected send empty buffer & empty array.
      for (const empty of [Buffer.alloc(0), []]) {
        const recvE = once(socket, 'message');
        const bE = await sendAsync(socket, empty);
        const [dE] = await recvE;
        strictEqual(bE, 0);
        strictEqual(dE.length, 0);
      }

      // Disconnect, verify errors, then reconnect to second echo server.
      socket.disconnect();
      throws(() => socket.remoteAddress(), {
        code: 'ERR_SOCKET_DGRAM_NOT_CONNECTED',
      });
      throws(() => socket.disconnect(), {
        code: 'ERR_SOCKET_DGRAM_NOT_CONNECTED',
      });

      // Unconnected send works again after disconnect!
      const rUnconn = await sendAndReceive(socket, 'after-disc', echo2, host);
      strictEqual(rUnconn.data.toString(), 's2:after-disc');

      // Reconnect to echo2.
      await new Promise((resolve, reject) => {
        socket.connect(echo2, host, (err) => {
          if (err) reject(err);
          else resolve();
        });
      });
      deepStrictEqual(socket.remoteAddress(), {
        address: host,
        family: 'IPv4',
        port: echo2,
      });
      const recv4 = once(socket, 'message');
      await sendAsync(socket, 'reconnected');
      const [d4] = await recv4;
      strictEqual(d4.toString(), 's2:reconnected');
    } finally {
      await waitForClose(socket);
    }
  },
};

// Modelled on test-dgram-ipv6, test-dgram-connect-send-default-host,
// test-dgram-send-default-host.
export const testIPv6AndDefaultHost = {
  async test(_ctrl, env) {
    const ipv6Port = Number(env.ECHO_IPV6_PORT);
    if (ipv6Port === 0) {
      // Environment has no IPv6 loopback; still verify family validation.
      const s = createSocket('udp6');
      await waitForClose(s);
      return;
    }

    // Unconnected udp6 with explicit '::1' and with omitted host (defaults to '::1').
    const s6 = createSocket('udp6');
    try {
      const r1 = await sendAndReceive(s6, 'hello-v6', ipv6Port, '::1');
      strictEqual(r1.data.toString(), 'hello-v6');
      strictEqual(r1.rinfo.family, 'IPv6');
      strictEqual(r1.rinfo.address, '::1');
      strictEqual(r1.rinfo.port, ipv6Port);

      // Omitted host defaults to '::1' for udp6 (test-dgram-send-default-host).
      const recvDefault = once(s6, 'message');
      const bDefault = await sendAsync(s6, 'default-v6', ipv6Port);
      const [dDefault, riDefault] = await recvDefault;
      strictEqual(bDefault, 10);
      strictEqual(dDefault.toString(), 'default-v6');
      strictEqual(riDefault.family, 'IPv6');

      // Connected udp6 with omitted host (defaults to '::1').
      await new Promise((resolve, reject) => {
        s6.connect(ipv6Port, (err) => {
          if (err) reject(err);
          else resolve();
        });
      });
      deepStrictEqual(s6.remoteAddress(), {
        address: '::1',
        family: 'IPv6',
        port: ipv6Port,
      });
      const recvConn = once(s6, 'message');
      await sendAsync(s6, 'conn-v6');
      const [dConn] = await recvConn;
      strictEqual(dConn.toString(), 'conn-v6');
    } finally {
      await waitForClose(s6);
    }

    // Family mismatch on send/connect emits/reports EINVAL.
    const s4 = createSocket('udp4');
    try {
      const err4 = await new Promise((resolve) => {
        s4.send('bad-family', ipv6Port, '::1', (err) => resolve(err));
      });
      strictEqual(err4.code, 'EINVAL');
      strictEqual(err4.syscall, 'send');

      const connErr = await new Promise((resolve) => {
        s4.connect(ipv6Port, '::1', (err) => resolve(err));
      });
      strictEqual(connErr.code, 'EINVAL');
      // Failed connect leaves socket disconnected so it can connect properly later.
      throws(() => s4.remoteAddress(), {
        code: 'ERR_SOCKET_DGRAM_NOT_CONNECTED',
      });
    } finally {
      await waitForClose(s4);
    }
  },
};

// Modelled on test-dgram-msgsize: oversized datagram -> EMSGSIZE AND socket
// stays usable afterwards in both unconnected and connected modes.
export const testMsgSizeAndRecovery = {
  async test(_ctrl, env) {
    const host = env.SIDECAR_HOSTNAME;
    const port = Number(env.ECHO_IPV4_PORT);
    const oversized = Buffer.alloc(65536, 0x78);

    // Unconnected socket: callback receives EMSGSIZE, then valid send works.
    const s1 = createSocket('udp4');
    try {
      const err = await new Promise((resolve) => {
        s1.send(oversized, port, host, (e) => resolve(e));
      });
      strictEqual(err.code, 'EMSGSIZE');
      strictEqual(err.syscall, 'send');

      // Without callback, EMSGSIZE is emitted as 'error'.
      const errEventP = once(s1, 'error');
      s1.send(oversized, port, host);
      const [emittedErr] = await errEventP;
      strictEqual(emittedErr.code, 'EMSGSIZE');

      // Socket must still work for normal and large (8 KiB) datagrams!
      const large = Buffer.alloc(8192, 0x5a);
      const rLarge = await sendAndReceive(s1, large, port, host);
      strictEqual(rLarge.bytes, 8192);
      ok(rLarge.data.equals(large));
    } finally {
      await waitForClose(s1);
    }

    // Connected socket: EMSGSIZE recovers cleanly on subsequent send().
    const s2 = createSocket('udp4');
    try {
      await new Promise((resolve, reject) => {
        s2.connect(port, host, (err) => (err ? reject(err) : resolve()));
      });
      const err = await new Promise((resolve) => {
        s2.send(oversized, (e) => resolve(e));
      });
      strictEqual(err.code, 'EMSGSIZE');

      const recv = once(s2, 'message');
      await sendAsync(s2, 'still-alive');
      const [data] = await recv;
      strictEqual(data.toString(), 'still-alive');
    } finally {
      await waitForClose(s2);
    }
  },
};

// Modelled on test-dgram-custom-lookup.
export const testCustomLookup = {
  async test(_ctrl, env) {
    const host = env.SIDECAR_HOSTNAME;
    const port = Number(env.ECHO_IPV4_PORT);
    const calls = [];

    const socket = createSocket({
      type: 'udp4',
      lookup(hostname, family, callback) {
        calls.push({ hostname, family });
        if (hostname === 'echo.custom.test') {
          queueMicrotask(() => callback(null, host, 4));
        } else if (hostname === 'fail.custom.test') {
          const err = new Error('custom lookup failure');
          err.code = 'ENOTFOUND';
          queueMicrotask(() => callback(err));
        } else {
          queueMicrotask(() => callback(null, hostname, family));
        }
      },
    });

    try {
      await new Promise((resolve) => socket.bind(0, '127.0.0.1', resolve));
      deepStrictEqual(calls[0], { hostname: '127.0.0.1', family: 4 });

      // Custom alias resolves to sidecar host and echoes back.
      const r = await sendAndReceive(
        socket,
        'via-custom-lookup',
        port,
        'echo.custom.test'
      );
      strictEqual(r.data.toString(), 'via-custom-lookup');
      deepStrictEqual(calls[1], { hostname: 'echo.custom.test', family: 4 });

      // Failing lookup reports error to send callback without emitting 'error'.
      let unexpectedError = null;
      socket.on('error', (e) => {
        unexpectedError = e;
      });
      const lookupErr = await new Promise((resolve) => {
        socket.send('nope', port, 'fail.custom.test', (err) => resolve(err));
      });
      strictEqual(lookupErr.code, 'ENOTFOUND');
      strictEqual(unexpectedError, null);

      // Failing lookup on connect reports to connect callback and leaves socket unbound to peer.
      const connLookupErr = await new Promise((resolve) => {
        socket.connect(port, 'fail.custom.test', (err) => resolve(err));
      });
      strictEqual(connLookupErr.code, 'ENOTFOUND');
      throws(() => socket.remoteAddress(), {
        code: 'ERR_SOCKET_DGRAM_NOT_CONNECTED',
      });
    } finally {
      await waitForClose(socket);
    }

    // Default lookup delegates dynamically to dns.lookup (modelled on
    // test-dgram-custom-lookup).
    const originalLookup = dns.lookup;
    const defaultCalls = [];
    const defaultSocket = createSocket('udp4');
    try {
      dns.lookup = (hostname, family, callback) => {
        defaultCalls.push({ hostname, family });
        originalLookup(hostname, family, callback);
      };
      await new Promise((resolve) => defaultSocket.bind(resolve));
      deepStrictEqual(defaultCalls, [{ hostname: '0.0.0.0', family: 4 }]);
    } finally {
      dns.lookup = originalLookup;
      await waitForClose(defaultSocket);
    }
  },
};

// Modelled on test-dgram-blocklist (sendBlockList + receiveBlockList).
export const testBlockLists = {
  async test(_ctrl, env) {
    const host = env.SIDECAR_HOSTNAME;
    const port1 = Number(env.ECHO_IPV4_PORT);
    const port2 = Number(env.ECHO_IPV4_2_PORT);

    // sendBlockList blocks send() and connect() to matching IP/subnet.
    const sendBL = new BlockList();
    sendBL.addAddress(host, 'ipv4');

    const sSend = createSocket({ type: 'udp4', sendBlockList: sendBL });
    try {
      const sendErr = await new Promise((resolve) => {
        sSend.send('blocked', port1, host, (err) => resolve(err));
      });
      strictEqual(sendErr.code, 'ERR_IP_BLOCKED');

      const sendErrEventP = once(sSend, 'error');
      sSend.send('blocked', port1, host);
      const [emitted] = await sendErrEventP;
      strictEqual(emitted.code, 'ERR_IP_BLOCKED');

      const connErr = await new Promise((resolve) => {
        sSend.connect(port1, host, (err) => resolve(err));
      });
      strictEqual(connErr.code, 'ERR_IP_BLOCKED');
    } finally {
      await waitForClose(sSend);
    }

    // receiveBlockList drops replies from blocked address, while non-blocked
    // address is still received.
    const recvBL = new BlockList();
    recvBL.addAddress(host, 'ipv4');
    const sRecv = createSocket({ type: 'udp4', receiveBlockList: recvBL });
    const sControl = createSocket('udp4');
    try {
      const droppedMessages = [];
      sRecv.on('message', (msg) => droppedMessages.push(msg.toString()));
      // Send on blocked-receive socket, then perform a full round-trip on
      // control socket to ensure the sidecar has processed and replied.
      await sendAsync(sRecv, 'should-drop', port1, host);
      const ctrl1 = await sendAndReceive(sControl, 'barrier-1', port1, host);
      strictEqual(ctrl1.data.toString(), 'barrier-1');
      const ctrl2 = await sendAndReceive(sControl, 'barrier-2', port2, host);
      strictEqual(ctrl2.data.toString(), 's2:barrier-2');
      strictEqual(droppedMessages.length, 0);
    } finally {
      await waitForClose(sRecv);
      await waitForClose(sControl);
    }
  },
};

// Modelled on test-dgram-setttl, test-dgram-setBroadcast,
// test-dgram-multicast-set-ttl, test-dgram-multicast-loopback,
// test-dgram-buffer-size, test-dgram-ref-unref.
export const testSocketOptionsAndBuffers = {
  async test() {
    // Buffer sizes before bind throw ERR_SOCKET_BUFFER_SIZE (EBADF).
    const s = createSocket({
      type: 'udp4',
      recvBufferSize: 8192,
      sendBufferSize: 16384,
    });

    throws(() => s.getRecvBufferSize(), { code: 'ERR_SOCKET_BUFFER_SIZE' });
    throws(() => s.getSendBufferSize(), { code: 'ERR_SOCKET_BUFFER_SIZE' });
    throws(() => s.setRecvBufferSize(4096), { code: 'ERR_SOCKET_BUFFER_SIZE' });
    throws(() => s.setSendBufferSize(4096), { code: 'ERR_SOCKET_BUFFER_SIZE' });
    throws(() => s.setTTL(64), { code: 'EBADF' });
    throws(() => s.setBroadcast(true), { code: 'EBADF' });
    throws(() => s.setMulticastTTL(1), { code: 'EBADF' });
    throws(() => s.setMulticastLoopback(true), { code: 'EBADF' });

    // ref/unref return `this` even before bind.
    strictEqual(s.unref(), s);
    strictEqual(s.ref(), s);

    await new Promise((resolve) => s.bind(resolve));

    try {
      // Constructor buffer size options applied on bind.
      strictEqual(s.getRecvBufferSize(), 8192);
      strictEqual(s.getSendBufferSize(), 16384);

      s.setRecvBufferSize(32768);
      s.setSendBufferSize(65536);
      strictEqual(s.getRecvBufferSize(), 32768);
      strictEqual(s.getSendBufferSize(), 65536);

      // Invalid buffer sizes -> ERR_SOCKET_BAD_BUFFER_SIZE.
      for (const bad of [-1, 1.5, NaN, Infinity, '4096', null, 0x1_0000_0000]) {
        throws(() => s.setRecvBufferSize(bad), {
          code: 'ERR_SOCKET_BAD_BUFFER_SIZE',
        });
        throws(() => s.setSendBufferSize(bad), {
          code: 'ERR_SOCKET_BAD_BUFFER_SIZE',
        });
      }

      // setTTL: 1..255 valid; non-number -> ERR_INVALID_ARG_TYPE; OOR -> EINVAL.
      strictEqual(s.setTTL(64), 64);
      strictEqual(s.setTTL(1), 1);
      strictEqual(s.setTTL(255), 255);
      throws(() => s.setTTL('64'), { code: 'ERR_INVALID_ARG_TYPE' });
      throws(() => s.setTTL(0), { code: 'EINVAL' });
      throws(() => s.setTTL(256), { code: 'EINVAL' });

      // setMulticastTTL: 0..255 valid.
      strictEqual(s.setMulticastTTL(0), 0);
      strictEqual(s.setMulticastTTL(128), 128);
      strictEqual(s.setMulticastTTL(255), 255);
      throws(() => s.setMulticastTTL('1'), { code: 'ERR_INVALID_ARG_TYPE' });
      throws(() => s.setMulticastTTL(-1), { code: 'EINVAL' });
      throws(() => s.setMulticastTTL(256), { code: 'EINVAL' });

      // setMulticastLoopback & setBroadcast.
      strictEqual(s.setMulticastLoopback(true), true);
      strictEqual(s.setMulticastLoopback(false), false);
      strictEqual(s.setBroadcast(true), undefined);
      strictEqual(s.setBroadcast(false), undefined);

      // Multicast membership methods validate required args then throw
      // ERR_METHOD_NOT_IMPLEMENTED.
      throws(() => s.addMembership(), { code: 'ERR_MISSING_ARGS' });
      throws(() => s.dropMembership(), { code: 'ERR_MISSING_ARGS' });
      throws(() => s.addMembership('224.0.0.1'), {
        code: 'ERR_METHOD_NOT_IMPLEMENTED',
      });
      throws(() => s.dropMembership('224.0.0.1'), {
        code: 'ERR_METHOD_NOT_IMPLEMENTED',
      });
      throws(() => s.setMulticastInterface(123), {
        code: 'ERR_INVALID_ARG_TYPE',
      });
      throws(() => s.setMulticastInterface('0.0.0.0'), {
        code: 'ERR_METHOD_NOT_IMPLEMENTED',
      });
      throws(() => s.addSourceSpecificMembership(123, '224.0.0.1'), {
        code: 'ERR_INVALID_ARG_TYPE',
      });
      throws(() => s.addSourceSpecificMembership('1.2.3.4', 123), {
        code: 'ERR_INVALID_ARG_TYPE',
      });
      throws(() => s.addSourceSpecificMembership('1.2.3.4', '224.0.0.1'), {
        code: 'ERR_METHOD_NOT_IMPLEMENTED',
      });
      throws(() => s.dropSourceSpecificMembership('1.2.3.4', '224.0.0.1'), {
        code: 'ERR_METHOD_NOT_IMPLEMENTED',
      });
    } finally {
      await waitForClose(s);
    }

    // ref/unref still safe after close; getters throw ERR_SOCKET_DGRAM_NOT_RUNNING.
    strictEqual(s.ref(), s);
    strictEqual(s.unref(), s);
    throws(() => s.getRecvBufferSize(), {
      code: 'ERR_SOCKET_DGRAM_NOT_RUNNING',
    });
    throws(() => s.setTTL(64), { code: 'ERR_SOCKET_DGRAM_NOT_RUNNING' });
  },
};

// Modelled on test-dgram-send-cb-quelches-error: denied destination passes
// error to callback without emitting 'error', or emits 'error' when no cb.
export const testSendAndConnectDeniedError = {
  async test() {
    const socket = createSocket('udp4');
    try {
      // 192.0.2.1 is TEST-NET-1 (public), denied by `network = (allow = ["private"])`.
      let emitted = null;
      const onErr = (e) => {
        emitted = e;
      };
      socket.on('error', onErr);

      const cbErr = await new Promise((resolve) => {
        socket.send('denied', 9999, '192.0.2.1', (err) => resolve(err));
      });
      ok(cbErr instanceof Error);
      strictEqual(emitted, null);
      socket.off('error', onErr);

      // Without callback, error is emitted on the socket.
      const errP = once(socket, 'error');
      socket.send('denied', 9999, '192.0.2.1');
      const [evErr] = await errP;
      ok(evErr instanceof Error);
    } finally {
      await waitForClose(socket);
    }
  },
};

// Regression: cached unconnected outbound flows keep their read loop alive
// across a connect() / disconnect() cycle.
export const testCachedFlowSurvivesConnectDisconnect = {
  async test(_ctrl, env) {
    const port1 = Number(env.ECHO_IPV4_PORT);
    const port2 = Number(env.ECHO_IPV4_2_PORT);
    const host = env.SIDECAR_HOSTNAME;

    const socket = createSocket('udp4');
    try {
      const r1 = await sendAndReceive(socket, 'before-connect', port1, host);
      strictEqual(r1.data.toString(), 'before-connect');

      await new Promise((resolve, reject) => {
        socket.connect(port2, host, (err) => (err ? reject(err) : resolve()));
      });
      const recv2 = once(socket, 'message');
      await sendAsync(socket, 'while-connected');
      const [d2] = await recv2;
      strictEqual(d2.toString(), 's2:while-connected');

      socket.disconnect();

      const r3 = await sendAndReceive(socket, 'after-disconnect', port1, host);
      strictEqual(r3.data.toString(), 'after-disconnect');
    } finally {
      await waitForClose(socket);
    }
  },
};

// Regression: BlockList resolves hostnames and fails closed on non-IP results.
export const testBlockListHostnameAndFailClosed = {
  async test(_ctrl, env) {
    const port1 = Number(env.ECHO_IPV4_PORT);
    const bl = new BlockList();
    bl.addAddress('127.0.0.1', 'ipv4');

    const sLocalhost = createSocket({ type: 'udp4', sendBlockList: bl });
    try {
      const sendErr = await new Promise((resolve) => {
        sLocalhost.send('blocked', port1, 'localhost', (err) => resolve(err));
      });
      strictEqual(sendErr.code, 'ERR_IP_BLOCKED');

      const connErr = await new Promise((resolve) => {
        sLocalhost.connect(port1, 'localhost', (err) => resolve(err));
      });
      strictEqual(connErr.code, 'ERR_IP_BLOCKED');
    } finally {
      await waitForClose(sLocalhost);
    }

    // If lookup yields a non-IP string, BlockList fails closed.
    const sNonIp = createSocket({
      type: 'udp4',
      sendBlockList: bl,
      lookup(_host, _family, cb) {
        cb(null, 'not-an-ip-address', 4);
      },
    });
    try {
      const err = await new Promise((resolve) => {
        sNonIp.send('blocked', port1, 'example.invalid', (e) => resolve(e));
      });
      strictEqual(err.code, 'ERR_IP_BLOCKED');
    } finally {
      await waitForClose(sNonIp);
    }
  },
};

// Regression: implicitly bound egress sockets do not reserve a udpPorts slot,
// so unclosed ephemeral clients cannot leak port table entries.
export const testImplicitBindDoesNotReservePortTable = {
  async test(_ctrl, env) {
    const port1 = Number(env.ECHO_IPV4_PORT);
    const host = env.SIDECAR_HOSTNAME;

    const implicitClient = createSocket('udp4');
    const explicitSocket = createSocket('udp4');
    try {
      const r = await sendAndReceive(implicitClient, 'implicit', port1, host);
      strictEqual(r.data.toString(), 'implicit');
      const implicitPort = implicitClient.address().port;
      ok(implicitPort > 0);

      // Explicitly binding the same ephemeral port succeeds while
      // implicitClient is still open.
      await new Promise((resolve, reject) => {
        explicitSocket.once('error', reject);
        explicitSocket.bind(implicitPort, '127.0.0.1', resolve);
      });
      strictEqual(explicitSocket.address().port, implicitPort);
    } finally {
      await waitForClose(implicitClient);
      await waitForClose(explicitSocket);
    }
  },
};

export const testReuseAddrAndReusePort = {
  async test() {
    const s1 = createSocket({ type: 'udp4', reuseAddr: true });
    const s2 = createSocket({ type: 'udp4', reuseAddr: true });
    const s3 = createSocket({ type: 'udp4' });
    const s4 = createSocket({ type: 'udp4', reusePort: true });
    try {
      await new Promise((resolve, reject) => {
        s1.once('error', reject);
        s1.bind(41234, '127.0.0.1', resolve);
      });
      await new Promise((resolve, reject) => {
        s2.once('error', reject);
        s2.bind(41234, '127.0.0.1', resolve);
      });
      await new Promise((resolve, reject) => {
        s4.once('error', reject);
        s4.bind(41234, '127.0.0.1', resolve);
      });
      strictEqual(s1.address().port, 41234);
      strictEqual(s2.address().port, 41234);
      strictEqual(s4.address().port, 41234);

      const err = await new Promise((resolve) => {
        s3.once('error', resolve);
        s3.bind(41234, '127.0.0.1');
      });
      strictEqual(err.code, 'EADDRINUSE');
    } finally {
      await waitForClose(s1);
      await waitForClose(s2);
      await waitForClose(s4);
      await waitForClose(s3);
    }

    // After all sharing sockets close, an exclusive bind succeeds.
    const s5 = createSocket('udp4');
    try {
      await new Promise((resolve, reject) => {
        s5.once('error', reject);
        s5.bind(41234, '127.0.0.1', resolve);
      });
      strictEqual(s5.address().port, 41234);
    } finally {
      await waitForClose(s5);
    }
  },
};

export const testBindSyncAndConnectSync = {
  async test(_ctrl, env) {
    const port1 = Number(env.ECHO_IPV4_PORT);
    const port2 = Number(env.ECHO_IPV4_2_PORT);
    const host =
      env.SIDECAR_HOSTNAME === 'localhost' ? '127.0.0.1' : env.SIDECAR_HOSTNAME;

    // bindSync returns AddressInfo, supports reuseAddr/IPv6, and defers
    // 'listening' to nextTick.
    const b1 = createSocket({ type: 'udp4', reuseAddr: true });
    const b2 = createSocket({ type: 'udp4', reuseAddr: true });
    const bExclusive = createSocket('udp4');
    const b6 = createSocket('udp6');
    const bClosedEarly = createSocket('udp4');
    let listeningEvents = 0;
    let closedEarlyListening = 0;
    b1.on('listening', () => {
      listeningEvents++;
    });
    bClosedEarly.on('listening', () => {
      closedEarlyListening++;
    });
    try {
      const boundAddr = b1.bindSync({ port: 41235, address: '127.0.0.1' });
      deepStrictEqual(boundAddr, {
        address: '127.0.0.1',
        family: 'IPv4',
        port: 41235,
      });
      deepStrictEqual(b1.address(), boundAddr);
      // 'listening' is deferred to nextTick, so listeners attached right after
      // bindSync() still fire.
      strictEqual(listeningEvents, 0);
      const afterBindListening = once(b1, 'listening');

      throws(() => b1.bindSync({ port: 0 }), {
        code: 'ERR_SOCKET_ALREADY_BOUND',
      });

      const b2Addr = b2.bindSync({ port: 41235, address: '127.0.0.1' });
      strictEqual(b2Addr.port, 41235);

      throws(() => bExclusive.bindSync({ port: 41235, address: '127.0.0.1' }), {
        code: 'EADDRINUSE',
      });
      // Failed bindSync leaves the socket unbound and reusable.
      const exclusiveAddr = bExclusive.bindSync();
      strictEqual(exclusiveAddr.address, '0.0.0.0');
      ok(exclusiveAddr.port > 0);

      const b6Addr = b6.bindSync({ port: 0, address: '::1' });
      strictEqual(b6Addr.address, '::1');
      strictEqual(b6Addr.family, 'IPv6');
      ok(b6Addr.port > 0);

      // Closing before nextTick suppresses deferred 'listening'.
      bClosedEarly.bindSync();
      await waitForClose(bClosedEarly);
      await afterBindListening;
      strictEqual(listeningEvents, 1);
      strictEqual(closedEarlyListening, 0);
    } finally {
      await waitForClose(b1);
      await waitForClose(b2);
      await waitForClose(bExclusive);
      await waitForClose(b6);
    }

    // bindSync validation errors (options object only).
    const v = createSocket('udp4');
    try {
      throws(() => v.bindSync(null), {
        code: 'ERR_INVALID_ARG_TYPE',
      });
      throws(() => v.bindSync(41236, '127.0.0.1'), {
        code: 'ERR_INVALID_ARG_TYPE',
      });
      throws(() => v.bindSync({ port: 0, address: null }), {
        code: 'ERR_INVALID_ARG_TYPE',
      });
      throws(() => v.bindSync({ port: 0, address: 'localhost' }), {
        code: 'ERR_INVALID_ARG_VALUE',
      });
      throws(() => v.bindSync({ port: 0, address: '::1' }), {
        code: 'EINVAL',
      });
      throws(() => v.bindSync({ port: 0, address: '198.51.100.1' }), {
        code: 'EADDRNOTAVAIL',
      });
      throws(() => v.bindSync({ fd: 5 }), {
        code: 'ERR_INVALID_FD_TYPE',
      });
      throws(() => v.bindSync({ port: 70000 }), {
        code: 'ERR_SOCKET_BAD_PORT',
      });
    } finally {
      await waitForClose(v);
    }
    throws(() => v.bindSync(), { code: 'ERR_SOCKET_DGRAM_NOT_RUNNING' });

    // connectSync: synchronous connect, implicit bind with deferred
    // 'listening' before 'connect', send/recv, disconnect, and reconnect.
    const client = createSocket('udp4');
    const events = [];
    client.on('listening', () => {
      events.push('listening');
    });
    client.on('connect', () => {
      events.push('connect');
    });
    try {
      throws(() => client.connectSync(0, host), {
        code: 'ERR_SOCKET_BAD_PORT',
      });
      throws(() => client.connectSync(port1, 'localhost'), {
        code: 'ERR_INVALID_ARG_VALUE',
      });
      throws(() => client.connectSync(port1, '::1'), {
        code: 'EINVAL',
      });

      client.connectSync(port1, host);
      // Both 'listening' and 'connect' are deferred to nextTick.
      deepStrictEqual(events, []);
      const afterConnect = once(client, 'connect');
      deepStrictEqual(client.remoteAddress(), {
        address: host,
        family: 'IPv4',
        port: port1,
      });
      strictEqual(
        client.address().address,
        host === '127.0.0.1' ? '127.0.0.1' : '240.1.0.1'
      );
      ok(client.address().port > 0);

      throws(() => client.connectSync(port2, host), {
        code: 'ERR_SOCKET_DGRAM_IS_CONNECTED',
      });

      await afterConnect;
      deepStrictEqual(events, ['listening', 'connect']);

      const r1 = once(client, 'message');
      await sendAsync(client, 'sync-one');
      const [m1] = await r1;
      strictEqual(m1.toString(), 'sync-one');

      // Disconnecting before nextTick suppresses deferred 'connect'.
      client.disconnect();
      client.connectSync(port2, host);
      client.disconnect();
      client.connectSync(port2, host);
      const afterReconnect = once(client, 'connect');
      await afterReconnect;
      deepStrictEqual(events, ['listening', 'connect', 'connect']);

      const r2 = once(client, 'message');
      await sendAsync(client, 'sync-two');
      const [m2] = await r2;
      strictEqual(m2.toString(), 's2:sync-two');
    } finally {
      await waitForClose(client);
    }
    // Closed socket check runs before argument validation.
    throws(() => client.connectSync(0), {
      code: 'ERR_SOCKET_DGRAM_NOT_RUNNING',
    });
    throws(() => client.connectSync(port1, host), {
      code: 'ERR_SOCKET_DGRAM_NOT_RUNNING',
    });

    // connectSync respects sendBlockList.
    const bl = new BlockList();
    bl.addAddress('127.0.0.1', 'ipv4');
    const blocked = createSocket({ type: 'udp4', sendBlockList: bl });
    try {
      throws(() => blocked.connectSync(port1, '127.0.0.1'), {
        code: 'ERR_IP_BLOCKED',
      });
    } finally {
      await waitForClose(blocked);
    }

    // close() queued while an async bind() fails still settles cleanly.
    const failingBind = createSocket('udp4');
    const bindErrPromise = once(failingBind, 'error');
    const closePromise = new Promise((resolve) => {
      failingBind.bind(0, '198.51.100.1');
      // Queue a send so #queue is initialized while binding, then close().
      failingBind.send('queued', port1, host);
      failingBind.close(resolve);
    });
    const [bindErr] = await bindErrPromise;
    strictEqual(bindErr.code, 'EADDRNOTAVAIL');
    await closePromise;
  },
};
