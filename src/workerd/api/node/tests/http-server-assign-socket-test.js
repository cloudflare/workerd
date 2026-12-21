// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0
//
// ServerResponse.assignSocket() and detachSocket(), used the way injection
// test harnesses and fetch-to-Node adapters use them.
import { ServerResponse } from 'node:http';
import { Duplex, Writable } from 'node:stream';
import { once } from 'node:events';
import { Buffer } from 'node:buffer';
import { setImmediate } from 'node:timers';
import { ok, strictEqual, throws } from 'node:assert';

const req = { method: 'GET', httpVersionMajor: 1, httpVersionMinor: 1 };

// A socket that keeps everything written to it.
function recordingSocket(options = {}) {
  const chunks = [];
  const socket = new Writable({
    ...options,
    write(chunk, _encoding, callback) {
      chunks.push(Buffer.from(chunk));
      setImmediate(callback);
    },
  });
  socket.text = () => Buffer.concat(chunks).toString('latin1');
  return socket;
}

// A socket that splits the response into its head and body.
class HeadBodySocket extends Duplex {
  head = null;
  body = [];
  constructor() {
    super({ allowHalfOpen: true });
  }
  _read() {}
  _write(chunk, encoding, callback) {
    let buf = typeof chunk === 'string' ? Buffer.from(chunk, encoding) : chunk;
    if (this.head === null) {
      const end = buf.indexOf('\r\n\r\n');
      ok(end !== -1, 'the first write holds the whole head');
      this.head = buf.subarray(0, end).toString('latin1');
      buf = buf.subarray(end + 4);
    }
    if (buf.length > 0) this.body.push(Buffer.from(buf));
    callback();
  }
}

function split(raw) {
  const end = raw.indexOf('\r\n\r\n');
  return { head: raw.slice(0, end), body: raw.slice(end + 4) };
}

export const assignSocketSetsSocketAndEmits = {
  async test() {
    const res = new ServerResponse(req);
    // Without a socket the response has neither property, as before.
    strictEqual('socket' in res, false);
    strictEqual('connection' in res, false);

    const socket = recordingSocket();
    const emitted = once(res, 'socket');
    res.assignSocket(socket);
    strictEqual((await emitted)[0], socket);
    strictEqual(res.socket, socket);
    strictEqual(res.connection, socket);
    strictEqual(socket._httpMessage, res);
  },
};

// What an injection harness does: subclass ServerResponse, assign a null
// socket in the constructor and keep the payload from write().
export const injectionHarnessResponse = {
  async test() {
    class InjectResponse extends ServerResponse {
      payload = [];
      constructor(request) {
        super(request);
        this.assignSocket(recordingSocket());
      }
      write(data, encoding, callback) {
        super.write(data, encoding, callback);
        this.payload.push(Buffer.from(data, encoding));
        return true;
      }
      end(data, encoding, callback) {
        if (data) this.write(data, encoding);
        super.end(callback);
      }
    }

    const res = new InjectResponse(req);
    const finished = once(res, 'finish');
    res.setHeader('content-type', 'text/html; charset=utf-8');
    res.end('Hello World!');
    await finished;
    strictEqual(res.statusCode, 200);
    strictEqual(Buffer.concat(res.payload).toString(), 'Hello World!');

    const { head, body } = split(res.socket.text());
    ok(head.startsWith('HTTP/1.1 200 OK\r\n'), head);
    ok(head.includes('\r\ncontent-type: text/html; charset=utf-8'), head);
    // end(data) goes through write(), so the length isn't known up front
    // and the body is chunked, as in Node.
    ok(head.includes('\r\nTransfer-Encoding: chunked'), head);
    strictEqual(body, 'c\r\nHello World!\r\n0\r\n\r\n');
  },
};

// What a fetch-to-Node adapter does: a Duplex socket, with chunked encoding
// turned off, so the body is the bytes after the head.
export const adapterResponseWithoutChunking = {
  async test() {
    const socket = new HeadBodySocket();
    const res = new ServerResponse(req);
    res.assignSocket(socket);
    res.useChunkedEncodingByDefault = false;
    res.once('finish', () => socket.end());

    res.writeHead(201, { 'content-type': 'application/octet-stream' });
    res.write('ab');
    res.write(Buffer.from('cd'));
    res.end(new Uint8Array([0x65, 0x66]));
    await once(socket, 'finish');

    ok(socket.head.startsWith('HTTP/1.1 201 Created\r\n'), socket.head);
    ok(
      socket.head.includes('\r\ncontent-type: application/octet-stream'),
      socket.head
    );
    ok(!/transfer-encoding/i.test(socket.head), socket.head);
    strictEqual(Buffer.concat(socket.body).toString(), 'abcdef');
  },
};

