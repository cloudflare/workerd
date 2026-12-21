// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Inbound UDP server + bidirectional dgram tests exercising declared `udp`
// sockets routed through `connectHandler()`.

import { ok, strictEqual, notStrictEqual, deepStrictEqual } from 'node:assert';
import { Buffer } from 'node:buffer';
import dgram from 'node:dgram';
import { once } from 'node:events';
import { BlockList } from 'node:net';
import { connectHandler } from 'cloudflare:node';
import { DurableObject } from 'cloudflare:workers';

export default connectHandler();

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

// Stateless Worker entrypoint sharing a module-scope dgram.Socket across
// separate fetch() requests (distinct IoContexts) to verify cross-request
// outbound flow reopening.
let moduleSharedSocket = null;
let moduleConnectedSocket = null;
export const StatelessReuse = {
  async fetch(request) {
    const url = new URL(request.url);
    const connected = url.searchParams.get('connected') === '1';
    if (url.searchParams.get('close') === '1') {
      const target = connected ? moduleConnectedSocket : moduleSharedSocket;
      if (connected) {
        moduleConnectedSocket = null;
      } else {
        moduleSharedSocket = null;
      }
      if (target !== null) {
        await waitForClose(target);
      }
      return new Response('closed');
    }
    const port = Number(url.searchParams.get('port'));
    const msg = url.searchParams.get('msg') ?? 'stateless';
    if (connected) {
      if (moduleConnectedSocket === null) {
        const s = dgram.createSocket('udp4');
        await new Promise((resolve, reject) => {
          s.connect(port, '127.0.0.1', (err) =>
            err ? reject(err) : resolve()
          );
        });
        moduleConnectedSocket = s;
      }
      const sock = moduleConnectedSocket;
      const expected = `reply:${msg}`;
      const replyP = new Promise((resolve) => {
        const onMessage = (buf) => {
          const text = buf.toString();
          if (text === expected) {
            sock.off('message', onMessage);
            resolve(text);
          }
        };
        sock.on('message', onMessage);
      });
      await sendAsync(sock, msg);
      return new Response(await replyP);
    }
    if (moduleSharedSocket === null) {
      moduleSharedSocket = dgram.createSocket('udp4');
    }
    const host = url.searchParams.get('host') ?? '127.0.0.1';
    if (url.searchParams.get('fire') === '1') {
      await sendAsync(moduleSharedSocket, msg, port, host);
      return new Response('sent');
    }
    const port2Param = url.searchParams.get('port2');
    if (port2Param !== null) {
      const port2 = Number(port2Param);
      const sock = moduleSharedSocket;
      const got = new Set();
      const bothP = new Promise((resolve) => {
        const onMessage = (buf) => {
          got.add(buf.toString());
          if (got.size === 2) {
            sock.off('message', onMessage);
            resolve([...got].sort().join(','));
          }
        };
        sock.on('message', onMessage);
      });
      await sendAsync(sock, 'first-peer', port, '127.0.0.1');
      await sendAsync(sock, 'second-peer', port2, '127.0.0.1');
      return new Response(await bothP);
    }
    const recv = once(moduleSharedSocket, 'message');
    await sendAsync(moduleSharedSocket, msg, port, host);
    const [reply] = await recv;
    return new Response(reply.toString());
  },
};

// Durable Object that sends a UDP datagram via node:dgram and returns the reply.
// With `?reuse=1`, keeps a single dgram.Socket across fetch() requests to verify
// cross-request flow reopening. Also exposes `/barrier` for deterministic
// cross-request test synchronization without sleeping.
export class UdpPeer extends DurableObject {
  sharedSocket = null;
  barriers = new Map();

