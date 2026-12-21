// Copyright (c) 2023 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0
import { deepStrictEqual, strictEqual, throws, ok } from 'node:assert';
import { inspect } from 'node:util';

// Test for the Encoding standard Web API implementation.
// The implementation for these are in api/encoding.{h|c++}

function decodeStreaming(decoder, input) {
  // Test truncation behavior while streaming by feeding the decoder a single byte at a time.
  // Note we don't try-catch here because we don't expect this ever to fail, because we're
  // streaming text.
  let x = '';
  for (let i = 0; i < input.length; ++i) {
    x += decoder.decode(input.slice(i, i + 1), { stream: true });
  }
  x += decoder.decode();
  return x;
}

// From https://developer.mozilla.org/en-US/docs/Web/API/Encoding_API/Encodings
const windows1252Labels = [
  'ansi_x3.4-1968',
  'ascii',
  'cp1252',
  'cp819',
  'csisolatin1',
  'ibm819',
  'iso-8859-1',
  'iso-ir-100',
  'iso8859-1',
  'iso88591',
  'iso_8859-1',
  'iso_8859-1:1987',
  'l1',
  'latin1',
  'us-ascii',
  'windows-1252',
  'x-cp1252',
];

const utf8Labels = ['unicode-1-1-utf-8', 'utf-8', 'utf8'];

export const decodeStreamingTest = {
  test() {
    let _results = [];

    for (const label of windows1252Labels) {
      ok(
        new TextDecoder(`${label}`).encoding === 'windows-1252',
        `TextDecoder constructed with '${label}' label to have 'windows-1252' encoding.`
      );
    }
    for (const label of utf8Labels) {
      ok(
        new TextDecoder(`${label}`).encoding === 'utf-8',
        `TextDecoder constructed with '${label}' label to have 'utf-8' encoding.`
      );
    }

    const decoder = new TextDecoder();
    const fatalDecoder = new TextDecoder('utf-8', { fatal: true });
    const fatalIgnoreBomDecoder = new TextDecoder('utf-8', {
      fatal: true,
      ignoreBOM: true,
    });

    ok(decoder.encoding === 'utf-8', "default encoding property to be 'utf-8'");
    ok(decoder.fatal === false, 'default fatal property to be false');
    ok(decoder.ignoreBOM === false, 'default ignoreBOM property to be false');

    const fooCat = new Uint8Array([102, 111, 111, 32, 240, 159, 152, 186]);

    ok(decoder.decode().length === 0, 'decoded undefined array length to be 0');
    ok(
      decoder.decode(fooCat) === 'foo 😺',
      'foo-cat from Uint8Buffer to be foo 😺'
    );
    ok(
      decoder.decode(fooCat.buffer) === 'foo 😺',
      'foo-cat from ArrayBuffer to be foo 😺'
    );

    const twoByteCodePoint = new Uint8Array([0xc2, 0xa2]); // cent sign
    const threeByteCodePoint = new Uint8Array([0xe2, 0x82, 0xac]); // euro sign
    const fourByteCodePoint = new Uint8Array([240, 159, 152, 186]); // cat emoji

    [twoByteCodePoint, threeByteCodePoint, fourByteCodePoint].forEach(
      (input) => {
        // For each input sequence of code units, try decoding each subsequence of code units except the
        // full code point itself.
        for (let i = 1; i < input.length; ++i) {
          const head = input.slice(0, input.length - i);
          const tail = input.slice(input.length - i);

          ok(
            decoder.decode(head) === '�',
            'code point fragment (head) to be replaced with replacement character'
          );
          ok(
            decoder.decode(tail) === '�'.repeat(tail.length),
            'code point fragment (tail) to be replaced with replacement character'
          );

          const _errMsg = 'Failed to decode input.';

          // Exception to be thrown decoding code point fragment (tail) in fatal mode
          throws(() => fatalDecoder.decode(head));
          throws(() => fatalDecoder.decode(tail));
        }
      }
    );

    // Test ASCII
    const asciiDecoder = new TextDecoder('ascii');
    ok(
      asciiDecoder.decode().length === 0,
      'decoded undefined array length to be 0'
    );
    ok(
      asciiDecoder.decode(new Uint8Array([162, 174, 255])) === '¢®ÿ',
      'decoded extended ascii correctly'
    );

    // Test streaming

    ok(
      decodeStreaming(fatalDecoder, twoByteCodePoint) === '¢',
      '2-byte code point (cent sign) to be decoded correctly'
    );
    ok(
      decodeStreaming(fatalDecoder, threeByteCodePoint) === '€',
      '3-byte code point (euro sign) to be decoded correctly'
    );
    ok(
      decodeStreaming(fatalDecoder, fourByteCodePoint) === '😺',
      '4-byte code point (cat emoji) to be decoded correctly'
    );

    const bom = new Uint8Array([0xef, 0xbb, 0xbf]);
    const bomBom = new Uint8Array([0xef, 0xbb, 0xbf, 0xef, 0xbb, 0xbf]);

    ok(
      decodeStreaming(fatalDecoder, bom) === '',
      'BOM to be stripped by TextDecoder without ignoreBOM set'
    );
    ok(
      decodeStreaming(fatalDecoder, bomBom) === '\ufeff',
      'first BOM to be stripped by TextDecoder without ignoreBOM set'
    );

    ok(
      decodeStreaming(fatalIgnoreBomDecoder, bom) === '\ufeff',
      'BOM not to be stripped by TextDecoder with ignoreBOM set'
    );
    ok(
      decodeStreaming(fatalIgnoreBomDecoder, bomBom) === '\ufeff\ufeff',
      'first BOM not to be stripped by TextDecoder with ignoreBOM set'
    );

    const shiftJisDecoder = new TextDecoder('shift_jis');
    let shiftJisResult = '';
    shiftJisResult += shiftJisDecoder.decode(new Uint8Array([0x82]), {
      stream: true,
    });
    shiftJisResult += shiftJisDecoder.decode(new Uint8Array(), {
      stream: true,
    });
    shiftJisResult += shiftJisDecoder.decode(new Uint8Array([0xa0]), {
      stream: true,
    });
    shiftJisResult += shiftJisDecoder.decode();
    ok(
      shiftJisResult === 'あ',
      'streaming Shift_JIS should tolerate empty chunks without flushing state'
    );
  },
};

export const textEncoderTest = {
  test() {
    const encoder = new TextEncoder();
    strictEqual(encoder.encoding, 'utf-8');
    strictEqual(encoder.encode().length, 0);
    deepStrictEqual(
      encoder.encode('foo 😺'),
      new Uint8Array([102, 111, 111, 32, 240, 159, 152, 186])
    );
  },
};

