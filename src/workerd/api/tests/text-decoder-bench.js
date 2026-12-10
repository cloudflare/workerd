// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// TextDecoder.decode() across encodings, buffer sizes, alignment, and streaming
// chunks, exercising the UTF-8 ASCII and UTF-16LE fast paths as well as
// non-ASCII UTF-8 and single-byte decoding.

const LENGTHS = [32, 256, 1024, 8192];

function makeRepeatedBytes(unit, byteLen) {
  const out = new Uint8Array(byteLen);
  for (let i = 0; i < byteLen; i++) {
    out[i] = unit[i % unit.length];
  }
  return out;
}

export default {
  bench(b) {
    const encoder = new TextEncoder();
    const utf8 = new TextDecoder('utf-8');
    const utf16le = new TextDecoder('utf-16le');
    const win1251 = new TextDecoder('windows-1251');
    const win1252 = new TextDecoder('windows-1252');
    const shiftJis = new TextDecoder('shift_jis');

    for (const len of LENGTHS) {
      const ascii = encoder.encode('a'.repeat(len));
      b.run(`decode utf-8 ascii ${len}`, () => b.blackBox(utf8.decode(ascii)));

      const nonAsciiUnit = encoder.encode('Hi 👋 при 漢字 café! ');
      const nonAscii = makeRepeatedBytes(
        nonAsciiUnit,
        Math.ceil(len / nonAsciiUnit.length) * nonAsciiUnit.length
      );
      b.run(`decode utf-8 mixed ${len}`, () =>
        b.blackBox(utf8.decode(nonAscii))
      );

      const u16Aligned = new Uint8Array(len * 2);
      for (let i = 0; i < len; i++) {
        u16Aligned[i * 2] = 0x61 + (i % 26);
        u16Aligned[i * 2 + 1] = 0x00;
      }
      b.run(`decode utf-16le aligned ${len}`, () =>
        b.blackBox(utf16le.decode(u16Aligned))
      );

      const u16Backing = new ArrayBuffer(len * 2 + 1);
      const u16Odd = new Uint8Array(u16Backing, 1, len * 2);
      u16Odd.set(u16Aligned);
      b.run(`decode utf-16le odd-offset ${len}`, () =>
        b.blackBox(utf16le.decode(u16Odd))
      );

      const singleByte = makeRepeatedBytes(
        new Uint8Array([0x41, 0x80, 0xe9, 0x20]),
        len
      );
      b.run(`decode windows-1251 ${len}`, () =>
        b.blackBox(win1251.decode(singleByte))
      );
      b.run(`decode windows-1252 ${len}`, () =>
        b.blackBox(win1252.decode(singleByte))
      );
    }

    const sjisShort = makeRepeatedBytes(new Uint8Array([0x82, 0xa0]), 32);
    b.run('decode shift_jis 32', () => b.blackBox(shiftJis.decode(sjisShort)));

    // Chunked streaming UTF-8 (16 chunks of 64 bytes each).
    const streamAsciiChunks = Array.from({ length: 16 }, () =>
      encoder.encode('a'.repeat(64))
    );
    const streamMixedBytes = encoder.encode('Hi 👋 при 漢字 café! '.repeat(32));
    const streamMixedChunks = [];
    for (let offset = 0; offset < streamMixedBytes.length; offset += 64) {
      streamMixedChunks.push(streamMixedBytes.subarray(offset, offset + 64));
    }

    b.run('decode stream utf-8 ascii 16x64', () => {
      let total = 0;
      for (let i = 0; i < streamAsciiChunks.length; i++) {
        total += utf8.decode(streamAsciiChunks[i], {
          stream: i < streamAsciiChunks.length - 1,
        }).length;
      }
      b.blackBox(total);
    });

    b.run('decode stream utf-8 mixed 64B chunks', () => {
      let total = 0;
      for (let i = 0; i < streamMixedChunks.length; i++) {
        total += utf8.decode(streamMixedChunks[i], {
          stream: i < streamMixedChunks.length - 1,
        }).length;
      }
      b.blackBox(total);
    });

    // Chunked streaming UTF-16LE where chunk boundaries split a surrogate pair
    // and then resume aligned decoding on subsequent chunks.
    const u16StreamChunks = [
      // 31 ASCII code units + lead surrogate 0xD83D (64 bytes total).
      (() => {
        const c = new Uint8Array(64);
        for (let i = 0; i < 31; i++) c[i * 2] = 0x61 + (i % 26);
        c[62] = 0x3d;
        c[63] = 0xd8;
        return c;
      })(),
      // Trail surrogate 0xDE00 + 31 ASCII code units (64 bytes total).
      (() => {
        const c = new Uint8Array(64);
        c[0] = 0x00;
        c[1] = 0xde;
        for (let i = 1; i < 32; i++) c[i * 2] = 0x61 + (i % 26);
        return c;
      })(),
      // Aligned pure-BMP chunk that resumes the UTF-16LE fast path.
      (() => {
        const c = new Uint8Array(64);
        for (let i = 0; i < 32; i++) c[i * 2] = 0x61 + (i % 26);
        return c;
      })(),
    ];

    b.run('decode stream utf-16le split-surrogate 3x64', () => {
      let total = 0;
      for (let i = 0; i < u16StreamChunks.length; i++) {
        total += utf16le.decode(u16StreamChunks[i], {
          stream: i < u16StreamChunks.length - 1,
        }).length;
      }
      b.blackBox(total);
    });
  },
};