// A body written before the head was sent, as a Buffer: the head goes out
// first, ahead of the queued chunk.
export const adapterResponseBufferFirstWrite = {
  async test() {
    const socket = new HeadBodySocket();
    const res = new ServerResponse(req);
    res.assignSocket(socket);
    res.useChunkedEncodingByDefault = false;
    const finished = once(res, 'finish');
    res.end(Buffer.from('{"ok":true}'));
    await finished;
    ok(socket.head.startsWith('HTTP/1.1 200 OK\r\n'), socket.head);
    // Without chunked encoding, Node frames the body by closing the
    // connection and sends no length.
    ok(socket.head.includes('\r\nConnection: close'), socket.head);
    ok(!/content-length/i.test(socket.head), socket.head);
    strictEqual(Buffer.concat(socket.body).toString(), '{"ok":true}');
  },
};

// With chunked encoding on, the socket gets a chunked body, as in Node.
export const chunkedBodyIsFramed = {
  async test() {
    const socket = recordingSocket();
    const res = new ServerResponse(req);
    res.assignSocket(socket);
    const finished = once(res, 'finish');
    res.writeHead(200);
    res.write('Hello');
    res.end(', World');
    await finished;

    const { head, body } = split(socket.text());
    ok(head.includes('\r\nTransfer-Encoding: chunked'), head);
    strictEqual(body, '5\r\nHello\r\n7\r\n, World\r\n0\r\n\r\n');
  },
};

// Writes buffered while the response is corked go out as one chunk.
export const corkedChunksAreOneChunk = {
  async test() {
    const socket = recordingSocket();
    const res = new ServerResponse(req);
    res.assignSocket(socket);
    const finished = once(res, 'finish');
    res.writeHead(200);
    res.write('');
    res.cork();
    res.write('ab');
    res.write('cde');
    res.uncork();
    res.end();
    await finished;

    const { body } = split(socket.text());
    strictEqual(body, '5\r\nabcde\r\n0\r\n\r\n');
  },
};

// end() flushes chunks still corked before the last chunk.
export const endFlushesCorkedChunks = {
  async test() {
    const socket = recordingSocket();
    const res = new ServerResponse(req);
    res.assignSocket(socket);
    const finished = once(res, 'finish');
    res.writeHead(200);
    res.write('');
    res.cork();
    res.write('ab');
    res.end('c');
    await finished;

    const { body } = split(socket.text());
    strictEqual(body, '3\r\nabc\r\n0\r\n\r\n');
  },
};

// write() returns what the socket's write() returns.
export const writeReportsSocketBackpressure = {
  async test() {
    const socket = recordingSocket({ highWaterMark: 4 });
    const res = new ServerResponse(req);
    res.assignSocket(socket);
    res.useChunkedEncodingByDefault = false;
    res.writeHead(200);
    strictEqual(res.write('more than four bytes'), false);
    await once(socket, 'drain');
    res.end();
  },
};

export const secondAssignThrows = {
  test() {
    const socket = recordingSocket();
    const res = new ServerResponse(req);
    res.assignSocket(socket);
    throws(() => new ServerResponse(req).assignSocket(socket), {
      code: 'ERR_HTTP_SOCKET_ASSIGNED',
      name: 'Error',
      message: 'ServerResponse has an already assigned socket',
    });
    throws(() => res.assignSocket(socket), {
      code: 'ERR_HTTP_SOCKET_ASSIGNED',
    });
  },
};

export const detachSocketClearsBothSides = {
  async test() {
    const socket = recordingSocket();
    const res = new ServerResponse(req);
    res.assignSocket(socket);
    throws(() => new ServerResponse(req).detachSocket(socket), {
      code: 'ERR_ASSERTION',
    });
    res.detachSocket(socket);
    strictEqual(res.socket, null);
    strictEqual(res.connection, null);
    strictEqual(socket._httpMessage, null);

    // The socket can then be given to another response, and the detached
    // response's close no longer comes from it.
    let closed = false;
    res.on('close', () => {
      closed = true;
    });
    const other = new ServerResponse(req);
    other.assignSocket(socket);
    strictEqual(socket._httpMessage, other);
    const otherClosed = once(other, 'close');
    socket.destroy();
    await otherClosed;
    strictEqual(closed, false);
  },
};

export const socketCloseClosesResponse = {
  async test() {
    const socket = recordingSocket();
    const res = new ServerResponse(req);
    res.assignSocket(socket);
    const closed = once(res, 'close');
    socket.destroy();
    await closed;
    strictEqual(res.destroyed, true);
    strictEqual(res.closed, true);
  },
};

export const destroyDestroysSocket = {
  async test() {
    const socket = recordingSocket();
    const res = new ServerResponse(req);
    res.assignSocket(socket);
    const socketClosed = once(socket, 'close');
    res.destroy();
    await socketClosed;
    strictEqual(socket.destroyed, true);
  },
};
