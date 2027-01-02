// Copyright (c) 2025 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0
import http from 'node:http';
import https from 'node:https';
import net from 'node:net';
import { WorkerEntrypoint } from 'cloudflare:workers';
import { strictEqual, ok, throws, notStrictEqual, rejects } from 'node:assert';
import { httpServerHandler, handleAsNodeRequest } from 'cloudflare:node';
import { mock } from 'node:test';
import url from 'node:url';
import qs from 'node:querystring';
import { destroy as destroyStream, pipeline, Writable } from 'node:stream';

// Module-scope port tracker for the default fetch handler.
//
// Each test starts its own http.Server on port 0 (kernel-assigned) and
// writes the resulting port number here. The default fetch handler reads
// this variable to route incoming requests back to the test's server via
// handleAsNodeRequest. Hardcoding a single port (e.g. 8080) caused
// EADDRINUSE in CI because the wd_test macro spawns three workerd
// processes per test concurrently.
//
// Tests run sequentially, so a single shared variable is safe.
let currentTestPort;

export class GlobalService extends WorkerEntrypoint {
  async fetch(request) {
    await rejects(handleAsNodeRequest({}, request), {
      message: /Failed to determine port for server/,
    });
    await rejects(handleAsNodeRequest(1234, request), {
      message: /^Http server with port 1234 not found/,
    });
    await globalServerReady;
    return await handleAsNodeRequest({ port: globalServerPort }, request);
  }
}

export const testHttpServerHandler = {
  test() {
    throws(() => httpServerHandler(null), {
      message: /Server descriptor cannot be null or undefined/,
    });

    throws(() => httpServerHandler({}), {
      message: /Failed to determine port for server/,
    });
  },
};

const globalServer = http.createServer((req, res) => {
  res.writeHead(200);
  res.end('Hello, World!');
});

let globalServerPort;
const { promise: globalServerReady, resolve: globalServerReadyResolve } =
  Promise.withResolvers();
globalServer.listen(0, () => {
  globalServerPort = globalServer.address().port;
  globalServerReadyResolve();
});

export const testGlobalHttpServe = {
  async test(_ctrl, env) {
    await globalServerReady;
    strictEqual(globalServer.listening, true);
    ok(globalServer.address().port > 0);

    const res = await env.GLOBAL_SERVICE.fetch('https://cloudflare.com');
    strictEqual(res.status, 200);
    strictEqual(await res.text(), 'Hello, World!');

    globalServer.close();
  },
};

// Test is taken from test/parallel/test-http-server-async-dispose.js
export const testHttpServerAsyncDispose = {
  async test() {
    const server = http.createServer();

    await new Promise((resolve) => server.listen(0, resolve));
    ok(server.listening);
    const closeFn = mock.fn();
    server.on('close', closeFn);
    await server[Symbol.asyncDispose]();
    ok(!server.listening);
    strictEqual(closeFn.mock.callCount(), 1);
  },
};

// Test is taken from test/parallel/test-http-server-method.query.js
export const testHttpServerMethodQuery = {
  async test(_ctrl, env) {
    await using server = http.createServer((req, res) => {
      strictEqual(req.method, 'QUERY');
      res.end('OK');
    });
    await new Promise((resolve) => server.listen(0, resolve));
    currentTestPort = server.address().port;

    const res = await env.SERVICE.fetch('https://cloudflare.com', {
      method: 'QUERY',
    });
    strictEqual(res.status, 200);
    strictEqual(await res.text(), 'OK');
  },
};

// Body parsers decide whether a request has a body from its headers, the way
// type-is does: a transfer-encoding header, or a numeric content-length. A
// request off the wire always has one of them when it has a body, but a
// Request built in JavaScript may have neither.
function hasBody(req) {
  return (
    req.headers['transfer-encoding'] !== undefined ||
    !isNaN(req.headers['content-length'])
  );
}

