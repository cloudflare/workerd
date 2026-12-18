// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

use jsg::ToJS;
use jsg_test::EvalContext;
use jsg_test::Harness;

use super::*;

/// Runs `f` with `codec(compress, format, strict)` defined in JavaScript.
fn with_codecs(f: impl FnOnce(&mut jsg::Lock<'_>, &EvalContext<'_>)) {
    Harness::new().run_in_context(|lock, ctx| {
        let mut codecs = Vec::new();
        for (direction, strict) in [
            (Direction::Compress, false),
            (Direction::Decompress, false),
            (Direction::Decompress, true),
        ] {
            for format in ["gzip", "deflate", "deflate-raw", "brotli"] {
                let codec = CompressionCodec::new(lock, direction, format, strict)?;
                codecs.push(jsg::Rc::new(lock, codec));
            }
        }
        let codecs = codecs.to_js(lock)?;
        ctx.set_global(lock, "codecs", codecs);
        ctx.eval_raw(
            lock,
            "const formats = ['gzip', 'deflate', 'deflate-raw', 'brotli']; \
             globalThis.codec = (kind, format) => \
               codecs[['compress', 'decompress', 'strict'].indexOf(kind) * 4 + \
                 formats.indexOf(format)]; \
             globalThis.drain = (c) => { const parts = []; let p; \
               while ((p = c.pull(7)) !== undefined) parts.push(...p); \
               return new Uint8Array(parts); }; \
             globalThis.enc = (s) => Uint8Array.from(s, (ch) => ch.charCodeAt(0)); \
             globalThis.dec = (b) => String.fromCharCode(...b);",
        )
        .unwrap();
        f(lock, ctx);
        Ok(())
    });
}

fn check(lock: &mut jsg::Lock<'_>, ctx: &EvalContext<'_>, code: &str) {
    assert!(ctx.eval::<bool>(lock, code).unwrap(), "{code}");
}

#[test]
fn every_format_round_trips() {
    with_codecs(|lock, ctx| {
        check(
            lock,
            ctx,
            "formats.every((f) => { \
               const c = codec('compress', f); c.push(enc('hello '.repeat(50))); c.end(); \
               const z = drain(c); \
               const d = codec('decompress', f); d.push(z.buffer); d.end(); \
               return dec(drain(d)) === 'hello '.repeat(50); })",
        );
    });
}

#[test]
fn pull_returns_undefined_when_nothing_is_buffered() {
    with_codecs(|lock, ctx| {
        check(
            lock,
            ctx,
            "const c = codec('compress', 'gzip'); c.pull(100) === undefined && \
             (c.push(enc('x')), c.end(), c.pull(3).length === 3) && \
             (c.clear(), c.pull(100) === undefined)",
        );
    });
}

#[test]
fn corrupt_input_and_strict_checks_are_type_errors() {
    with_codecs(|lock, ctx| {
        check(
            lock,
            ctx,
            "try { codec('decompress', 'gzip').push(enc('not gzip at all')); false } \
             catch (e) { e instanceof TypeError }",
        );
        // A truncated stream is an error at close only in strict mode.
        check(
            lock,
            ctx,
            "const c = codec('compress', 'deflate'); c.push(enc('hello')); c.end(); \
             const z = drain(c).subarray(0, 4); \
             codec('decompress', 'deflate').push(z); codec('decompress', 'deflate').end(); \
             const s = codec('strict', 'deflate'); s.push(z); \
             try { s.end(); false } catch (e) { e instanceof TypeError }",
        );
    });
}

#[test]
fn a_format_outside_the_spec_is_a_type_error() {
    Harness::new().run_in_context(|lock, _ctx| {
        let error = CompressionCodec::new(lock, Direction::Compress, "zstd", false)
            .err()
            .unwrap();
        assert_eq!(error.name, jsg::ExceptionType::TypeError);
        assert_eq!(error.message, compression::web::INVALID_FORMAT_MESSAGE);
        Ok(())
    });
}
