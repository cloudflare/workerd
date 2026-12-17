// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

import assert from 'node:assert/strict';
import { once } from 'node:events';
import { mkdtemp, writeFile } from 'node:fs/promises';
import { createServer } from 'node:http';
import { tmpdir } from 'node:os';
import { join } from 'node:path';
import { env } from 'node:process';
import { test } from 'node:test';

import { serve } from './wrangler-serve.mjs';

test('fetch uses the proxy for each scheme and honors NO_PROXY', async (t) => {
  const requests = [];
  const proxy = createServer((req, res) => {
    requests.push([req.method, req.url, req.headers.host]);
    assert.equal(req.headers['proxy-authorization'], undefined);
    assert.equal(req.headers['proxy-connection'], undefined);
    assert.equal(req.headers.authorization, 'Bearer origin');
    res.end('proxied');
  });
  const origin = createServer();
  origin.on('upgrade', (req, socket) => {
    requests.push([req.method, req.url, req.headers.host, req.headers.upgrade]);
    socket.end('HTTP/1.1 200 OK\r\nContent-Length: 8\r\n\r\ntunneled');
  });
  proxy.on('connect', (req, socket) => {
    requests.push([req.method, req.url]);
    if (req.url === 'origin.invalid:8080' || req.url === 'origin.invalid:80') {
      socket.write('HTTP/1.1 200 OK\r\n\r\n');
      origin.emit('connection', socket);
      return;
    }
    socket.end('HTTP/1.1 403 Forbidden\r\nContent-Length: 0\r\n\r\n');
  });
  proxy.listen(0, '127.0.0.1');
  await once(proxy, 'listening');
  t.after(() => proxy.close());
  const addr = `http://127.0.0.1:${proxy.address().port}`;
  const dir = await mkdtemp(join(env.TEST_TMPDIR ?? tmpdir(), 'proxy-'));
  await writeFile(
    join(dir, 'wrangler.jsonc'),
    JSON.stringify({
      main: 'index.js',
      compatibility_date: '2026-01-01',
      compatibility_flags: ['fetch_treats_unknown_protocols_as_http'],
      no_bundle: true,
    })
  );
  await writeFile(
    join(dir, 'index.js'),
    `export default {
      async fetch(req) {
        try {
          const url = new URL(req.url).searchParams.get('url');
          const headers = {
            Authorization: 'Bearer origin',
            'Proxy-Authorization': 'test',
            'Proxy-Connection': 'keep-alive',
          };
          if (url.endsWith('/upgrade')) headers.Upgrade = 'websocket';
          return await fetch(url, { headers });
        } catch {
          return new Response('failed');
        }
      }
    };`
  );
  const server = await serve(dir, [], {
    HTTP_PROXY: addr,
    HTTPS_PROXY: addr,
    NO_PROXY: 'localhost,bad:port',
  });
  assert.ok(server.port, server.stderr);
  t.after(async () => {
    await server.stop();
    assert.match(server.stderr(), /must block non-public destinations/);
    assert.match(server.stderr(), /Ignoring invalid NO_PROXY entry 2/);
  });
  const get = async (url) => {
    const u = new URL(`http://127.0.0.1:${server.port}`);
    u.searchParams.set('url', url);
    return (await fetch(u)).text();
  };
  const url = 'http://origin.invalid:8080/path?q=1';
  assert.equal(await get(url), 'proxied');
  // An idle HTTP connection to the same authority cannot carry this upgrade.
  assert.equal(await get('http://origin.invalid:8080/upgrade'), 'tunneled');
  assert.equal(await get('http://origin.invalid/upgrade'), 'tunneled');
  assert.equal(await get('ftp://legacy.invalid/path'), 'proxied');
  assert.equal(await get('https://origin.invalid/'), 'failed');
  // The request list below verifies that localhost bypassed the proxy.
  assert.equal(await get('http://localhost/'), 'failed');
  assert.deepEqual(requests, [
    ['GET', url, 'origin.invalid:8080'],
    ['CONNECT', 'origin.invalid:8080'],
    ['GET', '/upgrade', 'origin.invalid:8080', 'websocket'],
    ['CONNECT', 'origin.invalid:80'],
    ['GET', '/upgrade', 'origin.invalid', 'websocket'],
    ['GET', 'http://legacy.invalid/path', 'legacy.invalid'],
    ['CONNECT', 'origin.invalid:443'],
  ]);
});

test(
  '--watch recovers from an invalid internetProxy',
  { skip: process.platform === 'win32' },
  async (t) => {
    const dir = await mkdtemp(
      join(env.TEST_TMPDIR ?? tmpdir(), 'proxy-watch-')
    );
    const config = 'worker.capnp';
    const write = (proxy) =>
      writeFile(
        join(dir, config),
        `using Workerd = import "/workerd/workerd.capnp";
const config :Workerd.Config = (
  internetProxy = (http = "${proxy}"),
  services = [(name = "app", worker = (
    modules = [(name = "app.js", esModule = "export default {fetch(){return new Response('ok')}}")],
    compatibilityDate = "2026-01-01",
  ))],
  sockets = [(name = "http", address = "127.0.0.1:0", http = (), service = "app")],
);`
      );
    await write('http://proxy:0');
    const server = await serve(dir, ['--watch'], {}, config);
    assert.ok(server.port, server.stderr);
    t.after(server.stop);
    await server.waitForStderr('internetProxy.http');
    const port = server.relisten();
    await write('');
    const response = await fetch(`http://127.0.0.1:${await port}/`);
    assert.equal(await response.text(), 'ok');
  }
);
