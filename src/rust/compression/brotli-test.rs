// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

use super::*;

fn compress(input: &[u8], quality: u32) -> Vec<u8> {
    let mut encoder = BrotliEncoder::new().unwrap();
    assert!(encoder.set_parameter(BROTLI_PARAM_QUALITY, quality));
    let mut out = vec![0; input.len() + 64];
    let step = encoder.compress(BROTLI_OPERATION_FINISH, input, (&mut out[..]).into());
    assert!(step.result);
    assert_eq!(step.consumed, input.len());
    assert!(encoder.is_finished());
    out.truncate(step.produced);
    out
}

#[test]
fn round_trip() {
    let input = b"brotli brotli brotli".repeat(50);
    for quality in [0, 5, 11] {
        let compressed = compress(&input, quality);
        let mut decoder = BrotliDecoder::new().unwrap();
        let mut out = vec![0; input.len()];
        let step = decoder.decompress(&compressed, (&mut out[..]).into());
        assert_eq!(step.result, BROTLI_DECODER_RESULT_SUCCESS);
        assert!(decoder.is_finished());
        assert_eq!(out, input);
    }
}

#[test]
fn decoder_asks_for_more_output_and_input() {
    let input = b"0123456789".repeat(100);
    let compressed = compress(&input, 5);
    let mut decoder = BrotliDecoder::new().unwrap();
    let mut out = [0; 10];
    let step = decoder.decompress(&compressed, (&mut out[..]).into());
    assert_eq!(step.result, BROTLI_DECODER_RESULT_NEEDS_MORE_OUTPUT);
    assert_eq!(step.produced, 10);

    let mut decoder = BrotliDecoder::new().unwrap();
    let mut out = vec![0; input.len()];
    let step = decoder.decompress(&compressed[..compressed.len() / 2], (&mut out[..]).into());
    assert_eq!(step.result, BROTLI_DECODER_RESULT_NEEDS_MORE_INPUT);
}

#[test]
fn decoder_reports_corrupt_input() {
    let mut decoder = BrotliDecoder::new().unwrap();
    let mut out = [0; 64];
    let step = decoder.decompress(&[0xff; 16], (&mut out[..]).into());
    assert_eq!(step.result, BROTLI_DECODER_RESULT_ERROR);
    let code = decoder.error_code();
    assert!(code < 0);
    assert!(decoder_error_string(code).starts_with("_ERROR_"));
    assert_eq!(decoder_error_string(BROTLI_DECODER_NO_ERROR), "_NO_ERROR");
}

#[test]
fn rejects_unknown_parameters() {
    let mut encoder = BrotliEncoder::new().unwrap();
    assert!(!encoder.set_parameter(1000, 1));
    let mut decoder = BrotliDecoder::new().unwrap();
    assert!(!decoder.set_parameter(1000, 1));
}

#[test]
fn allocates_through_the_allocator() {
    let mut encoder = BrotliEncoder::new().unwrap();
    let before = encoder.live_bytes();
    assert!(before > 0);
    let mut out = [0; 64];
    let _ = encoder.compress(BROTLI_OPERATION_PROCESS, b"x", (&mut out[..]).into());
    assert!(encoder.live_bytes() >= before);
    assert!(!encoder.has_more_output());
}