  #getBarrier(name) {
    let b = this.barriers.get(name);
    if (b === undefined) {
      let resolve;
      const promise = new Promise((r) => {
        resolve = r;
      });
      b = { promise, resolve };
      this.barriers.set(name, b);
    }
    return b;
  }

  async fetch(request) {
    const url = new URL(request.url);
    if (url.pathname === '/barrier') {
      const name = url.searchParams.get('name') ?? 'default';
      const op = url.searchParams.get('op');
      const b = this.#getBarrier(name);
      if (op === 'signal') {
        b.resolve();
        return new Response('signaled');
      }
      await b.promise;
      return new Response('released');
    }
    if (url.searchParams.get('close') === '1') {
      if (this.sharedSocket !== null) {
        const s = this.sharedSocket;
        this.sharedSocket = null;
        await waitForClose(s);
      }
      return new Response('closed');
    }

    const port = Number(url.searchParams.get('port'));
    const msg = url.searchParams.get('msg') ?? 'from-do';
    const reuse = url.searchParams.get('reuse') === '1';

    if (reuse) {
      if (this.sharedSocket === null) {
        this.sharedSocket = dgram.createSocket('udp4');
      }
      const recv = once(this.sharedSocket, 'message');
      await sendAsync(this.sharedSocket, msg, port, '127.0.0.1');
      const [reply] = await recv;
      return new Response(reply.toString());
    }

    const client = dgram.createSocket('udp4');
    try {
      const recv = once(client, 'message');
      await sendAsync(client, msg, port, '127.0.0.1');
      const [reply] = await recv;
      return new Response(reply.toString());
    } finally {
      await waitForClose(client);
    }
  }
}

// Declared UDP listener ports are claimed by explicit bind(0) in order,
// overflow bind(0) falls back to ephemeral, and implicit bind never steals
// a declared listener port.
export const testDeclaredUdpPorts = {
  async test() {
    const a = dgram.createSocket('udp4');
    const b = dgram.createSocket('udp4');
    await new Promise((resolve) => a.bind(0, '127.0.0.1', resolve));
    await new Promise((resolve) => b.bind(0, '127.0.0.1', resolve));
    const portA = a.address().port;
    const portB = b.address().port;
    ok(portA > 0 && portB > 0);
    notStrictEqual(portA, portB);

    // Third bind(0) falls back to an ephemeral port rather than failing, since
    // dgram sockets may also be used purely for egress.
    const c = dgram.createSocket('udp4');
    await new Promise((resolve) => c.bind(0, '127.0.0.1', resolve));
    ok(c.address().port >= 49152);
    notStrictEqual(c.address().port, portA);
    notStrictEqual(c.address().port, portB);

    // Closing `a` returns `portA` so another socket can claim it explicitly.
    await waitForClose(a);
    const a2 = dgram.createSocket('udp4');
    await new Promise((resolve) => a2.bind(portA, '127.0.0.1', resolve));
    strictEqual(a2.address().port, portA);

    await waitForClose(a2);
    await waitForClose(b);
    await waitForClose(c);
  },
};

// Full bidirectional UDP server <-> client communication over workerd's
// declared UDP listener (`connectHandler()`).
export const testInboundUdpEchoAndMultiClient = {
  async test() {
    const server = dgram.createSocket('udp4');
    const seen = [];
    server.on('message', (msg, rinfo) => {
      seen.push({ text: msg.toString(), rinfo });
      const reply =
        msg.length === 0
          ? Buffer.alloc(0)
          : Buffer.concat([Buffer.from('srv:'), msg]);
      server.send(reply, rinfo.port, rinfo.address);
    });
    await new Promise((resolve) => server.bind(0, '127.0.0.1', resolve));
    const serverPort = server.address().port;

    const c1 = dgram.createSocket('udp4');
    const c2 = dgram.createSocket('udp4');
    try {
      // Client 1 sends multiple packets (text, binary, empty) on the same flow.
      const recv1 = once(c1, 'message');
      await sendAsync(c1, 'hello', serverPort, '127.0.0.1');
      const [d1, r1] = await recv1;
      strictEqual(d1.toString(), 'srv:hello');
      strictEqual(r1.address, '127.0.0.1');
      strictEqual(r1.port, serverPort);
      strictEqual(r1.family, 'IPv4');

      const recv2 = once(c1, 'message');
      await sendAsync(c1, 'second', serverPort, '127.0.0.1');
      const [d2] = await recv2;
      strictEqual(d2.toString(), 'srv:second');

      // Empty 0-byte packet round-trip through inbound server!
      const recvEmpty = once(c1, 'message');
      await sendAsync(c1, Buffer.alloc(0), serverPort, '127.0.0.1');
      const [dEmpty] = await recvEmpty;
      strictEqual(dEmpty.length, 0);

      // Client 2 talks concurrently to the same server.
      const recvC2 = once(c2, 'message');
      await sendAsync(c2, 'client-two', serverPort, '127.0.0.1');
      const [dC2] = await recvC2;
      strictEqual(dC2.toString(), 'srv:client-two');

      // Server saw real peer metadata from both clients.
      strictEqual(seen.length, 4);
      strictEqual(seen[0].rinfo.address, '127.0.0.1');
      strictEqual(seen[0].rinfo.family, 'IPv4');
      strictEqual(seen[0].rinfo.size, 5);
      ok(seen[0].rinfo.port > 0);
      // Same client flow kept same source port; second client had different port.
      strictEqual(seen[1].rinfo.port, seen[0].rinfo.port);
      notStrictEqual(seen[3].rinfo.port, seen[0].rinfo.port);
    } finally {
      await waitForClose(c1);
      await waitForClose(c2);
      // Closing the server must tear down active inbound flows immediately.
      await waitForClose(server);
    }
  },
};

