// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Regression test: hooking Function.prototype.bind before lazy-loading built-in
// modules must not capture internal native JSG objects or internal module
// namespaces.
//
// Deliberately has NO static imports so built-in modules evaluate lazily while
// the Function.prototype.bind hook is installed.

const origBind = Function.prototype.bind;
const captured = [];

function installBindHook() {
  captured.length = 0;
  Function.prototype.bind = function hookedBind(thisArg, ...args) {
    captured.push({ fn: this, thisArg, args });
    return Reflect.apply(origBind, this, [thisArg, ...args]);
  };
}

function restoreBindHook() {
  Function.prototype.bind = origBind;
}

function assert(cond, msg) {
  if (!cond) {
    throw new Error(`Assertion failed: ${msg}`);
  }
}

function assertNoDisallowedThisArg(label, allowedSet) {
  for (const entry of captured) {
    const { thisArg, fn } = entry;
    if (
      (typeof thisArg === 'object' && thisArg !== null) ||
      typeof thisArg === 'function'
    ) {
      if (!allowedSet.has(thisArg)) {
        const keys = Reflect.ownKeys(thisArg).map(String).slice(0, 10);
        throw new Error(
          `${label}: Function.prototype.bind leaked object ` +
            `(fn=${fn?.name ?? '<anon>'}, keys=[${keys.join(', ')}])`
        );
      }
    }
  }
}

function assertNoNativeZlibHandle(label) {
  const nativeHandleMethods = ['setErrorHandler', 'initialize', 'writeSync'];
  for (const entry of captured) {
    for (const candidate of [entry.thisArg, ...entry.args]) {
      if (typeof candidate === 'object' && candidate !== null) {
        for (const method of nativeHandleMethods) {
          if (typeof candidate[method] === 'function') {
            throw new Error(
              `${label}: Function.prototype.bind leaked native zlib handle ` +
                `(has method ${method})`
            );
          }
        }
      }
    }
  }
}

async function runStream(stream, input) {
  return await new Promise((resolve, reject) => {
    const chunks = [];
    stream.on('data', (chunk) => chunks.push(chunk));
    stream.on('end', () => resolve(chunks));
    stream.on('error', reject);
    stream.end(input);
  });
}

