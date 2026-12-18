// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

use super::*;
use crate::brotli;
use crate::node::Mode;
use crate::node_brotli::BrotliDecoderContext;
use crate::node_brotli::BrotliEncoderContext;
use crate::node_zlib::ZlibContext;
use crate::node_zstd::ZstdDecoderContext;
use crate::node_zstd::ZstdEncoderContext;
use crate::zlib;
use crate::zstd;

const MAX: usize = 128 * 1024 * 1024;

fn zlib_context(mode: Mode) -> ZlibContext {
    let mut ctx = ZlibContext::new(mode);
    ctx.initialize(-1, 15, 8, 0, None).unwrap();
    ctx.set_flush(zlib::Z_FINISH);
    ctx
}

fn input() -> Vec<u8> {
    // Compresses poorly, so the output spans several chunks.
    let mut state = 0x2545_f491_u32;
    (0..200_000)
        .map(|_| {
            state ^= state << 13;
            state ^= state >> 17;
            state ^= state << 5;
            state.to_le_bytes()[0]
        })
        .collect()
}

#[test]
fn zlib_round_trip_across_chunks() {
    let input = input();
    let compressed = process(&mut zlib_context(Mode::Gzip), &input, MAX).unwrap();
    assert!(compressed.len() > ZLIB_PERFORMANT_CHUNK_SIZE);
    let output = process(&mut zlib_context(Mode::Gunzip), &compressed, MAX).unwrap();
    assert_eq!(output, input);
}

#[test]
fn output_that_fits_exactly_is_returned() {
    let input = b"exact fit".repeat(1000);
    let compressed = process(&mut zlib_context(Mode::Deflate), &input, MAX).unwrap();
    let output = process(&mut zlib_context(Mode::Inflate), &compressed, input.len()).unwrap();
    assert_eq!(output, input);
}

#[test]
fn output_past_the_maximum_is_too_large() {
    let input = b"too large".repeat(1000);
    let compressed = process(&mut zlib_context(Mode::Deflate), &input, MAX).unwrap();
    assert_eq!(
        process(
            &mut zlib_context(Mode::Inflate),
            &compressed,
            input.len() - 1
        ),
        Err(OneShotError::TooLarge(input.len() - 1))
    );
}

#[test]
fn context_errors_are_returned() {
    let error = process(&mut zlib_context(Mode::Inflate), b"garbage", MAX).unwrap_err();
    let OneShotError::Compression(error) = error else {
        panic!("{error:?}");
    };
    assert_eq!(error.code, "Z_DATA_ERROR");
}

#[test]
fn empty_input() {
    let compressed = process(&mut zlib_context(Mode::Deflate), b"", MAX).unwrap();
    assert_eq!(
        process(&mut zlib_context(Mode::Inflate), &compressed, MAX).unwrap(),
        b""
    );
}

#[test]
fn brotli_round_trip() {
    let input = input();
    let mut encoder = BrotliEncoderContext::new(Mode::BrotliEncode);
    encoder.set_flush(brotli::BROTLI_OPERATION_FINISH);
    let compressed = process(&mut encoder, &input, MAX).unwrap();
    let mut decoder = BrotliDecoderContext::new(Mode::BrotliDecode);
    decoder.set_flush(brotli::BROTLI_OPERATION_FINISH);
    assert_eq!(
        process(&mut decoder, &compressed, input.len()).unwrap(),
        input
    );
}

#[test]
fn zstd_round_trip_with_exact_maximum() {
    let input = input();
    let mut encoder = ZstdEncoderContext::new(Mode::ZstdEncode);
    encoder.set_flush(zstd::ZSTD_E_END);
    let compressed = process(&mut encoder, &input, MAX).unwrap();
    let mut decoder = ZstdDecoderContext::new(Mode::ZstdDecode);
    decoder.set_flush(zstd::ZSTD_E_END);
    assert_eq!(
        process(&mut decoder, &compressed, input.len()).unwrap(),
        input
    );

    let mut decoder = ZstdDecoderContext::new(Mode::ZstdDecode);
    decoder.set_flush(zstd::ZSTD_E_END);
    assert_eq!(
        process(&mut decoder, &compressed, input.len() - 1),
        Err(OneShotError::TooLarge(input.len() - 1))
    );
}

#[test]
fn refusal_is_returned() {
    let mut ctx = BrotliEncoderContext::new(Mode::Deflate);
    assert_eq!(
        process(&mut ctx, b"x", MAX),
        Err(OneShotError::Refused("Mode should be BROTLI_ENCODE"))
    );
}