// receiveBlockList on an inbound UDP server drops packets from blocked peers.
export const testInboundReceiveBlockList = {
  async test() {
    const bl = new BlockList();
    bl.addAddress('127.0.0.1', 'ipv4');
    const blockedServer = dgram.createSocket({
      type: 'udp4',
      receiveBlockList: bl,
    });
    const openServer = dgram.createSocket('udp4');

    const blockedMsgs = [];
    blockedServer.on('message', (msg) => blockedMsgs.push(msg.toString()));
    openServer.on('message', (msg, rinfo) => {
      openServer.send(msg, rinfo.port, rinfo.address);
    });

    await new Promise((resolve) => blockedServer.bind(0, '127.0.0.1', resolve));
    await new Promise((resolve) => openServer.bind(0, '127.0.0.1', resolve));

    const client = dgram.createSocket('udp4');
    try {
      await sendAsync(
        client,
        'dropped',
        blockedServer.address().port,
        '127.0.0.1'
      );
      // Barrier round-trip through openServer to verify network delivery works.
      const recv = once(client, 'message');
      await sendAsync(
        client,
        'allowed',
        openServer.address().port,
        '127.0.0.1'
      );
      const [reply] = await recv;
      strictEqual(reply.toString(), 'allowed');
      deepStrictEqual(blockedMsgs, []);
    } finally {
      await waitForClose(client);
      await waitForClose(blockedServer);
      await waitForClose(openServer);
    }
  },
};

// Durable Object sending UDP via node:dgram to the worker's inbound server.
export const testDurableObjectDgram = {
  async test(_ctrl, env) {
    const server = dgram.createSocket('udp4');
    server.on('message', (msg, rinfo) => {
      server.send(`echo:${msg.toString()}`, rinfo.port, rinfo.address);
    });
    await new Promise((resolve) => server.bind(0, '127.0.0.1', resolve));
    const port = server.address().port;

    try {
      const id = env.PEERS.idFromName('peer-1');
      const stub = env.PEERS.get(id);
      const res = await stub.fetch(`http://peer/?port=${port}&msg=hello-do`);
      strictEqual(res.status, 200);
      strictEqual(await res.text(), 'echo:hello-do');
    } finally {
      await waitForClose(server);
    }
  },
};

// Modelled on test-dgram-send-default-host,
// test-dgram-send-callback-buffer-empty-address,
// test-dgram-send-callback-buffer-length-empty-address,
// test-dgram-send-callback-multi-buffer-empty-address,
// test-dgram-connect-send-default-host:
// omitted/empty host and 'localhost' default to 127.0.0.1 on udp4.
export const testDefaultHostAndEmptyAddressIPv4 = {
  async test() {
    const server = dgram.createSocket('udp4');
    server.on('message', (msg, rinfo) => {
      server.send(msg, rinfo.port, rinfo.address);
    });
    await new Promise((resolve) => server.bind(0, '127.0.0.1', resolve));
    const port = server.address().port;

    const client = dgram.createSocket('udp4');
    try {
      // send(buf, port, cb) -> defaults to 127.0.0.1
      const r1 = once(client, 'message');
      await sendAsync(client, Buffer.from('omitted'), port);
      const [d1] = await r1;
      strictEqual(d1.toString(), 'omitted');

      // send(buf, port, '', cb) -> empty string defaults to 127.0.0.1
      const r2 = once(client, 'message');
      await sendAsync(client, Buffer.from('empty-str'), port, '');
      const [d2] = await r2;
      strictEqual(d2.toString(), 'empty-str');

      // send(buf, offset, length, port, '', cb) -> empty address with slice
      const r3 = once(client, 'message');
      await sendAsync(client, Buffer.from('__sliced__'), 2, 6, port, '');
      const [d3] = await r3;
      strictEqual(d3.toString(), 'sliced');

      // send([buf1, buf2], port, '', cb) -> multi-buffer with empty address
      const r4 = once(client, 'message');
      await sendAsync(
        client,
        [Buffer.from('m1-'), Buffer.from('m2')],
        port,
        ''
      );
      const [d4] = await r4;
      strictEqual(d4.toString(), 'm1-m2');

      // send(buf, port, 'localhost', cb) -> localhost resolves to 127.0.0.1
      const r5 = once(client, 'message');
      await sendAsync(client, 'via-localhost', port, 'localhost');
      const [d5] = await r5;
      strictEqual(d5.toString(), 'via-localhost');

      // connect(port, cb) -> defaults host to 127.0.0.1
      await new Promise((resolve, reject) => {
        client.connect(port, (err) => (err ? reject(err) : resolve()));
      });
      deepStrictEqual(client.remoteAddress(), {
        address: '127.0.0.1',
        family: 'IPv4',
        port,
      });
      const r6 = once(client, 'message');
      await sendAsync(client, 'conn-default');
      const [d6] = await r6;
      strictEqual(d6.toString(), 'conn-default');

      // disconnect then connect(port, '', cb)
      client.disconnect();
      await new Promise((resolve, reject) => {
        client.connect(port, '', (err) => (err ? reject(err) : resolve()));
      });
      const r7 = once(client, 'message');
      await sendAsync(client, 'conn-empty-host');
      const [d7] = await r7;
      strictEqual(d7.toString(), 'conn-empty-host');
    } finally {
      await waitForClose(client);
      await waitForClose(server);
    }
  },
};

