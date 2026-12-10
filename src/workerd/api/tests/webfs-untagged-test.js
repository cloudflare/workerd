// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Without set_tostring_tag, FileSystemWritableFileStream has no
// Symbol.toStringTag: JSG sets none, and the TypeScript implementation
// removes its own. webfs-untagged-test.wd-test and webfs-untagged-ts-test.wd-test
// run this against each implementation.

import { strictEqual } from 'node:assert';

export const hasNoStringTag = {
  async test() {
    const dir = await navigator.storage.getDirectory();
    const tmp = await dir.getDirectoryHandle('tmp');
    const file = await tmp.getFileHandle('untagged.txt', { create: true });
    const writable = await file.createWritable();
    strictEqual(
      FileSystemWritableFileStream.prototype[Symbol.toStringTag],
      undefined
    );
    strictEqual(Object.prototype.toString.call(writable), '[object Object]');
    await writable.abort();
  },
};