export const textEncoderInterfaceTest = {
  test() {
    const encoder = new TextEncoder();
    ok(encoder instanceof TextEncoder);

    // `encoding` is an accessor on the prototype under jsg_property_on_prototype_template and
    // an own property of each instance before it; either way it is in exactly one place.
    strictEqual(
      Object.hasOwn(encoder, 'encoding'),
      !Object.hasOwn(TextEncoder.prototype, 'encoding')
    );

    // JSG's and the language's messages differ.
    throws(() => TextEncoder(), TypeError);
    throws(() => TextEncoder.prototype.encode.call({}, 'a'), TypeError);
    throws(
      () => TextEncoder.prototype.encodeInto.call({}, 'a', new Uint8Array(1)),
      TypeError
    );

    // `optional USVString input = ""`: only undefined is missing; anything else is
    // stringified, null included.
    const decoder = new TextDecoder();
    strictEqual(decoder.decode(encoder.encode(undefined)), '');
    strictEqual(decoder.decode(encoder.encode(null)), 'null');
    strictEqual(decoder.decode(encoder.encode(123)), '123');
    strictEqual(
      decoder.decode(encoder.encode({ toString: () => 'obj' })),
      'obj'
    );
    throws(() => encoder.encode(Symbol()), TypeError);

    throws(() => encoder.encodeInto('a', new Uint16Array(1)), TypeError);
    throws(() => encoder.encodeInto('a'), TypeError);
    throws(() => encoder.encodeInto(), {
      name: 'TypeError',
      message:
        "Failed to execute 'encodeInto' on 'TextEncoder': parameter 1 is not of type 'String'.",
    });
    // The arguments are converted in order, so the source is converted to a string, which can
    // run JavaScript or throw, before the destination is checked.
    let sourceConverted = false;
    const source = {
      toString() {
        sourceConverted = true;
        return 'a';
      },
    };
    throws(() => encoder.encodeInto(source, new Uint16Array(1)), TypeError);
    ok(sourceConverted);
    throws(() => encoder.encodeInto(Symbol(), new Uint16Array(1)), {
      name: 'TypeError',
      message: 'Cannot convert a Symbol value to a string',
    });
    deepStrictEqual(encoder.encodeInto(null, new Uint8Array(8)), {
      read: 4,
      written: 4,
    });
    // Only a missing source is an error; `undefined` converts to "undefined".
    deepStrictEqual(encoder.encodeInto(undefined, new Uint8Array(16)), {
      read: 9,
      written: 9,
    });
  },
};

export const encodeWptTest = {
  test() {
    w3cTestEncode();
    w3cTestEncodeInto();

    function w3cTestEncode() {
      const bad = [
        {
          input: '\uD800',
          expected: '\uFFFD',
          name: 'lone surrogate lead',
        },
        {
          input: '\uDC00',
          expected: '\uFFFD',
          name: 'lone surrogate trail',
        },
        {
          input: '\uD800\u0000',
          expected: '\uFFFD\u0000',
          name: 'unmatched surrogate lead',
        },
        {
          input: '\uDC00\u0000',
          expected: '\uFFFD\u0000',
          name: 'unmatched surrogate trail',
        },
        {
          input: '\uDC00\uD800',
          expected: '\uFFFD\uFFFD',
          name: 'swapped surrogate pair',
        },
        {
          input: '\uD834\uDD1E',
          expected: '\uD834\uDD1E',
          name: 'properly encoded MUSICAL SYMBOL G CLEF (U+1D11E)',
        },
      ];

      bad.forEach(function (t) {
        const encoded = new TextEncoder().encode(t.input);
        const decoded = new TextDecoder().decode(encoded);
        strictEqual(decoded, t.expected);
      });

      strictEqual(new TextEncoder().encode().length, 0);
    }

    function w3cTestEncodeInto() {
      [
        {
          input: 'Hi',
          read: 0,
          destinationLength: 0,
          written: [],
        },
        {
          input: 'A',
          read: 1,
          destinationLength: 10,
          written: [0x41],
        },
        {
          input: '\u{1D306}', // "\uD834\uDF06"
          read: 2,
          destinationLength: 4,
          written: [0xf0, 0x9d, 0x8c, 0x86],
        },
        {
          input: '\u{1D306}A',
          read: 0,
          destinationLength: 3,
          written: [],
        },
        {
          input: '\uD834A\uDF06A¥Hi',
          read: 5,
          destinationLength: 10,
          written: [0xef, 0xbf, 0xbd, 0x41, 0xef, 0xbf, 0xbd, 0x41, 0xc2, 0xa5],
        },
        {
          input: 'A\uDF06',
          read: 2,
          destinationLength: 4,
          written: [0x41, 0xef, 0xbf, 0xbd],
        },
        {
          input: '¥¥',
          read: 2,
          destinationLength: 4,
          written: [0xc2, 0xa5, 0xc2, 0xa5],
        },
      ].forEach((testData) => {
        [
          {
            bufferIncrease: 0,
            destinationOffset: 0,
            filler: 0,
          },
          {
            bufferIncrease: 10,
            destinationOffset: 4,
            filler: 0,
          },
          {
            bufferIncrease: 0,
            destinationOffset: 0,
            filler: 0x80,
          },
          {
            bufferIncrease: 10,
            destinationOffset: 4,
            filler: 0x80,
          },
          {
            bufferIncrease: 0,
            destinationOffset: 0,
            filler: 'random',
          },
          {
            bufferIncrease: 10,
            destinationOffset: 4,
            filler: 'random',
          },
        ].forEach((destinationData) => {
          const bufferLength =
            testData.destinationLength + destinationData.bufferIncrease;
          const destinationOffset = destinationData.destinationOffset;
          const destinationLength = testData.destinationLength;
          const destinationFiller = destinationData.filler;
          const encoder = new TextEncoder();
          const buffer = new ArrayBuffer(bufferLength);
          const view = new Uint8Array(
            buffer,
            destinationOffset,
            destinationLength
          );
          const fullView = new Uint8Array(buffer);
          const control = Array.from({ length: bufferLength }, () => 0);
          let byte = destinationFiller;
          for (let i = 0; i < bufferLength; i++) {
            if (destinationFiller === 'random') {
              byte = Math.floor(Math.random() * 256);
            }
            control[i] = byte;
            fullView[i] = byte;
          }

          // It's happening
          const result = encoder.encodeInto(testData.input, view);

          // Basics
          strictEqual(view.byteLength, destinationLength);
          strictEqual(view.length, destinationLength);

          // Remainder
          strictEqual(result.read, testData.read);
          strictEqual(result.written, testData.written.length);
          for (let i = 0; i < bufferLength; i++) {
            if (
              i < destinationOffset ||
              i >= destinationOffset + testData.written.length
            ) {
              strictEqual(fullView[i], control[i]);
            } else {
              strictEqual(fullView[i], testData.written[i - destinationOffset]);
            }
          }
        });
      });

      [
        DataView,
        Int8Array,
        Int16Array,
        Int32Array,
        Uint16Array,
        Uint32Array,
        Uint8ClampedArray,
        Float16Array,
        Float32Array,
        Float64Array,
      ].forEach((view) => {
        const enc = new TextEncoder();
        throws(() => enc.encodeInto('', new view(new ArrayBuffer(0))));
      });

      {
        const enc = new TextEncoder();
        throws(() => enc.encodeInto('', new ArrayBuffer(0)));
      }
    }
  },
};

// The Encoding Standard's encodeInto(): code points in order, a lone surrogate as U+FFFD, up to
// the last one that fits. Returns the code unit and byte offset after each code point.
function referenceEncodeInto(input) {
  const bytes = [];
  const ends = [{ read: 0, written: 0 }];
  for (let i = 0; i < input.length;) {
    let c = input.charCodeAt(i);
    let units = 1;
    if (c >= 0xd800 && c <= 0xdbff && i + 1 < input.length) {
      const next = input.charCodeAt(i + 1);
      if (next >= 0xdc00 && next <= 0xdfff) {
        c = 0x10000 + ((c - 0xd800) << 10) + (next - 0xdc00);
        units = 2;
      }
    }
    if (c >= 0xd800 && c <= 0xdfff) c = 0xfffd;
    if (c < 0x80) {
      bytes.push(c);
    } else if (c < 0x800) {
      bytes.push(0xc0 | (c >> 6), 0x80 | (c & 0x3f));
    } else if (c < 0x10000) {
      bytes.push(0xe0 | (c >> 12), 0x80 | ((c >> 6) & 0x3f), 0x80 | (c & 0x3f));
    } else {
      bytes.push(
        0xf0 | (c >> 18),
        0x80 | ((c >> 12) & 0x3f),
        0x80 | ((c >> 6) & 0x3f),
        0x80 | (c & 0x3f)
      );
    }
    i += units;
    ends.push({ read: i, written: bytes.length });
  }
  return { bytes, ends };
}

