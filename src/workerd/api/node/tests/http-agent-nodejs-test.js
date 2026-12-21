// Copyright (c) 2017-2022 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

import http from 'node:http';
import https from 'node:https';
import { EventEmitter } from 'node:events';
import { strictEqual, ok, throws } from 'node:assert';

export const checkPortsSetCorrectly = {
  test(_ctrl, env) {
    const keys = ['SIDECAR_HOSTNAME', 'PONG_SERVER_PORT'];
    for (const key of keys) {
      strictEqual(typeof env[key], 'string');
      ok(env[key].length > 0);
    }
  },
};

// Test is taken from test/parallel/test-http-agent-getname.js
export const testHttpAgentGetName = {
  async test() {
    const agent = new http.Agent();

    // Default to localhost
    strictEqual(
      agent.getName({
        port: 80,
        localAddress: '192.168.1.1',
      }),
      'localhost:80:192.168.1.1'
    );

    // empty argument
    strictEqual(agent.getName(), 'localhost::');

    // empty options
    strictEqual(agent.getName({}), 'localhost::');

    // pass all arguments
    strictEqual(
      agent.getName({
        host: '0.0.0.0',
        port: 80,
        localAddress: '192.168.1.1',
      }),
      '0.0.0.0:80:192.168.1.1'
    );

    // unix socket
    strictEqual(
      agent.getName({
        socketPath: '/tmp/foo/bar',
      }),
      `localhost:::/tmp/foo/bar`
    );

    for (const family of [0, null, undefined, 'bogus'])
      strictEqual(agent.getName({ family }), 'localhost::');

    for (const family of [4, 6])
      strictEqual(agent.getName({ family }), `localhost:::${family}`);
  },
};

// Test is taken from test/parallel/test-http-agent-null.js
export const testHttpAgentNull = {
  async test(_ctrl, env) {
    const { promise, resolve } = Promise.withResolvers();
    http.get(
      {
        agent: null,
        port: env.PONG_SERVER_PORT,
        host: env.SIDECAR_HOSTNAME,
      },
      resolve
    );
    await promise;
  },
};

// Test is taken from test/parallel/test-https-agent-constructor.js
export const testHttpsAgentConstructor = {
  async test() {
    ok(https.Agent() instanceof https.Agent);
    strictEqual(typeof https.request, 'function');
    strictEqual(typeof http.get, 'function');
  },
};

// As in Node.js, http.Agent() and https.Agent() can be called without `new`,
// and stay subclassable with `class extends`.
export const testHttpAgentCallWithoutNew = {
  async test() {
    const agent = http.Agent({ keepAlive: true, maxSockets: 7 });
    ok(agent instanceof http.Agent);
    strictEqual(agent.constructor, http.Agent);
    strictEqual(agent.keepAlive, true);
    strictEqual(agent.maxSockets, 7);
    strictEqual(agent.defaultPort, 80);
    strictEqual(Object.getPrototypeOf(http.Agent), EventEmitter);
    strictEqual(Object.getPrototypeOf(https.Agent), http.Agent);

    const secure = https.Agent({ maxSockets: 3 });
    ok(secure instanceof https.Agent);
    ok(secure instanceof http.Agent);
    strictEqual(secure.constructor, https.Agent);
    strictEqual(secure.defaultPort, 443);
    strictEqual(secure.protocol, 'https:');
    strictEqual(secure.maxSockets, 3);
    strictEqual(secure.maxCachedSessions, 100);
    ok(http.globalAgent instanceof http.Agent);
    ok(https.globalAgent instanceof https.Agent);

    // A pre-ES6 subclass can't call Agent on its own `this`.
    throws(() => http.Agent.call(new http.Agent()), {
      name: 'TypeError',
      message: "Class constructor Agent cannot be invoked without 'new'",
    });
  },
};

