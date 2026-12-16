// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

use jsg_test::EvalContext;
use jsg_test::Harness;

use super::*;

fn id_of(enc: &'static encoding_rs::Encoding) -> u32 {
    encoding_index(enc).unwrap() as u32
}

fn with_text_decoder(test: impl FnOnce(&mut jsg::Lock, &mut EvalContext)) {
    let harness = Harness::new();
    harness.run_in_context(|lock, ctx| {
        let constructor = jsg::resource::function_template_of::<TextDecoderUtil>(lock)?;
        ctx.set_global(lock, "TextDecoderUtil", constructor);
        test(lock, ctx);
        Ok(())
    });
}

#[test]
fn resolve_label_handles_valid_whitespace_and_invalid_labels() {
    with_text_decoder(|lock, ctx| {
        for (idx, &enc) in ENCODINGS.iter().enumerate() {
            let name = enc.name().to_ascii_lowercase();
            let expected = format!("{name}:{idx}");

            let got: String = ctx
                .eval(
                    lock,
                    &format!(
                        "(() => {{
                            const id = TextDecoderUtil.resolveLabel('{name}');
                            if (id === undefined) return 'undefined';
                            return TextDecoderUtil.encodingName(id) + ':' + id;
                        }})()"
                    ),
                )
                .unwrap();
            assert_eq!(got, expected, "label {name}");

            let padded: String = ctx
                .eval(
                    lock,
                    &format!(
                        r"(() => {{
                            const id = TextDecoderUtil.resolveLabel('\t\n\f\r {name} \r\f\n\t');
                            if (id === undefined) return 'undefined';
                            return TextDecoderUtil.encodingName(id) + ':' + id;
                        }})()"
                    ),
                )
                .unwrap();
            assert_eq!(padded, expected, "padded label {name}");
        }

        // V8 keeps slices of length >= 13 from a two-byte string in two-byte representation.
        // resolveLabel must decide on content, not internal representation.
        let x_user_defined_id = id_of(encoding_rs::X_USER_DEFINED);
        assert_eq!(
            ctx.eval::<String>(
                lock,
                r"(() => {
                    const id = TextDecoderUtil.resolveLabel('あx-user-defined'.slice(1));
                    if (id === undefined) return 'undefined';
                    return TextDecoderUtil.encodingName(id) + ':' + id;
                })()",
            )
            .unwrap(),
            format!("x-user-defined:{x_user_defined_id}")
        );
        let utf8_id = id_of(encoding_rs::UTF_8);
        assert_eq!(
            ctx.eval::<String>(
                lock,
                r"(() => {
                    const id = TextDecoderUtil.resolveLabel('\u3042  \t unicode-1-1-utf-8 \r\n'.slice(1));
                    if (id === undefined) return 'undefined';
                    return TextDecoderUtil.encodingName(id) + ':' + id;
                })()",
            )
            .unwrap(),
            format!("utf-8:{utf8_id}")
        );

        for invalid in [
            "'replacement'",
            "'hz-gb-2312'",
            "'iso-2022-cn'",
            "'iso-2022-kr'",
            "'not-an-encoding'",
            r"'\u000butf-8'",
            r"'\u00a0utf-8'",
            r"'utf-8\u2028'",
            r"'\u212a'",
        ] {
            let is_undefined: bool = ctx
                .eval(
                    lock,
                    &format!("TextDecoderUtil.resolveLabel({invalid}) === undefined"),
                )
                .unwrap();
            assert!(is_undefined, "expected invalid for {invalid}");
        }
    });
}

#[test]
fn legacy_cjk_uses_icu() {
    with_text_decoder(|lock, ctx| {
        let gb18030 = id_of(encoding_rs::GB18030);
        let gbk = id_of(encoding_rs::GBK);
        let sjis = id_of(encoding_rs::SHIFT_JIS);

        // GB18030 / GBK [0x80] decodes to U+FFFD under ICU vs Euro sign under encoding_rs.
        for enc_id in [gb18030, gbk] {
            assert_eq!(
                ctx.eval::<String>(
                    lock,
                    &format!(
                        "TextDecoderUtil.decode({enc_id}, {FLAG_LEGACY_CJK}, new Uint8Array([0x80]))"
                    ),
                )
                .unwrap(),
                "�"
            );
            assert_eq!(
                ctx.eval::<String>(
                    lock,
                    &format!("TextDecoderUtil.decode({enc_id}, 0, new Uint8Array([0x80]))"),
                )
                .unwrap(),
                "€"
            );
        }

        // Streaming across chunks + empty flush + fatal error under ICU.
        assert_eq!(
            ctx.eval::<String>(
                lock,
                &format!(
                    "(() => {{
                        const s = TextDecoderUtil.createState({sjis}, {FLAG_LEGACY_CJK});
                        const a = s.decode(new Uint8Array([0x82]), false);
                        const b = s.decode(new Uint8Array([0xa0]), true);
                        const c = s.decode(new Uint8Array([0x82]), false);
                        const d = s.decode(new Uint8Array(0), true);
                        return a + '|' + b + '|' + c + '|' + d;
                    }})()"
                ),
            )
            .unwrap(),
            "|あ||�"
        );

        // Exercise all 6 legacy ICU CJK converters (one-shot + streaming across boundaries).
        let big5 = id_of(encoding_rs::BIG5);
        let euc_jp = id_of(encoding_rs::EUC_JP);
        let euc_kr = id_of(encoding_rs::EUC_KR);
        let iso_2022_jp = id_of(encoding_rs::ISO_2022_JP);
        assert_eq!(
            ctx.eval::<String>(
                lock,
                &format!(
                    "(() => {{
                        const oneShot = [
                            TextDecoderUtil.decode({big5}, {FLAG_LEGACY_CJK}, new Uint8Array([0xa4, 0x40])),
                            TextDecoderUtil.decode({euc_jp}, {FLAG_LEGACY_CJK}, new Uint8Array([0xa4, 0xa2])),
                            TextDecoderUtil.decode({euc_kr}, {FLAG_LEGACY_CJK}, new Uint8Array([0xb0, 0xa1])),
                            TextDecoderUtil.decode({iso_2022_jp}, {FLAG_LEGACY_CJK}, new Uint8Array([0x1b, 0x24, 0x42, 0x24, 0x22, 0x1b, 0x28, 0x42])),
                        ];
                        // Stream an iso-2022-jp escape sequence split across chunks.
                        const s = TextDecoderUtil.createState({iso_2022_jp}, {FLAG_LEGACY_CJK});
                        const p1 = s.decode(new Uint8Array([0x1b, 0x24]), false);
                        const p2 = s.decode(new Uint8Array([0x42, 0x24]), false);
                        const p3 = s.decode(new Uint8Array([0x22, 0x1b, 0x28, 0x42]), true);
                        return oneShot.join('|') + '|' + p1 + p2 + p3;
                    }})()"
                ),
            )
            .unwrap(),
            "一|あ|가|あ|あ"
        );
    });
}