// Regression: an oversized reply (EMSGSIZE) on an inbound UDP flow is rejected
// before writing to the platform stream, so the inbound flow stays healthy and
// subsequent replies still originate from the server's listening port.
export const testInboundOversizedReplyRecovery = {
  async test() {
    const server = dgram.createSocket('udp4');
    server.on('message', (msg, rinfo) => {
      if (msg.toString() === 'probe-oversized') {
        server.send(Buffer.alloc(70000), rinfo.port, rinfo.address, (err1) => {
          server.send(
            `recovered:${err1 ? err1.code : 'none'}`,
            rinfo.port,
            rinfo.address
          );
        });
      }
    });

    await new Promise((resolve) => server.bind(0, '127.0.0.1', resolve));
    const port = server.address().port;

    const client = dgram.createSocket('udp4');
    try {
      await new Promise((resolve, reject) => {
        client.connect(port, '127.0.0.1', (err) =>
          err ? reject(err) : resolve()
        );
      });
      const recvP = once(client, 'message');
      await sendAsync(client, 'probe-oversized');
      const [reply, rinfo] = await recvP;
      strictEqual(reply.toString(), 'recovered:EMSGSIZE');
      strictEqual(rinfo.port, port);
    } finally {
      await waitForClose(client);
      await waitForClose(server);
    }
  },
};

// Regression: a dgram.Socket cached on a Durable Object across separate fetch()
// requests transparently reopens its outbound flow in the new request instead
// of losing the first datagram to a cross-request I/O error.
export const testCrossRequestReusedSocketInDurableObject = {
  async test(_ctrl, env) {
    const server = dgram.createSocket('udp4');
    server.on('message', (msg, rinfo) => {
      server.send(`echo:${msg.toString()}`, rinfo.port, rinfo.address);
    });
    await new Promise((resolve) => server.bind(0, '127.0.0.1', resolve));
    const port = server.address().port;

    const id = env.PEERS.idFromName('reuse-peer');
    const stub = env.PEERS.get(id);
    try {
      const r1 = await stub.fetch(
        `http://peer/?port=${port}&msg=req-1&reuse=1`
      );
      strictEqual(r1.status, 200);
      strictEqual(await r1.text(), 'echo:req-1');

      const r2 = await stub.fetch(
        `http://peer/?port=${port}&msg=req-2&reuse=1`
      );
      strictEqual(r2.status, 200);
      strictEqual(await r2.text(), 'echo:req-2');
    } finally {
      await stub.fetch('http://peer/?close=1');
      await waitForClose(server);
    }
  },
};

// Modelled on test-dgram-connect-send-{callback-multi-buffer,empty-array,
// empty-buffer,multi-string-array}: a bound socket connected to its own port
// receives its own datagrams with rinfo.port matching its bound port.
// Runs in a dedicated worker with handle_cross_request_promise_resolution
// because awaiting once(client, 'message') on a self-connected socket resolves
// the fetch() request's promise from the loopback inbound connect() request.
export const testSelfConnectedSocket = {
  async test(_ctrl, env) {
    const res = await env.SELF_CONNECT.fetch('http://self-connect/');
    strictEqual(res.status, 200);
    strictEqual(await res.text(), 'ok');
  },
};

