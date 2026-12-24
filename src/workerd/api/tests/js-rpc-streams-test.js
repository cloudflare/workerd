// Copyright (c) 2024 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0
import assert from 'node:assert';

export let connectBinding = {
  async test(controller, env, ctx) {
    let socket = await env.MyService.connect('localhost:8081');
    await socket.opened;
    const dec = new TextDecoder();
    let result = '';
    for await (const chunk of socket.readable) {
      result += dec.decode(chunk, { stream: true });
    }
    result += dec.decode();
    assert.strictEqual(result, 'hello');
    await socket.closed;
  },
};

// Socket transfer over RPC is only exercised in the socket (loopback) variants of this test.
// The in-process variants can't sustain it: once getSocket() returns, the producer's request
// context tears down (there is no persistent RPC session to hold it open), so the byte pump
// feeding the transferred readable stops. The `socketTransfer` marker binding is present only
// in js-rpc-socket-streams-test.wd-test and js-rpc-socket-streams-ts-test.wd-test.
export let socketTransfer = {
  async test(controller, env, ctx) {
    if (!env.socketTransfer) {
      return;
    }

    // A Socket returned over RPC is transferred to the caller. Verify a real byte round-trip
    // through the reconstructed (transferred) socket: getSocket() connects to our connect()
    // handler which writes "hello" and closes, so reading to EOF must yield "hello".
    {
      const socket = await env.MyService.getSocket();

      // The `opened` metadata must survive the transfer: getSocket() connected to
      // 'localhost:1234', so the deserialized socket should report that as its remote address.
      const info = await socket.opened;
      assert.strictEqual(info.remoteAddress, 'localhost:1234');

      const dec = new TextDecoder();
      let result = '';
      for await (const chunk of socket.readable) {
        result += dec.decode(chunk, { stream: true });
      }
      result += dec.decode();
      assert.strictEqual(result, 'hello');
    }

    // Exercise the write direction through a transferred socket: getEchoSocket() connects to an
    // echo handler, so bytes we write must come back unchanged. This proves both socket.writable
    // and socket.readable survive the RPC transfer.
    {
      const socket = await env.MyService.getEchoSocket();
      await socket.opened;

      const enc = new TextEncoder();
      const dec = new TextDecoder();
      const writer = socket.writable.getWriter();
      await writer.write(enc.encode('ping'));
      await writer.close();

      let result = '';
      for await (const chunk of socket.readable) {
        result += dec.decode(chunk, { stream: true });
      }
      result += dec.decode();
      assert.strictEqual(result, 'ping');
    }
  },
};

