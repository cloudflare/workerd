// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

use super::*;

fn context(mode: Mode, dictionary: Option<&[u8]>) -> ZlibContext {
    let mut ctx = ZlibContext::new(mode);
    ctx.initialize(-1, 15, 8, 0, dictionary.map(<[u8]>::to_vec))
        .unwrap();
    ctx
}

fn run(ctx: &mut ZlibContext, input: &[u8], flush: i32) -> Vec<u8> {
    let mut out = vec![0; 4096];
    ctx.set_flush(flush);
    ctx.work(input, (&mut out[..]).into()).unwrap();
    out.truncate(4096 - ctx.avail_out());
    out
}

fn compress(mode: Mode, input: &[u8], dictionary: Option<&[u8]>) -> Vec<u8> {
    let mut ctx = context(mode, dictionary);
    let out = run(&mut ctx, input, zlib::Z_FINISH);
    assert_eq!(ctx.error(), None);
    assert!(ctx.is_stream_end());
    out
}

#[test]
fn each_mode_pair_round_trips() {
    let input = b"node zlib context ".repeat(30);
    for (deflate, inflate) in [
        (Mode::Deflate, Mode::Inflate),
        (Mode::Gzip, Mode::Gunzip),
        (Mode::DeflateRaw, Mode::InflateRaw),
        (Mode::Gzip, Mode::Unzip),
        (Mode::Deflate, Mode::Unzip),
    ] {
        let compressed = compress(deflate, &input, None);
        let mut ctx = context(inflate, None);
        assert_eq!(run(&mut ctx, &compressed, zlib::Z_FINISH), input);
        assert_eq!(ctx.error(), None, "{deflate:?} -> {inflate:?}");
    }
}

#[test]
fn unzip_detects_gzip_split_across_writes() {
    let input = b"split header".repeat(5);
    let compressed = compress(Mode::Gzip, &input, None);
    let mut ctx = context(Mode::Unzip, None);
    let mut output = run(&mut ctx, &compressed[..1], zlib::Z_NO_FLUSH);
    assert_eq!(ctx.mode, Mode::Unzip);
    output.extend(run(&mut ctx, &compressed[1..], zlib::Z_FINISH));
    assert_eq!(ctx.mode, Mode::Gunzip);
    assert_eq!(output, input);
}

#[test]
fn gunzip_reads_every_member_and_skips_zero_padding() {
    let mut compressed = compress(Mode::Gzip, b"first ", None);
    compressed.extend(compress(Mode::Gzip, b"second", None));
    compressed.extend([0, 0, 0]);
    let mut ctx = context(Mode::Gunzip, None);
    assert_eq!(run(&mut ctx, &compressed, zlib::Z_FINISH), b"first second");
    assert_eq!(ctx.error(), None);
    assert_eq!(ctx.avail_in(), 3);
}

#[test]
fn gunzip_reports_trailing_garbage() {
    let mut compressed = compress(Mode::Gzip, b"data", None);
    compressed.extend(b"garbage");
    let mut ctx = context(Mode::Gunzip, None);
    let _ = run(&mut ctx, &compressed, zlib::Z_FINISH);
    let error = ctx.error().unwrap();
    assert_eq!(error.code, "Z_DATA_ERROR");
    assert_eq!(error.errno, zlib::Z_DATA_ERROR);
    assert_eq!(error.message, "incorrect header check");
}

#[test]
fn truncated_input_is_unexpected_end_of_file() {
    let compressed = compress(Mode::Deflate, &b"truncate me".repeat(10), None);
    let mut ctx = context(Mode::Inflate, None);
    let _ = run(
        &mut ctx,
        &compressed[..compressed.len() / 2],
        zlib::Z_FINISH,
    );
    let error = ctx.error().unwrap();
    assert_eq!(error.message, "unexpected end of file");
    assert_eq!(error.code, "Z_BUF_ERROR");
    assert_eq!(error.errno, zlib::Z_BUF_ERROR);
}

