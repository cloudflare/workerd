// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Streaming UTF-16LE lone surrogates without text_decoder_replace_surrogates:
// the C++ and TypeScript TextDecoders must agree. See icu_is_surrogate_lead()
// in src/rust/encoding/text_decoder.rs.
import { strictEqual, throws } from 'node:assert';

const replaceSurrogates =
  Cloudflare.compatibilityFlags.text_decoder_replace_surrogates === true;

function decodeStream(bytes, options) {
  return new TextDecoder('utf-16le', options).decode(Uint8Array.from(bytes), {
    stream: true,
  });
}

async function decodeWithStream(chunks) {
  // A writer, not ReadableStream.from(), which needs streams_enable_constructors
  // at this compatibility date.
  const { readable, writable } = new TextDecoderStream('utf-16le');
  const writer = writable.getWriter();
  const writing = (async () => {
    for (const chunk of chunks) await writer.write(Uint8Array.from(chunk));
    await writer.close();
  })();
  let out = '';
  for await (const s of readable) out += s;
  await writing;
  return out;
}

export const streamedLoneSurrogateReplaced = {
  test() {
    // Last code unit 0x28cd or 0x0061: C++ uses ICU, which replaces.
    strictEqual(decodeStream([0x24, 0xd8, 0xcd, 0x28]), '�⣍');
    strictEqual(decodeStream([0x00, 0xdc, 0x61, 0x00]), '�a');
    strictEqual(decodeStream([0x00, 0xd8, 0x61, 0x00]), '�a');

    const d = new TextDecoder('utf-16le');
    strictEqual(d.decode(Uint8Array.of(0x61, 0x00), { stream: true }), 'a');
    strictEqual(
      d.decode(Uint8Array.of(0x00, 0xdc, 0x62, 0x00), { stream: true }),
      '�b'
    );
    strictEqual(d.decode(), '');
  },
};

export const streamedLoneSurrogateFatal = {
  test() {
    for (const bytes of [
      [0x24, 0xd8, 0xcd, 0x28],
      [0x00, 0xdc, 0x61, 0x00],
    ]) {
      throws(() => decodeStream(bytes, { fatal: true }), {
        name: 'TypeError',
        message: 'Failed to decode input.',
      });
    }
  },
};

export const streamedLoneSurrogatePassedThrough = {
  test() {
    // A last code unit with bit 0x400 set (here a lone trail surrogate) keeps
    // C++ on its fast path, which only replaces under the flag.
    const trail = replaceSurrogates ? '�' : '\udc00';
    strictEqual(decodeStream([0x61, 0x00, 0x00, 0xdc]), 'a' + trail);
    strictEqual(decodeStream([0x00, 0xdc]), trail);
    const fatal = () => decodeStream([0x61, 0x00, 0x00, 0xdc], { fatal: true });
    if (replaceSurrogates) {
      throws(fatal, { name: 'TypeError', message: 'Failed to decode input.' });
    } else {
      strictEqual(fatal(), 'a\udc00');
    }
  },
};

export const flushedLoneSurrogate = {
  test() {
    // A flushing decode always takes the C++ fast path.
    const lead = replaceSurrogates ? '�' : '\ud824';
    strictEqual(
      new TextDecoder('utf-16le').decode(Uint8Array.of(0x24, 0xd8, 0xcd, 0x28)),
      lead + '⣍'
    );
  },
};

export const textDecoderStream = {
  async test() {
    strictEqual(await decodeWithStream([[0x24, 0xd8, 0xcd, 0x28]]), '�⣍');
    strictEqual(
      await decodeWithStream([
        [0x61, 0x00],
        [0x00, 0xdc, 0x61, 0x00],
      ]),
      'a�a'
    );
  },
};