export let streams = {
  async test(controller, env, ctx) {
    // Send WritableStream.
    {
      let { readable, writable } = new IdentityTransformStream();
      let promise = env.MyService.writeToStream(writable);
      let text = await new Response(readable).text();
      assert.strictEqual(text, 'foo, bar, baz!');
      await promise;
    }

    {
      const dec = new TextDecoder();
      let result = '';
      const { promise, resolve } = Promise.withResolvers();
      const writable = new WritableStream({
        write(chunk) {
          result += dec.decode(chunk, { stream: true });
        },
        close() {
          result += dec.decode();
          resolve();
        },
      });
      const p1 = env.MyService.writeToStream(writable);
      await promise;
      assert.strictEqual(result, 'foo, bar, baz!');
      await p1;
    }

    {
      // In this test, the remote side writes a chunk to the stream below, which throws
      // an error. Ideally the error would propagate back to the calling side so that the
      // remote knows the stream failed and can no longer be written to. The call to
      // writeToStreamExpectingError should throw because the error should be propagated
      // through the round trip.
      let _result = '';
      let writeCalled = 0;
      const writable = new WritableStream({
        write(chunk) {
          writeCalled++;
          throw new Error('boom');
        },
      });

      try {
        await env.MyService.writeToStreamExpectingError(writable);
        throw new Error('should have thrown');
      } catch (err) {
        assert.strictEqual(err.message, 'boom');
        // The write method should have been called once.
        assert.strictEqual(writeCalled, 1);
      }
    }

    {
      // In this test, the remote side aborts the writable stream it receives.
      // The abort should propagate such that the abort algorithm is called and the
      // writeToStreamAbort call should succeed. The error passed on to abort(reason)
      // should be the error that was given on the remote side when abort is called,
      // but we currently do not propagate the abort reason through. What ends up
      // happening is that the local stream is dropped with a generic cancelation
      // error.
      const { promise, resolve } = Promise.withResolvers();
      const writable = new WritableStream({
        write(chunk) {},
        abort(reason) {
          resolve(reason);
        },
      });
      await env.MyService.writeToStreamAbort(writable);
      const reason = await promise;
      // TODO(someday): The reason should be the error that was passed to abort on the
      // remote side, but we currently do not propagate this. We end up with a generic
      // disconnection error instead, which certainly not ideal.
      assert.strictEqual(
        reason.message,
        'WritableStream received over RPC was disconnected because the remote execution ' +
          'context has ended.'
      );
    }

    // TODO(someday): Is there any way to construct an encoded WritableStream? Only system
    //   streams can be encoded, but there's no API that returns an encoded WritableStream I think.

    // Send ReadableStream.
    {
      let { readable, writable } = new IdentityTransformStream();
      let promise = env.MyService.readFromStream(readable);

      let writer = writable.getWriter();
      let enc = new TextEncoder();
      await writer.write(enc.encode('foo, '));
      await writer.write(enc.encode('bar, '));
      await writer.write(enc.encode('baz!'));
      await writer.close();

      assert.strictEqual(await promise, 'foo, bar, baz!');
    }

    // Send a JS-backed ReadableStream.
    {
      let controller;
      let readable = new ReadableStream({
        start(c) {
          controller = c;
        },
      });
      let promise = env.MyService.readFromStream(readable);

      let enc = new TextEncoder();
      controller.enqueue(enc.encode('foo, '));
      controller.enqueue(enc.encode('bar, '));
      controller.enqueue(enc.encode('baz!'));
      controller.close();

      assert.strictEqual(await promise, 'foo, bar, baz!');
    }

    // Send streams that are locked.
    {
      let { readable, writable } = new IdentityTransformStream();

      let writer = writable.getWriter();
      let enc = new TextEncoder();
      writer.write(enc.encode('foo'));

      let reader = readable.getReader();

      assert.rejects(env.MyService.writeToStream(writable), {
        name: 'TypeError',
        message: 'The WritableStream has been locked to a writer.',
      });
      assert.rejects(env.MyService.readFromStream(readable), {
        name: 'TypeError',
        message: 'The ReadableStream has been locked to a reader.',
      });

      // Verify the streams still work.
      let dec = new TextDecoder();
      assert.strictEqual(dec.decode((await reader.read()).value), 'foo');

      writer.write(enc.encode('bar'));
      assert.strictEqual(dec.decode((await reader.read()).value), 'bar');

      writer.close();
      assert.strictEqual((await reader.read()).done, true);
    }

    // Receive ReadableStream.
    {
      let readable = await env.MyService.returnReadableStream();
      let text = await new Response(readable).text();
      assert.strictEqual(text, 'foo, bar, baz!');
    }

    // Receive multiple ReadableStreams.
    {
      let readables = await env.MyService.returnMultipleReadableStreams();
      assert.strictEqual(
        await new Response(readables[0]).text(),
        'foo, bar, baz!'
      );
      assert.strictEqual(
        await new Response(readables[1]).text(),
        'foo, bar, baz!'
      );
    }

    // Send ReadableStream, but fail to fully write it.
    {
      let { readable, writable } = new IdentityTransformStream();
      let promise = env.MyService.readFromStream(readable);

      let writer = writable.getWriter();
      let enc = new TextEncoder();
      await writer.write(enc.encode('foo, '));
      await writer.write(enc.encode('bar, '));
      await writer.write(enc.encode('baz!'));
      await writer.abort('foo');

      await assert.rejects(promise, {
        name: 'Error',
        // TODO(someday): Propagate the actual error.
        message: 'ReadableStream received over RPC disconnected prematurely.',
      });
    }

    // Send fixed-length ReadableStream.
    {
      let { readable, writable } = new FixedLengthStream(
        'foo, bar, baz!'.length
      );
      let promise = env.MyService.readFromStream(readable);

      let writer = writable.getWriter();
      let enc = new TextEncoder();
      await writer.write(enc.encode('foo, '));
      await writer.write(enc.encode('bar, '));
      await writer.write(enc.encode('baz!'));
      await writer.close();

      assert.strictEqual(await promise, 'foo, bar, baz!');
    }

    // Send an encoded ReadableStream
    {
      let gzippedResp = await env.self.fetch('http://foo/gzip');

      let text = await env.MyService.readFromStream(gzippedResp.body);

      assert.strictEqual(text, 'this text was gzipped');
    }

    // Round trip streams.
    {
      let { readable, writable } = new IdentityTransformStream();

      readable = await env.MyService.roundTrip(readable);
      writable = await env.MyService.roundTrip(writable);

      let readPromise = new Response(readable).text();

      let writer = writable.getWriter();
      let enc = new TextEncoder();
      await writer.write(enc.encode('foo, '));
      await writer.write(enc.encode('bar, '));
      await writer.write(enc.encode('baz!'));
      await writer.close();

      assert.strictEqual(await readPromise, 'foo, bar, baz!');
    }

    // Perform an HTTP request whose response uses a ReadableStream obtained over RPC.
    {
      let resp = await env.self.fetch('http://foo/stream-from-rpc');

      assert.strictEqual(await resp.text(), 'foo, bar, baz!');
    }

    // Same, but the stream has a known length and the response is gzip-encoded, so the body is
    // pumped by length into an encoder that must still be ended afterwards.
    {
      let resp = await env.self.fetch('http://foo/gzip-body-from-rpc');

      assert.strictEqual(resp.headers.get('Content-Encoding'), 'gzip');
      assert.strictEqual(await resp.text(), 'Response body!');
    }

    // When the producer of a stream obtained over RPC fails partway through, the response must
    // fail rather than end cleanly with truncated content. Depending on the transport, the failure
    // surfaces either from fetch() or from reading the body.
    await assert.rejects(async () => {
      let resp = await env.self.fetch('http://foo/aborted-stream-from-rpc');
      await resp.text();
    });
  },
};