#[test]
fn legacy_cjk_icu_cache_fatal_recovery() {
    with_text_decoder(|lock, ctx| {
        let gb18030 = id_of(encoding_rs::GB18030);
        let sjis = id_of(encoding_rs::SHIFT_JIS);
        let iso_2022_jp = id_of(encoding_rs::ISO_2022_JP);
        // ONE_SHOT_ICU_CACHE reuse after fatal errors: converter must be reset cleanly even when
        // an error occurs with pending state (orphaned lead byte / incomplete escape sequence).
        let fatal_legacy = FLAG_FATAL | FLAG_LEGACY_CJK;
        assert_eq!(
            ctx.eval::<String>(
                lock,
                &format!(
                    "(() => {{
                        const expectFatal = (encId, badBytes) => {{
                            try {{
                                TextDecoderUtil.decode(encId, {fatal_legacy}, new Uint8Array(badBytes));
                                throw new Error('expected TypeError');
                            }} catch (e) {{
                                if (!(e instanceof TypeError)) throw e;
                            }}
                        }};
                        expectFatal({gb18030}, [0x80]);
                        const okGb = TextDecoderUtil.decode({gb18030}, {fatal_legacy}, new Uint8Array([0x41]));
                        expectFatal({sjis}, [0x82]);
                        const okSjis = TextDecoderUtil.decode({sjis}, {fatal_legacy}, new Uint8Array([0x82, 0xa0]));
                        expectFatal({iso_2022_jp}, [0x1b, 0x24]);
                        const okIso = TextDecoderUtil.decode({iso_2022_jp}, {fatal_legacy}, new Uint8Array([0x41]));

                        // Streaming ICU fatal error followed by flush reset.
                        const s = TextDecoderUtil.createState({sjis}, {fatal_legacy});
                        let threw = false;
                        try {{
                            s.decode(new Uint8Array([0x82, 0x00]), false);
                        }} catch (e) {{
                            threw = e instanceof TypeError;
                        }}
                        const afterReset = s.decode(new Uint8Array([0x82, 0xa0]), true);
                        return [okGb, okSjis, okIso, threw, afterReset].join('|');
                    }})()"
                ),
            )
            .unwrap(),
            "A|あ|A|true|あ"
        );
    });
}

#[test]
fn one_shot_utf8_and_bom_handling() {
    with_text_decoder(|lock, ctx| {
        let utf8 = id_of(encoding_rs::UTF_8);
        let flags_default = FLAG_REPLACE_SURROGATES;
        let flags_fatal = FLAG_FATAL | FLAG_REPLACE_SURROGATES;
        let flags_ignore_bom = FLAG_IGNORE_BOM | FLAG_REPLACE_SURROGATES;

        assert_eq!(
            ctx.eval::<String>(
                lock,
                &format!(
                    "TextDecoderUtil.decode({utf8}, {flags_default}, new Uint8Array([97, 98, 99]))"
                ),
            )
            .unwrap(),
            "abc"
        );
        // UTF-8 BOM stripped by default, preserved with ignoreBOM.
        assert_eq!(
            ctx.eval::<String>(
                lock,
                &format!(
                    "TextDecoderUtil.decode({utf8}, {flags_default}, new Uint8Array([0xef, 0xbb, 0xbf, 97]))"
                ),
            )
            .unwrap(),
            "a"
        );
        assert_eq!(
            ctx.eval::<String>(
                lock,
                &format!(
                    "TextDecoderUtil.decode({utf8}, {flags_ignore_bom}, new Uint8Array([0xef, 0xbb, 0xbf, 97]))"
                ),
            )
            .unwrap(),
            "﻿a"
        );
        // Malformed UTF-8: replacement vs fatal.
        assert_eq!(
            ctx.eval::<String>(
                lock,
                &format!("TextDecoderUtil.decode({utf8}, {flags_default}, new Uint8Array([0xff]))"),
            )
            .unwrap(),
            "�"
        );
        assert!(
            ctx.eval::<bool>(
                lock,
                &format!(
                    "(() => {{ try {{ TextDecoderUtil.decode({utf8}, {flags_fatal}, new Uint8Array([0xff])); return false; }} catch (e) {{ return e instanceof TypeError && e.message === 'Failed to decode input.'; }} }})()"
                ),
            )
            .unwrap()
        );
        // Longer than MAX_STACK_UNITS (4096) for both ASCII and multi-byte UTF-8.
        assert_eq!(
            ctx.eval::<i32>(
                lock,
                &format!(
                    "TextDecoderUtil.decode({utf8}, {flags_default}, new Uint8Array(5000).fill(97)).length"
                ),
            )
            .unwrap(),
            5000
        );
        assert_eq!(
            ctx.eval::<i32>(
                lock,
                &format!(
                    "(() => {{ const b = new Uint8Array(10000); for (let i = 0; i < 10000; i += 2) {{ b[i] = 0xc3; b[i + 1] = 0xa9; }} return TextDecoderUtil.decode({utf8}, {flags_default}, b).length; }})()"
                ),
            )
            .unwrap(),
            5000
        );
    });
}