// Buffer sizes to check for an input of `length` code units that encodes to `byteLength` bytes.
// A bounded conversion converts chunks that shrink with the space left, then finishes the last
// few code points one at a time, so every size up to 1024 covers each way a chunk can end, and
// every size near the end covers the last code points. Between those, a stride that is coprime
// with every UTF-8 sequence length still ends some buffers inside each kind of sequence; checking
// every size there would make the test quadratic in the input length. The largest two cover both
// sides of the size above which any input fits.
function encodeIntoSizes(length, byteLength) {
  const sizes = new Set();
  for (let size = 0; size <= byteLength + 2; size++) {
    if (size <= 1024 || size >= byteLength - 64 || size % 61 === 0) {
      sizes.add(size);
    }
  }
  sizes.add(length * 3 - 1);
  sizes.add(length * 3);
  return [...sizes].sort((a, b) => a - b);
}

// encodeInto() at the sizes from encodeIntoSizes(), across string lengths that are converted in
// one chunk and in several.
export const encodeIntoMatchesTheStandard = {
  test() {
    const enc = new TextEncoder();
    const patterns = {
      ascii: 'hello world ',
      latin1: 'caf\xe9 cr\xe8me br\xfbl\xe9e ',
      cyrillic: 'привет ',
      cjk: '漢字仮名',
      emoji: '\u{1F639}\u{1F389}',
      mixed: 'Hi \u{1F44B} при 漢字 caf\xe9!',
      pairThenAscii: '漢漢漢\u{1F639}a',
      loneSurrogates: 'ab\ud800cd\udc00ef',
      loneLead: 'abп\ud800',
      loneTrail: '漢\udc00',
      sparseLoneSurrogate: 'x'.repeat(500) + '\ud800' + 'п'.repeat(499),
      latin1Boundaries: '\x7f\x80\xff',
      utf16Boundaries: '\x7f\x80\u07ff\u0800\uffff\u{10000}',
    };
    const SENTINEL = 0x5a;
    for (const [name, pattern] of Object.entries(patterns)) {
      const lengths = [pattern.length, 300, 2500];
      for (const repeats of new Set(
        lengths.map((n) => Math.ceil(n / pattern.length))
      )) {
        const input = pattern.repeat(repeats);
        const { bytes, ends } = referenceEncodeInto(input);
        let fit = 0;
        for (const size of encodeIntoSizes(input.length, bytes.length)) {
          while (fit + 1 < ends.length && ends[fit + 1].written <= size) fit++;
          while (ends[fit].written > size) fit--;
          const buffer = new Uint8Array(size + 8).fill(SENTINEL);
          const { read, written } = enc.encodeInto(
            input,
            buffer.subarray(0, size)
          );
          const label = `${name} x${repeats} into ${size}`;
          deepStrictEqual({ read, written }, ends[fit], label);
          for (let i = 0; i < written; i++) {
            if (buffer[i] !== bytes[i])
              strictEqual(buffer[i], bytes[i], `${label} byte ${i}`);
          }
          for (let i = written; i < buffer.length; i++) {
            if (buffer[i] !== SENTINEL)
              strictEqual(buffer[i], SENTINEL, `${label} wrote ${i}`);
          }
        }
      }
    }
  },
};

export const big5 = {
  test() {
    // Input is the Big5 encoding for the word 中國人 (meaning Chinese Person)
    // Check is the UTF-8 encoding for the same word.
    const input = new Uint8Array([0xa4, 0xa4, 0xb0, 0xea, 0xa4, 0x48]);
    const check = new Uint8Array([
      0xe4, 0xb8, 0xad, 0xe5, 0x9c, 0x8b, 0xe4, 0xba, 0xba,
    ]);
    const enc = new TextEncoder();
    const dec = new TextDecoder('big5', { ignoreBOM: true });
    const result = enc.encode(dec.decode(input));
    strictEqual(result.length, check.length);
    for (let n = 0; n < result.length; n++) {
      strictEqual(result[n], check[n]);
    }
  },
};

export const utf16leFastTrack = {
  test() {
    // Input is the UTF-16le encoding for the word Hello. This should trigger the fast-path
    // which should handle the encoding with no problems. Here we only test that the results
    // are expected. We cannot verify here that the fast track is actually used.
    const input = new Uint8Array([
      0x68, 0x00, 0x65, 0x00, 0x6c, 0x00, 0x6c, 0x00, 0x6f, 0x00,
    ]);
    const dec = new TextDecoder('utf-16le');
    strictEqual(dec.decode(input), 'hello');
  },
};