export const testHttpServerBodyWithoutLength = {
  async test() {
    await using server = http.createServer(async (req, res) => {
      let body = '';
      for await (const chunk of req) body += chunk;
      res.end(
        JSON.stringify({
          hasBody: hasBody(req),
          te: req.headers['transfer-encoding'] ?? null,
          cl: req.headers['content-length'] ?? null,
          body,
        })
      );
    });
    await new Promise((resolve) => server.listen(0, resolve));
    const port = server.address().port;
    const call = async (init) => {
      const res = await handleAsNodeRequest(
        { port },
        new Request('https://cloudflare.com/', init)
      );
      return res.json();
    };

    // A body with no length header is described as chunked.
    let r = await call({ method: 'POST', body: '{"a":1}' });
    strictEqual(r.hasBody, true);
    strictEqual(r.te, 'chunked');
    strictEqual(r.cl, null);
    strictEqual(r.body, '{"a":1}');

    // A request that already has content-length is left alone.
    r = await call({
      method: 'POST',
      body: '{"a":1}',
      headers: { 'content-length': '7' },
    });
    strictEqual(r.hasBody, true);
    strictEqual(r.te, null);
    strictEqual(r.cl, '7');
    strictEqual(r.body, '{"a":1}');

    // A request without a body gets neither header.
    r = await call({ method: 'POST' });
    strictEqual(r.hasBody, false);
    strictEqual(r.te, null);
    strictEqual(r.cl, null);
    strictEqual(r.body, '');
  },
};

// stream.destroy() and pipeline() clear a server request's `socket` when they
// tear it down, which threw while `socket` had only a getter.
export const testHttpServerRequestStreamTeardown = {
  async test() {
    await using server = http.createServer((req, res) => {
      const url = req.url;
      req.on('error', (err) => {
        req.on('close', () => {
          res.end(`${url} ${err.name} ${req.destroyed} ${req.socket}`);
        });
      });
      if (url === '/destroy') {
        destroyStream(req);
      } else {
        const sink = new Writable({
          write(chunk, encoding, callback) {
            callback(new Error('sink failed'));
          },
        });
        pipeline(req, sink, () => {});
      }
    });
    await new Promise((resolve) => server.listen(0, resolve));
    const port = server.address().port;
    const call = async (path, init) => {
      const res = await handleAsNodeRequest(
        { port },
        new Request(`https://cloudflare.com${path}`, init)
      );
      return res.text();
    };

    strictEqual(await call('/destroy'), '/destroy AbortError true null');
    strictEqual(
      await call('/pipeline', { method: 'POST', body: 'hello' }),
      '/pipeline Error true null'
    );
  },
};

export const testHttpServerDefaultStatusMessage = {
  async test(_ctrl, env) {
    await using server = http.createServer((req, res) => {
      strictEqual(res.statusMessage, undefined);
      if (req.url === '/custom') {
        res.statusMessage = 'Custom';
      } else if (req.url === '/tab') {
        res.statusMessage = 'a\tb';
      } else if (req.url === '/missing') {
        res.statusCode = 404;
      }
      res.end();
      if (req.url === '/') {
        strictEqual(res.statusMessage, 'OK');
      }
    });
    await new Promise((resolve) => server.listen(0, resolve));
    currentTestPort = server.address().port;

    const ok = await env.SERVICE.fetch('https://cloudflare.com/');
    strictEqual(ok.status, 200);
    strictEqual(ok.statusText, 'OK');

    const missing = await env.SERVICE.fetch('https://cloudflare.com/missing');
    strictEqual(missing.status, 404);
    strictEqual(missing.statusText, 'Not Found');

    const custom = await env.SERVICE.fetch('https://cloudflare.com/custom');
    strictEqual(custom.status, 200);
    strictEqual(custom.statusText, 'Custom');

    // _checkInvalidHeaderChar() allows a tab, and so does the Response the
    // message is passed to.
    const tab = await env.SERVICE.fetch('https://cloudflare.com/tab');
    strictEqual(tab.status, 200);
    strictEqual(tab.statusText, 'a\tb');
  },
};