export const testHttpAgentDefaultMaxSockets = {
  async test() {
    strictEqual(http.Agent.defaultMaxSockets, Infinity);
    strictEqual(https.Agent.defaultMaxSockets, Infinity);
    strictEqual(http.Agent().maxSockets, Infinity);
    http.Agent.defaultMaxSockets = 5;
    try {
      strictEqual(https.Agent.defaultMaxSockets, 5);
      strictEqual(http.Agent().maxSockets, 5);
      strictEqual(new https.Agent().maxSockets, 5);
    } finally {
      http.Agent.defaultMaxSockets = Infinity;
    }
  },
};

export const testHttpAgentSubclass = {
  async test() {
    class MyAgent extends http.Agent {
      tag = 'mine';
      getName(options) {
        return `my:${super.getName(options)}`;
      }
    }
    const agent = new MyAgent({ maxFreeSockets: 9 });
    ok(agent instanceof MyAgent);
    ok(agent instanceof http.Agent);
    strictEqual(agent.constructor, MyAgent);
    strictEqual(agent.tag, 'mine');
    strictEqual(agent.maxFreeSockets, 9);
    strictEqual(agent.getName({ host: 'a', port: 1 }), 'my:a:1:');

    class MySecureAgent extends https.Agent {}
    const secure = new MySecureAgent();
    ok(secure instanceof MySecureAgent);
    ok(secure instanceof https.Agent);
    strictEqual(secure.constructor, MySecureAgent);
    strictEqual(secure.defaultPort, 443);
  },
};

// Tests covering http-agent
// - [ ] test/parallel/test-http-agent-abort-controller.js
// - [ ] test/parallel/test-http-agent-close.js
// - [ ] test/parallel/test-http-agent-destroyed-socket.js
// - [ ] test/parallel/test-http-agent-domain-reused-gc.js
// - [ ] test/parallel/test-http-agent-error-on-idle.js
// - [ ] test/parallel/test-http-agent-false.js
// - [x] test/parallel/test-http-agent-getname.js
// - [ ] test/parallel/test-http-agent-keepalive-delay.js
// - [ ] test/parallel/test-http-agent-keepalive.js
// - [ ] test/parallel/test-http-agent-maxsockets-respected.js
// - [ ] test/parallel/test-http-agent-maxsockets.js
// - [ ] test/parallel/test-http-agent-maxtotalsockets.js
// - [ ] test/parallel/test-http-agent-no-protocol.js
// - [x] test/parallel/test-http-agent-null.js
// - [ ] test/parallel/test-http-agent-remove.js
// - [ ] test/parallel/test-http-agent-reuse-drained-socket-only.js
// - [ ] test/parallel/test-http-agent-scheduling.js
// - [ ] test/parallel/test-http-agent-timeout-option.js
// - [ ] test/parallel/test-http-agent-timeout.js
// - [ ] test/parallel/test-http-agent-uninitialized-with-handle.js
// - [ ] test/parallel/test-http-agent.js
// - [ ] test/parallel/test-https-agent-abort-controller.js
// - [ ] test/parallel/test-https-agent-additional-options.js
// - [x] test/parallel/test-https-agent-constructor.js
// - [ ] test/parallel/test-https-agent-create-connection.js
// - [ ] test/parallel/test-https-agent-disable-session-reuse.js
// - [ ] test/parallel/test-https-agent-getname.js
// - [ ] test/parallel/test-https-agent-keylog.js
// - [ ] test/parallel/test-https-agent-servername.js
// - [ ] test/parallel/test-https-agent-session-eviction.js
// - [ ] test/parallel/test-https-agent-session-injection.js
// - [ ] test/parallel/test-https-agent-session-reuse.js
// - [ ] test/parallel/test-https-agent-sni.js
// - [ ] test/parallel/test-https-agent-sockets-leak.js
// - [ ] test/parallel/test-https-agent-unref-socket.js
// - [ ] test/parallel/test-https-agent.js

// Tests doesn't make sense for workerd:
//
// - [ ] test/parallel/test-http-agent-uninitialized.js
