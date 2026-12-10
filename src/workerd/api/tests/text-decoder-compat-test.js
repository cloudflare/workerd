// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0
import { deepStrictEqual, strictEqual, throws, ok } from 'node:assert';
import { inspect } from 'node:util';

export const compatSurfaceAndBehavior = {
  test() {
    const flags = Cloudflare.compatibilityFlags;
    const protoProps = flags.workers_api_getters_setters_on_prototype === true;
    const specAttrs = flags.spec_compliant_property_attributes === true;
    const replaceSurrogates = flags.text_decoder_replace_surrogates === true;
    const setToStringTag = flags.set_tostring_tag === true;

    const dec = new TextDecoder('utf-8', { fatal: true, ignoreBOM: true });
    strictEqual(dec.encoding, 'utf-8');
    strictEqual(dec.fatal, true);
    strictEqual(dec.ignoreBOM, true);

    for (const prop of ['encoding', 'fatal', 'ignoreBOM']) {
      strictEqual(Object.hasOwn(dec, prop), !protoProps, prop);
      strictEqual(Object.hasOwn(TextDecoder.prototype, prop), protoProps, prop);
      if (protoProps) {
        const desc = Object.getOwnPropertyDescriptor(
          TextDecoder.prototype,
          prop
        );
        ok(desc && typeof desc.get === 'function');
        strictEqual(desc.enumerable, true);
        strictEqual(desc.configurable, true);
        strictEqual(desc.get.name, specAttrs ? `get ${prop}` : '');
        strictEqual(desc.get.length, 0);
        throws(() => desc.get.call({}), TypeError);
      } else {
        const desc = Object.getOwnPropertyDescriptor(dec, prop);
        ok(desc);
        strictEqual(desc.writable, false);
        strictEqual(desc.enumerable, true);
        strictEqual(desc.configurable, true);
      }
    }

    strictEqual(TextDecoder.prototype.decode.name, 'decode');
    strictEqual(TextDecoder.prototype.decode.length, 0);

    // Global placement under spec_compliant_property_attributes.
    strictEqual(Object.hasOwn(globalThis, 'TextDecoder'), specAttrs);
    ok(Object.hasOwn(Object.getPrototypeOf(globalThis), 'TextDecoder'));

    // Symbol.toStringTag follows set_tostring_tag / do_not_set_tostring_tag.
    strictEqual(
      TextDecoder.prototype[Symbol.toStringTag],
      setToStringTag ? 'TextDecoder' : undefined
    );
    strictEqual(
      Object.hasOwn(TextDecoder.prototype, Symbol.toStringTag),
      setToStringTag
    );

    // UTF-16LE lone surrogate flag behavior (both one-shot and after a split
    // surrogate pair resumes the UTF-16LE fast path).
    const u16 = new TextDecoder('utf-16le');
    const decodedSurrogate = u16.decode(new Uint8Array([0x00, 0xd8]));
    strictEqual(
      decodedSurrogate.charCodeAt(0),
      replaceSurrogates ? 0xfffd : 0xd800
    );
    strictEqual(u16.decode(new Uint8Array([0x3d, 0xd8]), { stream: true }), '');
    strictEqual(
      u16.decode(new Uint8Array([0x00, 0xde]), { stream: true }),
      '😀'
    );
    strictEqual(
      u16.decode(new Uint8Array([0x00, 0xd8])).charCodeAt(0),
      replaceSurrogates ? 0xfffd : 0xd800
    );

    // CJK decoding under text_decoder_cjk_decoder off (ICU) vs on
    // (encoding_rs). GB18030 [0x80] diverges between legacy ICU (U+FFFD) and
    // WHATWG/encoding_rs (U+20AC Euro sign), verifying the flag switches
    // between the legacy ICU path and encoding_rs.
    const cjkDecoder = flags.text_decoder_cjk_decoder === true;
    const gb18030 = new TextDecoder('gb18030');
    strictEqual(gb18030.encoding, 'gb18030');
    strictEqual(gb18030.decode(new Uint8Array([0x80])), cjkDecoder ? '€' : '�');
    const sjis = new TextDecoder('shift_jis');
    strictEqual(sjis.encoding, 'shift_jis');
    strictEqual(sjis.decode(new Uint8Array([0x82, 0xa0])), 'あ');
    // All 6 CJK encodings work under both legacy ICU and encoding_rs.
    strictEqual(
      new TextDecoder('big5').decode(new Uint8Array([0xa4, 0x40])),
      '一'
    );
    strictEqual(
      new TextDecoder('euc-jp').decode(new Uint8Array([0xa4, 0xa2])),
      'あ'
    );
    strictEqual(
      new TextDecoder('euc-kr').decode(new Uint8Array([0xb0, 0xa1])),
      '가'
    );
    strictEqual(
      new TextDecoder('gbk').decode(new Uint8Array([0x80])),
      cjkDecoder ? '€' : '\uFFFD'
    );
    strictEqual(
      new TextDecoder('iso-2022-jp').decode(
        new Uint8Array([0x1b, 0x24, 0x42, 0x24, 0x22, 0x1b, 0x28, 0x42])
      ),
      'あ'
    );
    // Streaming across chunks for CJK, and post-fatal one-shot reuse.
    strictEqual(sjis.decode(new Uint8Array([0x82]), { stream: true }), '');
    strictEqual(sjis.decode(new Uint8Array([0xa0])), 'あ');
    const sjisFatal = new TextDecoder('shift_jis', { fatal: true });
    throws(() => sjisFatal.decode(new Uint8Array([0x82])), TypeError);
    strictEqual(sjisFatal.decode(new Uint8Array([0x82, 0xa0])), 'あ');

    // An initial pure-ASCII streaming chunk starts the stream, so a BOM
    // arriving in a later chunk is preserved as U+FEFF (matching non-ASCII).
    const utf8 = new TextDecoder('utf-8');
    let out = utf8.decode(Uint8Array.of(0x61), { stream: true });
    out += utf8.decode(new Uint8Array([0xef, 0xbb, 0xbf, 0x62]));
    strictEqual(out, 'a\uFEFFb');
    let outNonAscii = utf8.decode(Uint8Array.of(0xc3, 0xa9), { stream: true });
    outNonAscii += utf8.decode(new Uint8Array([0xef, 0xbb, 0xbf, 0x62]));
    strictEqual(outNonAscii, 'é\uFEFFb');

    // Bare SharedArrayBuffer length is captured before options.stream runs,
    // matching C++ JSG's kj::Array<kj::byte> unwrap (for both UTF-8 and CJK).
    for (const label of ['utf-8', 'shift_jis']) {
      const growable = new SharedArrayBuffer(1, { maxByteLength: 4 });
      new Uint8Array(growable)[0] = 0x41;
      const d = new TextDecoder(label);
      strictEqual(
        d.decode(growable, {
          get stream() {
            growable.grow(2);
            new Uint8Array(growable)[1] = 0x42;
            return false;
          },
        }),
        'A',
        `${label}: bare SharedArrayBuffer grown in options.stream`
      );
    }

    // A fixed-length SharedArrayBuffer retained across WebAssembly.Memory.grow()
    // decodes the same extent with omitted and empty options.
    for (const label of ['utf-8', 'shift_jis']) {
      const mem = new WebAssembly.Memory({
        initial: 1,
        maximum: 2,
        shared: true,
      });
      const oldBuf = mem.buffer;
      mem.grow(1);
      const d = new TextDecoder(label);
      strictEqual(
        d.decode(oldBuf),
        d.decode(oldBuf, {}),
        `${label}: stale WebAssembly.Memory SharedArrayBuffer`
      );
    }

    // Structured clone rejects TextDecoder with DataCloneError.
    throws(() => structuredClone(dec), { name: 'DataCloneError' });

    // util.inspect and Object.keys match JSG's property order.
    strictEqual(
      inspect(dec),
      protoProps
        ? "TextDecoder { encoding: 'utf-8', fatal: true, ignoreBOM: true }"
        : "TextDecoder { ignoreBOM: true, fatal: true, encoding: 'utf-8' }"
    );
    deepStrictEqual(
      Object.keys(new TextDecoder()),
      protoProps ? [] : ['ignoreBOM', 'fatal', 'encoding']
    );

    // Bare ArrayBuffer detached or resized inside options.stream.
    const bareDetached = new Uint8Array([0x68, 0x69]).buffer;
    strictEqual(
      new TextDecoder().decode(bareDetached, {
        get stream() {
          bareDetached.transfer();
          return false;
        },
      }),
      ''
    );
    const bareResizable = new ArrayBuffer(4, { maxByteLength: 8 });
    new Uint8Array(bareResizable).set([0x61, 0x62, 0x63, 0x64]);
    strictEqual(
      new TextDecoder().decode(bareResizable, {
        get stream() {
          bareResizable.resize(2);
          return false;
        },
      }),
      'ab'
    );

    // Subclassing TextDecoder preserves getters, decode(), and streaming state.
    class SubDecoder extends TextDecoder {}
    const sub = new SubDecoder('utf-8', { fatal: true, ignoreBOM: true });
    ok(sub instanceof SubDecoder);
    ok(sub instanceof TextDecoder);
    strictEqual(sub.encoding, 'utf-8');
    strictEqual(sub.fatal, true);
    strictEqual(sub.ignoreBOM, true);
    strictEqual(Object.hasOwn(sub, 'encoding'), !protoProps);
    strictEqual(sub.decode(new Uint8Array([0xc3]), { stream: true }), '');
    strictEqual(sub.decode(new Uint8Array([0xa9])), 'é');
  },
};

