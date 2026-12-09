// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// The KV operations whose user trace spans spans-tail.js checks. This worker
// streams its trail to that tail worker. Each test here is one invocation,
// which the tail tells apart by its entrypoint, the test's name.

import { KV, MOCK, settle } from 'harness';

async function run(responses, fn) {
  await MOCK.reset(responses);
  await settle(fn);
  await MOCK.takeLog();
}

export const spanGet = {
  async test() {
    await run([{ body: 'value', headers: { 'CF-Cache-Status': 'HIT' } }], () =>
      KV.get('key1', { type: 'text', cacheTtl: 60 })
    );
  },
};

export const spanGetNotFound = {
  async test() {
    await run([{ status: 404 }], () => KV.get('missing', 'json'));
  },
};

export const spanGetError = {
  async test() {
    await run([{ status: 500 }], () => KV.get('broken'));
  },
};

export const spanGetInvalidKey = {
  async test() {
    await run([], () => KV.get(''));
  },
};

export const spanGetStream = {
  async test() {
    await run([{ body: 'streamed' }], async () => {
      const stream = await KV.get('s', 'stream');
      return new Response(stream).text();
    });
  },
};

export const spanGetWithMetadata = {
  async test() {
    await run(
      [{ body: '{"a":1}', headers: { 'CF-KV-Metadata': '{"m":1}' } }],
      () => KV.getWithMetadata('meta', 'json')
    );
  },
};

export const spanGetWithMetadataInvalidKey = {
  async test() {
    await run([], () => KV.getWithMetadata('.'));
  },
};

export const spanBulkGet = {
  async test() {
    await run([{ body: '{"a":"1","b":"2","0":"dropped"}' }], () =>
      KV.get(['a', 'b', '0'], { type: 'text', cacheTtl: 30 })
    );
  },
};

// The joined keys are cut at byte 509 and "..." appended, here after the
// first byte of a two-byte character.
export const spanBulkGetLongKeys = {
  async test() {
    const keys = ['a'.repeat(506), '\u00e9\u00e9\u00e9'];
    await run([{ body: '{}' }], () => KV.getWithMetadata(keys, 'json'));
  },
};

export const spanList = {
  async test() {
    await run(
      [
        {
          body: '{"keys":[{"name":"a"}],"list_complete":false,"cursor":"next","expiration":99}',
          headers: { 'CF-Cache-Status': 'MISS' },
        },
      ],
      () => KV.list({ limit: 0, prefix: 'p', cursor: 'c' })
    );
  },
};

export const spanPutText = {
  async test() {
    await run([], () =>
      KV.put('t', 'text value', {
        expiration: 10,
        expirationTtl: 20,
        metadata: { m: 1 },
      })
    );
  },
};

export const spanPutBytes = {
  async test() {
    await run([], () => KV.put('b', new Uint8Array(7)));
  },
};

export const spanPutStream = {
  async test() {
    await run([], () => KV.put('s', new Response('stream body').body));
  },
};

export const spanPutError = {
  async test() {
    await run([{ status: 413 }], () => KV.put('big', 'v'));
  },
};

export const spanDelete = {
  async test() {
    await run([], () => KV.delete('d'));
  },
};

export const spanDeleteBulk = {
  async test() {
    await run([], () => KV.deleteBulk(['x', 'y']));
  },
};