#[test]
fn dictionaries() {
    let dictionary = b"a dictionary of words";
    let input = b"words of a dictionary";
    for (deflate, inflate) in [
        (Mode::Deflate, Mode::Inflate),
        (Mode::DeflateRaw, Mode::InflateRaw),
    ] {
        let compressed = compress(deflate, input, Some(dictionary));
        let mut ctx = context(inflate, Some(dictionary));
        assert_eq!(run(&mut ctx, &compressed, zlib::Z_FINISH), input);
        assert_eq!(ctx.error(), None);
    }

    let compressed = compress(Mode::Deflate, input, Some(dictionary));
    let mut missing = context(Mode::Inflate, None);
    let _ = run(&mut missing, &compressed, zlib::Z_FINISH);
    let error = missing.error().unwrap();
    assert_eq!(error.message, "Missing dictionary");
    assert_eq!(error.code, "Z_NEED_DICT");

    let mut bad = context(Mode::Inflate, Some(b"another dictionary"));
    let _ = run(&mut bad, &compressed, zlib::Z_FINISH);
    let error = bad.error().unwrap();
    assert_eq!(error.message, "Bad dictionary");
    assert_eq!(error.code, "Z_NEED_DICT");
    assert_eq!(error.errno, zlib::Z_NEED_DICT);
}

#[test]
fn rejects_out_of_range_parameters() {
    let mut ctx = ZlibContext::new(Mode::Deflate);
    assert_eq!(
        ctx.initialize(-1, 16, 8, 0, None),
        Err(ArgumentError::RangeError(
            "The value of \"options.windowBits\" is out of range. It must be >= 8 and <= 15. \
             Received 16"
                .into()
        ))
    );
    assert_eq!(
        ctx.initialize(10, 15, 8, 0, None),
        Err(ArgumentError::RangeError(
            "The value of \"options.level\" is out of range. It must be >= -1 and <= 9. \
             Received 10"
                .into()
        ))
    );
    assert_eq!(
        ctx.initialize(-1, 15, 0, 0, None),
        Err(ArgumentError::RangeError(
            "The value of \"options.memLevel\" is out of range. It must be >= 1 and <= 9. \
             Received 0"
                .into()
        ))
    );
    assert_eq!(
        ctx.initialize(-1, 15, 8, 5, None),
        Err(ArgumentError::Error("invalid strategy"))
    );
}

#[test]
fn inflate_modes_accept_window_bits_zero() {
    for mode in [Mode::Inflate, Mode::Gunzip, Mode::Unzip] {
        assert_eq!(ZlibContext::new(mode).initialize(-1, 0, 8, 0, None), Ok(()));
    }
    assert!(
        ZlibContext::new(Mode::InflateRaw)
            .initialize(-1, 0, 8, 0, None)
            .is_err()
    );
}

#[test]
fn params_and_reset() {
    let mut ctx = context(Mode::Deflate, None);
    let _ = run(&mut ctx, b"some input", zlib::Z_NO_FLUSH);
    ctx.clear_buffers();
    assert_eq!(ctx.set_params(9, zlib::Z_FILTERED), Ok(()));
    assert_eq!(ctx.error(), None);
    assert_eq!(ctx.reset_stream(), Ok(()));
    let out = run(&mut ctx, b"after reset", zlib::Z_FINISH);
    let mut inflate = context(Mode::Inflate, None);
    assert_eq!(run(&mut inflate, &out, zlib::Z_FINISH), b"after reset");
}

#[test]
fn failed_initialization_is_reported_by_each_operation() {
    // zlib refuses windowBits 8 for raw deflate, which Node.js' range check allows.
    let mut ctx = ZlibContext::new(Mode::DeflateRaw);
    ctx.initialize(-1, 8, 8, 0, None).unwrap();
    let mut out = [0; 16];
    ctx.set_flush(zlib::Z_FINISH);
    ctx.work(b"x", (&mut out[..]).into()).unwrap();
    assert_eq!(ctx.avail_in(), 1);
    assert_eq!(ctx.avail_out(), 16);
    let error = ctx.error().unwrap();
    assert_eq!(error.code, "Z_STREAM_ERROR");
    assert_eq!(error.message, "Zlib error");
    assert_eq!(ctx.mode, Mode::None);
    assert_eq!(ctx.reset_stream().unwrap_err().code, "Z_STREAM_ERROR");
}

#[test]
fn reports_allocations() {
    let mut ctx = context(Mode::Deflate, None);
    assert_eq!(ctx.live_bytes(), 0);
    let _ = run(&mut ctx, b"x", zlib::Z_NO_FLUSH);
    assert!(ctx.live_bytes() > 0);
}
