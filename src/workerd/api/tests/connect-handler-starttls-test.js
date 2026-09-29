// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0
//
// startTls() coverage for the connect() handler, on both transports that can deliver a CONNECT to
// a handler: a TCP listener configured with a keypair, and a service binding. The tests live apart
// from connect-handler-test.js because that module is also embedded by tail-worker-test.wd-test,
// whose config has neither a keypair nor the service bindings these tests need.
import { connect } from 'cloudflare:sockets';
import { WorkerEntrypoint } from 'cloudflare:workers';
import { ok, rejects, strictEqual } from 'assert';

// Reads from `reader` until a full CRLF-terminated line is available and returns it, line ending
// included. The miniature STARTTLS protocol below is line-based and strictly alternating, so a
// single read almost always yields exactly one line, but nothing about the stream guarantees that.
async function readLine(reader) {
  const dec = new TextDecoder();
  let line = '';
  while (!line.endsWith('\r\n')) {
    const { value, done } = await reader.read();
    ok(!done, `peer closed mid-line: ${line}`);
    line += dec.decode(value, { stream: true });
  }
  return line;
}

// Exercises startTls() on the TCP listener path. The listener's socket carries a keypair, so both
// ends run a real handshake: the handler's startTls() serves it and this side's verifies the
// certificate against the trusted certificate the `internet` service was given.
export const startTlsViaTcpListener = {
  async test() {
    const socket = connect('localhost:8084', { secureTransport: 'starttls' });
    await socket.opened;

    const tlsSock = socket.startTls();
    const dec = new TextDecoder();
    let result = '';
    for await (const chunk of tlsSock.readable) {
      result += dec.decode(chunk, { stream: true });
    }
    result += dec.decode();
    strictEqual(result, 'hello-over-tls');

    await tlsSock.closed;
  },
};

// Speaks the client side of the miniature STARTTLS protocol that StartTlsEndpoint (in
// connect-handler-test-proxy.js) and StartTlsServer below serve.
async function speakStartTlsClient(socket) {
  const enc = new TextEncoder();
  await socket.opened;

  let reader = socket.readable.getReader();
  let writer = socket.writable.getWriter();
  strictEqual(await readLine(reader), '220 ready\r\n');
  await writer.write(enc.encode('STARTTLS\r\n'));
  strictEqual(await readLine(reader), '220 go ahead\r\n');

  // startTls() requires the streams to be unlocked: it detaches them from this socket and hands
  // the connection to the socket it returns.
  reader.releaseLock();
  writer.releaseLock();

  const secure = socket.startTls();
  await secure.opened;

  reader = secure.readable.getReader();
  writer = secure.writable.getWriter();
  await writer.write(enc.encode('EHLO client\r\n'));
  strictEqual(await readLine(reader), '250 secure\r\n');
  await writer.close();

  // The service binding's pipe outlives the handler that served it, so nothing reports a
  // write-disconnect here. What ends the upgraded socket is the EOF the server sent by closing
  // its own writer, and reading it is what settles `closed`, allowHalfOpen being false.
  strictEqual((await reader.read()).done, true);
  reader.releaseLock();
  await secure.closed;
}

// Exercises startTls() on the service-binding path, where neither end of the tunnel can perform a
// TLS handshake: the bytes never leave the runtime. Both ends still have to call startTls(),
// because the protocol they speak announces the upgrade in-band and each end swaps its stream over
// to a fresh Socket at that point in the stream.
export const startTlsViaServiceBinding = {
  async test(ctrl, env) {
    await speakStartTlsClient(
      env.STARTTLS_TARGET.connect('smtp.example.com:25', {
        secureTransport: 'starttls',
      })
    );
  },
};

// Exercises startTls() through a connect() handler that does nothing but proxyTo() an upstream
// socket. The handler never calls startTls(): the client's call is forwarded to the upstream
// socket, which runs a real handshake with StartTlsServer, verified against the certificate the
// `internet` service trusts. The client is the same one startTlsViaServiceBinding uses, so it
// cannot tell the two apart.
export const startTlsForwardedByProxyTo = {
  async test(ctrl, env) {
    await speakStartTlsClient(
      env.STARTTLS_PROXY.connect('smtp.example.com:25', {
        secureTransport: 'starttls',
      })
    );
  },
};

// Speaks the client side of the same protocol up to the upgrade, to a handler that answers the
// upgrade request and then does not upgrade its own end, and checks that startTls() fails with
// `message`.
async function expectStartTlsRefused(socket, message) {
  const enc = new TextEncoder();
  await socket.opened;

  const reader = socket.readable.getReader();
  const writer = socket.writable.getWriter();
  strictEqual(await readLine(reader), '220 ready\r\n');
  await writer.write(enc.encode('STARTTLS\r\n'));
  strictEqual(await readLine(reader), '220 go ahead\r\n');
  reader.releaseLock();
  writer.releaseLock();

  const secure = socket.startTls();
  await rejects(secure.opened, { message });
}

// The handler finishes without upgrading, although its socket outlives it.
export const startTlsRefusedByHandlerFinishing = {
  async test(ctrl, env) {
    await expectStartTlsRefused(
      // The handler can finish before this side calls startTls(), and that ends the tunnel. With
      // allowHalfOpen, reaching the end of the tunnel does not close this socket, so its startTls()
      // still reaches the handler's side and hears why.
      env.FINISHES_WITHOUT_STARTTLS.connect('smtp.example.com:25', {
        secureTransport: 'starttls',
        allowHalfOpen: true,
      }),
      'The connect() handler finished without starting TLS.'
    );
  },
};

// The handler closes its socket instead of upgrading it.
export const startTlsRefusedByHandlerClosing = {
  async test(ctrl, env) {
    await expectStartTlsRefused(
      // As in startTlsRefusedByHandlerFinishing.
      env.CLOSES_WITHOUT_STARTTLS.connect('smtp.example.com:25', {
        secureTransport: 'starttls',
        allowHalfOpen: true,
      }),
      "The connect() handler's socket closed before it started TLS."
    );
  },
};

// Serves the TCP listener on port 8085 for startTlsForwardedByProxyTo: the protocol
// StartTlsEndpoint serves, with a real handshake at the upgrade.
export class StartTlsServer extends WorkerEntrypoint {
  async connect(socket) {
    strictEqual(socket.secureTransport, 'starttls');

    const enc = new TextEncoder();
    let reader = socket.readable.getReader();
    let writer = socket.writable.getWriter();
    await writer.write(enc.encode('220 ready\r\n'));
    strictEqual(await readLine(reader), 'STARTTLS\r\n');
    await writer.write(enc.encode('220 go ahead\r\n'));

    reader.releaseLock();
    writer.releaseLock();

    const secure = socket.startTls();
    reader = secure.readable.getReader();
    writer = secure.writable.getWriter();
    strictEqual(await readLine(reader), 'EHLO client\r\n');
    await writer.write(enc.encode('250 secure\r\n'));

    reader.releaseLock();
    await writer.close();
  }
}

// Serves the TCP listener on port 8084 for startTlsViaTcpListener.
export default {
  async connect(socket) {
    // The listener offers the upgrade because its socket is configured with a keypair.
    strictEqual(socket.secureTransport, 'starttls');

    const tlsSock = socket.startTls();
    const writer = tlsSock.writable.getWriter();
    await writer.write(new TextEncoder().encode('hello-over-tls'));
    await writer.close();
  },
};
