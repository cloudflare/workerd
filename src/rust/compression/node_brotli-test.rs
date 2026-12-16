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
    let mut ctx = BrotliEncoderContext::new(Mode::BrotliEncode);
    let out = run(
        &mut ctx,
        input,
        brotli::BROTLI_OPERATION_FINISH,
        input.len() + 64,
    );
    assert_eq!(ctx.error(), None);
    assert!(ctx.is_stream_end());
    out
}

#[test]
fn round_trip() {
    let input = b"node brotli context".repeat(40);
    let compressed = compress(&input);
    let mut ctx = BrotliDecoderContext::new(Mode::BrotliDecode);
    assert_eq!(
        run(
            &mut ctx,
            &compressed,
            brotli::BROTLI_OPERATION_FINISH,
            input.len()
        ),
        input
    );
    assert_eq!(ctx.error(), None);
    assert!(ctx.is_stream_end());
}

#[test]
fn params() {
    let mut ctx = BrotliEncoderContext::new(Mode::BrotliEncode);
    assert_eq!(ctx.set_params(brotli::BROTLI_PARAM_QUALITY, 3), Ok(()));
    assert_eq!(
        ctx.set_params(brotli::BROTLI_PARAM_QUALITY + 1000, 3),
        Err(CompressionError::new(
            "Setting parameter failed",
            "ERR_BROTLI_PARAM_SET_FAILED",
            -1
        ))
    );
    let mut ctx = BrotliDecoderContext::new(Mode::BrotliDecode);
    assert!(ctx.set_params(1000, 1).is_err());
}

#[test]
fn corrupt_input_is_reported_until_the_context_is_dropped() {
    let mut ctx = BrotliDecoderContext::new(Mode::BrotliDecode);
    let _ = run(&mut ctx, &[0xff; 16], brotli::BROTLI_OPERATION_FINISH, 64);
    let error = ctx.error().unwrap();
    assert_eq!(error.message, "Compression failed");
    assert!(error.code.starts_with("ERR__ERROR_"), "{}", error.code);
    assert_eq!(error.errno, -1);
    assert_eq!(ctx.reset_stream(), Ok(()));
    assert_eq!(ctx.error(), Some(error));
}

#[test]
fn truncated_input_is_unexpected_end_of_file() {
    let input = b"truncated".repeat(100);
    let compressed = compress(&input);
    let mut ctx = BrotliDecoderContext::new(Mode::BrotliDecode);
    let _ = run(
        &mut ctx,
        &compressed[..compressed.len() / 2],
        brotli::BROTLI_OPERATION_FINISH,
        input.len(),
    );
    assert_eq!(
        ctx.error(),
        Some(CompressionError::new(
            "Unexpected end of file",
            "Z_BUF_ERROR",
            zlib::Z_BUF_ERROR
        ))
    );
    assert!(!ctx.is_stream_end());
}

#[test]
fn encoder_failure_is_compression_failed() {
    let mut ctx = BrotliEncoderContext::new(Mode::BrotliEncode);
    // brotli emits at most 16 MiB of metadata at once.
    let _ = run(
        &mut ctx,
        &vec![0; (1 << 24) + 1],
        brotli::BROTLI_OPERATION_EMIT_METADATA,
        64,
    );
    assert_eq!(
        ctx.error(),
        Some(CompressionError::new(
            "Compression failed",
            "ERR_BROTLI_COMPRESSION_FAILED",
            -1
        ))
    );
}

#[test]
fn reset_starts_a_new_stream() {
    let mut ctx = BrotliEncoderContext::new(Mode::BrotliEncode);
    let _ = run(&mut ctx, b"discarded", brotli::BROTLI_OPERATION_PROCESS, 64);
    assert_eq!(ctx.reset_stream(), Ok(()));
    let out = run(&mut ctx, b"kept", brotli::BROTLI_OPERATION_FINISH, 64);
    let mut decoder = BrotliDecoderContext::new(Mode::BrotliDecode);
    assert_eq!(
        run(&mut decoder, &out, brotli::BROTLI_OPERATION_FINISH, 64),
        b"kept"
    );
}

#[test]
fn another_mode_refuses_work() {
    let mut out = [0; 8];
    assert_eq!(
        BrotliEncoderContext::new(Mode::Deflate).work(b"x", (&mut out[..]).into()),
        Err("Mode should be BROTLI_ENCODE")
    );
    assert_eq!(
        BrotliDecoderContext::new(Mode::BrotliEncode).work(b"x", (&mut out[..]).into()),
        Err("Mode should have been BROTLI_DECODE")
    );
}

#[test]
fn reports_allocations() {
    assert!(BrotliEncoderContext::new(Mode::BrotliEncode).live_bytes() > 0);
    assert!(BrotliDecoderContext::new(Mode::BrotliDecode).live_bytes() > 0);
}
