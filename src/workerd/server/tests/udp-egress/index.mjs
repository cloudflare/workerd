import { connect } from 'cloudflare:sockets';

function check(value, message) {
  if (!value) throw new Error(message);
}

async function send(request) {
  for (const Stream of [ReadableStream, WritableStream]) {
    let disabled = false;
    try {
      new Stream();
    } catch (error) {
      disabled = error.message.includes('streams_enable_constructors');
    }
    check(disabled, 'UDP must preserve disabled public stream constructors');
  }
  const url = new URL(request.url);
  const address = {
    hostname: url.searchParams.get('host') ?? '127.0.0.1',
    port: Number(url.searchParams.get('port')),
  };
  const socket = connect(address, { protocol: 'udp' });
  check(socket.protocol === 'udp', 'incorrect protocol');
  let byobRejected = false;
  try {
    socket.readable.getReader({ mode: 'byob' });
  } catch (e) {
    byobRejected = e instanceof TypeError;
  }
  check(byobRejected, 'UDP readable must be a value stream');
  const writer = socket.writable.getWriter();
  let lastWrite;
  let expectedCloseError;
  try {
    if (url.pathname === '/denied') {
      const results = await Promise.allSettled([
        socket.opened,
        writer.write(new Uint8Array([1])),
        writer.closed,
        socket.closed,
      ]);
      check(
        results.every(
          (r) =>
            r.status === 'rejected' &&
            r.reason.message === 'No permitted UDP destination address.'
        ),
        'all UDP setup rejections must preserve the same useful error'
      );
      expectedCloseError = results[0].reason;
      return new Response('denied');
    }
    if (url.pathname === '/oversized') {
      await writer.write(new Uint8Array(65508)).then(
        () => {
          throw new Error('oversized write succeeded');
        },
        (error) => {
          expectedCloseError = error;
          check(
            error instanceof RangeError &&
              error.message === 'UDP payload exceeds the 65507-byte limit.',
            'expected standalone UDP payload-limit RangeError'
          );
        }
      );
    } else if (url.pathname === '/read-after-failed-write') {
      await socket.opened;
      await writer.write('invalid').then(
        () => {
          throw new Error('invalid write succeeded');
        },
        (error) => {
          expectedCloseError = error;
          check(error instanceof TypeError, 'expected invalid-chunk TypeError');
        }
      );
    } else if (url.pathname === '/echo') {
      const bytes = new Uint8Array([0, 32, 255]);
      await writer.write(bytes);
      const { value, done } = await socket.readable.getReader().read();
      check(!done && value instanceof Uint8Array, 'expected Uint8Array packet');
      check(
        value.length === bytes.length && value.every((v, i) => v === bytes[i]),
        'bad reply'
      );
    } else {
      // Intentionally write before awaiting opened, and never read or wait for a reply.
      await writer.write(new Uint8Array());
      await writer.write(new Uint8Array([0, 32, 255]));
      const backing = new Uint8Array([99, 1, 2, 3, 99]);
      await writer.write(backing.subarray(1, 4));
      // Typed-array elements are not converted: only the view's raw byte range is sent.
      for (const View of [
        Int8Array,
        Uint8ClampedArray,
        Int16Array,
        Uint16Array,
        Int32Array,
        Uint32Array,
        BigInt64Array,
        BigUint64Array,
        Float32Array,
        Float64Array,
      ]) {
        const width = View.BYTES_PER_ELEMENT;
        const bytes = new Uint8Array(4 * width).fill(99);
        bytes.fill(42, width, 3 * width);
        await writer.write(new View(bytes.buffer, width, 2));
      }
      await writer.write(
        new DataView(new Uint8Array([99, 42, 42, 42, 99]).buffer, 1, 3)
      );
      await writer.write(new ArrayBuffer(0));
      await writer.write(new Uint8Array(1500).fill(42).buffer);
      // close() must drain this queued packet even before its write promise is awaited.
      lastWrite = writer.write(
        new Uint8Array(Number(url.searchParams.get('size') ?? 9000)).fill(42)
      );
      // A failed close can skip the final await; observe rejection immediately as well.
      lastWrite.catch(() => {});
    }
  } finally {
    writer.releaseLock();
    await socket.close().then(
      () => check(!expectedCloseError, 'close swallowed the UDP failure'),
      (error) => {
        if (!expectedCloseError) throw error;
        check(
          error === expectedCloseError,
          'close must preserve the UDP failure'
        );
      }
    );
    if (
      url.pathname === '/oversized' ||
      url.pathname === '/read-after-failed-write'
    ) {
      await socket.closed.then(
        () => {
          throw new Error('socket.closed swallowed the UDP write failure');
        },
        (error) =>
          check(
            error === expectedCloseError,
            'socket.closed must preserve the write error'
          )
      );
    }
    await lastWrite;
  }
  if (url.pathname === '/read-after-failed-write') {
    await socket.readable
      .getReader()
      .read()
      .then(
        () => {
          throw new Error('read after failed close succeeded');
        },
        (error) =>
          check(
            error.message === 'This socket has been closed.',
            'expected closed-socket error'
          )
      );
  }
  return new Response('sent');
}

export class Sender {
  constructor(state) {
    this.state = state;
  }
  async fetch(request) {
    // The outgoing open must wait for this storage operation's output gate.
    const stored = this.state.storage.put('sent', true);
    const sent = send(request);
    await stored;
    return sent;
  }
}

let heldSocket;
export default {
  async fetch(request, env) {
    const url = new URL(request.url);
    if (url.pathname === '/binding') {
      try {
        env.NET.connect('127.0.0.1:8125', { protocol: 'udp' });
      } catch (error) {
        check(
          error instanceof TypeError &&
            error.message === 'UDP is not supported through service bindings.',
          'expected binding rejection'
        );
        return new Response('unsupported');
      }
      throw new Error('service binding UDP was accepted');
    }
    if (url.pathname === '/held') {
      heldSocket = connect(`127.0.0.1:${url.searchParams.get('port')}`, {
        protocol: 'udp',
      });
      await heldSocket.writable.getWriter().write(new Uint8Array([42]));
      const reader = heldSocket.readable.getReader();
      await reader.read();
      reader.releaseLock();
      await heldSocket.close();
      return new Response('closed');
    }
    if (url.pathname === '/foreign-close') {
      let rejected = false;
      try {
        await heldSocket.close();
      } catch (error) {
        rejected = error.message.includes('different request');
      }
      check(rejected, 'foreign close must reject');
      return new Response('rejected');
    }
    if (new URL(request.url).pathname === '/object') {
      return env.OBJECT.get(env.OBJECT.idFromName('sender')).fetch(request);
    }
    return send(request);
  },
};
