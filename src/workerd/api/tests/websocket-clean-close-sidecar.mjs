// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

import assert from 'node:assert/strict';
import { createHash } from 'node:crypto';
import { createServer } from 'node:http';

const disconnections = new Map();
const server = createServer(async (req, res) => {
  const url = new URL(req.url, 'http://localhost');
  const id = url.searchParams.get('id');
  const disconnected = disconnections.get(id);
  if (url.pathname !== '/closed' || !disconnected) {
    res.writeHead(404).end();
    return;
  }
  const result = await disconnected;
  disconnections.delete(id);
  res.writeHead(200, { 'Content-Type': 'application/json' });
  res.end(JSON.stringify(result));
});

function closeFrame(payload) {
  return Buffer.concat([Buffer.from([0x88, payload.length]), payload]);
}

server.on('upgrade', (req, socket, head) => {
  const url = new URL(req.url, 'http://localhost');
  const peerInitiated = url.pathname === '/peer';
  const closePayload = Buffer.concat([
    Buffer.from([0x03, 0xe8]),
    Buffer.from('normal shutdown'),
  ]);
  let receivedClose;
  disconnections.set(
    url.searchParams.get('id'),
    new Promise((resolve) => {
      socket.once('close', () => resolve(receivedClose ?? null));
    })
  );
  socket.once('end', () => socket.end());
  socket.on('error', (error) => {
    console.error(error);
  });

  let pending = Buffer.alloc(0);
  function receive(chunk) {
    pending = Buffer.concat([pending, chunk]);
    while (pending.length >= 2) {
      // The fixture accepts only short, masked, unfragmented client frames.
      assert.ok(pending[0] & 0x80);
      assert.ok(pending[1] & 0x80);
      const length = pending[1] & 0x7f;
      assert.ok(length <= 125);
      if (pending.length < 6 + length) return;
      const opcode = pending[0] & 0x0f;
      const payload = Buffer.from(pending.subarray(6, 6 + length));
      for (let i = 0; i < length; ++i) {
        payload[i] ^= pending[2 + (i % 4)];
      }
      pending = pending.subarray(6 + length);
      if (opcode === 1) {
        assert.ok(peerInitiated);
        assert.equal(payload.toString(), 'ready');
        socket.write(closeFrame(closePayload));
      } else {
        assert.equal(opcode, 8);
        assert.deepEqual(payload, closePayload);
        receivedClose = {
          code: payload.readUInt16BE(0),
          reason: payload.subarray(2).toString(),
        };
        switch (url.pathname) {
          case '/peer':
            socket.end();
            break;
          case '/client':
            socket.end(closeFrame(payload));
            break;
          default:
            assert.fail(`Unexpected close scenario: ${url.pathname}`);
        }
      }
    }
  }
  socket.on('data', receive);

  const acceptKey = createHash('sha1')
    .update(
      req.headers['sec-websocket-key'] + '258EAFA5-E914-47DA-95CA-C5AB0DC85B11'
    )
    .digest('base64');
  socket.write(
    'HTTP/1.1 101 Switching Protocols\r\n' +
      'Upgrade: websocket\r\n' +
      'Connection: Upgrade\r\n' +
      `Sec-WebSocket-Accept: ${acceptKey}\r\n\r\n`
  );
  if (head.length > 0) receive(head);
});

server.listen({ port: 0, host: process.env.SIDECAR_HOSTNAME }, () => {
  console.log(`CLEAN_CLOSE_SERVER_PORT=${server.address().port}`);
});
