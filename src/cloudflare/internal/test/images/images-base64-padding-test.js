// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0
// @ts-expect-error - no type declarations for node:assert in this context
import * as assert from 'node:assert';

const encoder = new TextEncoder();

async function decode(env, chunks) {
  const input = new ReadableStream({
    start(controller) {
      for (const chunk of chunks) {
        controller.enqueue(encoder.encode(chunk));
      }
      controller.close();
    },
  });
  const result = await env.images
    .input(input, { encoding: 'base64' })
    .output({ format: 'image/avif' });
  const body = await result.response().json();
  return body.image;
}

export const test_images_base64_split_padding = {
  async test(_, env) {
    assert.strictEqual(await decode(env, ['QQ=', '=']), 'A');
    assert.strictEqual(await decode(env, ['QQ', '=', '=']), 'A');
  },
};