export const allTheDecoders = {
  test() {
    [
      ['unicode-1-1-utf-8', 'utf-8'],
      ['unicode11utf8', 'utf-8'],
      ['unicode20utf8', 'utf-8'],
      ['utf-8', 'utf-8'],
      ['utf8', 'utf-8'],
      ['x-unicode20utf8', 'utf-8'],
      ['866', 'ibm866'],
      ['cp866', 'ibm866'],
      ['csibm866', 'ibm866'],
      ['ibm866', 'ibm866'],
      ['csisolatin2', 'iso-8859-2'],
      ['iso-8859-2', 'iso-8859-2'],
      ['iso-ir-101', 'iso-8859-2'],
      ['iso8859-2', 'iso-8859-2'],
      ['iso88592', 'iso-8859-2'],
      ['iso_8859-2', 'iso-8859-2'],
      ['iso_8859-2:1987', 'iso-8859-2'],
      ['l2', 'iso-8859-2'],
      ['latin2', 'iso-8859-2'],
      ['csisolatin3', 'iso-8859-3'],
      ['iso-8859-3', 'iso-8859-3'],
      ['iso-ir-109', 'iso-8859-3'],
      ['iso8859-3', 'iso-8859-3'],
      ['iso88593', 'iso-8859-3'],
      ['iso_8859-3', 'iso-8859-3'],
      ['iso_8859-3:1988', 'iso-8859-3'],
      ['l3', 'iso-8859-3'],
      ['latin3', 'iso-8859-3'],
      ['csisolatin4', 'iso-8859-4'],
      ['iso-8859-4', 'iso-8859-4'],
      ['iso-ir-110', 'iso-8859-4'],
      ['iso8859-4', 'iso-8859-4'],
      ['iso88594', 'iso-8859-4'],
      ['iso_8859-4', 'iso-8859-4'],
      ['iso_8859-4:1988', 'iso-8859-4'],
      ['l4', 'iso-8859-4'],
      ['latin4', 'iso-8859-4'],
      ['csisolatincyrillic', 'iso-8859-5'],
      ['cyrillic', 'iso-8859-5'],
      ['iso-8859-5', 'iso-8859-5'],
      ['iso-ir-144', 'iso-8859-5'],
      ['iso8859-5', 'iso-8859-5'],
      ['iso88595', 'iso-8859-5'],
      ['iso_8859-5', 'iso-8859-5'],
      ['iso_8859-5:1988', 'iso-8859-5'],
      ['arabic', 'iso-8859-6'],
      ['asmo-708', 'iso-8859-6'],
      ['csiso88596e', 'iso-8859-6'],
      ['csiso88596i', 'iso-8859-6'],
      ['csisolatinarabic', 'iso-8859-6'],
      ['ecma-114', 'iso-8859-6'],
      ['iso-8859-6', 'iso-8859-6'],
      ['iso-8859-6-e', 'iso-8859-6'],
      ['iso-8859-6-i', 'iso-8859-6'],
      ['iso-ir-127', 'iso-8859-6'],
      ['iso8859-6', 'iso-8859-6'],
      ['iso88596', 'iso-8859-6'],
      ['iso_8859-6', 'iso-8859-6'],
      ['iso_8859-6:1987', 'iso-8859-6'],
      ['csisolatingreek', 'iso-8859-7'],
      ['ecma-118', 'iso-8859-7'],
      ['elot_928', 'iso-8859-7'],
      ['greek', 'iso-8859-7'],
      ['greek8', 'iso-8859-7'],
      ['iso-8859-7', 'iso-8859-7'],
      ['iso-ir-126', 'iso-8859-7'],
      ['iso8859-7', 'iso-8859-7'],
      ['iso88597', 'iso-8859-7'],
      ['iso_8859-7', 'iso-8859-7'],
      ['iso_8859-7:1987', 'iso-8859-7'],
      ['sun_eu_greek', 'iso-8859-7'],
      ['csiso88598e', 'iso-8859-8'],
      ['csisolatinhebrew', 'iso-8859-8'],
      ['hebrew', 'iso-8859-8'],
      ['iso-8859-8', 'iso-8859-8'],
      ['iso-8859-8-e', 'iso-8859-8'],
      ['iso-ir-138', 'iso-8859-8'],
      ['iso8859-8', 'iso-8859-8'],
      ['iso88598', 'iso-8859-8'],
      ['iso_8859-8', 'iso-8859-8'],
      ['iso_8859-8:1988', 'iso-8859-8'],
      ['visual', 'iso-8859-8'],
      ['csiso88598i', 'iso-8859-8-i'],
      ['iso-8859-8-i', 'iso-8859-8-i'],
      ['logical', 'iso-8859-8-i'],
      ['csisolatin6', 'iso-8859-10'],
      ['iso-8859-10', 'iso-8859-10'],
      ['iso-ir-157', 'iso-8859-10'],
      ['iso8859-10', 'iso-8859-10'],
      ['iso885910', 'iso-8859-10'],
      ['l6', 'iso-8859-10'],
      ['latin6', 'iso-8859-10'],
      ['iso-8859-13', 'iso-8859-13'],
      ['iso8859-13', 'iso-8859-13'],
      ['iso885913', 'iso-8859-13'],
      ['iso-8859-14', 'iso-8859-14'],
      ['iso8859-14', 'iso-8859-14'],
      ['iso885914', 'iso-8859-14'],
      ['csisolatin9', 'iso-8859-15'],
      ['iso-8859-15', 'iso-8859-15'],
      ['iso8859-15', 'iso-8859-15'],
      ['iso885915', 'iso-8859-15'],
      ['iso_8859-15', 'iso-8859-15'],
      ['l9', 'iso-8859-15'],
      ['iso-8859-16', 'iso-8859-16'],
      ['cskoi8r', 'koi8-r'],
      ['koi', 'koi8-r'],
      ['koi8', 'koi8-r'],
      ['koi8-r', 'koi8-r'],
      ['koi8_r', 'koi8-r'],
      ['koi8-ru', 'koi8-u'],
      ['koi8-u', 'koi8-u'],
      ['csmacintosh', 'macintosh'],
      ['mac', 'macintosh'],
      ['macintosh', 'macintosh'],
      ['x-mac-roman', 'macintosh'],
      ['dos-874', 'windows-874'],
      ['iso-8859-11', 'windows-874'],
      ['iso8859-11', 'windows-874'],
      ['iso885911', 'windows-874'],
      ['tis-620', 'windows-874'],
      ['windows-874', 'windows-874'],
      ['cp1250', 'windows-1250'],
      ['windows-1250', 'windows-1250'],
      ['x-cp1250', 'windows-1250'],
      ['cp1251', 'windows-1251'],
      ['windows-1251', 'windows-1251'],
      ['x-cp1251', 'windows-1251'],
      ['ansi_x3.4-1968', 'windows-1252'],
      ['ascii', 'windows-1252'],
      ['cp1252', 'windows-1252'],
      ['cp819', 'windows-1252'],
      ['csisolatin1', 'windows-1252'],
      ['ibm819', 'windows-1252'],
      ['iso-8859-1', 'windows-1252'],
      ['iso-ir-100', 'windows-1252'],
      ['iso8859-1', 'windows-1252'],
      ['iso88591', 'windows-1252'],
      ['iso_8859-1', 'windows-1252'],
      ['iso_8859-1:1987', 'windows-1252'],
      ['l1', 'windows-1252'],
      ['latin1', 'windows-1252'],
      ['us-ascii', 'windows-1252'],
      ['windows-1252', 'windows-1252'],
      ['x-cp1252', 'windows-1252'],
      ['cp1253', 'windows-1253'],
      ['windows-1253', 'windows-1253'],
      ['x-cp1253', 'windows-1253'],
      ['cp1254', 'windows-1254'],
      ['csisolatin5', 'windows-1254'],
      ['iso-8859-9', 'windows-1254'],
      ['iso-ir-148', 'windows-1254'],
      ['iso8859-9', 'windows-1254'],
      ['iso88599', 'windows-1254'],
      ['iso_8859-9', 'windows-1254'],
      ['iso_8859-9:1989', 'windows-1254'],
      ['l5', 'windows-1254'],
      ['latin5', 'windows-1254'],
      ['windows-1254', 'windows-1254'],
      ['x-cp1254', 'windows-1254'],
      ['cp1255', 'windows-1255'],
      ['windows-1255', 'windows-1255'],
      ['x-cp1255', 'windows-1255'],
      ['cp1256', 'windows-1256'],
      ['windows-1256', 'windows-1256'],
      ['x-cp1256', 'windows-1256'],
      ['cp1257', 'windows-1257'],
      ['windows-1257', 'windows-1257'],
      ['x-cp1257', 'windows-1257'],
      ['cp1258', 'windows-1258'],
      ['windows-1258', 'windows-1258'],
      ['x-cp1258', 'windows-1258'],
      ['x-mac-cyrillic', 'x-mac-cyrillic'],
      ['x-mac-ukrainian', 'x-mac-cyrillic'],
      ['chinese', 'gbk'],
      ['csgb2312', 'gbk'],
      ['csiso58gb231280', 'gbk'],
      ['gb2312', 'gbk'],
      ['gb_2312', 'gbk'],
      ['gb_2312-80', 'gbk'],
      ['gbk', 'gbk'],
      ['iso-ir-58', 'gbk'],
      ['x-gbk', 'gbk'],
      ['gb18030', 'gb18030'],
      ['big5', 'big5'],
      ['big5-hkscs', 'big5'],
      ['cn-big5', 'big5'],
      ['csbig5', 'big5'],
      ['x-x-big5', 'big5'],
      ['cseucpkdfmtjapanese', 'euc-jp'],
      ['euc-jp', 'euc-jp'],
      ['x-euc-jp', 'euc-jp'],
      ['csiso2022jp', 'iso-2022-jp'],
      ['iso-2022-jp', 'iso-2022-jp'],
      ['csshiftjis', 'shift_jis'],
      ['ms932', 'shift_jis'],
      ['ms_kanji', 'shift_jis'],
      ['shift-jis', 'shift_jis'],
      ['shift_jis', 'shift_jis'],
      ['sjis', 'shift_jis'],
      ['windows-31j', 'shift_jis'],
      ['x-sjis', 'shift_jis'],
      ['cseuckr', 'euc-kr'],
      ['csksc56011987', 'euc-kr'],
      ['euc-kr', 'euc-kr'],
      ['iso-ir-149', 'euc-kr'],
      ['korean', 'euc-kr'],
      ['ks_c_5601-1987', 'euc-kr'],
      ['ks_c_5601-1989', 'euc-kr'],
      ['ksc5601', 'euc-kr'],
      ['ksc_5601', 'euc-kr'],
      ['windows-949', 'euc-kr'],
      ['csiso2022kr', undefined],
      ['hz-gb-2312', undefined],
      ['iso-2022-cn', undefined],
      ['iso-2022-cn-ext', undefined],
      ['iso-2022-kr', undefined],
      ['replacement', undefined],
      ['unicodefffe', 'utf-16be'],
      ['utf-16be', 'utf-16be'],
      ['csunicode', 'utf-16le'],
      ['iso-10646-ucs-2', 'utf-16le'],
      ['ucs-2', 'utf-16le'],
      ['unicode', 'utf-16le'],
      ['unicodefeff', 'utf-16le'],
      ['utf-16', 'utf-16le'],
      ['utf-16le', 'utf-16le'],
      ['x-user-defined', 'x-user-defined'],
      // Test that match is case-insensitive
      ['UTF-8', 'utf-8'],
      ['UtF-8', 'utf-8'],
    ].forEach((pair) => {
      const [label, key] = pair;
      if (key === undefined) {
        throws(() => new TextDecoder(label));
      } else {
        {
          const dec = new TextDecoder(label);
          strictEqual(dec.encoding, key);
        }
        {
          // Whitespace leading and trailing the label will be ignored.
          const dec = new TextDecoder(`\t\n\r ${label}\t\n\r`);
          strictEqual(dec.encoding, key);
        }
      }
    });
  },
};

