// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

use jsg::ToJS;
use jsg_test::EvalContext;
use jsg_test::Harness;

use crate::zlib::ZlibUtil;

/// Runs `f` with the module object as the global `zlib`, its constants as `c`, and helpers.
fn with_zlib(f: impl FnOnce(&mut jsg::Lock<'_>, &EvalContext<'_>)) {
    Harness::new().run_in_context(|lock, ctx| {
        let zlib = ZlibUtil::new(lock).to_js(lock)?;
        ctx.set_global(lock, "zlib", zlib);
        ctx.eval_raw(
            lock,
            "globalThis.c = zlib.getConstants(); \
             globalThis.enc = (s) => Uint8Array.from(s, (ch) => ch.charCodeAt(0)); \
             globalThis.dec = (b) => String.fromCharCode(...new Uint8Array(b)); \
             globalThis.state = new Uint32Array(2); \
             globalThis.errors = []; \
             globalThis.writes = 0; \
             globalThis.handle = (h) => { \
               h.setErrorHandler((errno, code, message) => errors.push([errno, code, message])); \
               return h; \
             };",
        )
        .unwrap();
        f(lock, ctx);
        Ok(())
    });
}

fn check(lock: &mut jsg::Lock<'_>, ctx: &EvalContext<'_>, code: &str) {
    assert!(ctx.eval::<bool>(lock, code).unwrap(), "{code}");
}

fn throws(lock: &mut jsg::Lock<'_>, ctx: &EvalContext<'_>, code: &str, message: &str) {
    check(
        lock,
        ctx,
        &format!("try {{ {code}; false }} catch (e) {{ e.message === {message:?} }}"),
    );
}

#[test]
fn zlib_stream_writes_and_reports_what_is_left() {
    with_zlib(|lock, ctx| {
        check(
            lock,
            ctx,
            "const d = handle(new zlib.ZlibStream(c.GZIP)); \
             d.initialize(15, 6, 8, 0, state, () => writes++); \
             const input = enc('hello '.repeat(100)); const out = new Uint8Array(1024); \
             d.write(c.Z_FINISH, input, 0, input.length, out, 0, out.length); \
             const n = out.length - state[0]; \
             state[1] === 0 && n > 0 && n < 100 && writes === 1 && errors.length === 0 && \
             dec(zlib.zlibSync(out.subarray(0, n), {}, c.GUNZIP)) === 'hello '.repeat(100)",
        );
        // writeSync doesn't call the write callback.
        check(
            lock,
            ctx,
            "const s = handle(new zlib.ZlibStream(c.DEFLATE)); \
             s.initialize(15, 6, 8, 0, state, () => writes++); \
             s.writeSync(c.Z_FINISH, enc('x'), 0, 1, new Uint8Array(64), 0, 64); \
             writes === 1 && state[0] > 0",
        );
    });
}

#[test]
fn write_checks_its_arguments_in_cpp_order() {
    with_zlib(|lock, ctx| {
        ctx.eval_raw(
            lock,
            "globalThis.z = handle(new zlib.ZlibStream(c.DEFLATE)); \
             globalThis.buf = new Uint8Array(64);",
        )
        .unwrap();
        throws(
            lock,
            ctx,
            "z.writeSync(6, buf, 0, 1, buf, 8, 8)",
            "Invalid flush value",
        );
        throws(
            lock,
            ctx,
            "z.writeSync(0, buf, 60, 8, new Uint8Array(8), 0, 8)",
            "Input access is not within bounds",
        );
        throws(
            lock,
            ctx,
            "z.writeSync(0, buf, 0xffffffff, 2, new Uint8Array(8), 0, 8)",
            "Input access is not within bounds",
        );
        throws(
            lock,
            ctx,
            "z.writeSync(0, undefined, 0, 0, buf, 60, 8)",
            "Output access is not within bounds",
        );
        throws(
            lock,
            ctx,
            "z.writeSync(0, buf, 0, 16, buf, 8, 16)",
            "Input and output buffers must not overlap",
        );
        throws(
            lock,
            ctx,
            "z.writeSync(0, buf, 0, 8, buf, 8, 8)",
            "Writing before initializing",
        );
        check(
            lock,
            ctx,
            "z.initialize(15, 6, 8, 0, state, () => {}); \
             z.writeSync(0, buf, 0, 8, buf, 8, 8); true",
        );
        throws(
            lock,
            ctx,
            "z.close(); z.writeSync(0, buf, 0, 8, buf, 8, 8)",
            "Already finalized",
        );
    });
}

