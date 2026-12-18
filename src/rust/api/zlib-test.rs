// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

use jsg::ToJS;
use jsg_test::EvalContext;
use jsg_test::Harness;

use super::*;

/// Runs `f` with the module object as the global `zlib`.
fn with_zlib(f: impl FnOnce(&mut jsg::Lock<'_>, &EvalContext<'_>)) {
    Harness::new().run_in_context(|lock, ctx| {
        let zlib = ZlibUtil::new(lock).to_js(lock)?;
        ctx.set_global(lock, "zlib", zlib);
        // The harness's global scope has no TextEncoder or TextDecoder.
        ctx.eval_raw(
            lock,
            "globalThis.enc = (s) => Uint8Array.from(s, (c) => c.charCodeAt(0)); \
             globalThis.dec = (b) => String.fromCharCode(...new Uint8Array(b));",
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
fn constants_are_read_only_in_nodes_order() {
    with_zlib(|lock, ctx| {
        check(
            lock,
            ctx,
            "const c = zlib.getConstants(); Object.keys(c).length === 172",
        );
        check(
            lock,
            ctx,
            "const k = Object.keys(zlib.getConstants()); \
             k[0] === 'Z_NO_FLUSH' && k[171] === 'ZSTD_error_noForwardProgress_inputEmpty'",
        );
        check(
            lock,
            ctx,
            "const c2 = zlib.getConstants(); c2.Z_FINISH = 0; delete c2.GZIP; \
             c2.Z_FINISH === 4 && c2.GZIP === 3 && c2.BROTLI_ENCODE === 9 && \
             c2.ZSTD_COMPRESS === 10 && c2.Z_MAX_CHUNK === 134217728",
        );
    });
}

#[test]
fn crc32_takes_strings_and_buffer_sources() {
    with_zlib(|lock, ctx| {
        // crc32("hello") is 0x3610a686.
        check(lock, ctx, "zlib.crc32('hello', 0) === 0x3610a686");
        check(lock, ctx, "zlib.crc32(enc('hello'), 0) === 0x3610a686");
        check(
            lock,
            ctx,
            "zlib.crc32(enc('hello').buffer, 0) === 0x3610a686",
        );
        check(
            lock,
            ctx,
            "const s = new SharedArrayBuffer(5); \
             new Uint8Array(s).set(enc('hello')); \
             zlib.crc32(s, 0) === 0x3610a686 && zlib.crc32(new Uint8Array(s), 0) === 0x3610a686",
        );
        // A running value continues the checksum.
        check(
            lock,
            ctx,
            "zlib.crc32('lo', zlib.crc32('hel', 0)) === 0x3610a686",
        );
    });
}

#[test]
fn input_of_another_type_names_the_cpp_type() {
    with_zlib(|lock, ctx| {
        check(
            lock,
            ctx,
            "try { zlib.crc32(1, 0); false } catch (e) { e instanceof TypeError && \
             e.message.includes(\"'string or ArrayBuffer or ArrayBufferView'\") }",
        );
    });
}

#[test]
fn option_type_errors_name_the_cpp_struct() {
    with_zlib(|lock, ctx| {
        for call in [
            "zlib.zlibSync('x', { dictionary: 1 }, 1)",
            "zlib.brotliCompressSync('x', { params: 1 })",
            "zlib.zstdCompressSync('x', { params: 1 })",
        ] {
            check(
                lock,
                ctx,
                &format!(
                    "try {{ {call}; false }} catch (e) {{ e instanceof TypeError && \
                     e.message.includes(\"field on 'Options'\") }}"
                ),
            );
        }
    });
}

#[test]
fn zlib_sync_round_trips_each_mode() {
    with_zlib(|lock, ctx| {
        let c = "const c = zlib.getConstants(); const input = 'hello '.repeat(1000);";
        for (compress, decompress) in [
            ("DEFLATE", "INFLATE"),
            ("GZIP", "GUNZIP"),
            ("DEFLATERAW", "INFLATERAW"),
            ("GZIP", "UNZIP"),
            ("DEFLATE", "UNZIP"),
        ] {
            check(
                lock,
                ctx,
                &format!(
                    "{{ {c} const z = zlib.zlibSync(input, {{}}, c.{compress}); \
                     const out = zlib.zlibSync(z, {{}}, c.{decompress}); \
                     z.byteLength < 100 && dec(out) === input }}"
                ),
            );
        }
    });
}

#[test]
fn resizable_input_is_read_as_converted() {
    with_zlib(|lock, ctx| {
        // An options getter shrinks the input after it was converted.
        check(
            lock,
            ctx,
            "const c = zlib.getConstants(); \
             const ab = new ArrayBuffer(5, { maxByteLength: 16 }); \
             new Uint8Array(ab).set(enc('hello')); \
             const opts = { get level() { ab.resize(0); return 6; } }; \
             const z = zlib.zlibSync(new Uint8Array(ab), opts, c.DEFLATE); \
             ab.byteLength === 0 && dec(zlib.zlibSync(z, {}, c.INFLATE)) === 'hello'",
        );
    });
}

#[test]
fn brotli_and_zstd_round_trip() {
    with_zlib(|lock, ctx| {
        check(
            lock,
            ctx,
            "const input = 'hello '.repeat(1000); \
             const b = zlib.brotliCompressSync(input, { params: { 1: 11 } }); \
             const z = zlib.zstdCompressSync(input, { pledgedSrcSize: 6000 }); \
             dec(zlib.brotliDecompressSync(b, {})) === input && \
             dec(zlib.zstdDecompressSync(z, {})) === input",
        );
    });
}

#[test]
fn one_shot_errors_carry_node_codes() {
    with_zlib(|lock, ctx| {
        check(
            lock,
            ctx,
            "const c = zlib.getConstants(); \
             try { zlib.zlibSync('not deflate', {}, c.INFLATE); false } catch (e) { \
               e.constructor === Error && e.code === 'Z_DATA_ERROR' && e.errno === -3 && \
               e.message === 'incorrect header check' }",
        );
        check(
            lock,
            ctx,
            "try { zlib.brotliDecompressSync('not brotli', {}); false } catch (e) { \
               e.code.startsWith('ERR__ERROR_') && typeof e.errno === 'number' }",
        );
        check(
            lock,
            ctx,
            "try { zlib.zstdDecompressSync('not zstd', {}); false } catch (e) { \
               e.code === 'ERR_ZSTD_DECOMPRESSION_FAILED' && e.errno === -1 }",
        );
    });
}

#[test]
fn options_out_of_range_are_err_out_of_range() {
    with_zlib(|lock, ctx| {
        for (call, name, range) in [
            (
                "zlib.zlibSync('', { chunkSize: 1 }, 1)",
                "chunkSize",
                ">= 64 and <= 134217728",
            ),
            (
                "zlib.brotliCompressSync('', { maxOutputLength: 0 })",
                "maxOutputLength",
                ">= 1 and <= 134217728",
            ),
            (
                "zlib.zlibSync('', { flush: 7 }, 1)",
                "flush",
                ">= 0 and <= 6",
            ),
            (
                "zlib.brotliCompressSync('', { finishFlush: 4 })",
                "finishFlush",
                ">= 0 and <= 3",
            ),
            (
                "zlib.zstdCompressSync('', { flush: 3 })",
                "flush",
                ">= 0 and <= 2",
            ),
        ] {
            check(
                lock,
                ctx,
                &format!(
                    "try {{ {call}; false }} catch (e) {{ e instanceof RangeError && \
                     e.code === 'ERR_OUT_OF_RANGE' && \
                     e.message.startsWith('The value of \"options.{name}\" is out of range. \
                     It must be {range}.') }}"
                ),
            );
        }
        // The context's own checks are RangeErrors without a code.
        check(
            lock,
            ctx,
            "try { zlib.zlibSync('', { level: 10 }, 1); false } catch (e) { \
               e instanceof RangeError && e.code === undefined }",
        );
        check(
            lock,
            ctx,
            "try { zlib.zlibSync('', { strategy: 9 }, 1); false } catch (e) { \
               e.constructor === Error && e.message === 'invalid strategy' }",
        );
    });
}

#[test]
fn output_past_max_output_length_is_err_buffer_too_large() {
    with_zlib(|lock, ctx| {
        check(
            lock,
            ctx,
            "const c = zlib.getConstants(); \
             const z = zlib.zlibSync('a'.repeat(1000), {}, c.DEFLATE); \
             try { zlib.zlibSync(z, { maxOutputLength: 999 }, c.INFLATE); false } catch (e) { \
               e instanceof RangeError && e.code === 'ERR_BUFFER_TOO_LARGE' && \
               e.message === 'Cannot create a Buffer larger than 999 bytes' }",
        );
        // Output that exactly fills the limit is not too large.
        check(
            lock,
            ctx,
            "zlib.zlibSync(z, { maxOutputLength: 1000 }, c.INFLATE).byteLength === 1000",
        );
    });
}

#[test]
fn callbacks_get_the_result_or_the_error_once() {
    with_zlib(|lock, ctx| {
        check(
            lock,
            ctx,
            "const c = zlib.getConstants(); const calls = []; \
             zlib.zlib('x', {}, c.GZIP, (r) => calls.push(r)); \
             zlib.zlib('not gzip', {}, c.GUNZIP, (r) => calls.push(r)); \
             zlib.brotliCompress('x', { flush: 9 }, (r) => calls.push(r)); \
             zlib.zstdDecompress('not zstd', {}, (r) => calls.push(r)); \
             calls.length === 4 && calls[0] instanceof ArrayBuffer && \
             calls[1].code === 'Z_DATA_ERROR' && calls[2].code === 'ERR_OUT_OF_RANGE' && \
             calls[3].code === 'ERR_ZSTD_DECOMPRESSION_FAILED'",
        );
    });
}
