// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

use super::*;

fn run<C: Context>(ctx: &mut C, input: &[u8], flush: i32, capacity: usize) -> Vec<u8> {
    let mut out = vec![0; capacity];
    ctx.set_flush(flush);
    ctx.work(input, (&mut out[..]).into()).unwrap();
    out.truncate(capacity - ctx.avail_out());
    out
}

fn compress(input: &[u8]) -> Vec<u8> {
    let mut ctx = ZstdEncoderContext::new(Mode::ZstdEncode);
    ctx.initialize(zstd::ZSTD_CONTENTSIZE_UNKNOWN).unwrap();
    let out = run(&mut ctx, input, zstd::ZSTD_E_END, input.len() + 64);
    assert_eq!(ctx.error(), None);
    assert!(ctx.is_stream_end());
    out
}

fn decompress(input: &[u8], capacity: usize) -> (ZstdDecoderContext, Vec<u8>) {
    let mut ctx = ZstdDecoderContext::new(Mode::ZstdDecode);
    ctx.initialize().unwrap();
    let out = run(&mut ctx, input, zstd::ZSTD_E_END, capacity);
    (ctx, out)
}

fn skippable_frame(payload: &[u8]) -> Vec<u8> {
    let mut frame = (zstd::ZSTD_MAGIC_SKIPPABLE_START | 3)
        .to_le_bytes()
        .to_vec();
    frame.extend(u32::try_from(payload.len()).unwrap().to_le_bytes());
    frame.extend(payload);
    frame
}

#[test]
fn round_trip() {
    let input = b"node zstd context".repeat(50);
    let (ctx, out) = decompress(&compress(&input), input.len() + 1);
    assert_eq!(out, input);
    assert_eq!(ctx.error(), None);
    assert!(ctx.is_stream_end());
}

#[test]
fn decodes_concatenated_and_skippable_frames() {
    let mut input = compress(b"first ");
    input.extend(skippable_frame(b"ignored"));
    input.extend(compress(b"second"));
    let (ctx, out) = decompress(&input, 64);
    assert_eq!(out, b"first second");
    assert_eq!(ctx.error(), None);
    assert!(ctx.is_stream_end());
}

#[test]
fn ignores_trailing_junk_and_short_tails() {
    let mut input = compress(b"data");
    input.extend(b"junk after the frame");
    let (ctx, out) = decompress(&input, 64);
    assert_eq!(out, b"data");
    assert_eq!(ctx.error(), None);
    assert!(ctx.is_stream_end());

    // Fewer than 4 bytes that could start another frame.
    let mut input = compress(b"data");
    input.extend(&zstd::ZSTD_MAGICNUMBER.to_le_bytes()[..2]);
    let (ctx, out) = decompress(&input, 64);
    assert_eq!(out, b"data");
    assert_eq!(ctx.error(), None);
    assert!(ctx.is_stream_end());
}

#[test]
fn truncated_frame_is_unexpected_end_of_file() {
    let input = compress(&b"truncated".repeat(100));
    let (ctx, _) = decompress(&input[..input.len() / 2], 4096);
    assert_eq!(
        ctx.error(),
        Some(CompressionError::new(
            "unexpected end of file",
            "ERR_ZSTD_DECOMPRESSION_FAILED",
            -1
        ))
    );
    assert!(!ctx.is_stream_end());
}

#[test]
fn corrupt_frame_is_reported() {
    let mut input = compress(&b"corrupt".repeat(100));
    let last = input.len() - 1;
    input[5..last].fill(0xaa);
    let (ctx, _) = decompress(&input, 4096);
    let error = ctx.error().unwrap();
    assert!(
        error.message.starts_with("Zstd decompression failed: "),
        "{}",
        error.message
    );
    assert_eq!(error.code, "ERR_ZSTD_DECOMPRESSION_FAILED");
    assert_eq!(error.errno, -1);
}

#[test]
fn frame_ending_at_the_output_end_adds_no_empty_frame() {
    let input = b"exactly".repeat(30);
    let size = compress(&input).len();
    let mut ctx = ZstdEncoderContext::new(Mode::ZstdEncode);
    ctx.initialize(zstd::ZSTD_CONTENTSIZE_UNKNOWN).unwrap();
    let mut out = run(&mut ctx, &input, zstd::ZSTD_E_END, size);
    assert_eq!(ctx.avail_out(), 0);
    out.extend(run(&mut ctx, b"", zstd::ZSTD_E_END, 64));
    assert_eq!(out.len(), size);
    assert!(ctx.is_stream_end());
}

#[test]
fn decoder_stops_between_frames_with_full_output() {
    let input = b"0123456789".to_vec();
    let compressed = compress(&input);
    let mut ctx = ZstdDecoderContext::new(Mode::ZstdDecode);
    let out = run(&mut ctx, &compressed, zstd::ZSTD_E_END, input.len());
    assert_eq!(out, input);
    assert!(ctx.is_stream_end());
    let more = run(&mut ctx, b"", zstd::ZSTD_E_END, 16);
    assert!(more.is_empty());
    assert_eq!(ctx.error(), None);
}