#[test]
fn write_result_must_hold_two_slots() {
    with_zlib(|lock, ctx| {
        throws(
            lock,
            ctx,
            "const z = new zlib.ZlibStream(c.DEFLATE); \
             z.initialize(15, 6, 8, 0, new Uint8Array(7), () => {}); \
             z.writeSync(0, enc('x'), 0, 1, new Uint8Array(64), 0, 64)",
            "Invalid write result buffer",
        );
        // Any view of 8 bytes or more will do, aligned or not.
        check(
            lock,
            ctx,
            "const u = new Uint8Array(new ArrayBuffer(12), 1, 9); \
             const z2 = new zlib.ZlibStream(c.DEFLATE); \
             z2.initialize(15, 6, 8, 0, u, () => {}); \
             z2.writeSync(0, enc('x'), 0, 1, new Uint8Array(64), 0, 64); \
             const v = new DataView(u.buffer, 1); \
             v.getUint32(0, true) > 0 && v.getUint32(0, true) <= 64 && v.getUint32(4, true) === 0",
        );
    });
}

#[test]
fn compression_errors_go_to_the_error_handler() {
    with_zlib(|lock, ctx| {
        check(
            lock,
            ctx,
            "const i = handle(new zlib.ZlibStream(c.INFLATE)); \
             i.initialize(15, 6, 8, 0, state, () => writes++); \
             i.write(c.Z_FINISH, enc('not deflate'), 0, 11, new Uint8Array(64), 0, 64); \
             writes === 0 && errors.length === 1 && errors[0][0] === -3 && \
             errors[0][1] === 'Z_DATA_ERROR' && errors[0][2] === 'incorrect header check'",
        );
    });
}

#[test]
fn zlib_stream_rejects_other_modes_and_bad_options() {
    with_zlib(|lock, ctx| {
        for mode in [0, 8, 12] {
            check(
                lock,
                ctx,
                &format!(
                    "try {{ new zlib.ZlibStream({mode}); false }} catch (e) {{ \
                     e instanceof TypeError && e.message === 'Invalid zlib mode' }}"
                ),
            );
        }
        check(
            lock,
            ctx,
            "try { new zlib.ZlibStream(c.DEFLATE).initialize(7, 6, 8, 0, state, () => {}); \
             false } catch (e) { e instanceof RangeError && \
             e.message.startsWith('The value of \"options.windowBits\" is out of range') }",
        );
    });
}

#[test]
fn shared_buffers_are_read_and_written() {
    with_zlib(|lock, ctx| {
        check(
            lock,
            ctx,
            "const input = new Uint8Array(new SharedArrayBuffer(600)); \
             input.set(enc('hello '.repeat(100))); \
             const out = new Uint8Array(new SharedArrayBuffer(1024)); out.fill(0xee); \
             const d = handle(new zlib.ZlibStream(c.DEFLATE)); \
             d.initialize(15, 6, 8, 0, state, () => {}); \
             d.writeSync(c.Z_FINISH, input, 0, 600, out, 0, 1024); \
             const n = 1024 - state[0]; \
             out[n] === 0xee && \
             dec(zlib.zlibSync(out.slice(0, n), {}, c.INFLATE)) === 'hello '.repeat(100)",
        );
    });
}