// Test that windows-1252 correctly decodes bytes 0x80-0x9F.
// These bytes differ between windows-1252 and ISO-8859-1/Latin-1.
// Per the WHATWG Encoding Standard, labels like "ascii", "latin1", and
// "iso-8859-1" all map to windows-1252, so they must produce the
// windows-1252 code points — not the raw byte values (C1 control chars).
// See: https://encoding.spec.whatwg.org/#names-and-labels
export const windows1252Decode = {
  test() {
    // The windows-1252 mapping for bytes 0x80-0x9F per the WHATWG Encoding Standard.
    // See: https://encoding.spec.whatwg.org/index-windows-1252.txt
    // Bytes 0x81, 0x8D, 0x8F, 0x90, 0x9D map to their C1 control character
    // code points (identity) rather than being undefined.
    const win1252UpperTable = {
      0x80: 0x20ac, // € Euro Sign
      0x81: 0x0081, // <control>
      0x82: 0x201a, // ‚ Single Low-9 Quotation Mark
      0x83: 0x0192, // ƒ Latin Small Letter F With Hook
      0x84: 0x201e, // „ Double Low-9 Quotation Mark
      0x85: 0x2026, // … Horizontal Ellipsis
      0x86: 0x2020, // † Dagger
      0x87: 0x2021, // ‡ Double Dagger
      0x88: 0x02c6, // ˆ Modifier Letter Circumflex Accent
      0x89: 0x2030, // ‰ Per Mille Sign
      0x8a: 0x0160, // Š Latin Capital Letter S With Caron
      0x8b: 0x2039, // ‹ Single Left-Pointing Angle Quotation Mark
      0x8c: 0x0152, // Œ Latin Capital Ligature OE
      0x8d: 0x008d, // <control>
      0x8e: 0x017d, // Ž Latin Capital Letter Z With Caron
      0x8f: 0x008f, // <control>
      0x90: 0x0090, // <control>
      0x91: 0x2018, // ' Left Single Quotation Mark
      0x92: 0x2019, // ' Right Single Quotation Mark
      0x93: 0x201c, // " Left Double Quotation Mark
      0x94: 0x201d, // " Right Double Quotation Mark
      0x95: 0x2022, // • Bullet
      0x96: 0x2013, // – En Dash
      0x97: 0x2014, // — Em Dash
      0x98: 0x02dc, // ˜ Small Tilde
      0x99: 0x2122, // ™ Trade Mark Sign
      0x9a: 0x0161, // š Latin Small Letter S With Caron
      0x9b: 0x203a, // › Single Right-Pointing Angle Quotation Mark
      0x9c: 0x0153, // œ Latin Small Ligature OE
      0x9d: 0x009d, // <control>
      0x9e: 0x017e, // ž Latin Small Letter Z With Caron
      0x9f: 0x0178, // Ÿ Latin Capital Letter Y With Diaeresis
    };

    // Test with all aliases that map to windows-1252
    for (const label of [
      'windows-1252',
      'ascii',
      'latin1',
      'iso-8859-1',
      'us-ascii',
    ]) {
      const decoder = new TextDecoder(label);
      for (const [byte, expectedCodePoint] of Object.entries(
        win1252UpperTable
      )) {
        const byteVal = Number(byte);
        const decoded = decoder.decode(Uint8Array.of(byteVal));
        const actualCodePoint = decoded.codePointAt(0);
        strictEqual(
          actualCodePoint,
          expectedCodePoint,
          `${label}: byte 0x${byteVal.toString(16)} should decode to ` +
            `U+${expectedCodePoint.toString(16).toUpperCase().padStart(4, '0')}, ` +
            `got U+${actualCodePoint.toString(16).toUpperCase().padStart(4, '0')}`
        );
      }
    }

    // Verify that bytes outside 0x80-0x9F still work correctly
    const decoder = new TextDecoder('windows-1252');
    // ASCII range (0x00-0x7F) should be identity
    strictEqual(decoder.decode(Uint8Array.of(0x41)).codePointAt(0), 0x41); // 'A'
    strictEqual(decoder.decode(Uint8Array.of(0x7f)).codePointAt(0), 0x7f);
    // 0xA0-0xFF range is identical between latin-1 and windows-1252
    strictEqual(decoder.decode(Uint8Array.of(0xa2)).codePointAt(0), 0xa2); // ¢
    strictEqual(decoder.decode(Uint8Array.of(0xff)).codePointAt(0), 0xff); // ÿ
  },
};

// Per the WHATWG encoding spec (section 10.1.1), GBK's decoder is gb18030's decoder.
// The .encoding property must still return "gbk", but decoding results must match gb18030.
// https://encoding.spec.whatwg.org/#gbk-decoder
export const gbkDecoderIsGb18030Decoder = {
  test() {
    const gbk = new TextDecoder('gbk');
    const gb18030 = new TextDecoder('gb18030');

    // .encoding property must still distinguish the two
    strictEqual(gbk.encoding, 'gbk');
    strictEqual(gb18030.encoding, 'gb18030');

    // Decoding results must be identical. These byte pairs exercise boundary
    // conditions where gbk and gb18030 would diverge if the ICU converter
    // for gbk were used directly instead of delegating to gb18030.
    const testBytes = [
      [0, 255],
      [128, 255],
      [129, 48],
      [129, 255],
      [254, 48],
      [254, 255],
      [255, 0],
      [255, 255],
    ];
    for (const bytes of testBytes) {
      const u8 = Uint8Array.from(bytes);
      strictEqual(
        gbk.decode(u8),
        gb18030.decode(u8),
        `gbk and gb18030 must decode [${bytes}] identically`
      );
    }
  },
};

const gbVersionAndRangesTest = (encoding) => {
  const loose = new TextDecoder(encoding);
  const checkAll = (...list) => list.forEach((x) => check(...x));
  const check = (bytes, str, invalid = false) => {
    const fatal = new TextDecoder(encoding, { fatal: true });
    const u8 = Uint8Array.from(bytes);
    strictEqual(loose.decode(u8), str);
    if (!invalid) strictEqual(fatal.decode(u8), str);
    if (invalid) throws(() => fatal.decode(u8));
  };

  check([0x84, 0x31, 0xa4, 0x36], '\uFFFC');
  check([0x84, 0x31, 0xa4, 0x37], '\uFFFD');
  check([0x84, 0x31, 0xa4, 0x38], '\uFFFE');
  check([0x84, 0x31, 0xa4, 0x39], '\uFFFF');
  check([0x84, 0x31, 0xa5, 0x30], '\uFFFD', true);
  check([0x8f, 0x39, 0xfe, 0x39], '\uFFFD', true);
  check([0x90, 0x30, 0x81, 0x30], String.fromCodePoint(0x1_00_00));
  check([0x90, 0x30, 0x81, 0x31], String.fromCodePoint(0x1_00_01));

  check([0xe3, 0x32, 0x9a, 0x35], String.fromCodePoint(0x10_ff_ff));
  check([0xe3, 0x32, 0x9a, 0x36], '\uFFFD', true);
  check([0xe3, 0x32, 0x9a, 0x37], '\uFFFD', true);

  check([0xfe, 0x39, 0xfe, 0x39], '\uFFFD', true);
  check([0xff, 0x39, 0xfe, 0x39], '\uFFFD9\uFFFD', true);
  check([0xfe, 0x40, 0xfe, 0x39], '\uFA0C\uFFFD', true);
  check([0xfe, 0x39, 0xff, 0x39], '\uFFFD9\uFFFD9', true);
  check([0xfe, 0x39, 0xfe, 0x40], '\uFFFD9\uFA0C', true);

  checkAll(
    [[0xa8, 0xbb], '\u0251'],
    [[0xa8, 0xbc], '\u1E3F'],
    [[0xa8, 0xbd], '\u0144']
  );
  check([0x81, 0x35, 0xf4, 0x36], '\u1E3E');
  check([0x81, 0x35, 0xf4, 0x37], '\uE7C7');
  check([0x81, 0x35, 0xf4, 0x38], '\u1E40');

  checkAll(
    [[0xa6, 0xd9], '\uFE10'],
    [[0xa6, 0xed], '\uFE18'],
    [[0xa6, 0xf3], '\uFE19']
  );
  checkAll([[0xfe, 0x59], '\u9FB4'], [[0xfe, 0xa0], '\u9FBB']);
};