#[test]
fn one_shot_utf16le_odd_offset_and_surrogate_flag() {
    with_text_decoder(|lock, ctx| {
        let utf16le = id_of(encoding_rs::UTF_16LE);
        let flags_replace = FLAG_REPLACE_SURROGATES;
        let flags_fatal = FLAG_FATAL | FLAG_REPLACE_SURROGATES;
        let flags_legacy = 0u32;

        // Odd byte offset into an ArrayBuffer.
        assert_eq!(
            ctx.eval::<String>(
                lock,
                &format!(
                    "(() => {{
                        const buf = new ArrayBuffer(32);
                        const view = new Uint8Array(buf, 3, 6);
                        view.set([0x61, 0x00, 0x62, 0x00, 0x63, 0x00]);
                        return TextDecoderUtil.decode({utf16le}, {flags_replace}, view);
                    }})()"
                ),
            )
            .unwrap(),
            "abc"
        );

        // Lone lead surrogate: replaced when flag is on, passed through when off.
        assert_eq!(
            ctx.eval::<i32>(
                lock,
                &format!(
                    "TextDecoderUtil.decode({utf16le}, {flags_replace}, new Uint8Array([0x00, 0xd8])).charCodeAt(0)"
                ),
            )
            .unwrap(),
            0xfffd
        );
        assert_eq!(
            ctx.eval::<i32>(
                lock,
                &format!(
                    "TextDecoderUtil.decode({utf16le}, {flags_legacy}, new Uint8Array([0x00, 0xd8])).charCodeAt(0)"
                ),
            )
            .unwrap(),
            0xd800
        );
        assert!(
            ctx.eval::<bool>(
                lock,
                &format!(
                    "(() => {{ try {{ TextDecoderUtil.decode({utf16le}, {flags_fatal}, new Uint8Array([0x00, 0xd8])); return false; }} catch (e) {{ return e instanceof TypeError; }} }})()"
                ),
            )
            .unwrap()
        );
    });
}

#[test]
fn streaming_bom_after_ascii() {
    with_text_decoder(|lock, ctx| {
        let utf8 = id_of(encoding_rs::UTF_8);
        let flags_default = FLAG_REPLACE_SURROGATES;

        // An initial pure-ASCII streaming chunk starts the stream, so a BOM arriving in a
        // later chunk (whole or split) is preserved as U+FEFF.
        assert_eq!(
            ctx.eval::<String>(
                lock,
                &format!(
                    "(() => {{
                        const s = TextDecoderUtil.createState({utf8}, {flags_default});
                        let out = s.decode(new Uint8Array([0x61]), false);
                        out += s.decode(new Uint8Array([0xef, 0xbb, 0xbf, 0x62]), true);
                        return out;
                    }})()"
                ),
            )
            .unwrap(),
            "a\u{feff}b"
        );
        assert_eq!(
            ctx.eval::<String>(
                lock,
                &format!(
                    "(() => {{
                        const s = TextDecoderUtil.createState({utf8}, {flags_default});
                        let out = s.decode(new Uint8Array([0x61]), false);
                        out += s.decode(new Uint8Array([0xef, 0xbb]), false);
                        out += s.decode(new Uint8Array([0xbf, 0x62]), true);
                        return out;
                    }})()"
                ),
            )
            .unwrap(),
            "a\u{feff}b"
        );
        // Partial leading BOM byte followed by ASCII must not bypass pending BOM state.
        assert_eq!(
            ctx.eval::<String>(
                lock,
                &format!(
                    "(() => {{
                        const s = TextDecoderUtil.createState({utf8}, {flags_default});
                        let out = s.decode(new Uint8Array([0xef]), false);
                        out += s.decode(new Uint8Array([0x61]), true);
                        return out;
                    }})()"
                ),
            )
            .unwrap(),
            "\u{fffd}a"
        );
        assert_eq!(
            ctx.eval::<String>(
                lock,
                &format!(
                    "(() => {{
                        const s = TextDecoderUtil.createState({utf8}, {flags_default});
                        let out = s.decode(new Uint8Array([0xc3, 0xa9]), false);
                        out += s.decode(new Uint8Array([0xef, 0xbb, 0xbf, 0x62]), true);
                        return out;
                    }})()"
                ),
            )
            .unwrap(),
            "é﻿b"
        );

        // Empty leading streaming chunk does not mark BOM seen.
        assert_eq!(
            ctx.eval::<String>(
                lock,
                &format!(
                    "(() => {{
                        const s = TextDecoderUtil.createState({utf8}, {flags_default});
                        let out = s.decode(new Uint8Array(0), false);
                        out += s.decode(new Uint8Array([0xef, 0xbb, 0xbf, 0x62]), true);
                        return out;
                    }})()"
                ),
            )
            .unwrap(),
            "b"
        );

        // ASCII chunk after an incomplete multi-byte lead byte must NOT bypass pending state.
        assert_eq!(
            ctx.eval::<String>(
                lock,
                &format!(
                    "(() => {{
                        const s = TextDecoderUtil.createState({utf8}, {flags_default});
                        let out = s.decode(new Uint8Array([0xc3]), false);
                        out += s.decode(new Uint8Array([0x61]), true);
                        return out;
                    }})()"
                ),
            )
            .unwrap(),
            "�a"
        );
    });
}

