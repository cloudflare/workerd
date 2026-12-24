// Copyright (c) 2017-2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

import { Buffer } from 'node:buffer';
import { createCipheriv } from 'node:crypto';
import { strictEqual } from 'node:assert';

// With node_cipher_output_encoding_legacy, each call encodes only its own bytes,
// so update() alone carries the whole GCM ciphertext.
export const outputEncodingPerCall = {
  test() {
    const key = Buffer.alloc(32, 1);
    const create = () =>
      createCipheriv('aes-256-gcm', key, Buffer.alloc(12, 2));
    const expected = create().update('Hello World', 'utf8').toString('base64');

    const cipher = create();
    strictEqual(cipher.update('Hello World', 'utf8', 'base64'), expected);
    strictEqual(cipher.final('base64'), '');

    const switched = create();
    strictEqual(switched.update('Hello World', 'utf8', 'base64'), expected);
    strictEqual(switched.final('hex'), '');
  },
};
