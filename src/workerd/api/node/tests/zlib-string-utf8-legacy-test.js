// Copyright (c) 2017-2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

import assert from 'node:assert';
import { Buffer } from 'node:buffer';
import zlib from 'node:zlib';

// With zlib_string_utf8_legacy, the one-shot functions and crc32() keep
// encoding a lone surrogate as its own three bytes (WTF-8).
export const loneSurrogateStringInputLegacy = {
  test() {
    const wtf8 = Buffer.from([0xed, 0xa0, 0x80]);
    assert.deepStrictEqual(zlib.inflateSync(zlib.deflateSync('\ud800')), wtf8);
    assert.strictEqual(zlib.crc32('\ud800'), zlib.crc32(wtf8));
  },
};
