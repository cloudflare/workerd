// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Without strip_bom_in_read_all_text, a body's text() keeps a leading
// UTF-8 byte order mark, and json() fails on it (parity). These bodies are
// native: the legacy cells have no ReadableStream constructor.

import { rejects, strictEqual } from 'node:assert';

const enc = new TextEncoder();

function withBom(text) {
  return new Uint8Array([0xef, 0xbb, 0xbf, ...enc.encode(text)]);
}

export const legacyBodyTextKeepsLeadingBom = {
  async test() {
    strictEqual(await new Response(withBom('hi')).text(), '﻿hi');
    const request = new Request('http://example.org', {
      method: 'POST',
      body: withBom('hi'),
    });
    strictEqual(await request.text(), '﻿hi');
    await rejects(new Response(withBom('{"a":1}')).json(), SyntaxError);
  },
};