// Tests is taken from test/parallel/test-http-server-multiheaders.js
export const testHttpServerMultiHeaders = {
  async test(_ctrl, env) {
    const server = http.createServer(function (req, res) {
      strictEqual(req.headers.accept, 'abc, def, ghijklmnopqrst');
      strictEqual(req.headers.host, 'foo');
      strictEqual(req.headers['www-authenticate'], 'foo, bar, baz');
      strictEqual(req.headers['proxy-authenticate'], 'foo, bar, baz');
      strictEqual(req.headers['x-foo'], 'bingo');
      strictEqual(req.headers['x-bar'], 'banjo, bango');
      strictEqual(req.headers['sec-websocket-protocol'], 'chat, share');
      strictEqual(
        req.headers['sec-websocket-extensions'],
        'foo; 1, bar; 2, baz'
      );
      strictEqual(req.headers.constructor, 'foo, bar, baz');

      res.writeHead(200, { 'Content-Type': 'text/plain' });
      res.end('EOF');

      server.close();
    });

    await new Promise((resolve) => server.listen(0, resolve));
    currentTestPort = server.address().port;

    const res = await env.SERVICE.fetch('https://cloudflare.com', {
      headers: [
        ['accept', 'abc'],
        ['accept', 'def'],
        ['Accept', 'ghijklmnopqrst'],
        ['host', 'foo'],
        ['Host', 'bar'],
        ['hOst', 'baz'],
        ['www-authenticate', 'foo'],
        ['WWW-Authenticate', 'bar'],
        ['WWW-AUTHENTICATE', 'baz'],
        ['proxy-authenticate', 'foo'],
        ['Proxy-Authenticate', 'bar'],
        ['PROXY-AUTHENTICATE', 'baz'],
        ['x-foo', 'bingo'],
        ['x-bar', 'banjo'],
        ['x-bar', 'bango'],
        ['sec-websocket-protocol', 'chat'],
        ['sec-websocket-protocol', 'share'],
        ['sec-websocket-extensions', 'foo; 1'],
        ['sec-websocket-extensions', 'bar; 2'],
        ['sec-websocket-extensions', 'baz'],
        ['constructor', 'foo'],
        ['constructor', 'bar'],
        ['constructor', 'baz'],
      ],
    });

    strictEqual(res.status, 200);
    strictEqual(res.headers.get('content-type'), 'text/plain');
    strictEqual(await res.text(), 'EOF');
  },
};

// Test is taken from test/parallel/test-http-server-multiheaders2.js
export const testHttpServerMultiHeaders2 = {
  async test(_ctrl, env) {
    // One difference between Node.js and Cloudflare workers is that Cookie is allowed
    // to have multiple values but in Workers it is not supported.
    const multipleAllowed = [
      'Accept',
      'Accept-Charset',
      'Accept-Encoding',
      'Accept-Language',
      'Connection',
      'DAV', // GH-2750
      'Pragma', // GH-715
      'Link', // GH-1187
      'WWW-Authenticate', // GH-1083
      'Proxy-Authenticate', // GH-4052
      'Sec-Websocket-Extensions', // GH-2764
      'Sec-Websocket-Protocol', // GH-2764
      'Via', // GH-6660

      // not a special case, just making sure it's parsed correctly
      'X-Forwarded-For',

      // Make sure that unspecified headers is treated as multiple
      'Some-Random-Header',
      'X-Some-Random-Header',
    ];

    const multipleForbidden = [
      'Content-Type',
      'User-Agent',
      'Referer',
      'Host',
      'Authorization',
      'Proxy-Authorization',
      'If-Modified-Since',
      'If-Unmodified-Since',
      'From',
      'Location',
      'Max-Forwards',
    ];

    await using server = http.createServer(function (req, res) {
      for (const header of multipleForbidden) {
        const value = req.headers[header.toLowerCase()];
        strictEqual(
          value,
          'foo',
          `multiple forbidden header parsed incorrectly: ${header} with value: "${value}"`
        );
      }
      for (const header of multipleAllowed) {
        const sep = header.toLowerCase() === 'cookie' ? '; ' : ', ';
        strictEqual(
          req.headers[header.toLowerCase()],
          `foo${sep}bar`,
          `multiple allowed header parsed incorrectly: ${header}`
        );
      }

      res.writeHead(200, { 'Content-Type': 'text/plain' });
      res.end('EOF');
    });

    function makeHeader(value) {
      return function (header) {
        return [header, value];
      };
    }

    const headers = []
      .concat(multipleAllowed.map(makeHeader('foo')))
      .concat(multipleForbidden.map(makeHeader('foo')))
      .concat(multipleAllowed.map(makeHeader('bar')))
      .concat(multipleForbidden.map(makeHeader('bar')));

    await new Promise((resolve) => server.listen(0, resolve));
    currentTestPort = server.address().port;

    const res = await env.SERVICE.fetch('https://cloudflare.com/', {
      headers,
    });
    strictEqual(res.status, 200);
  },
};