export const bindHijackNoLeak = {
  async test() {
    let proc;
    let util;
    let utilTypes;
    let workers;
    let nodeCrypto;
    let timers;
    let dns;
    let zlib;

    installBindHook();
    try {
      // 1. Lazy globalThis.process getter (public_process.ts)
      captured.length = 0;
      proc = globalThis.process;
      assertNoDisallowedThisArg('globalThis.process', new Set([globalThis]));

      // 2. node:util (util.ts)
      captured.length = 0;
      util = await import('node:util');
      assertNoDisallowedThisArg('node:util', new Set([globalThis]));

      // 3. node:util/types (internal_types.ts)
      captured.length = 0;
      utilTypes = await import('node:util/types');
      assertNoDisallowedThisArg('node:util/types', new Set([globalThis]));

      // 4. cloudflare:workers (workers.ts)
      captured.length = 0;
      workers = await import('cloudflare:workers');
      // Also exercise the cache proxy getter while bind is hooked.
      void workers.cache.purge;
      assert(
        captured.length === 0,
        `cloudflare:workers called bind ${captured.length} times`
      );

      // 5. node:crypto (crypto.ts + crypto_cipher.ts)
      captured.length = 0;
      nodeCrypto = await import('node:crypto');
      assertNoDisallowedThisArg(
        'node:crypto',
        new Set([globalThis, globalThis.crypto])
      );

      // 6. node:timers (internal_timers.ts)
      captured.length = 0;
      timers = await import('node:timers');
      assertNoDisallowedThisArg('node:timers', new Set([globalThis]));

      // 7. node:dns (dns.ts)
      captured.length = 0;
      dns = await import('node:dns');
      assert(
        captured.length === 0,
        `node:dns called bind ${captured.length} times`
      );

      // 8. node:zlib stream handles (internal_zlib_base.ts)
      captured.length = 0;
      zlib = await import('node:zlib');
      const gzipChunks = await runStream(zlib.createGzip(), 'hello gzip');
      assert(gzipChunks.length > 0, 'gzip stream produced output');
      const brotliChunks = await runStream(
        zlib.createBrotliCompress(),
        'hello brotli'
      );
      assert(brotliChunks.length > 0, 'brotli stream produced output');
      const zstdChunks = await runStream(
        zlib.createZstdCompress(),
        'hello zstd'
      );
      assert(zstdChunks.length > 0, 'zstd stream produced output');
      assertNoNativeZlibHandle('node:zlib');
    } finally {
      restoreBindHook();
    }

    // Functional checks on the wrapped APIs.
    assert(typeof proc.cwd() === 'string', 'process.cwd() returns string');
    if (!Cloudflare.compatibilityFlags.remove_nodejs_compat_eol_v23) {
      assert(typeof proc.assert === 'function', 'process.assert is a function');
      proc.assert(true);
      let assertZeroArgThrew = false;
      try {
        proc.assert();
      } catch (err) {
        assertZeroArgThrew = /No value argument passed/.test(String(err));
      }
      assert(assertZeroArgThrew, 'process.assert() with 0 args throws');
    }

    function outerCallSites() {
      function middleCallSites() {
        function innerCallSites() {
          const sites = util.getCallSites();
          assert(sites.length >= 3, 'getCallSites returns caller frames');
          assert(
            sites[0].functionName === 'innerCallSites' &&
              sites[1].functionName === 'middleCallSites' &&
              sites[2].functionName === 'outerCallSites',
            `expected nested caller frames, got ${sites.map((s) => s.functionName).join(', ')}`
          );
          const single = util.getCallSites(1);
          assert(
            single.length === 2,
            `expected getCallSites(1) to return 2 frames, got ${single.length}`
          );
          assert(
            single[0].functionName === 'innerCallSites' &&
              single[1].functionName === 'middleCallSites',
            `expected getCallSites(1) frames innerCallSites/middleCallSites, got ${single.map((s) => s.functionName).join(', ')}`
          );
          const aliasSites = util.getCallSite(1);
          assert(
            aliasSites.length === 2,
            `expected getCallSite(1) to return 2 frames, got ${aliasSites.length}`
          );
          assert(
            aliasSites[0].functionName === 'innerCallSites' &&
              aliasSites[1].functionName === 'middleCallSites',
            `expected getCallSite(1) frames innerCallSites/middleCallSites, got ${aliasSites.map((s) => s.functionName).join(', ')}`
          );
        }
        innerCallSites();
      }
      middleCallSites();
    }
    outerCallSites();

    assert(
      utilTypes.isUint8Array(new Uint8Array(1)) === true,
      'util/types.isUint8Array true'
    );
    assert(
      utilTypes.isUint8Array({}) === false,
      'util/types.isUint8Array false'
    );

    workers.waitUntil(Promise.resolve());

    const ciphers = nodeCrypto.getCiphers();
    assert(
      Array.isArray(ciphers) && ciphers.length > 0,
      'crypto.getCiphers() returns non-empty array'
    );

    await new Promise((resolve) => {
      const imm = timers.setImmediate(
        (a, b) => {
          assert(a === 1 && b === 2, 'setImmediate forwards args');
          resolve();
        },
        1,
        2
      );
      assert(imm != null, 'setImmediate returns Immediate');
    });

    const cancelled = timers.setImmediate(() => {
      throw new Error('cleared immediate should not run');
    });
    timers.clearImmediate(cancelled);

    let clearImmediateZeroArgThrew = false;
    try {
      timers.clearImmediate();
    } catch (err) {
      clearImmediateZeroArgThrew = err instanceof TypeError;
    }
    assert(
      clearImmediateZeroArgThrew,
      'clearImmediate() with 0 args throws TypeError'
    );

    const servers = dns.getServers();
    assert(
      Array.isArray(servers) && servers.length > 0,
      'dns.getServers() returns non-empty array'
    );
  },
};