// Regression: a udp4 socket bound to a dual-stack wildcard (*:0) listener
// unwraps IPv4-mapped IPv6 peer addresses (::ffff:127.0.0.1) instead of
// closing IPv4 flows.
export const testWildcardListenerUdp4 = {
  async test() {
    // Claim both declared listeners (udp-a = 127.0.0.1:0, udp-b = *:0).
    const first = dgram.createSocket('udp4');
    const wildcard = dgram.createSocket('udp4');
    const seen = [];
    wildcard.on('message', (msg, rinfo) => {
      seen.push({ text: msg.toString(), rinfo });
      wildcard.send(`wild:${msg.toString()}`, rinfo.port, rinfo.address);
    });

    await new Promise((resolve) => first.bind(0, '127.0.0.1', resolve));
    await new Promise((resolve) => wildcard.bind(0, '0.0.0.0', resolve));

    const client = dgram.createSocket('udp4');
    try {
      const recv = once(client, 'message');
      await sendAsync(
        client,
        'hello-wildcard',
        wildcard.address().port,
        '127.0.0.1'
      );
      const [reply, rinfo] = await recv;
      strictEqual(reply.toString(), 'wild:hello-wildcard');
      strictEqual(rinfo.family, 'IPv4');
      strictEqual(seen.length, 1);
      strictEqual(seen[0].rinfo.family, 'IPv4');
      strictEqual(seen[0].rinfo.address, '127.0.0.1');
    } finally {
      await waitForClose(client);
      await waitForClose(wildcard);
      await waitForClose(first);
    }
  },
};

// Regression: a module-scope dgram.Socket reused across separate stateless
// fetch() requests (distinct IoContexts) transparently reopens its outbound
// flow when the cached flow belonged to an earlier request.
export const testCrossRequestReusedSocketStateless = {
  async test(_ctrl, env) {
    const server = dgram.createSocket('udp4');
    server.on('message', (msg, rinfo) => {
      server.send(`echo:${msg.toString()}`, rinfo.port, rinfo.address);
    });
    await new Promise((resolve) => server.bind(0, '127.0.0.1', resolve));
    const port = server.address().port;

    try {
      const r1 = await env.STATELESS_REUSE.fetch(
        `http://stateless/?port=${port}&msg=first-req`
      );
      strictEqual(r1.status, 200);
      strictEqual(await r1.text(), 'echo:first-req');

      const r2 = await env.STATELESS_REUSE.fetch(
        `http://stateless/?port=${port}&msg=second-req`
      );
      strictEqual(r2.status, 200);
      strictEqual(await r2.text(), 'echo:second-req');
    } finally {
      await env.STATELESS_REUSE.fetch('http://stateless/?close=1');
      await waitForClose(server);
    }
  },
};

// Regression: IP-literal bind/send works when globalThis.process is absent
// (nodejs_compat with no_nodejs_compat_v2).
export const testNoNodejsCompatV2 = {
  async test(_ctrl, env) {
    const server = dgram.createSocket('udp4');
    server.on('message', (msg, rinfo) => {
      server.send(`ok:${msg.toString()}`, rinfo.port, rinfo.address);
    });
    await new Promise((resolve) => server.bind(0, '127.0.0.1', resolve));
    const port = server.address().port;

    try {
      const res = await env.NO_V2.fetch(`http://no-v2/?port=${port}`);
      strictEqual(res.status, 200);
      strictEqual(await res.text(), 'ok:no-v2-ping');
    } finally {
      await waitForClose(server);
    }
  },
};