export const primordialIsolation = {
  test() {
    const origTrim = String.prototype.trim;
    const origSubarray = Uint8Array.prototype.subarray;
    const origAbByteLen = Object.getOwnPropertyDescriptor(
      ArrayBuffer.prototype,
      'byteLength'
    );
    const origSabByteLen = Object.getOwnPropertyDescriptor(
      SharedArrayBuffer.prototype,
      'byteLength'
    );
    try {
      String.prototype.trim = () => {
        throw new Error('tampered String.prototype.trim');
      };
      Uint8Array.prototype.subarray = () => {
        throw new Error('tampered Uint8Array.prototype.subarray');
      };
      Object.defineProperty(ArrayBuffer.prototype, 'byteLength', {
        get() {
          throw new Error('tampered ArrayBuffer.prototype.byteLength');
        },
        configurable: true,
      });
      Object.defineProperty(SharedArrayBuffer.prototype, 'byteLength', {
        get() {
          throw new Error('tampered SharedArrayBuffer.prototype.byteLength');
        },
        configurable: true,
      });

      const d = new TextDecoder('  UTF-8  ');
      strictEqual(d.encoding, 'utf-8');
      strictEqual(d.decode(new Uint8Array([0x68, 0x69])), 'hi');
      strictEqual(d.decode(new Uint8Array([0x68, 0x69]).buffer), 'hi');
      const sab = new SharedArrayBuffer(2);
      new Uint8Array(sab).set([0x6f, 0x6b]);
      strictEqual(d.decode(sab), 'ok');
      strictEqual(d.decode(sab, {}), 'ok');
    } finally {
      String.prototype.trim = origTrim;
      Uint8Array.prototype.subarray = origSubarray;
      if (origAbByteLen) {
        Object.defineProperty(
          ArrayBuffer.prototype,
          'byteLength',
          origAbByteLen
        );
      }
      if (origSabByteLen) {
        Object.defineProperty(
          SharedArrayBuffer.prototype,
          'byteLength',
          origSabByteLen
        );
      }
    }
  },
};