#[test]
fn streaming_utf8_and_cjk_fatal_carry() {
    with_text_decoder(|lock, ctx| {
        let utf8 = id_of(encoding_rs::UTF_8);
        let gb18030 = id_of(encoding_rs::GB18030);
        let flags_fatal = FLAG_FATAL | FLAG_REPLACE_SURROGATES;

        // Fatal streaming UTF-8 discards unread bytes on error (WPT textdecoder-mistakes.any.js).
        assert_eq!(
            ctx.eval::<String>(
                lock,
                &format!(
                    "(() => {{
                        const s = TextDecoderUtil.createState({utf8}, {flags_fatal});
                        try {{
                            s.decode(new Uint8Array([0xfd, 0xef]), false);
                            return 'no-throw';
                        }} catch {{}}
                        return s.decode(new Uint8Array(0), true);
                    }})()"
                ),
            )
            .unwrap(),
            ""
        );

        // Fatal streaming GB18030 carries unread bytes after a malformed sequence throw.
        assert_eq!(
            ctx.eval::<String>(
                lock,
                &format!(
                    "(() => {{
                        const s = TextDecoderUtil.createState({gb18030}, {flags_fatal});
                        s.decode(new Uint8Array([0x80]), false);
                        try {{
                            s.decode(new Uint8Array([0x81, 0x30, 0x21, 0x21, 0x21]), false);
                            return 'no-throw';
                        }} catch {{}}
                        return s.decode(new Uint8Array([0x80]), true);
                    }})()"
                ),
            )
            .unwrap(),
            "0!!!€"
        );
    });
}

#[test]
fn streaming_utf16le_boundaries_and_fast_path_resume() {
    with_text_decoder(|lock, ctx| {
        let utf16le = id_of(encoding_rs::UTF_16LE);
        let flags_replace = FLAG_REPLACE_SURROGATES;
        let flags_legacy = 0u32;

        // BOM split across two 1-byte chunks is stripped, and a second BOM is preserved.
        assert_eq!(
            ctx.eval::<String>(
                lock,
                &format!(
                    "(() => {{
                        const s = TextDecoderUtil.createState({utf16le}, {flags_replace});
                        let out = s.decode(new Uint8Array([0xff]), false);
                        out += s.decode(new Uint8Array([0xfe]), false);
                        out += s.decode(new Uint8Array([0xff, 0xfe, 0x61, 0x00]), true);
                        return out;
                    }})()"
                ),
            )
            .unwrap(),
            "﻿a"
        );

        // Surrogate pair split across chunks decodes properly, and the next aligned chunk resumes
        // the fast path (so with replace_surrogates off, a later lone surrogate passes through).
        assert_eq!(
            ctx.eval::<String>(
                lock,
                &format!(
                    "(() => {{
                        const s = TextDecoderUtil.createState({utf16le}, {flags_legacy});
                        let out = s.decode(new Uint8Array([0x3d, 0xd8]), false);
                        out += s.decode(new Uint8Array([0x00, 0xde]), false);
                        out += s.decode(new Uint8Array([0x00, 0xd8, 0x61, 0x00]), true);
                        return [out.codePointAt(0), out.charCodeAt(2), out.charCodeAt(3)].join(',');
                    }})()"
                ),
            )
            .unwrap(),
            format!("{},{},{}", 0x1F600, 0xD800, b'a')
        );

        // Same sequence with replace_surrogates on replaces the later lone surrogate with U+FFFD.
        assert_eq!(
            ctx.eval::<String>(
                lock,
                &format!(
                    "(() => {{
                        const s = TextDecoderUtil.createState({utf16le}, {flags_replace});
                        let out = s.decode(new Uint8Array([0x3d, 0xd8]), false);
                        out += s.decode(new Uint8Array([0x00, 0xde]), false);
                        out += s.decode(new Uint8Array([0x00, 0xd8, 0x61, 0x00]), true);
                        return [out.codePointAt(0), out.charCodeAt(2), out.charCodeAt(3)].join(',');
                    }})()"
                ),
            )
            .unwrap(),
            format!("{},{},{}", 0x1F600, 0xFFFD, b'a')
        );

        // Odd-length chunk followed by completing byte restores the fast path.
        assert_eq!(
            ctx.eval::<String>(
                lock,
                &format!(
                    "(() => {{
                        const s = TextDecoderUtil.createState({utf16le}, {flags_legacy});
                        let out = s.decode(new Uint8Array([0x61]), false);
                        out += s.decode(new Uint8Array([0x00, 0x62, 0x00]), false);
                        out += s.decode(new Uint8Array([0x00, 0xd8]), true);
                        return [out.charCodeAt(0), out.charCodeAt(1), out.charCodeAt(2)].join(',');
                    }})()"
                ),
            )
            .unwrap(),
            format!("{},{},{}", b'a', b'b', 0xD800)
        );

        // Fatal streaming error with a pending odd byte must not desync parity tracking if the
        // caller catches the TypeError and continues streaming.
        let flags_fatal = FLAG_FATAL | FLAG_REPLACE_SURROGATES;
        assert_eq!(
            ctx.eval::<String>(
                lock,
                &format!(
                    "(() => {{
                        const s = TextDecoderUtil.createState({utf16le}, {flags_fatal});
                        let out = s.decode(new Uint8Array([0x61]), false);
                        let threw = false;
                        try {{
                            s.decode(new Uint8Array([0x00, 0x00, 0xdc, 0x62, 0x00]), false);
                        }} catch {{
                            threw = true;
                        }}
                        out += s.decode(new Uint8Array([0x63]), false);
                        out += s.decode(new Uint8Array([0x00, 0x64, 0x00]), true);
                        return threw + ':' + out;
                    }})()"
                ),
            )
            .unwrap(),
            "true:cd"
        );
    });
}