// Regression: attempting to send from one stateless inbound flow's handler to
// another request's active inbound flow fails with a cross-request error
// without touching or erroring the target flow's WritableStream, leaving the
// target flow intact for both sync and async same-request replies.
export const testCrossRequestInboundSendPreservesFlow = {
  async test() {
    const server = dgram.createSocket('udp4');
    let peer1 = null;
    server.on('message', (msg, rinfo) => {
      const text = msg.toString();
      if (text === 'register') {
        peer1 = { address: rinfo.address, port: rinfo.port };
        server.send('registered', rinfo.port, rinfo.address);
      } else if (text === 'relay' && peer1 !== null) {
        server.send('relayed-from-c2', peer1.port, peer1.address, (err) => {
          server.send(
            err ? `relay-err:${err.message}` : 'relay-ok',
            rinfo.port,
            rinfo.address
          );
        });
      } else if (text === 'async-echo') {
        // Async reply in the same request IoContext works directly.
        void Promise.resolve().then(() => {
          server.send('async-ok', rinfo.port, rinfo.address);
        });
      } else {
        server.send(`echo:${text}`, rinfo.port, rinfo.address);
      }
    });
    await new Promise((resolve) => server.bind(0, '127.0.0.1', resolve));
    const port = server.address().port;

    const c1 = dgram.createSocket('udp4');
    const c2 = dgram.createSocket('udp4');
    try {
      await new Promise((resolve, reject) => {
        c1.connect(port, '127.0.0.1', (err) => (err ? reject(err) : resolve()));
      });
      const regP = once(c1, 'message');
      await sendAsync(c1, 'register');
      const [regReply] = await regP;
      strictEqual(regReply.toString(), 'registered');

      // Client 2 triggers a cross-request send targeting Client 1's inbound flow.
      const relayReplyP = once(c2, 'message');
      await sendAsync(c2, 'relay', port, '127.0.0.1');
      const [relayReply] = await relayReplyP;
      ok(
        relayReply
          .toString()
          .includes('Cannot perform I/O on behalf of a different request'),
        `unexpected cross-request reply: ${relayReply.toString()}`
      );

      // Client 1's inbound flow remains intact for direct and async replies.
      const echoP = once(c1, 'message');
      await sendAsync(c1, 'still-alive');
      const [echoReply, echoInfo] = await echoP;
      strictEqual(echoReply.toString(), 'echo:still-alive');
      strictEqual(echoInfo.port, port);

      const asyncP = once(c1, 'message');
      await sendAsync(c1, 'async-echo');
      const [asyncReply, asyncInfo] = await asyncP;
      strictEqual(asyncReply.toString(), 'async-ok');
      strictEqual(asyncInfo.port, port);
    } finally {
      await waitForClose(c1);
      await waitForClose(c2);
      await waitForClose(server);
    }
  },
};

// Regression: a bound server that connect()s to an active inbound peer replies
// over that inbound flow so the reply originates from the listening port.
export const testConnectedServerRepliesOnInboundFlow = {
  async test() {
    const server = dgram.createSocket('udp4');
    server.on('message', (msg, rinfo) => {
      if (msg.toString() === 'ping') {
        server.connect(rinfo.port, rinfo.address, () => {
          server.send('connected-pong');
        });
      }
    });
    await new Promise((resolve) => server.bind(0, '127.0.0.1', resolve));
    const port = server.address().port;

    const client = dgram.createSocket('udp4');
    try {
      await new Promise((resolve, reject) => {
        client.connect(port, '127.0.0.1', (err) =>
          err ? reject(err) : resolve()
        );
      });
      const pongP = once(client, 'message');
      await sendAsync(client, 'ping');
      const [pong, info] = await pongP;
      strictEqual(pong.toString(), 'connected-pong');
      strictEqual(info.port, port);
    } finally {
      await waitForClose(client);
      await waitForClose(server);
    }

    // Non-canonical IPv6 peer spelling on connect() reuses the inbound flow,
    // canonicalizes remoteAddress(), and continues receiving later datagrams.
    const holder = dgram.createSocket('udp4');
    const server6 = dgram.createSocket('udp6');
    server6.on('message', (msg, rinfo) => {
      const text = msg.toString();
      if (text === 'ping-v6-1') {
        // Spell ::ffff:127.0.0.1 non-canonically on connect().
        const nonCanonical = rinfo.address.replace(
          /^::ffff:/i,
          '0:0:0:0:0:FFFF:'
        );
        server6.connect(rinfo.port, nonCanonical, () => {
          server6.send(`connected-1:${server6.remoteAddress().address}`);
        });
      } else if (text === 'ping-v6-2') {
        server6.send('connected-2');
      }
    });
    await new Promise((resolve) => holder.bind(0, '127.0.0.1', resolve));
    await new Promise((resolve) => server6.bind(0, '::', resolve));
    const port6 = server6.address().port;

    const client6 = dgram.createSocket('udp4');
    try {
      await new Promise((resolve, reject) => {
        client6.connect(port6, '127.0.0.1', (err) =>
          err ? reject(err) : resolve()
        );
      });
      const r1P = once(client6, 'message');
      await sendAsync(client6, 'ping-v6-1');
      const [r1, i1] = await r1P;
      strictEqual(r1.toString(), 'connected-1:::ffff:127.0.0.1');
      strictEqual(i1.port, port6);

      // A second datagram after connect() must pass the connected-peer filter.
      const r2P = once(client6, 'message');
      await sendAsync(client6, 'ping-v6-2');
      const [r2, i2] = await r2P;
      strictEqual(r2.toString(), 'connected-2');
      strictEqual(i2.port, port6);
    } finally {
      await waitForClose(client6);
      await waitForClose(server6);
      await waitForClose(holder);
    }
  },
};