#[test]
fn params_and_reset_report_through_the_handler() {
    with_zlib(|lock, ctx| {
        check(
            lock,
            ctx,
            "const d = handle(new zlib.ZlibStream(c.DEFLATE)); \
             d.initialize(15, 6, 8, 0, state, () => {}); \
             d.writeSync(c.Z_NO_FLUSH, enc('abc'), 0, 3, new Uint8Array(64), 0, 64); \
             d.params(1, 0); d.reset(); \
             d.writeSync(c.Z_FINISH, enc('abc'), 0, 3, new Uint8Array(64), 0, 64); \
             errors.length === 0",
        );
    });
}

#[test]
fn brotli_handles_round_trip_and_check_their_mode() {
    with_zlib(|lock, ctx| {
        check(
            lock,
            ctx,
            "const params = new Uint32Array(10).fill(0xffffffff); params[1] = 11; \
             const e = handle(new zlib.BrotliEncoder(c.BROTLI_ENCODE)); \
             const ok = e.initialize(params, state, () => {}); \
             const out = new Uint8Array(1024); const input = enc('hello '.repeat(100)); \
             e.writeSync(c.BROTLI_OPERATION_FINISH, input, 0, input.length, out, 0, 1024); \
             const n = 1024 - state[0]; \
             ok && errors.length === 0 && e.params() === undefined && \
             dec(zlib.brotliDecompressSync(out.subarray(0, n), {})) === 'hello '.repeat(100)",
        );
        check(
            lock,
            ctx,
            "const bad = handle(new zlib.BrotliEncoder(c.GZIP)); \
             bad.initialize(new Uint32Array(0), state, () => {}); \
             try { bad.writeSync(0, enc('x'), 0, 1, new Uint8Array(64), 0, 64); false } \
             catch (e) { e.message === 'Mode should be BROTLI_ENCODE' }",
        );
        // A parameter brotli doesn't know fails initialize() through the handler.
        check(
            lock,
            ctx,
            "const p = new Uint32Array(100).fill(0xffffffff); p[99] = 1; \
             const r = handle(new zlib.BrotliEncoder(c.BROTLI_ENCODE)); \
             r.initialize(p, state, () => {}) === false && \
             errors.at(-1)[1] === 'ERR_BROTLI_PARAM_SET_FAILED'",
        );
    });
}

#[test]
fn zstd_handles_round_trip_and_check_their_mode() {
    with_zlib(|lock, ctx| {
        check(
            lock,
            ctx,
            "const e = handle(new zlib.ZstdEncoder(c.ZSTD_ENCODE)); \
             const params = new Int32Array(101).fill(-1); params[100] = 19; \
             const ok = e.initialize(params, state, () => {}, 600); \
             const out = new Uint8Array(1024); const input = enc('hello '.repeat(100)); \
             e.writeSync(c.ZSTD_e_end, input, 0, input.length, out, 0, 1024); \
             const n = 1024 - state[0]; \
             const d = handle(new zlib.ZstdDecoder(c.ZSTD_DECODE)); \
             d.initialize(new Int32Array(0), state, () => {}); \
             const back = new Uint8Array(1024); \
             d.writeSync(c.ZSTD_e_end, out, 0, n, back, 0, 1024); \
             ok && errors.length === 0 && \
             dec(back.subarray(0, 1024 - state[0])) === 'hello '.repeat(100)",
        );
        check(
            lock,
            ctx,
            "const bad = handle(new zlib.ZstdDecoder(c.ZSTD_ENCODE)); \
             bad.initialize(new Int32Array(0), state, () => {}); \
             try { bad.writeSync(0, enc('x'), 0, 1, new Uint8Array(64), 0, 64); false } \
             catch (e) { e.message === 'Mode should be ZSTD_DECODE' }",
        );
    });
}

#[test]
fn close_before_initialize_is_harmless() {
    with_zlib(|lock, ctx| {
        check(
            lock,
            ctx,
            "for (const H of [zlib.ZlibStream, zlib.BrotliEncoder, zlib.BrotliDecoder, \
               zlib.ZstdEncoder, zlib.ZstdDecoder]) { new H(c.DEFLATE === 1 && H === \
               zlib.ZlibStream ? 1 : 9).close(); } true",
        );
    });
}