#[test]
fn streaming_utf16le_replaces_where_cpp_leaves_fast_path() {
    // See `icu_is_surrogate_lead`: without replace_surrogates, a non-flush chunk replaces lone
    // surrogates (or throws when fatal) if its last code unit has bit 0x400 clear.
    const FAILED: &str = "TypeError: Failed to decode input.";
    with_text_decoder(|lock, ctx| {
        let utf16le = id_of(encoding_rs::UTF_16LE);
        let legacy = 0u32;
        let fatal = FLAG_FATAL;
        // (flags, bytes, offset into them, flush, expected code units or error)
        let cases: [(u32, &str, usize, bool, &str); 9] = [
            (legacy, "0x24, 0xd8, 0xcd, 0x28", 0, false, "fffd 28cd"),
            (legacy, "0x00, 0xdc, 0x61, 0x00", 0, false, "fffd 61"),
            (legacy, "0x00, 0xd8, 0x61, 0x00", 0, false, "fffd 61"),
            (fatal, "0x24, 0xd8, 0xcd, 0x28", 0, false, FAILED),
            (fatal, "0x00, 0xdc, 0x61, 0x00", 0, false, FAILED),
            // Odd byte offset takes the scratch-copy branch.
            (
                legacy,
                "0x00, 0x24, 0xd8, 0xcd, 0x28",
                1,
                false,
                "fffd 28cd",
            ),
            // Bit 0x400 set in the last unit, or a flush: passed through.
            (legacy, "0x61, 0x00, 0x00, 0xdc", 0, false, "61 dc00"),
            (fatal, "0x61, 0x00, 0x00, 0xdc", 0, false, "61 dc00"),
            (legacy, "0x24, 0xd8, 0xcd, 0x28", 0, true, "d824 28cd"),
        ];
        for (flags, bytes, offset, flush, expected) in cases {
            let script = format!(
                "(() => {{
                    const s = TextDecoderUtil.createState({utf16le}, {flags});
                    try {{
                        const out = s.decode(new Uint8Array([{bytes}]).subarray({offset}), {flush});
                        return [...out].map((c) => c.charCodeAt(0).toString(16)).join(' ');
                    }} catch (e) {{
                        return e.name + ': ' + e.message;
                    }}
                }})()"
            );
            assert_eq!(
                ctx.eval::<String>(lock, &script).unwrap(),
                expected,
                "flags={flags} bytes=[{bytes}] offset={offset} flush={flush}"
            );
        }
    });
}