// Test for RFC 7230 compliant header splitting with quoted strings and escaped characters
export const testHttpServerQuotedStringHeaders = {
  async test(_ctrl, env) {
    await using server = http.createServer((req, res) => {
      // Basic quoted strings with commas
      strictEqual(req.headers['content-type'], 'text/plain; f="a, b, c"');
      strictEqual(req.headers['authorization'], 'Bearer token="abc, def"');
      strictEqual(
        req.headers['proxy-authorization'],
        'Basic realm="test, realm"'
      );

      // Escaped characters in quoted strings
      strictEqual(
        req.headers['user-agent'],
        'Mozilla/5.0; comment="has \\"quotes\\" and, commas"'
      );

      res.writeHead(200, { 'content-type': 'text/plain' });
      res.end('ok');
    });

    await new Promise((resolve) => server.listen(0, resolve));
    currentTestPort = server.address().port;
    const res = await env.SERVICE.fetch('https://cloudflare.com', {
      method: 'GET',
      headers: [
        // Basic quoted string tests
        ['content-type', 'text/plain; f="a, b, c"'],
        ['content-type', 'text/foo; a="1, 2, 3"'],
        ['authorization', 'Bearer token="abc, def"'],
        ['authorization', 'Bearer token="ghi, jkl"'],
        ['proxy-authorization', 'Basic realm="test, realm"'],
        ['proxy-authorization', 'Basic realm="another, realm"'],
        // Escaped character tests
        ['user-agent', 'Mozilla/5.0; comment="has \\"quotes\\" and, commas"'],
        ['user-agent', 'Chrome/100.0; info="version \\"100\\""'],
      ],
    });

    strictEqual(res.status, 200);
    strictEqual(await res.text(), 'ok');
  },
};

// Test is taken from test/parallel/test-http-server-non-utf8-header.js
export const testHttpServerNonUtf8Header = {
  async test(_ctrl, env) {
    const nonUtf8Header = 'bår';
    const nonUtf8ToLatin1 = Buffer.from(nonUtf8Header).toString('latin1');

    {
      await using server = http.createServer((req, res) => {
        res.writeHead(200, [
          'content-disposition',
          Buffer.from(nonUtf8Header).toString('binary'),
        ]);
        res.end('hello');
      });

      await new Promise((resolve) => server.listen(0, resolve));
      currentTestPort = server.address().port;
      const res = await env.SERVICE.fetch('https://cloudflare.com', {
        method: 'GET',
      });
      strictEqual(res.status, 200);
      strictEqual(res.headers.get('content-disposition'), nonUtf8ToLatin1);
    }

    {
      // Test multi-value header
      await using server = http.createServer((req, res) => {
        res.writeHead(200, [
          'content-disposition',
          [Buffer.from(nonUtf8Header).toString('binary')],
        ]);
        res.end('hello');
      });

      await new Promise((resolve) => server.listen(0, resolve));
      currentTestPort = server.address().port;
      const res = await env.SERVICE.fetch('https://cloudflare.com');
      strictEqual(res.status, 200);
      strictEqual(res.headers.get('content-disposition'), nonUtf8ToLatin1);
    }

    {
      await using server = http.createServer((req, res) => {
        res.writeHead(200, [
          'Content-Length',
          '5',
          'content-disposition',
          Buffer.from(nonUtf8Header).toString('binary'),
        ]);
        res.end('hello');
      });

      await new Promise((resolve) => server.listen(0, resolve));
      currentTestPort = server.address().port;

      const res = await env.SERVICE.fetch('https://cloudflare.com');
      strictEqual(res.status, 200);
      // The issue is that Content-Length causes different header encoding behavior
      // We expect the raw bytes to be interpreted as UTF-8 by the fetch API
      strictEqual(res.headers.get('content-disposition'), nonUtf8Header);
    }
  },
};

// Test is taken from test/parallel/test-http-server-options-incoming-message.js
export const testHttpServerOptionsIncomingMessage = {
  async test(_ctrl, env) {
    class MyIncomingMessage extends http.IncomingMessage {
      getUserAgent() {
        return this.headers['user-agent'] || 'unknown';
      }
    }

    await using server = http.createServer(
      {
        IncomingMessage: MyIncomingMessage,
      },
      (req, res) => {
        strictEqual(req.getUserAgent(), 'node-test');
        res.statusCode = 200;
        res.end();
      }
    );
    await new Promise((resolve) => server.listen(0, resolve));
    currentTestPort = server.address().port;

    const res = await env.SERVICE.fetch('https://cloudflare.com', {
      headers: { 'User-Agent': 'node-test' },
    });
    strictEqual(res.status, 200);
  },
};

// Test is taken from test/parallel/test-http-server-options-server-response.js
export const testHttpServerOptionsServerResponse = {
  async test(_ctrl, env) {
    class MyServerResponse extends http.ServerResponse {
      status(code) {
        return this.writeHead(code, { 'Content-Type': 'text/plain' });
      }
    }

    await using server = http.createServer(
      {
        ServerResponse: MyServerResponse,
      },
      (_req, res) => {
        res.status(200);
        res.end();
      }
    );
    await new Promise((resolve) => server.listen(0, resolve));
    currentTestPort = server.address().port;

    const res = await env.SERVICE.fetch('https://cloudflare.com');
    strictEqual(res.status, 200);
    strictEqual(res.headers.get('content-type'), 'text/plain');
  },
};

