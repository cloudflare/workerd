// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0
import assert from 'node:assert';
import process from 'node:process';
import zlib from 'node:zlib';

// Node.js warns once (DEP0184), the first time a zlib class is called
// without `new`. Each service runs in an isolate of its own, so no other
// test has made the call before this one.
export const warnsOnceWithoutNew = {
  async test(_ctrl, env) {
    // Without enable_nodejs_process_v2, process has no 'warning' event and
    // the calls only have to work.
    const warnings = [];
    const onWarning = (warning) => warnings.push(warning);
    if (env.expectWarning) process.on('warning', onWarning);

    new zlib.Deflate().close();
    zlib.Gzip().close();
    zlib.Deflate().close();
    zlib.BrotliCompress().close();

    if (!env.expectWarning) return;
    await new Promise((resolve) => setTimeout(resolve, 0));
    process.off('warning', onWarning);

    assert.strictEqual(warnings.length, 1);
    assert.strictEqual(warnings[0].name, 'DeprecationWarning');
    assert.strictEqual(warnings[0].code, 'DEP0184');
    assert.strictEqual(
      warnings[0].message,
      "Instantiating Gzip without the 'new' keyword has been deprecated."
    );
  },
};