export const gb18030VersionAndRanges = {
  test() {
    gbVersionAndRangesTest('gb18030');
  },
};

export const gbkVersionAndRanges = {
  test() {
    gbVersionAndRangesTest('gbk');
  },
};

// Verify that the WHATWG-required mapping corrections also produce the
// correct output when the corrected byte sequences appear inside a larger
// buffer (surrounded by ASCII), not only when they are the entire input.
export const gb18030OverridesEmbedded = {
  test() {
    const d = new TextDecoder('gb18030');

    // 0x80 → U+20AC (Euro sign) surrounded by ASCII
    strictEqual(d.decode(Uint8Array.of(0x41, 0x80, 0x42)), 'A\u20ACB');

    // Two-byte mapping corrections surrounded by ASCII
    strictEqual(d.decode(Uint8Array.of(0x41, 0xa8, 0xbb, 0x42)), 'A\u0251B');
    strictEqual(d.decode(Uint8Array.of(0x41, 0xa8, 0xbc, 0x42)), 'A\u1E3FB');
    strictEqual(d.decode(Uint8Array.of(0x41, 0xa8, 0xbd, 0x42)), 'A\u0144B');

    // Vertical form corrections surrounded by ASCII
    strictEqual(d.decode(Uint8Array.of(0x41, 0xa6, 0xd9, 0x42)), 'A\uFE10B');

    // CJK extension corrections surrounded by ASCII
    strictEqual(d.decode(Uint8Array.of(0x41, 0xfe, 0x59, 0x42)), 'A\u9FB4B');
  },
};

export const replacementPushbackAsciiCharactersLoose = {
  test() {
    const vectors = {
      big5: [
        [[0x80], '\uFFFD'],
        [[0x81, 0x40], '\uFFFD@'],
        [[0x83, 0x5c], '\uFFFD\\'],
        [[0x87, 0x87, 0x40], '\uFFFD@'],
        [[0x81, 0x81], '\uFFFD'],
      ],
      'iso-2022-jp': [
        [[0x1b, 0x24], '\uFFFD$'],
        [[0x1b, 0x24, 0x40, 0x1b, 0x24], '\uFFFD\uFFFD'],
      ],
      'euc-jp': [
        [[0x80], '\uFFFD'],
        [[0x8d, 0x8d], '\uFFFD\uFFFD'],
        [[0x8e, 0x8e], '\uFFFD'],
      ],
    };

    for (const [encoding, list] of Object.entries(vectors)) {
      const d = new TextDecoder(encoding);
      for (const [bytes, text] of list) {
        strictEqual(d.decode(Uint8Array.from(bytes)), text);
      }
    }
  },
};

export const stickyMultibyteStateIso2022JpLoose = {
  test() {
    const vectors = [
      [[27], '\uFFFD'],
      [[27, 0x28], '\uFFFD('],
      [[0x1b, 0x28, 0x49], ''],
    ];

    const d = new TextDecoder('iso-2022-jp');
    for (const [bytes, text] of vectors) {
      strictEqual(d.decode(Uint8Array.of(0x40)), '@');
      strictEqual(d.decode(Uint8Array.from(bytes)), text);
      strictEqual(d.decode(Uint8Array.of(0x40)), '@');
      strictEqual(d.decode(Uint8Array.of(0x2a)), '*');
      strictEqual(d.decode(Uint8Array.of(0x42)), 'B');
    }
  },
};

// A fatal streaming throw keeps the bytes the decoder restored to the I/O
// queue and the input it had not read yet; the next call decodes them.
export const fatalStreamGb18030Gbk = {
  test() {
    for (const encoding of ['gb18030', 'gbk']) {
      {
        const d = new TextDecoder(encoding, { fatal: true });
        strictEqual(d.decode(Uint8Array.of(0x80), { stream: true }), '\u20AC');
        throws(() =>
          d.decode(Uint8Array.of(0x81, 0x30, 0x21, 0x21, 0x21), {
            stream: true,
          })
        );
        strictEqual(d.decode(Uint8Array.of(0x80)), '0!!!\u20AC');
      }

      {
        const d = new TextDecoder(encoding, { fatal: true });
        strictEqual(d.decode(Uint8Array.of(0x80), { stream: true }), '\u20AC');
        throws(() =>
          d.decode(Uint8Array.of(0x81, 0x30, 0x81, 0x42, 0x42), {
            stream: true,
          })
        );
        strictEqual(d.decode(Uint8Array.of(0x80)), '0\u4E05B\u20AC');
      }

      {
        // An empty streaming chunk still decodes what the throw left queued.
        const d = new TextDecoder(encoding, { fatal: true });
        throws(() =>
          d.decode(Uint8Array.of(0x81, 0x30, 0x21, 0x21), { stream: true })
        );
        strictEqual(d.decode(new Uint8Array(0), { stream: true }), '0!!');
        strictEqual(d.decode(), '');
      }
    }
  },
};

// Per WHATWG Big5 decoder step 1, when end-of-queue is reached with a
// pending lead byte, the decoder must return error (U+FFFD in replacement
// mode, throw in fatal mode). This tests the streaming case where a lead
// byte is buffered in one call and then flushed without a trail byte.
export const big5OrphanedLeadOnFlush = {
  test() {
    // 0xA4 is a valid Big5 lead byte (e.g., first byte of 中 = 0xA4 0xA4).
    // Streaming it alone, then flushing, must produce U+FFFD.
    {
      const dec = new TextDecoder('big5');
      strictEqual(dec.decode(Uint8Array.of(0xa4), { stream: true }), '');
      strictEqual(dec.decode(), '\uFFFD');
    }

    // Fatal mode must throw on the orphaned lead.
    {
      const dec = new TextDecoder('big5', { fatal: true });
      strictEqual(dec.decode(Uint8Array.of(0xa4), { stream: true }), '');
      throws(() => dec.decode());
    }

    // Orphaned lead followed by an invalid trail byte on flush: the lead
    // must produce U+FFFD. 0x20 (space) is not a valid Big5 trail byte
    // (valid trails are 0x40-0x7E and 0xA1-0xFE).
    {
      const dec = new TextDecoder('big5');
      strictEqual(dec.decode(Uint8Array.of(0xa4), { stream: true }), '');
      const result = dec.decode(Uint8Array.of(0x20));
      // The orphaned lead must produce at least one U+FFFD.
      ok(
        result.includes('\uFFFD'),
        `expected U+FFFD in output, got: ${JSON.stringify(result)}`
      );
      // The space byte must not be swallowed.
      ok(
        result.includes(' '),
        `expected space in output, got: ${JSON.stringify(result)}`
      );
    }

    // Streaming a complete pair across two calls must still work.
    {
      const dec = new TextDecoder('big5');
      strictEqual(dec.decode(Uint8Array.of(0xa4), { stream: true }), '');
      strictEqual(dec.decode(Uint8Array.of(0xa4)), '中');
    }
  },
};