// Test is taken from test/parallel/test-http-server-timeouts-validation.js
export const testHttpServerTimeoutsValidation = {
  async test() {
    // This test validates that the HTTP server timeouts are properly validated and set.

    {
      const server = http.createServer();
      strictEqual(server.headersTimeout, 60000);
      strictEqual(server.requestTimeout, 300000);
    }

    {
      const server = http.createServer({
        headersTimeout: 10000,
        requestTimeout: 20000,
      });
      strictEqual(server.headersTimeout, 10000);
      strictEqual(server.requestTimeout, 20000);
    }

    {
      const server = http.createServer({
        headersTimeout: 10000,
        requestTimeout: 10000,
      });
      strictEqual(server.headersTimeout, 10000);
      strictEqual(server.requestTimeout, 10000);
    }

    {
      const server = http.createServer({ headersTimeout: 10000 });
      strictEqual(server.headersTimeout, 10000);
      strictEqual(server.requestTimeout, 300000);
    }

    {
      const server = http.createServer({ requestTimeout: 20000 });
      strictEqual(server.headersTimeout, 20000);
      strictEqual(server.requestTimeout, 20000);
    }

    {
      const server = http.createServer({ requestTimeout: 100000 });
      strictEqual(server.headersTimeout, 60000);
      strictEqual(server.requestTimeout, 100000);
    }

    {
      throws(
        () =>
          http.createServer({ headersTimeout: 10000, requestTimeout: 1000 }),
        { code: 'ERR_OUT_OF_RANGE' }
      );
    }
  },
};

// req.setTimeout() validates msecs as Node's socket.setTimeout() does and
// registers the callback as a 'timeout' listener. A server request has no
// socket to go idle, so nothing arms a timer.
export const testIncomingMessageSetTimeout = {
  async test(_ctrl, env) {
    await using server = http.createServer((req, res) => {
      throws(() => req.setTimeout('abc'), { code: 'ERR_INVALID_ARG_TYPE' });
      throws(() => req.setTimeout(-1), { code: 'ERR_OUT_OF_RANGE' });
      throws(() => req.setTimeout(NaN), { code: 'ERR_OUT_OF_RANGE' });
      const callback = () => {};
      strictEqual(req.setTimeout(10, callback), req);
      strictEqual(req.listenerCount('timeout'), 1);
      strictEqual(req.listeners('timeout')[0], callback);
      res.end('ok');
    });
    await new Promise((resolve) => server.listen(0, resolve));
    currentTestPort = server.address().port;

    const res = await env.SERVICE.fetch('https://cloudflare.com');
    strictEqual(await res.text(), 'ok');
  },
};

export const testHandleZeroNullUndefinedPortNumber = {
  async test() {
    // Test zero port number.
    {
      const { promise, resolve } = Promise.withResolvers();
      const server = http.createServer();
      const listeningFn = mock.fn();
      server.on('listening', listeningFn);
      server.listen(0, () => {
        ok(server.listening);
        notStrictEqual(server.address().port, 0);
        strictEqual(listeningFn.mock.callCount(), 1);
        server.close();
        resolve();
      });
      await promise;
    }
    // Test null/undefined port number.
    {
      const { promise, resolve } = Promise.withResolvers();
      const server = http.createServer();
      const listeningFn = mock.fn();
      server.on('listening', listeningFn);
      server.listen(() => {
        ok(server.listening);
        notStrictEqual(server.address().port, 0);
        strictEqual(listeningFn.mock.callCount(), 1);
        server.close();
        resolve();
      });
      await promise;
    }
  },
};

export const testInvalidPorts = {
  async test() {
    const server = http.createServer();
    for (const value of [NaN, Infinity, -1, 1.1, 9999999]) {
      throws(() => server.listen(value), {
        code: 'ERR_SOCKET_BAD_PORT',
      });
    }
    strictEqual(server.listening, false);
  },
};

// A listening server the user keeps no reference to stays routable: the port
// table entry is the GC root, as the libuv handle is in Node.
export const testUnreferencedServerSurvivesGc = {
  async test() {
    http.createServer((req, res) => res.end('alive')).listen(18080);
    await scheduler.wait(0);
    gc();
    await scheduler.wait(0);
    gc();
    await scheduler.wait(0);
    const res = await handleAsNodeRequest(
      { port: 18080 },
      new Request('https://cloudflare.com/')
    );
    strictEqual(await res.text(), 'alive');
  },
};