#[test]
fn streaming_utf16_fatal_lead_surrogate_recovery() {
    with_text_decoder(|lock, ctx| {
        let flags_fatal = FLAG_FATAL | FLAG_REPLACE_SURROGATES;
        // Fatal streaming UTF-16LE/BE errors where a pending lead surrogate meets a BMP unit or
        // another lead surrogate must drop internal decoder state so neither the triggering BMP
        // unit nor the second lead surrogate leaks into later calls.
        for (enc_id, lead1, bmp_ab, bmp_c, lead2, trail) in [
            (
                id_of(encoding_rs::UTF_16LE),
                "[0x00, 0xd8]",
                "[0x61, 0x00, 0x62, 0x00]",
                "[0x63, 0x00]",
                "[0x3d, 0xd8]",
                "[0x00, 0xde]",
            ),
            (
                id_of(encoding_rs::UTF_16BE),
                "[0xd8, 0x00]",
                "[0x00, 0x61, 0x00, 0x62]",
                "[0x00, 0x63]",
                "[0xd8, 0x3d]",
                "[0xde, 0x00]",
            ),
        ] {
            // Lead surrogate + BMP: later chunk decodes only 'c', not stale 'a' + 'c'.
            assert_eq!(
                ctx.eval::<String>(
                    lock,
                    &format!(
                        "(() => {{
                            const s = TextDecoderUtil.createState({enc_id}, {flags_fatal});
                            s.decode(new Uint8Array({lead1}), false);
                            let threw = false;
                            try {{
                                s.decode(new Uint8Array({bmp_ab}), false);
                            }} catch {{
                                threw = true;
                            }}
                            return threw + ':' + s.decode(new Uint8Array({bmp_c}), true);
                        }})()"
                    ),
                )
                .unwrap(),
                "true:c",
                "enc_id={enc_id} lead+BMP recovery"
            );

            // Lead surrogate + lead surrogate: subsequent empty flush succeeds with ''.
            assert_eq!(
                ctx.eval::<String>(
                    lock,
                    &format!(
                        "(() => {{
                            const s = TextDecoderUtil.createState({enc_id}, {flags_fatal});
                            s.decode(new Uint8Array({lead1}), false);
                            let threw = false;
                            try {{
                                s.decode(new Uint8Array({lead2}), false);
                            }} catch {{
                                threw = true;
                            }}
                            return threw + ':' + s.decode(new Uint8Array(0), true);
                        }})()"
                    ),
                )
                .unwrap(),
                "true:",
                "enc_id={enc_id} lead+lead empty flush"
            );

            // Lead surrogate + lead surrogate: a subsequent trail surrogate must throw rather
            // than pairing with the discarded second lead surrogate.
            assert!(
                ctx.eval::<bool>(
                    lock,
                    &format!(
                        "(() => {{
                            const s = TextDecoderUtil.createState({enc_id}, {flags_fatal});
                            s.decode(new Uint8Array({lead1}), false);
                            try {{
                                s.decode(new Uint8Array({lead2}), false);
                                return false;
                            }} catch {{}}
                            try {{
                                s.decode(new Uint8Array({trail}), true);
                                return false;
                            }} catch (e) {{
                                return e instanceof TypeError;
                            }}
                        }})()"
                    ),
                )
                .unwrap(),
                "enc_id={enc_id} lead+lead does not pair later trail"
            );
        }
    });
}

#[test]
fn decode_accepts_all_buffer_source_kinds() {
    with_text_decoder(|lock, ctx| {
        let utf8 = id_of(encoding_rs::UTF_8);
        let flags = FLAG_REPLACE_SURROGATES;
        assert_eq!(
            ctx.eval::<String>(
                lock,
                &format!(
                    "(() => {{
                        const sab = new SharedArrayBuffer(2);
                        new Uint8Array(sab).set([0x68, 0x69]);
                        const ab = new Uint8Array([0x68, 0x69]).buffer;
                        const dv = new DataView(ab);
                        const out = [
                            TextDecoderUtil.decode({utf8}, {flags}, undefined),
                            TextDecoderUtil.decode({utf8}, {flags}, sab),
                            TextDecoderUtil.decode({utf8}, {flags}, new Uint8Array(sab)),
                            TextDecoderUtil.decode({utf8}, {flags}, ab),
                            TextDecoderUtil.decode({utf8}, {flags}, dv),
                        ];
                        ab.transfer();
                        out.push(TextDecoderUtil.decode({utf8}, {flags}, ab));
                        out.push(TextDecoderUtil.decode({utf8}, {flags}, dv));
                        return out.join('|');
                    }})()"
                ),
            )
            .unwrap(),
            "|hi|hi|hi|hi||"
        );
    });
}

#[test]
fn heap_scratch_paths_exceeding_stack_limit() {
    with_text_decoder(|lock, ctx| {
        let utf8 = id_of(encoding_rs::UTF_8);
        let utf16le = id_of(encoding_rs::UTF_16LE);
        let sjis = id_of(encoding_rs::SHIFT_JIS);
        let flags = FLAG_REPLACE_SURROGATES;

        // 5000 code units > MAX_STACK_UNITS (4096), forcing heap scratch allocation across:
        // 1. Slow-path multi-byte UTF-8 (encoding_rs)
        // 2. Aligned UTF-16LE with lone surrogate (Borrowed -> heap scratch)
        // 3. Odd-offset UTF-16LE with lone surrogate (Owned -> heap scratch + in-place fix)
        // 4. Legacy ICU CJK (decode_with_icu -> heap scratch)
        assert_eq!(
            ctx.eval::<String>(
                lock,
                &format!(
                    "(() => {{
                        const N = 5000;

                        // 1. Multi-byte UTF-8: N x 'é' (0xC3 0xA9)
                        const utf8Bytes = new Uint8Array(N * 2);
                        for (let i = 0; i < N; i++) {{
                            utf8Bytes[i * 2] = 0xc3;
                            utf8Bytes[i * 2 + 1] = 0xa9;
                        }}
                        const utf8Out = TextDecoderUtil.decode({utf8}, {flags}, utf8Bytes);

                        // 2. Aligned UTF-16LE with lone lead surrogate at index 0 and end.
                        const alignedBytes = new Uint8Array(N * 2);
                        for (let i = 0; i < N; i++) alignedBytes[i * 2] = 0x41;
                        alignedBytes[0] = 0x00; alignedBytes[1] = 0xd8;
                        alignedBytes[(N - 1) * 2] = 0x00; alignedBytes[(N - 1) * 2 + 1] = 0xdc;
                        const alignedOut = TextDecoderUtil.decode({utf16le}, {flags}, alignedBytes);

                        // 3. Odd-offset UTF-16LE copy of the same bytes.
                        const oddBacking = new ArrayBuffer(N * 2 + 1);
                        const oddBytes = new Uint8Array(oddBacking, 1, N * 2);
                        oddBytes.set(alignedBytes);
                        const oddOut = TextDecoderUtil.decode({utf16le}, {flags}, oddBytes);

                        // 4. Legacy ICU Shift_JIS: N x 'あ' (0x82 0xA0)
                        const sjisBytes = new Uint8Array(N * 2);
                        for (let i = 0; i < N; i++) {{
                            sjisBytes[i * 2] = 0x82;
                            sjisBytes[i * 2 + 1] = 0xa0;
                        }}
                        const sjisOut = TextDecoderUtil.decode({sjis}, {FLAG_LEGACY_CJK}, sjisBytes);

                        return [
                            utf8Out.length, utf8Out[0], utf8Out[N - 1],
                            alignedOut.length, alignedOut.charCodeAt(0), alignedOut.charCodeAt(1), alignedOut.charCodeAt(N - 1),
                            oddOut === alignedOut,
                            sjisOut.length, sjisOut[0], sjisOut[N - 1],
                        ].join('|');
                    }})()"
                ),
            )
            .unwrap(),
            "5000|é|é|5000|65533|65|65533|true|5000|あ|あ"
        );
    });
}

