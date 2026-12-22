// Copyright (c) 2017-2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Each test pollutes Object.prototype with each property descriptor field in
// turn and calls node: code that defines properties from descriptor literals
// on every call.
import { deepStrictEqual, ok, strictEqual } from 'node:assert';
import http from 'node:http';
import { Writable } from 'node:stream';
import { Console } from 'node:console';
import util from 'node:util';
import { handleAsNodeRequest } from 'cloudflare:node';

const kDescriptorKeys = [
  'get',
  'set',
  'value',
  'writable',
  'enumerable',
  'configurable',
];

// A value for the polluted field that would change the resulting property if it were inherited.
function pollutionFor(key) {
  switch (key) {
    case 'get':
    case 'set':
      return function polluted() {
        return 'polluted';
      };
    case 'value':
      return 'polluted';
    default:
      return true;
  }
}

async function withPollutedPrototype(key, fn) {
  Object.defineProperty(Object.prototype, key, {
    __proto__: null,
    value: pollutionFor(key),
    writable: true,
    configurable: true,
  });
  try {
    await fn();
  } finally {
    Reflect.deleteProperty(Object.prototype, key);
  }
}

async function forEachDescriptorKey(fn) {
  const failures = [];
  for (const key of kDescriptorKeys) {
    try {
      await fn(key);
    } catch (err) {
      const detail = err instanceof Error ? err.stack || err.message : err;
      failures.push(`[${key}] ${detail}`);
    }
  }
  if (failures.length > 0) {
    throw new Error(
      `Failed for polluted Object.prototype key(s):\n${failures.join('\n')}`
    );
  }
}

export const httpIncomingSocket = {
  async test() {
    let socketProps;
    const server = http.createServer((req, res) => {
      socketProps = {
        encrypted: req.socket.encrypted,
        remoteFamily: req.socket.remoteFamily,
        localPort: req.socket.localPort,
        remoteAddressEnumerable: Object.getOwnPropertyDescriptor(
          req.socket,
          'remoteAddress'
        ).enumerable,
      };
      res.end('ok');
    });
    const { promise, resolve } = Promise.withResolvers();
    server.listen(0, resolve);
    await promise;
    const port = server.address().port;
    try {
      await forEachDescriptorKey(async (key) => {
        socketProps = undefined;
        await withPollutedPrototype(key, async () => {
          const res = await handleAsNodeRequest(
            { port },
            new Request('https://example.com/', {
              headers: { 'x-forwarded-proto': 'https' },
            })
          );
          strictEqual(await res.text(), 'ok');
        });
        deepStrictEqual(socketProps, {
          encrypted: true,
          remoteFamily: 'IPv4',
          localPort: port,
          remoteAddressEnumerable: false,
        });
      });
    } finally {
      server.close();
    }
  },
};

export const inspectJsgResource = {
  async test() {
    await forEachDescriptorKey(async (key) => {
      await withPollutedPrototype(key, () => {
        ok(util.inspect(new Headers()).startsWith('Headers'));
      });
    });
  },
};

export const consoleConstructor = {
  async test() {
    await forEachDescriptorKey(async (key) => {
      const chunks = [];
      const stream = new Writable({
        write(chunk, _encoding, callback) {
          chunks.push(String(chunk));
          callback();
        },
      });
      let c;
      await withPollutedPrototype(key, () => {
        c = new Console(stream);
      });
      c.log('hello');
      deepStrictEqual(chunks, ['hello\n']);
      strictEqual(c.log.name, 'log');
      deepStrictEqual(Object.getOwnPropertyDescriptor(c, '_stdout'), {
        value: stream,
        writable: true,
        enumerable: false,
        configurable: true,
      });
    });
  },
};

export const debuglogEnabled = {
  async test() {
    await forEachDescriptorKey(async (key) => {
      let logger;
      await withPollutedPrototype(key, () => {
        logger = util.debuglog('proto-test');
      });
      strictEqual(logger.enabled, true);
      strictEqual(
        Object.getOwnPropertyDescriptor(logger, 'enabled').writable,
        undefined
      );
    });
  },
};

export const processStdioAssignment = {
  async test() {
    // Assigning process.stdout replaces the lazy accessor with a data property.
    // Restore the original descriptor after each key so the setter runs again.
    const originalDescriptor = Object.getOwnPropertyDescriptor(
      process,
      'stdout'
    );
    strictEqual(typeof originalDescriptor?.set, 'function');
    const replacement = { fd: 1 };
    await forEachDescriptorKey(async (key) => {
      try {
        await withPollutedPrototype(key, () => {
          process.stdout = replacement;
        });
        deepStrictEqual(Object.getOwnPropertyDescriptor(process, 'stdout'), {
          value: replacement,
          writable: true,
          enumerable: true,
          configurable: true,
        });
      } finally {
        Object.defineProperty(process, 'stdout', originalDescriptor);
      }
    });
  },
};

export const utilInherits = {
  async test() {
    await forEachDescriptorKey(async (key) => {
      function Base() {}
      function Derived() {}
      await withPollutedPrototype(key, () => {
        util.inherits(Derived, Base);
      });
      deepStrictEqual(Object.getOwnPropertyDescriptor(Derived, 'super_'), {
        value: Base,
        writable: true,
        enumerable: false,
        configurable: true,
      });
    });
  },
};

export const utilPromisifyCustom = {
  async test() {
    await forEachDescriptorKey(async (key) => {
      const custom = async () => 'custom';
      function original() {}
      original[util.promisify.custom] = custom;
      let promisified;
      await withPollutedPrototype(key, () => {
        promisified = util.promisify(original);
      });
      strictEqual(promisified, custom);
      strictEqual(await promisified(), 'custom');
      deepStrictEqual(
        Object.getOwnPropertyDescriptor(custom, util.promisify.custom),
        {
          value: custom,
          writable: false,
          enumerable: false,
          configurable: true,
        }
      );
    });
  },
};

export const utilPromisify = {
  async test() {
    await forEachDescriptorKey(async (key) => {
      function original(a, cb) {
        cb(null, a + 1);
      }
      let promisified;
      await withPollutedPrototype(key, () => {
        promisified = util.promisify(original);
      });
      strictEqual(await promisified(1), 2);
      strictEqual(promisified.name, 'original');
      deepStrictEqual(
        Object.getOwnPropertyDescriptor(promisified, util.promisify.custom),
        {
          value: promisified,
          writable: false,
          enumerable: false,
          configurable: true,
        }
      );
    });
  },
};

export const utilCallbackify = {
  async test() {
    await forEachDescriptorKey(async (key) => {
      async function original(a) {
        return a + 1;
      }
      let callbackified;
      await withPollutedPrototype(key, () => {
        callbackified = util.callbackify(original);
      });
      strictEqual(callbackified.name, 'originalCallbackified');
      const { promise, resolve, reject } = Promise.withResolvers();
      callbackified(1, (err, value) => (err ? reject(err) : resolve(value)));
      strictEqual(await promise, 2);
    });
  },
};