// Regression: overlapping stateless requests sharing a module-scope connected
// dgram.Socket both receive their replies even when request B opens a new
// connected flow and replaces #connectedFlow before request A's reply arrives.
export const testOverlappingConnectedStatelessRequests = {
  async test(_ctrl, env) {
    const getBarrier = () =>
      env.PEERS.get(env.PEERS.idFromName('overlapping-connected-barrier'));
    const server = dgram.createSocket('udp4');
    server.on('message', (msg, rinfo) => {
      const text = msg.toString();
      if (text === 'req-a') {
        void (async () => {
          const barrier = getBarrier();
          await (
            await barrier.fetch('http://do/barrier?op=signal&name=a-arrived')
          ).text();
          await (
            await barrier.fetch('http://do/barrier?op=wait&name=b-arrived')
          ).text();
          server.send('reply:req-a', rinfo.port, rinfo.address);
        })();
      } else if (text === 'req-b') {
        void (async () => {
          const barrier = getBarrier();
          await (
            await barrier.fetch('http://do/barrier?op=signal&name=b-arrived')
          ).text();
          server.send('reply:req-b', rinfo.port, rinfo.address);
        })();
      }
    });
    await new Promise((resolve) => server.bind(0, '127.0.0.1', resolve));
    const port = server.address().port;

    try {
      // Request A opens the initial connected flow and sends 'req-a'; the
      // server holds its reply until Request B arrives.
      const pA = env.STATELESS_REUSE.fetch(
        `http://stateless/?connected=1&port=${port}&msg=req-a`
      );
      await (
        await getBarrier().fetch('http://do/barrier?op=wait&name=a-arrived')
      ).text();

      // Request B sends on the same connected socket while A is in flight,
      // replacing #connectedFlow before A's reply is delivered.
      const pB = env.STATELESS_REUSE.fetch(
        `http://stateless/?connected=1&port=${port}&msg=req-b`
      );
      const [rA, rB] = await Promise.all([pA, pB]);
      strictEqual(rA.status, 200);
      strictEqual(rB.status, 200);
      strictEqual(await rA.text(), 'reply:req-a');
      strictEqual(await rB.text(), 'reply:req-b');
    } finally {
      await env.STATELESS_REUSE.fetch('http://stateless/?connected=1&close=1');
      await waitForClose(server);
    }
  },
};