#[test]
fn icu_overflow_retry_paths_and_flush_reset() {
    with_text_decoder(|lock, ctx| {
        let sjis = id_of(encoding_rs::SHIFT_JIS);

        // 1. Real stack-buffer overflow path (4096-unit ICU_STACK_UNITS):
        // Pending Shift_JIS lead byte [0x82] + flush of 4096 ASCII 'A' bytes produces
        // 4097 units (U+FFFD + 4096 'A's), overflowing the stack buffer into Vec and then
        // resetting the converter cleanly on flush.
        assert_eq!(
            ctx.eval::<String>(
                lock,
                &format!(
                    "(() => {{
                        const s = TextDecoderUtil.createState({sjis}, {FLAG_LEGACY_CJK});
                        const first = s.decode(new Uint8Array([0x82]), false);
                        const ascii = new Uint8Array(4096).fill(0x41);
                        const out = s.decode(ascii, true);
                        const afterReset = s.decode(new Uint8Array([0x82, 0xa0]), true);
                        return [first, out.length, out.charCodeAt(0), out.charCodeAt(1), out.charCodeAt(4096), afterReset].join('|');
                    }})()"
                ),
            )
            .unwrap(),
            "|4097|65533|65|65|あ"
        );

        // 2. Heap grow-and-retry loop with small initial capacity (including odd capacity splits
        // across GB18030 surrogate pairs) + flush reset.
        let mut sjis_cnv = open_icu_converter("shift_jis", false).unwrap();
        let mut sjis_input = Vec::with_capacity(10_000);
        for _ in 0..5000 {
            sjis_input.extend_from_slice(&[0x82, 0xa0]);
        }
        let decoded = decode_with_icu_with_caps(
            lock,
            sjis_cnv.as_mut().unwrap(),
            &sjis_input,
            true,
            IcuLimits {
                stack_limit: 0,
                initial_heap_cap: 16,
                max_units: MAX_V8_STRING_LEN,
            },
        )
        .unwrap();
        let decoded_str = decoded.to_string(lock);
        assert_eq!(decoded_str.chars().count(), 5000);
        assert!(decoded_str.chars().all(|c| c == 'あ'));

        // Converter was reset on flush and still decodes cleanly.
        let after = decode_with_icu(lock, sjis_cnv.as_mut().unwrap(), &[0x82, 0xa0], true).unwrap();
        assert_eq!(after.to_string(lock), "あ");

        // GB18030 4-byte non-BMP surrogate pairs (U+10000 = 0x90 0x30 0x81 0x30) with odd initial
        // heap capacity (3) to exercise surrogate-pair splits across ICU U_BUFFER_OVERFLOW_ERROR.
        let mut gb_cnv = open_icu_converter("gb18030", false).unwrap();
        let mut gb_input = Vec::with_capacity(400);
        for _ in 0..100 {
            gb_input.extend_from_slice(&[0x90, 0x30, 0x81, 0x30]);
        }
        let gb_decoded = decode_with_icu_with_caps(
            lock,
            gb_cnv.as_mut().unwrap(),
            &gb_input,
            true,
            IcuLimits {
                stack_limit: 0,
                initial_heap_cap: 3,
                max_units: MAX_V8_STRING_LEN,
            },
        )
        .unwrap();
        let gb_str = gb_decoded.to_string(lock);
        assert_eq!(gb_str.chars().count(), 100);
        assert!(gb_str.chars().all(|c| c == '𐀀'));

        // 3. Exceeding max_units during flush returns RangeError and still resets the converter.
        let err = decode_with_icu_with_caps(
            lock,
            sjis_cnv.as_mut().unwrap(),
            &[0x82, 0xa0, 0x82, 0xa0, 0x82, 0xa0, 0x82, 0xa0, 0x82, 0xa0],
            true,
            IcuLimits {
                stack_limit: 0,
                initial_heap_cap: 2,
                max_units: 4,
            },
        )
        .unwrap_err();
        assert_eq!(err.name, jsg::ExceptionType::RangeError);
        let recovered =
            decode_with_icu(lock, sjis_cnv.as_mut().unwrap(), &[0x82, 0xa0], true).unwrap();
        assert_eq!(recovered.to_string(lock), "あ");
    });
}