/// The bytes each node named `workerd / {name}` reports through the edges in `fields`, the
/// largest if there are several.
fn reported_size(snapshot: &str, name: &str, fields: &[&str]) -> u64 {
    let value: serde_json::Value = serde_json::from_str(snapshot).unwrap();
    let meta = &value["snapshot"]["meta"];
    let index = |fields: &serde_json::Value, field: &str| {
        fields
            .as_array()
            .unwrap()
            .iter()
            .position(|f| f == field)
            .unwrap()
    };
    let (node_fields, edge_fields) = (&meta["node_fields"], &meta["edge_fields"]);
    let node_len = node_fields.as_array().unwrap().len();
    let edge_len = edge_fields.as_array().unwrap().len();
    let (node_name, node_size, node_edges) = (
        index(node_fields, "name"),
        index(node_fields, "self_size"),
        index(node_fields, "edge_count"),
    );
    let (edge_type, edge_name, edge_to) = (
        index(edge_fields, "type"),
        index(edge_fields, "name_or_index"),
        index(edge_fields, "to_node"),
    );
    let element_types = ["element", "hidden"];
    let edge_types = meta["edge_types"][edge_type].as_array().unwrap();
    let strings = value["strings"].as_array().unwrap();
    let numbers = |key: &str| -> Vec<usize> {
        value[key]
            .as_array()
            .unwrap()
            .iter()
            .map(|n| usize::try_from(n.as_u64().unwrap()).unwrap())
            .collect()
    };
    let (nodes, edges) = (numbers("nodes"), numbers("edges"));
    let wanted = format!("workerd / {name}");
    let mut largest = 0;
    let mut edge = 0;
    for node in nodes.chunks(node_len) {
        let first_edge = edge;
        edge += node[node_edges];
        if strings[node[node_name]] != wanted.as_str() {
            continue;
        }
        let mut total = 0;
        for e in edges[first_edge * edge_len..edge * edge_len].chunks(edge_len) {
            let kind = edge_types[e[edge_type]].as_str().unwrap();
            if element_types.contains(&kind)
                || !fields.contains(&strings[e[edge_name]].as_str().unwrap())
            {
                continue;
            }
            total += nodes[e[edge_to] + node_size] as u64;
        }
        largest = largest.max(total);
    }
    largest
}

#[test]
fn handles_report_their_native_memory() {
    with_zlib(|lock, ctx| {
        let before = Harness::external_memory(lock);
        // Node's defaults: level 6, windowBits 15, memLevel 8. The input is random, so that
        // the encoders keep their windows full.
        ctx.eval_raw(
            lock,
            "let s = 1; const data = Uint8Array.from({ length: 65536 }, () => { \
               s = (s * 1664525 + 1013904223) >>> 0; return s >>> 24; }); \
             const write = (h) => { h.writeSync(0, data, 0, data.length, \
               new Uint8Array(131072), 0, 131072); return h; }; \
             const z = new zlib.ZlibStream(c.DEFLATE); z.initialize(15, 6, 8, 0, state, () => {}); \
             const b = new zlib.BrotliEncoder(c.BROTLI_ENCODE); \
             b.initialize(new Uint32Array(10).fill(0xffffffff), state, () => {}); \
             const d = new zlib.ZstdEncoder(c.ZSTD_ENCODE); \
             d.initialize(new Int32Array(0), state, () => {}); \
             globalThis.kept = [write(z), write(b), write(d)];",
        )
        .unwrap();
        // All three allocate through the crate's allocator, which V8 is told about.
        let reported = Harness::external_memory(lock) - before;
        assert!(
            reported > 256 * 1024 + 64 * 1024 + 1024 * 1024,
            "{reported}"
        );

        let snapshot = Harness::take_heap_snapshot(lock);
        let zlib = reported_size(&snapshot, "ZlibStream", &["allocations", "dictionary"]);
        let brotli = reported_size(&snapshot, "BrotliEncoder", &["allocations"]);
        let zstd = reported_size(&snapshot, "ZstdEncoder", &["allocations"]);
        assert!(zlib > 256 * 1024, "{zlib}");
        assert!(brotli > 64 * 1024, "{brotli}");
        assert!(zstd > 1024 * 1024, "{zstd}");
    });
}

