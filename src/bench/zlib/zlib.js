// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// node:zlib: one-shot sync and callback calls, streams, and crc32, for the
// zlib, brotli and zstd families, on compressible input of a few sizes.

import zlib from 'node:zlib';
import { Buffer } from 'node:buffer';

const SIZES = [64, 1024, 65536];

// Text-like input: words from a small vocabulary, picked by a fixed LCG, so
// it compresses about as well as JSON or HTML does.
function makeInput(size) {
  const words = [
    'worker',
    'request',
    'response',
    'header',
    'body',
    'cache',
    'stream',
    '{"id":',
    '"name":',
    'true',
    'null',
    '</div>',
    '<span>',
    '\n',
  ];
  let seed = 12345;
  let text = '';
  while (text.length < size) {
    seed = (seed * 1103515245 + 12345) & 0x7fffffff;
    text += words[seed % words.length] + ' ';
  }
  return Buffer.from(text.slice(0, size), 'latin1');
}

function compressStream(stream, chunks) {
  return new Promise((resolve, reject) => {
    let total = 0;
    stream.on('data', (chunk) => {
      total += chunk.length;
    });
    stream.on('end', () => resolve(total));
    stream.on('error', reject);
    for (const chunk of chunks) stream.write(chunk);
    stream.end();
  });
}

export default {
  bench(b) {
    for (const size of SIZES) {
      const input = makeInput(size);
      const deflated = zlib.deflateSync(input);
      const gzipped = zlib.gzipSync(input);
      b.run(`deflateSync ${size}`, () => b.blackBox(zlib.deflateSync(input)));
      b.run(`inflateSync ${size}`, () =>
        b.blackBox(zlib.inflateSync(deflated))
      );
      b.run(`gzipSync ${size}`, () => b.blackBox(zlib.gzipSync(input)));
      b.run(`gunzipSync ${size}`, () => b.blackBox(zlib.gunzipSync(gzipped)));
      b.run(`unzipSync ${size}`, () => b.blackBox(zlib.unzipSync(gzipped)));
      b.run(`deflateSync info ${size}`, () =>
        b.blackBox(zlib.deflateSync(input, { info: true }))
      );
      b.run(`crc32 ${size}`, () => b.blackBox(zlib.crc32(input)));
    }

    const text = makeInput(1024).toString('latin1');
    b.run('crc32 string 1024', () => b.blackBox(zlib.crc32(text)));
    b.run('deflateSync string 1024', () => b.blackBox(zlib.deflateSync(text)));

    const input1k = makeInput(1024);
    b.run(
      'deflate callback 1024',
      () =>
        new Promise((resolve, reject) => {
          zlib.deflate(input1k, (err, out) =>
            err ? reject(err) : resolve(b.blackBox(out))
          );
        })
    );
    const deflated1k = zlib.deflateSync(input1k);
    b.run(
      'inflate callback 1024',
      () =>
        new Promise((resolve, reject) => {
          zlib.inflate(deflated1k, (err, out) =>
            err ? reject(err) : resolve(b.blackBox(out))
          );
        })
    );

    // Error path: one-shot inflate of corrupt input.
    const corrupt = Buffer.from('this is not deflate data');
    b.run('inflateSync error', () => {
      try {
        zlib.inflateSync(corrupt);
      } catch (e) {
        b.blackBox(e);
      }
    });

    b.run('createDeflate + close', () => {
      const s = zlib.createDeflate();
      s.close();
      b.blackBox(s);
    });

    // Many small writes: one handle.write() per chunk, so the binding cost dominates.
    const small = Array.from({ length: 256 }, (_, i) =>
      makeInput(64 + (i % 3))
    );
    b.run('gzip stream 256 x 64 B', () =>
      compressStream(zlib.createGzip(), small)
    );
    const big = Array.from({ length: 16 }, () => makeInput(4096));
    b.run('gzip stream 16 x 4 KiB', () =>
      compressStream(zlib.createGzip(), big)
    );
    const gz = zlib.gzipSync(Buffer.concat(big));
    const gzChunks = [];
    for (let i = 0; i < gz.length; i += 512)
      gzChunks.push(gz.subarray(i, i + 512));
    b.run('gunzip stream 512 B chunks', () =>
      compressStream(zlib.createGunzip(), gzChunks)
    );

    for (const size of [1024, 65536]) {
      const input = makeInput(size);
      const br = zlib.brotliCompressSync(input);
      const zst = zlib.zstdCompressSync(input);
      b.run(`brotliCompressSync ${size}`, () =>
        b.blackBox(zlib.brotliCompressSync(input))
      );
      b.run(`brotliDecompressSync ${size}`, () =>
        b.blackBox(zlib.brotliDecompressSync(br))
      );
      b.run(`zstdCompressSync ${size}`, () =>
        b.blackBox(zlib.zstdCompressSync(input))
      );
      b.run(`zstdDecompressSync ${size}`, () =>
        b.blackBox(zlib.zstdDecompressSync(zst))
      );
    }
    b.run('brotli stream 16 x 4 KiB', () =>
      compressStream(zlib.createBrotliCompress(), big)
    );
    b.run('zstd stream 16 x 4 KiB', () =>
      compressStream(zlib.createZstdCompress(), big)
    );
    b.run('zstdDecompressSync error', () => {
      try {
        zlib.zstdDecompressSync(corrupt);
      } catch (e) {
        b.blackBox(e);
      }
    });
  },
};