// Regression: more than MAX_OUTBOUND_FLOWS (128) sequential stateless requests
// on a module-scope socket do not retain dead flows or cause eviction to close
// the current request's live flows when sending to multiple peers.
export const testSequentialStatelessRequestsPastFlowCap = {
  async test(_ctrl, env) {
    const getBarrier = () =>
      env.PEERS.get(env.PEERS.idFromName('past-flow-cap-barrier'));
    const serverA = dgram.createSocket('udp4');
    const serverB = dgram.createSocket('udp4');

    serverA.on('message', (msg, rinfo) => {
      const text = msg.toString();
      if (text === 'first-peer') {
        void (async () => {
          const barrier = getBarrier();
          await (
            await barrier.fetch('http://do/barrier?op=wait&name=second-seen')
          ).text();
          serverA.send('reply:first', rinfo.port, rinfo.address);
        })();
      } else {
        serverA.send(`a:${text}`, rinfo.port, rinfo.address);
      }
    });
    serverB.on('message', (msg, rinfo) => {
      const text = msg.toString();
      if (text === 'second-peer') {
        void (async () => {
          const barrier = getBarrier();
          await (
            await barrier.fetch('http://do/barrier?op=signal&name=second-seen')
          ).text();
          serverB.send('reply:second', rinfo.port, rinfo.address);
        })();
      } else {
        serverB.send(`b:${text}`, rinfo.port, rinfo.address);
      }
    });

    await new Promise((resolve) => serverA.bind(0, '127.0.0.1', resolve));
    await new Promise((resolve) => serverB.bind(0, '0.0.0.0', resolve));
    const portA = serverA.address().port;
    const portB = serverB.address().port;

    try {
      const sinkPort = Number(
        await (await env.SINK.fetch('http://sink/')).text()
      );
      // Run 130 sequential stateless requests to distinct loopback destinations
      // (exceeding MAX_OUTBOUND_FLOWS = 128) on the shared module-scope socket.
      // Send to the dedicated sink listener so loopback does not reply with
      // ICMP port-unreachable (which would prune each flow before eviction runs)
      // and unacknowledged fill packets cannot race with later tests on udp-b.
      for (let i = 1; i <= 130; i++) {
        const host = `127.0.0.${i}`;
        const res = await env.STATELESS_REUSE.fetch(
          `http://stateless/?port=${sinkPort}&host=${host}&msg=fill&fire=1`
        );
        strictEqual(res.status, 200);
        strictEqual(await res.text(), 'sent');
      }

      // A single request sending to serverA (whose reply is held until serverB
      // receives its packet) and then serverB must keep serverA's flow alive.
      const res = await env.STATELESS_REUSE.fetch(
        `http://stateless/?port=${portA}&port2=${portB}`
      );
      strictEqual(res.status, 200);
      strictEqual(await res.text(), 'reply:first,reply:second');
    } finally {
      await env.STATELESS_REUSE.fetch('http://stateless/?close=1');
      await waitForClose(serverB);
      await waitForClose(serverA);
    }
  },
};

// bindSync claims a declared inbound UDP port synchronously, connectSync
// connects a client synchronously, and closing the inbound server tears down
// the flow cleanly.
export const testBindSyncConnectSyncInboundServer = {
  async test() {
    const server = dgram.createSocket('udp4');
    server.on('message', (msg, rinfo) => {
      server.send(`sync-srv:${msg.toString()}`, rinfo.port, rinfo.address);
    });
    const addr = server.bindSync({ port: 0, address: '127.0.0.1' });
    strictEqual(addr.address, '127.0.0.1');
    strictEqual(addr.family, 'IPv4');
    const port = addr.port;
    ok(port > 0);
    strictEqual(server.address().port, port);

    const client = dgram.createSocket('udp4');
    try {
      client.connectSync(port, '127.0.0.1');
      const replyP = once(client, 'message');
      await sendAsync(client, 'hello-sync');
      const [reply, rinfo] = await replyP;
      strictEqual(reply.toString(), 'sync-srv:hello-sync');
      strictEqual(rinfo.address, '127.0.0.1');
      strictEqual(rinfo.port, port);
    } finally {
      await waitForClose(client);
      await waitForClose(server);
    }
  },
};

// Closing a bound inbound UDP server from a different IoContext tears down its
// active inbound flow and unregisters the peer before 'close' fires, so a new
// server bound to the same port immediately receives subsequent datagrams from
// the exact same client source port.
export const testInboundCloseRebindsSameClientPort = {
  async test() {
    let server1 = dgram.createSocket('udp4');
    server1.on('message', (msg, rinfo) => {
      server1.send(`s1:${msg.toString()}`, rinfo.port, rinfo.address);
    });
    await new Promise((resolve) => server1.bind(0, '127.0.0.1', resolve));
    const port = server1.address().port;

    const client = dgram.createSocket('udp4');
    let server2 = null;
    try {
      const r1 = once(client, 'message');
      await sendAsync(client, 'first', port, '127.0.0.1');
      const [d1] = await r1;
      strictEqual(d1.toString(), 's1:first');

      // Keep `client` open so its next send reuses the same OS source port.
      const toClose = server1;
      server1 = null;
      await waitForClose(toClose);

      server2 = dgram.createSocket('udp4');
      server2.on('message', (msg, rinfo) => {
        server2.send(`s2:${msg.toString()}`, rinfo.port, rinfo.address);
      });
      server2.bindSync({ port, address: '127.0.0.1' });

      const r2 = once(client, 'message');
      await sendAsync(client, 'second', port, '127.0.0.1');
      const [d2] = await r2;
      strictEqual(d2.toString(), 's2:second');
    } finally {
      await waitForClose(client);
      if (server1 !== null) {
        await waitForClose(server1);
      }
      if (server2 !== null) {
        await waitForClose(server2);
      }
    }
  },
};