#[test]
fn compression_parameters() {
    let mut ctx = ZstdEncoderContext::new(Mode::ZstdEncode);
    assert_eq!(ctx.set_params(zstd::ZSTD_C_COMPRESSION_LEVEL, 19), Ok(()));
    assert_eq!(ctx.set_params(zstd::ZSTD_C_NB_WORKERS, 4), Ok(()));
    assert_eq!(
        ctx.set_params(1000, 1),
        Err(CompressionError::new(
            "Unsupported Zstd compression parameter: 1000",
            "ERR_ZSTD_PARAM_SET_FAILED",
            -1
        ))
    );
    let error = ctx.set_params(zstd::ZSTD_C_WINDOW_LOG, 1000).unwrap_err();
    assert!(
        error.message.starts_with("Setting parameter failed: "),
        "{}",
        error.message
    );
    assert_eq!(error.code, "ERR_ZSTD_PARAM_SET_FAILED");
}

#[test]
fn decompression_parameters() {
    let mut ctx = ZstdDecoderContext::new(Mode::ZstdDecode);
    assert_eq!(ctx.set_params(zstd::ZSTD_D_WINDOW_LOG_MAX, 20), Ok(()));
    assert_eq!(
        ctx.set_params(101, 1),
        Err(CompressionError::new(
            "Unsupported Zstd decompression parameter: 101",
            "ERR_ZSTD_PARAM_SET_FAILED",
            -1
        ))
    );
}

#[test]
fn pledged_size() {
    let input = b"pledged";
    let mut ctx = ZstdEncoderContext::new(Mode::ZstdEncode);
    ctx.initialize(input.len() as u64).unwrap();
    let out = run(&mut ctx, input, zstd::ZSTD_E_END, 64);
    assert_eq!(ctx.error(), None);
    assert_eq!(decompress(&out, 16).1, input);
}

#[test]
fn reset_starts_a_new_stream() {
    let mut ctx = ZstdDecoderContext::new(Mode::ZstdDecode);
    let compressed = compress(b"again");
    assert_eq!(run(&mut ctx, &compressed, zstd::ZSTD_E_END, 16), b"again");
    assert_eq!(ctx.reset_stream(), Ok(()));
    assert_eq!(run(&mut ctx, &compressed, zstd::ZSTD_E_END, 16), b"again");

    let mut encoder = ZstdEncoderContext::new(Mode::ZstdEncode);
    let _ = run(&mut encoder, b"dropped", zstd::ZSTD_E_CONTINUE, 64);
    assert_eq!(encoder.reset_stream(), Ok(()));
    let out = run(&mut encoder, b"kept", zstd::ZSTD_E_END, 64);
    assert_eq!(decompress(&out, 16).1, b"kept");
}

#[test]
fn another_mode_refuses_work() {
    let mut out = [0; 8];
    assert_eq!(
        ZstdEncoderContext::new(Mode::BrotliEncode).work(b"x", (&mut out[..]).into()),
        Err("Mode should be ZSTD_ENCODE")
    );
    assert_eq!(
        ZstdDecoderContext::new(Mode::ZstdEncode).work(b"x", (&mut out[..]).into()),
        Err("Mode should be ZSTD_DECODE")
    );
}

#[test]
fn reports_allocations() {
    let mut encoder = ZstdEncoderContext::new(Mode::ZstdEncode);
    let encoder_before = encoder.live_bytes();
    assert!(encoder_before > 0);
    encoder.initialize(zstd::ZSTD_CONTENTSIZE_UNKNOWN).unwrap();
    let input = b"node zstd allocation".repeat(1024);
    let compressed = run(&mut encoder, &input, zstd::ZSTD_E_END, input.len() + 64);
    assert_eq!(encoder.error(), None);
    assert!(encoder.live_bytes() > encoder_before);

    let mut decoder = ZstdDecoderContext::new(Mode::ZstdDecode);
    let decoder_before = decoder.live_bytes();
    assert!(decoder_before > 0);
    decoder.initialize().unwrap();
    // Decompress in chunks so zstd allocates its streaming window buffer.
    let mut out = Vec::new();
    let mut pos = 0;
    while !decoder.is_stream_end() {
        let part = run(&mut decoder, &compressed[pos..], zstd::ZSTD_E_END, 1024);
        assert_eq!(decoder.error(), None);
        pos = compressed.len() - decoder.avail_in();
        out.extend_from_slice(&part);
    }
    assert_eq!(out, input);
    assert!(decoder.live_bytes() > decoder_before);
}

#[test]
fn nb_workers_starts_no_threads() {
    let mut ctx = ZstdEncoderContext::new(Mode::ZstdEncode);
    ctx.initialize(zstd::ZSTD_CONTENTSIZE_UNKNOWN).unwrap();
    ctx.set_params(zstd::ZSTD_C_NB_WORKERS, 8).unwrap();
    assert_eq!(ctx.error(), None);
    // Accepted, but not passed on: with no workers, zstd compresses on the calling thread.
    let cctx = ctx.cctx.as_ref().unwrap();
    assert_eq!(cctx.parameter(zstd::ZSTD_C_NB_WORKERS), 0);
}