#[test]
fn decode_with_decoder_max_units_and_drain() {
    with_text_decoder(|lock, _ctx| {
        let params_flush = DecodeParams {
            flush: true,
            fatal: false,
            strip_bom: false,
            max_units: 4,
        };
        let params_stream = DecodeParams {
            flush: false,
            ..params_flush
        };

        // Leading BOM + 4 ASCII chars = 4 output units after BOM strip -> succeeds at max_units=4.
        let mut dec = encoding_rs::UTF_8.new_decoder_without_bom_handling();
        let (ok_str, written) = decode_with_decoder(
            lock,
            &mut dec,
            b"\xef\xbb\xbfabcd",
            DecodeParams {
                strip_bom: true,
                ..params_flush
            },
            None,
        )
        .unwrap();
        assert_eq!(ok_str.to_string(lock), "abcd");
        assert_eq!(written, 5);

        // Non-flush chunk exceeding max_units=4 ending in the first byte of 'é' (0xC3): returns
        // StringTooLong while consuming the chunk so the next chunk [0xA9] completes 'é'.
        let mut stream_dec = encoding_rs::UTF_8.new_decoder_without_bom_handling();
        let err = decode_with_decoder(lock, &mut stream_dec, b"abcdef\xc3", params_stream, None)
            .unwrap_err();
        assert!(matches!(err, DecodeError::StringTooLong { written: 6, .. }));
        let (tail, _) =
            decode_with_decoder(lock, &mut stream_dec, b"\xa9", params_flush, None).unwrap();
        assert_eq!(tail.to_string(lock), "é");

        // Fatal chunk exceeding max_units=4 with an invalid UTF-8 byte (0xFF) after the cap still
        // reports Malformed (TypeError) while draining.
        let mut fatal_dec = encoding_rs::UTF_8.new_decoder_without_bom_handling();
        let fatal_err = decode_with_decoder(
            lock,
            &mut fatal_dec,
            b"abcdef\xff",
            DecodeParams {
                fatal: true,
                ..params_flush
            },
            None,
        )
        .unwrap_err();
        assert!(matches!(fatal_err, DecodeError::Malformed(_)));

        // Exact max_units = 4 with non-ASCII UTF-8, UTF-16BE, surrogate pair, and non-flush
        // trailing partial lead byte (which triggers OutputFull with 0 drained units) all succeed.
        let mut utf8_exact = encoding_rs::UTF_8.new_decoder_without_bom_handling();
        let (s, w) =
            decode_with_decoder(lock, &mut utf8_exact, b"abc\xc3\xa9", params_flush, None).unwrap();
        assert_eq!((s.to_string(lock), w), ("abcé".to_owned(), 4));

        let mut utf16be_exact = encoding_rs::UTF_16BE.new_decoder_without_bom_handling();
        let (s, w) = decode_with_decoder(
            lock,
            &mut utf16be_exact,
            b"\x00a\x00b\x00c\x00d",
            params_flush,
            None,
        )
        .unwrap();
        assert_eq!((s.to_string(lock), w), ("abcd".to_owned(), 4));

        let mut partial_exact = encoding_rs::UTF_8.new_decoder_without_bom_handling();
        let (s, w) =
            decode_with_decoder(lock, &mut partial_exact, b"abcd\xc3", params_stream, None)
                .unwrap();
        assert_eq!((s.to_string(lock), w), ("abcd".to_owned(), 4));
        let (tail, w) =
            decode_with_decoder(lock, &mut partial_exact, b"\xa9", params_flush, None).unwrap();
        assert_eq!((tail.to_string(lock), w), ("é".to_owned(), 1));

        let mut astral_exact = encoding_rs::UTF_8.new_decoder_without_bom_handling();
        let (s, w) = decode_with_decoder(
            lock,
            &mut astral_exact,
            b"ab\xf0\x9f\x98\x80",
            params_flush,
            None,
        )
        .unwrap();
        assert_eq!((s.to_string(lock), w), ("ab😀".to_owned(), 4));

        let mut astral_over = encoding_rs::UTF_8.new_decoder_without_bom_handling();
        let over_err = decode_with_decoder(
            lock,
            &mut astral_over,
            b"abc\xf0\x9f\x98\x80",
            params_flush,
            None,
        )
        .unwrap_err();
        assert!(matches!(
            over_err,
            DecodeError::StringTooLong { written: 5, .. }
        ));

        // has_lone_surrogate_le detects valid pairs vs lone lead/trail surrogates.
        assert!(!has_lone_surrogate_le(&[
            0x41, 0x00, 0x3d, 0xd8, 0x00, 0xde
        ]));
        assert!(has_lone_surrogate_le(&[0x3d, 0xd8]));
        assert!(has_lone_surrogate_le(&[0x3d, 0xd8, 0x41, 0x00]));
        assert!(has_lone_surrogate_le(&[0x00, 0xde, 0x41, 0x00]));
    });
}