// Test x-user-defined encoding per WHATWG spec
// https://encoding.spec.whatwg.org/#x-user-defined-decoder
export const xUserDefinedDecode = {
  test() {
    const decoder = new TextDecoder('x-user-defined');
    strictEqual(decoder.encoding, 'x-user-defined');
    strictEqual(decoder.fatal, false);
    strictEqual(decoder.ignoreBOM, false);

    // Test ASCII bytes (0x00-0x7F) - identity mapping
    strictEqual(decoder.decode(Uint8Array.of(0x41)), 'A');
    strictEqual(decoder.decode(Uint8Array.of(0x00)), '\u0000');
    strictEqual(decoder.decode(Uint8Array.of(0x7f)), '\u007F');

    // Test high bytes (0x80-0xFF) - map to Private Use Area U+F780-U+F7FF
    strictEqual(decoder.decode(Uint8Array.of(0x80)), '\uF780');
    strictEqual(decoder.decode(Uint8Array.of(0x81)), '\uF781');
    strictEqual(decoder.decode(Uint8Array.of(0xff)), '\uF7FF');

    // Test mixed sequence
    const mixed = new Uint8Array([0x00, 0x7f, 0x80, 0x81, 0xff]);
    strictEqual(decoder.decode(mixed), '\u0000\u007F\uF780\uF781\uF7FF');

    // Test empty input
    strictEqual(decoder.decode(new Uint8Array([])), '');
    strictEqual(decoder.decode(), '');

    // Test pure ASCII input (fast path)
    strictEqual(
      decoder.decode(new Uint8Array([0x48, 0x65, 0x6c, 0x6c, 0x6f])),
      'Hello'
    );

    // Test streaming (x-user-defined is single-byte, streaming is trivial)
    const streamDecoder = new TextDecoder('x-user-defined');
    let result = '';
    result += streamDecoder.decode(Uint8Array.of(0x41), { stream: true });
    result += streamDecoder.decode(Uint8Array.of(0x80), { stream: true });
    result += streamDecoder.decode(Uint8Array.of(0xff), { stream: true });
    result += streamDecoder.decode();
    strictEqual(result, 'A\uF780\uF7FF');
  },
};

// Test x-user-defined with fatal option (all 256 bytes are valid)
export const xUserDefinedFatal = {
  test() {
    const decoder = new TextDecoder('x-user-defined', { fatal: true });
    strictEqual(decoder.fatal, true);

    // All 256 byte values are valid, fatal mode should never throw
    for (let byte = 0; byte < 256; byte++) {
      const decoded = decoder.decode(Uint8Array.of(byte));
      if (byte < 0x80) {
        strictEqual(decoded.codePointAt(0), byte);
      } else {
        strictEqual(decoded.codePointAt(0), 0xf700 + byte);
      }
    }
  },
};

// Verify that streaming with zero-length input works for every legacy
// encoding handled by the Rust LegacyDecoder. An empty chunk in streaming
// mode must produce an empty string and leave the decoder in a valid state
// for subsequent calls.
export const legacyStreamEmptyInput = {
  test() {
    const encodings = [
      'big5',
      'euc-jp',
      'euc-kr',
      'gb18030',
      'gbk',
      'iso-2022-jp',
      'shift_jis',
      'windows-1252',
      'x-user-defined',
    ];

    const empty = new Uint8Array(0);

    for (const label of encodings) {
      for (const fatal of [false, true]) {
        const dec = new TextDecoder(label, { fatal });

        // Empty stream chunk must produce empty string.
        strictEqual(
          dec.decode(empty, { stream: true }),
          '',
          `${label} (fatal=${fatal}): empty stream chunk should be ''`
        );

        // A second empty stream chunk must also be fine.
        strictEqual(
          dec.decode(empty, { stream: true }),
          '',
          `${label} (fatal=${fatal}): second empty stream chunk should be ''`
        );

        // Final flush with no pending bytes must produce empty string.
        strictEqual(
          dec.decode(),
          '',
          `${label} (fatal=${fatal}): flush after empty chunks should be ''`
        );

        // Decoder must still work normally after the empty-stream sequence.
        // Feed a single ASCII byte to verify.
        strictEqual(
          dec.decode(Uint8Array.of(0x41)),
          'A',
          `${label} (fatal=${fatal}): decode 'A' after empty stream should work`
        );
      }
    }
  },
};

export const decodeBufferKinds = {
  test() {
    // Every kind of BufferSource decodes, legacy and ICU decoders alike.
    for (const label of ['utf-8', 'utf-16le', 'windows-1252']) {
      const dec = new TextDecoder(label);
      const bytes = label === 'utf-16le' ? [0x68, 0, 0x69, 0] : [0x68, 0x69];
      const sab = new SharedArrayBuffer(bytes.length);
      new Uint8Array(sab).set(bytes);
      strictEqual(dec.decode(sab), 'hi', `${label}: SharedArrayBuffer`);
      strictEqual(dec.decode(new Uint8Array(sab)), 'hi', `${label}: SAB view`);
      const u8 = Uint8Array.from(bytes);
      strictEqual(dec.decode(u8.buffer), 'hi', `${label}: ArrayBuffer`);
      strictEqual(
        dec.decode(new DataView(u8.buffer)),
        'hi',
        `${label}: DataView`
      );

      // A buffer detached before decode() reads as empty.
      u8.buffer.transfer();
      strictEqual(dec.decode(u8), '', `${label}: detached view`);
      strictEqual(dec.decode(u8.buffer), '', `${label}: detached buffer`);
    }
  },
};