#[test]
fn brotli_and_zstd_memory_is_reported_before_initialize() {
    with_zlib(|lock, ctx| {
        // The constructors allocate the instances, before any initialize().
        for code in [
            "globalThis.be = new zlib.BrotliEncoder(c.BROTLI_ENCODE);",
            "globalThis.bd = new zlib.BrotliDecoder(c.BROTLI_DECODE);",
            "globalThis.ze = new zlib.ZstdEncoder(c.ZSTD_ENCODE);",
            "globalThis.zd = new zlib.ZstdDecoder(c.ZSTD_DECODE);",
        ] {
            let before = Harness::external_memory(lock);
            ctx.eval_raw(lock, code).unwrap();
            let reported = Harness::external_memory(lock) - before;
            assert!(reported > 0, "{code}: {reported}");
        }
    });
}

#[test]
fn zstd_external_memory_tracks_growth_and_releases_on_gc() {
    with_zlib(|lock, ctx| {
        let baseline = Harness::external_memory(lock);
        ctx.eval_raw(
            lock,
            "let s = 1; \
             globalThis.data = Uint8Array.from({ length: 65536 }, () => { \
               s = (s * 1664525 + 1013904223) >>> 0; return s >>> 24; }); \
             globalThis.e = handle(new zlib.ZstdEncoder(c.ZSTD_ENCODE)); \
             e.initialize(new Int32Array(0), state, () => {}); \
             globalThis.compressed = new Uint8Array(131072); \
             e.writeSync(c.ZSTD_e_end, data, 0, data.length, compressed, 0, compressed.length); \
             globalThis.compressedLen = compressed.length - state[0];",
        )
        .unwrap();
        let after_encode = Harness::external_memory(lock);
        assert!(
            after_encode - baseline > 1024 * 1024,
            "expected encoder workspace > 1 MiB, got {}",
            after_encode - baseline
        );

        ctx.eval_raw(
            lock,
            "globalThis.d = handle(new zlib.ZstdDecoder(c.ZSTD_DECODE)); \
             d.initialize(new Int32Array(0), state, () => {});",
        )
        .unwrap();
        let after_decoder_new = Harness::external_memory(lock);
        assert!(
            after_decoder_new > after_encode,
            "expected decoder construction to increase external memory: \
             {after_decoder_new} <= {after_encode}"
        );
        // Allocate the output buffer before measuring so `after_decode` reflects only the
        // decoder's streaming window growth, not the Uint8Array backing store.
        ctx.eval_raw(lock, "globalThis.out = new Uint8Array(1024);")
            .unwrap();
        let before_decode = Harness::external_memory(lock);
        // Decompress into a small output buffer so zstd allocates its streaming window buffer.
        ctx.eval_raw(
            lock,
            "d.writeSync(c.ZSTD_e_continue, compressed, 0, compressedLen, out, 0, out.length);",
        )
        .unwrap();
        let after_decode = Harness::external_memory(lock);
        assert!(
            after_decode > before_decode,
            "expected streaming decode to grow external memory: \
             {after_decode} <= {before_decode}"
        );

        ctx.eval_raw(
            lock,
            "e.close(); d.close(); \
             globalThis.e = null; globalThis.d = null; \
             globalThis.data = null; globalThis.compressed = null; globalThis.out = null;",
        )
        .unwrap();
        Harness::request_gc(lock);
        let after_gc = Harness::external_memory(lock);
        assert!(
            after_gc < after_encode - 1024 * 1024,
            "expected external memory to drop after GC: before={after_encode}, after={after_gc}"
        );
    });
}