// http servers share the isolate's virtual port table with node:net.
export const testPortTableSharedWithNet = {
  async test() {
    const other = http.createServer();
    await new Promise((resolve) => other.listen(0, resolve));
    const server = http.createServer();
    throws(() => server.listen(other.address().port), { code: 'EADDRINUSE' });
    strictEqual(server.listening, false);
    other.close();

    const bound = new net.BoundSocket({ port: 0 });
    const { port } = bound.address();
    throws(() => server.listen(port), {
      code: 'EADDRINUSE',
      message: `bind EADDRINUSE 127.0.0.1:${port}`,
    });
    throws(() => server.listen(port, '10.0.0.1'), {
      code: 'EADDRINUSE',
      message: `bind EADDRINUSE 10.0.0.1:${port}`,
    });
    bound.close();

    await new Promise((resolve) => server.listen(port, resolve));
    strictEqual(server.address().port, port);
    throws(() => new net.BoundSocket({ port }), { code: 'EADDRINUSE' });
    server.close();
    new net.BoundSocket({ port }).close();
  },
};

// Test is taken from test/parallel/test-http-server.js
export const testHttpServer = {
  async test(_ctrl, env) {
    const invalid_options = ['foo', 42, true, []];

    for (const option of invalid_options) {
      throws(
        () => {
          new http.Server(option);
        },
        {
          code: 'ERR_INVALID_ARG_TYPE',
        }
      );
    }

    let request_number = 0;

    await using server = http.createServer(function (req, res) {
      res.id = request_number;
      req.id = request_number++;

      strictEqual(res.req, req);

      if (req.id === 0) {
        strictEqual(req.method, 'GET');
        strictEqual(url.parse(req.url).pathname, '/hello');
        strictEqual(qs.parse(url.parse(req.url).query).hello, 'world');
        strictEqual(qs.parse(url.parse(req.url).query).foo, 'b==ar');
      }

      if (req.id === 1) {
        strictEqual(req.method, 'POST');
        strictEqual(url.parse(req.url).pathname, '/quit');
      }

      if (req.id === 2) {
        strictEqual(req.headers['x-x'], 'foo');
      }

      if (req.id === 3) {
        strictEqual(req.headers['x-x'], 'bar');
        this.close();
      }

      setTimeout(function () {
        res.writeHead(200, { 'Content-Type': 'text/plain' });
        res.write(url.parse(req.url).pathname);
        res.end();
      }, 1);
    });
    await new Promise((resolve) => server.listen(0, resolve));
    currentTestPort = server.address().port;

    server.httpAllowHalfOpen = true;

    const hello = await env.SERVICE.fetch(
      'https://example.com/hello?hello=world&foo=b==ar'
    );
    strictEqual(hello.status, 200);
    strictEqual(await hello.text(), '/hello');

    const quit = await env.SERVICE.fetch('https://example.com/quit', {
      method: 'POST',
    });
    strictEqual(quit.status, 200);
    strictEqual(await quit.text(), '/quit');

    const xxFoo = await env.SERVICE.fetch('https://example.com/', {
      method: 'POST',
      headers: {
        'x-x': 'foo',
      },
    });
    strictEqual(xxFoo.status, 200);
    strictEqual(await xxFoo.text(), '/');

    const xxBar = await env.SERVICE.fetch('https://example.com/', {
      method: 'POST',
      headers: {
        'x-x': 'bar',
      },
    });
    strictEqual(xxBar.status, 200);
    strictEqual(await xxBar.text(), '/');

    strictEqual(request_number, 4);
  },
};

// As in Node.js, http.Server() and https.Server() can be called without
// `new`, and stay subclassable with `class extends`.
export const testHttpServerCallWithoutNew = {
  async test(_ctrl, env) {
    throws(() => http.Server('foo'), { code: 'ERR_INVALID_ARG_TYPE' });

    await using server = http.Server((req, res) => {
      res.end(`http ${req.url}`);
    });
    ok(server instanceof http.Server);
    strictEqual(server.constructor, http.Server);
    strictEqual(Object.getPrototypeOf(server), http.Server.prototype);
    await new Promise((resolve) => server.listen(0, resolve));
    currentTestPort = server.address().port;
    const res = await env.SERVICE.fetch('https://example.com/plain');
    strictEqual(await res.text(), 'http /plain');

    const secure = https.Server({ highWaterMark: 1234 });
    ok(secure instanceof https.Server);
    ok(secure instanceof http.Server);
    strictEqual(secure.constructor, https.Server);
    strictEqual(secure.highWaterMark, 1234);
    strictEqual(typeof secure.setTicketKeys, 'function');
    strictEqual(Object.getPrototypeOf(https.Server), http.Server);
    strictEqual(
      Object.getPrototypeOf(https.Server.prototype),
      http.Server.prototype
    );

    // A pre-ES6 subclass can't call Server on its own `this`.
    throws(() => http.Server.call(new http.Server()), {
      name: 'TypeError',
      message: "Class constructor Server cannot be invoked without 'new'",
    });
  },
};