export const utf8StreamBomAfterAscii = {
  test() {
    const bomB = new Uint8Array([0xef, 0xbb, 0xbf, 0x62]);
    for (const fatal of [false, true]) {
      const dec = new TextDecoder('utf-8', { fatal });

      // An initial pure-ASCII streaming chunk starts the stream, so a BOM
      // arriving in a later chunk must be preserved as U+FEFF.
      let out = dec.decode(Uint8Array.of(0x61), { stream: true });
      out += dec.decode(bomB);
      strictEqual(out, 'a\uFEFFb', `fatal=${fatal}: BOM after ASCII chunk`);

      // After flush, the next stream still strips a leading BOM.
      strictEqual(
        dec.decode(bomB),
        'b',
        `fatal=${fatal}: leading BOM stripped after flush`
      );

      // A split BOM arriving after an ASCII chunk must also be preserved.
      out = dec.decode(Uint8Array.of(0x61), { stream: true });
      out += dec.decode(new Uint8Array([0xef, 0xbb]), { stream: true });
      out += dec.decode(new Uint8Array([0xbf, 0x62]));
      strictEqual(out, 'a\uFEFFb', `fatal=${fatal}: split BOM after ASCII`);

      // Non-streaming ASCII decode resets the decoder, so a subsequent decode
      // strips its leading BOM.
      strictEqual(dec.decode(Uint8Array.of(0x61)), 'a');
      strictEqual(
        dec.decode(bomB),
        'b',
        `fatal=${fatal}: leading BOM stripped after non-streaming ASCII`
      );

      // An empty streaming chunk does not mark the stream as started.
      out = dec.decode(new Uint8Array(0), { stream: true });
      out += dec.decode(bomB);
      strictEqual(
        out,
        'b',
        `fatal=${fatal}: leading BOM stripped after empty stream chunk`
      );
    }

    // An initial fatal streaming error on the slow path leaves BOM detection
    // pending, while an error after a completed chunk (including BOM-only)
    // preserves a subsequent BOM.
    {
      const utf8 = new TextDecoder('utf-8', { fatal: true });
      throws(
        () => utf8.decode(new Uint8Array([0xff]), { stream: true }),
        TypeError
      );
      strictEqual(utf8.decode(new Uint8Array([0xef, 0xbb, 0xbf, 0x41])), 'A');

      strictEqual(
        utf8.decode(new Uint8Array([0xef, 0xbb, 0xbf]), { stream: true }),
        ''
      );
      throws(
        () => utf8.decode(new Uint8Array([0xff]), { stream: true }),
        TypeError
      );
      strictEqual(
        utf8.decode(new Uint8Array([0xef, 0xbb, 0xbf, 0x41])),
        '\uFEFFA'
      );

      const u16be = new TextDecoder('utf-16be', { fatal: true });
      throws(
        () => u16be.decode(new Uint8Array([0xdc, 0x00]), { stream: true }),
        TypeError
      );
      strictEqual(u16be.decode(new Uint8Array([0xfe, 0xff, 0x00, 0x41])), 'A');

      strictEqual(
        u16be.decode(new Uint8Array([0xfe, 0xff]), { stream: true }),
        ''
      );
      throws(
        () => u16be.decode(new Uint8Array([0xdc, 0x00]), { stream: true }),
        TypeError
      );
      strictEqual(
        u16be.decode(new Uint8Array([0xfe, 0xff, 0x00, 0x41])),
        '\uFEFFA'
      );

      // BOM followed by a partial character in the same successful chunk still
      // marks the BOM as consumed even if the next chunk fails fatally.
      strictEqual(
        utf8.decode(new Uint8Array([0xef, 0xbb, 0xbf, 0xc3]), { stream: true }),
        ''
      );
      throws(
        () => utf8.decode(new Uint8Array([0x41]), { stream: true }),
        TypeError
      );
      strictEqual(
        utf8.decode(new Uint8Array([0xef, 0xbb, 0xbf, 0x42])),
        '\uFEFFB'
      );

      strictEqual(
        u16be.decode(new Uint8Array([0xfe, 0xff, 0xdc]), { stream: true }),
        ''
      );
      throws(
        () => u16be.decode(new Uint8Array([0x00]), { stream: true }),
        TypeError
      );
      strictEqual(
        u16be.decode(new Uint8Array([0xfe, 0xff, 0x00, 0x42])),
        '\uFEFFB'
      );

      const u16le = new TextDecoder('utf-16le', { fatal: true });
      strictEqual(
        u16le.decode(new Uint8Array([0xff, 0xfe, 0x00]), { stream: true }),
        ''
      );
      throws(
        () => u16le.decode(new Uint8Array([0xdc]), { stream: true }),
        TypeError
      );
      strictEqual(
        u16le.decode(new Uint8Array([0xff, 0xfe, 0x42, 0x00])),
        '\uFEFFB'
      );
    }
  },
};

export const textDecoderInterfaceTest = {
  test() {
    const decoder = new TextDecoder();
    ok(decoder instanceof TextDecoder);

    for (const prop of ['encoding', 'fatal', 'ignoreBOM']) {
      strictEqual(
        Object.hasOwn(decoder, prop),
        !Object.hasOwn(TextDecoder.prototype, prop)
      );
    }

    throws(() => TextDecoder(), TypeError);
    throws(
      () => TextDecoder.prototype.decode.call({}, new Uint8Array(0)),
      TypeError
    );

    // Constructor argument conversion order: label ToString runs before options
    // check, and options conversion runs before label validation.
    let labelConverted = false;
    throws(
      () =>
        new TextDecoder(
          {
            toString() {
              labelConverted = true;
              return 'utf-8';
            },
          },
          123
        ),
      {
        name: 'TypeError',
        message:
          "Failed to construct 'TextDecoder': constructor parameter 2 is not of type 'ConstructorOptions'.",
      }
    );
    ok(labelConverted);

    let optionsRead = false;
    throws(
      () =>
        new TextDecoder('invalid-encoding', {
          get fatal() {
            optionsRead = true;
            return false;
          },
        }),
      {
        name: 'RangeError',
        message: '"invalid-encoding" is not a valid encoding.',
      }
    );
    ok(optionsRead);

    // Web IDL converts null options to an empty dictionary.
    const nullOpts = new TextDecoder('utf-8', null);
    strictEqual(nullOpts.encoding, 'utf-8');
    strictEqual(nullOpts.fatal, false);
    strictEqual(nullOpts.ignoreBOM, false);
    strictEqual(new TextDecoder(undefined, null).encoding, 'utf-8');
    strictEqual(new TextDecoder('utf-16le', null).encoding, 'utf-16le');
    strictEqual(
      new TextDecoder('windows-1252', null).decode(new Uint8Array([0x80])),
      '\u20ac'
    );
    const nullMembers = new TextDecoder('utf-8', {
      fatal: null,
      ignoreBOM: null,
    });
    strictEqual(nullMembers.fatal, false);
    strictEqual(nullMembers.ignoreBOM, false);
    for (const bad of ['bad', 42]) {
      throws(() => new TextDecoder('utf-8', bad), {
        name: 'TypeError',
        message:
          "Failed to construct 'TextDecoder': constructor parameter 2 is not of type 'ConstructorOptions'.",
      });
    }
    throws(() => new TextDecoder(Symbol()), TypeError);

    // ASCII label stored in a two-byte V8 string (slice >= 13 chars from a
    // non-Latin-1 parent) must still resolve.
    strictEqual(
      new TextDecoder('あx-user-defined'.slice(1)).encoding,
      'x-user-defined'
    );

    // decode() argument order: parameter 1 type is checked before options are
    // read, while parameter 1 bytes are read after options are converted.
    let decodeOptsRead = false;
    throws(
      () =>
        decoder.decode(123, {
          get stream() {
            decodeOptsRead = true;
            return false;
          },
        }),
      {
        name: 'TypeError',
        message:
          "Failed to execute 'decode' on 'TextDecoder': parameter 1 is not of type 'BufferSource or ArrayBuffer or ArrayBufferView'.",
      }
    );
    strictEqual(decodeOptsRead, false);

    const detachedDuringOpts = new Uint8Array([0x68, 0x69]);
    strictEqual(
      decoder.decode(detachedDuringOpts, {
        get stream() {
          detachedDuringOpts.buffer.transfer();
          return false;
        },
      }),
      ''
    );

    strictEqual(decoder.decode(new Uint8Array([0x61]), null), 'a');
    strictEqual(decoder.decode(undefined, null), '');
    // null options end a stream like undefined does: the pending lead byte is flushed.
    const nullStream = new TextDecoder();
    strictEqual(
      nullStream.decode(new Uint8Array([0xc3]), { stream: true }),
      ''
    );
    strictEqual(nullStream.decode(new Uint8Array([0xa9]), null), '\u00e9');
    strictEqual(
      nullStream.decode(new Uint8Array([0xc3]), { stream: true }),
      ''
    );
    strictEqual(nullStream.decode(undefined, null), '\ufffd');
    strictEqual(decoder.decode(new Uint8Array([0x62]), { stream: null }), 'b');
    const nullSab = new SharedArrayBuffer(1);
    new Uint8Array(nullSab)[0] = 0x63;
    strictEqual(decoder.decode(nullSab, null), 'c');
    for (const bad of ['bad', 42]) {
      throws(() => decoder.decode(new Uint8Array([0x61]), bad), {
        name: 'TypeError',
        message:
          "Failed to execute 'decode' on 'TextDecoder': parameter 2 is not of type 'DecodeOptions'.",
      });
    }

    throws(() => structuredClone(decoder), { name: 'DataCloneError' });
    const inspected = inspect(decoder);
    ok(inspected.startsWith('TextDecoder {'));
    ok(inspected.includes("encoding: 'utf-8'"));
    ok(inspected.includes('fatal: false'));
    ok(inspected.includes('ignoreBOM: false'));
  },
};
