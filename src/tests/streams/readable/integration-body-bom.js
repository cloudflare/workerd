// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Under strip_bom_in_read_all_text, a body's text() and json() drop a
// leading UTF-8 byte order mark, whether the body is native or a
// JavaScript-backed stream (parity). A BOM later in the body is kept.
// legacy-body-bom.js asserts the unflagged side.
//
// DIVERGENCE (ledger #40): C++ looks for the BOM in a JavaScript-backed
// stream's first chunk only, so a BOM split across chunks is kept;
// TypeScript looks in all of the body's bytes and strips it.

import { deepStrictEqual, strictEqual } from 'node:assert';
import { usingTsImpl } from 'which-impl';

const enc = new TextEncoder();
const BOM = [0xef, 0xbb, 0xbf];

function withBom(text) {
  return new Uint8Array([...BOM, ...enc.encode(text)]);
}

function streamOf(...chunks) {
  return new ReadableStream({
    start(controller) {
      for (const chunk of chunks) controller.enqueue(chunk);
      controller.close();
    },
  });
}

export const bodyTextStripsLeadingBom = {
  async test() {
    strictEqual(await new Response(withBom('hi')).text(), 'hi');
    strictEqual(await new Response(streamOf(withBom('hi'))).text(), 'hi');
    const request = new Request('http://example.org', {
      method: 'POST',
      body: streamOf(withBom('hi')),
    });
    strictEqual(await request.text(), 'hi');
    deepStrictEqual(await new Response(withBom('{"a":1}')).json(), { a: 1 });
    deepStrictEqual(await new Response(streamOf(withBom('{"a":1}'))).json(), {
      a: 1,
    });
  },
};

export const bodyTextKeepsLaterBom = {
  async test() {
    strictEqual(await new Response('a﻿b').text(), 'a﻿b');
    strictEqual(
      await new Response(streamOf(enc.encode('a'), withBom('b'))).text(),
      'a﻿b'
    );
  },
};

export const bodyTextBomSplitAcrossChunks = {
  async test() {
    const body = streamOf(
      new Uint8Array(BOM.slice(0, 1)),
      new Uint8Array([...BOM.slice(1), ...enc.encode('hi')])
    );
    strictEqual(await new Response(body).text(), usingTsImpl ? 'hi' : '﻿hi');
  },
};