export const testHttpServerSubclass = {
  async test(_ctrl, env) {
    class MyServer extends http.Server {
      greeting = 'hi';
      constructor(listener) {
        super({ highWaterMark: 4321 }, listener);
      }
      address() {
        return { ...super.address(), mine: true };
      }
    }
    await using server = new MyServer((req, res) => {
      res.end(`${server.greeting} ${req.url}`);
    });
    ok(server instanceof MyServer);
    ok(server instanceof http.Server);
    strictEqual(server.constructor, MyServer);
    strictEqual(server.highWaterMark, 4321);
    await new Promise((resolve) => server.listen(0, resolve));
    strictEqual(server.address().mine, true);
    currentTestPort = server.address().port;
    const res = await env.SERVICE.fetch('https://example.com/sub');
    strictEqual(await res.text(), 'hi /sub');

    class MySecureServer extends https.Server {}
    const secure = new MySecureServer();
    ok(secure instanceof MySecureServer);
    ok(secure instanceof https.Server);
    ok(secure instanceof http.Server);
    strictEqual(secure.constructor, MySecureServer);
  },
};

export const testScheduled = {
  async test(_ctrl, env) {
    strictEqual(typeof env.SERVICE.scheduled, 'function');

    await env.SERVICE.scheduled({
      scheduledTime: Date.now(),
      cron: '0 0 * * *',
    });

    strictEqual(scheduledCallCount, 1);
  },
};

export const testConfigurableHighWaterMark = {
  async test(_ctrl, env) {
    {
      await using server = http.createServer({ highWaterMark: 9999 });
      strictEqual(server.highWaterMark, 9999);
    }

    {
      // Node.js supports 1.1 as a value for highWaterMark
      await using server = http.createServer({ highWaterMark: 1.11 });
      strictEqual(server.highWaterMark, 1.11);
    }

    {
      // Node.js omits negative values
      await using server = http.createServer({ highWaterMark: -1 });
      strictEqual(server.highWaterMark, 65536);
    }

    for (const highWaterMark of [null, 'hello world', ['merhaba dunya']]) {
      throws(() => http.createServer({ highWaterMark }), {
        code: 'ERR_INVALID_ARG_TYPE',
      });
    }
  },
};

export const testIncomingMessageSocket = {
  async test(_ctrl, env) {
    let serverPort;
    await using server = http.createServer((req, res) => {
      strictEqual(req.socket.encrypted, false);
      strictEqual(req.socket.localPort, serverPort);
      strictEqual(req.socket.localAddress, '127.0.0.1');
      strictEqual(req.socket.remoteAddress, '127.0.0.1');
      strictEqual(typeof req.socket.remotePort, 'number');
      ok(req.socket.remotePort >= Math.pow(2, 15));
      ok(req.socket.remotePort <= Math.pow(2, 16));
      strictEqual(req.socket.remoteFamily, 'IPv4');
      ok('on' in req.socket);

      res.writeHead(200);
      res.end('Hello, World!');
    });

    await new Promise((resolve) => server.listen(0, resolve));
    serverPort = server.address().port;
    currentTestPort = serverPort;

    const res = await env.SERVICE.fetch('https://cloudflare.com');
    strictEqual(res.status, 200);
    strictEqual(await res.text(), 'Hello, World!');
  },
};

// Test for header duplication bug where headers like "ttl: 60" become "ttl: TTL, 60"
export const testWebPushHeaderDuplication = {
  async test(_ctrl, env) {
    await using server = http.createServer((req, res) => {
      res.writeHead(200, { 'Content-Type': 'application/json' });
      res.end(
        JSON.stringify(
          Object.fromEntries(
            Object.entries(req.headers).filter(
              ([key, _]) =>
                key === 'ttl' || key === 'urgency' || key === 'topic'
            )
          )
        )
      );
    });

    await new Promise((resolve) => server.listen(0, resolve));
    currentTestPort = server.address().port;

    const res = await env.SERVICE.fetch('https://google.com', {
      headers: {
        TTL: '60',
        Urgency: 'high',
        Topic: 'test',
      },
    });
    const body = await res.json();
    strictEqual(body.ttl, '60');
    strictEqual(body.urgency, 'high');
    strictEqual(body.topic, 'test');
  },
};