export const rpcStreamLength = {
  async test(controller, env) {
    for (const text of ['', 'known remaining bytes']) {
      assert.deepStrictEqual(
        await env.MyService.inspectStreamLength(new Response(text).body),
        { length: String(text.length), text }
      );
      const returned = await env.MyService.roundTrip(new Response(text).body);
      const response = await env.self.fetch('http://foo/stream-length', {
        method: 'POST',
        body: returned,
      });
      assert.deepStrictEqual(await response.json(), {
        length: String(text.length),
        text,
      });
    }
  },
};

export let serializeHttpTypes = {
  async test(controller, env, ctx) {
    {
      let headers = await env.MyService.returnEmptyHeaders();
      assert.deepEqual([...headers], []);
    }

    {
      let headers = await env.MyService.returnHeaders();
      assert.strictEqual(headers instanceof Headers, true);

      // Awkwardly, there's actually no API to get the non-lowercased header names.
      assert.deepEqual(
        [...headers],
        [
          ['content-length', '123'],
          ['corge', '!@#'],
          ['foo', 'bar'],
          ['set-cookie', 'abc'],
          ['set-cookie', 'def'],
        ]
      );

      assert.deepEqual(headers.getSetCookie(), ['abc', 'def']);
    }

    {
      let req = await env.MyService.returnRequest();

      assert.strictEqual(req.url, 'http://my-url.com');
      assert.strictEqual(req.method, 'PUT');
      assert.strictEqual(req.headers.get('Accept-Encoding'), 'bazzip');
      assert.strictEqual(req.headers.get('Foo'), 'Bar');
      assert.strictEqual(req.redirect, 'manual');

      assert.strictEqual(await req.text(), 'Hello every body!');

      assert.deepEqual(req.cf, {
        abc: 123,
        hello: 'goodbye',
      });
    }

    {
      let req = await env.MyService.roundTrip(
        new Request('http://foo', { signal: AbortSignal.timeout(100) })
      );
      assert.strictEqual(req.url, 'http://foo');
      assert.ok(req.signal instanceof AbortSignal);
    }

    {
      let req = await env.MyService.returnResponse();

      assert.strictEqual(req.status, 404);
      assert.strictEqual(req.statusText, '');
      assert.strictEqual(req.headers.get('Content-Type'), 'abc');
      assert.deepEqual(req.cf, { foo: 123, bar: 'def' });

      assert.strictEqual(await req.text(), 'Response body!');
    }
  },
};

// A received Request or Response clones its `cf` with JSON.stringify(), which calls a `toJSON()`
// that `cf` inherits. It does that once the whole value has been read: while V8 reads a value, no
// JavaScript can run.
export let serializeRequestAndResponseCfWithToJson = {
  async test(controller, env, ctx) {
    // Made first, so that only the readers call toJSON().
    const request = new Request('http://foo', { cf: { abc: 123 } });
    const response = new Response('body', { cf: { foo: 'bar' } });
    let calls = 0;
    Object.defineProperty(Object.prototype, 'toJSON', {
      value() {
        calls++;
        return this;
      },
      writable: true,
      configurable: true,
    });
    let req;
    let res;
    try {
      req = await env.MyService.roundTrip(request);
      res = await env.MyService.roundTrip(response);
    } finally {
      delete Object.prototype.toJSON;
    }
    assert.deepEqual(req.cf, { abc: 123 });
    assert.deepEqual(res.cf, { foo: 'bar' });
    assert.strictEqual(await res.text(), 'body');
    assert.ok(calls > 0);
  },
};

export let serializeBlob = {
  async test(controller, env, ctx) {
    // Blob round-trips over RPC, both directly and nested in a plain object.
    let blob = await env.MyService.roundTrip(
      new Blob(['hello ', 'world'], { type: 'text/plain' })
    );
    assert.ok(blob instanceof Blob);
    assert.strictEqual(blob.type, 'text/plain');
    assert.strictEqual(await blob.text(), 'hello world');

    let doc = await env.MyService.roundTrip({
      name: 'doc.txt',
      blob: new Blob(['contents']),
    });
    assert.strictEqual(doc.name, 'doc.txt');
    assert.ok(doc.blob instanceof Blob);
    assert.strictEqual(await doc.blob.text(), 'contents');
  },
};