export const testHttpRequestFields = {
  async test(_ctrl, env) {
    await using server = http.createServer((req, res) => {
      strictEqual(req._consuming, false, 'Consuming should be false');
      strictEqual(req._dumped, false, 'Dumped should be false');
      strictEqual(req._paused, false, 'Paused should be false');
      res.end('OK');
    });
    await new Promise((resolve) => server.listen(0, resolve));
    currentTestPort = server.address().port;
    await env.SERVICE.fetch('https://cloudflare.com');
  },
};

let scheduledCallCount = 0;

export default {
  fetch(request) {
    return handleAsNodeRequest(currentTestPort, request);
  },
  async scheduled(event) {
    scheduledCallCount++;
    strictEqual(typeof event.scheduledTime, 'number');
    strictEqual(typeof event.cron, 'string');
  },
};

// Relevant Node.js tests
// - [x] test/parallel/test-http-server-async-dispose.js
// - [ ] test/parallel/test-http-server-capture-rejections.js
// - [ ] test/parallel/test-http-server-close-idle-wait-response.js
// - [ ] test/parallel/test-http-server-close-idle.js
// - [ ] test/parallel/test-http-server-consumed-timeout.js
// - [ ] test/parallel/test-http-server-headers-timeout-delayed-headers.js
// - [ ] test/parallel/test-http-server-headers-timeout-interrupted-headers.js
// - [ ] test/parallel/test-http-server-headers-timeout-keepalive.js
// - [ ] test/parallel/test-http-server-headers-timeout-pipelining.js
// - [x] test/parallel/test-http-server-incomingmessage-destroy.js (src/tests/node/http-server)
// - [x] test/parallel/test-http-server-method.query.js
// - [x] test/parallel/test-http-server-multiheaders.js
// - [x] test/parallel/test-http-server-multiheaders2.js
// - [x] test/parallel/test-http-server-non-utf8-header.js
// - [x] test/parallel/test-http-server-options-incoming-message.js
// - [x] test/parallel/test-http-server-options-server-response.js
// - [ ] test/parallel/test-http-server-request-timeout-delayed-body.js
// - [ ] test/parallel/test-http-server-request-timeout-delayed-headers.js
// - [ ] test/parallel/test-http-server-request-timeout-interrupted-body.js
// - [ ] test/parallel/test-http-server-request-timeout-interrupted-headers.js
// - [ ] test/parallel/test-http-server-request-timeout-keepalive.js
// - [ ] test/parallel/test-http-server-request-timeout-pipelining.js
// - [ ] test/parallel/test-http-server-request-timeout-upgrade.js
// - [x] test/parallel/test-http-server-timeouts-validation.js
// - [x] test/parallel/test-http-server-write-after-end.js (src/tests/node/http-server)
// - [x] test/parallel/test-http-server-write-end-after-end.js (src/tests/node/http-server)
// - [x] test/parallel/test-http-server.js

// Tests that does not apply to workerd.
// - [ ] test/parallel/test-http-server-connection-list-when-close.js
// - [ ] test/parallel/test-http-server-connections-checking-leak.js
// - [ ] test/parallel/test-http-server-clear-timer.js
// - [ ] test/parallel/test-http-server-client-error.js
// - [ ] test/parallel/test-http-server-close-all.js
// - [ ] test/parallel/test-http-server-close-destroy-timeout.js
// - [ ] test/parallel/test-http-server-de-chunked-trailer.js
// - [ ] test/parallel/test-http-server-delete-parser.js
// - [ ] test/parallel/test-http-server-destroy-socket-on-client-error.js
// - [ ] test/parallel/test-http-server-keep-alive-defaults.js
// - [ ] test/parallel/test-http-server-keep-alive-max-requests-null.js
// - [ ] test/parallel/test-http-server-keep-alive-timeout.js
// - [ ] test/parallel/test-http-server-keepalive-end.js
// - [ ] test/parallel/test-http-server-keepalive-req-gc.js
// - [ ] test/parallel/test-http-server-options-highwatermark.js
// - [ ] test/parallel/test-http-server-multiple-client-error.js
// - [ ] test/parallel/test-http-server-reject-chunked-with-content-length.js
// - [ ] test/parallel/test-http-server-reject-cr-no-lf.js
// - [ ] test/parallel/test-http-server-response-standalone.js
// - [ ] test/parallel/test-http-server-stale-close.js
// - [ ] test/parallel/test-http-server-unconsume.js
// - [ ] test/parallel/test-http-server-unconsume-consume.js
