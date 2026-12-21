// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

use super::*;

fn compress(input: &[u8]) -> Vec<u8> {
    let mut cctx = ZstdCompressor::new().unwrap();
    let mut out = vec![0; input.len() + 64];
    let step = cctx.compress(input, (&mut out[..]).into(), ZSTD_E_END);
    assert!(!step.result.is_error());
    assert_eq!(step.result.value(), 0);
    out.truncate(step.produced);
    out
}

#[test]
fn round_trip() {
    let input = b"zstd zstd zstd".repeat(100);
    let compressed = compress(&input);
    assert_eq!(&compressed[..4], &ZSTD_MAGICNUMBER.to_le_bytes());
    let mut dctx = ZstdDecompressor::new().unwrap();
    let mut out = vec![0; input.len()];
    let step = dctx.decompress(&compressed, (&mut out[..]).into());
    assert_eq!(step.result.value(), 0);
    assert_eq!(step.consumed, compressed.len());
    assert_eq!(out, input);
}

#[test]
fn reports_errors() {
    let mut dctx = ZstdDecompressor::new().unwrap();
    let mut out = [0; 64];
    let step = dctx.decompress(b"not a zstd frame", (&mut out[..]).into());
    assert!(step.result.is_error());
    assert_ne!(step.result.error_code(), 0);
    assert_eq!(step.result.error_name(), "Unknown frame descriptor");
    assert_eq!(
        error_string(step.result.error_code()),
        "Unknown frame descriptor"
    );
    assert_eq!(error_string(0), "No error detected");
}

#[test]
fn parameters() {
    let mut cctx = ZstdCompressor::new().unwrap();
    assert!(!cctx.set_parameter(ZSTD_C_COMPRESSION_LEVEL, 19).is_error());
    assert!(cctx.set_parameter(ZSTD_C_WINDOW_LOG, 1000).is_error());
    assert!(!cctx.set_pledged_src_size(5).is_error());
    assert!(!cctx.reset_session().is_error());
    assert!(cctx.live_bytes() > 0);

    let mut dctx = ZstdDecompressor::new().unwrap();
    assert!(!dctx.set_parameter(ZSTD_D_WINDOW_LOG_MAX, 20).is_error());
    assert!(!dctx.reset_session().is_error());
    assert!(dctx.live_bytes() > 0);
}

#[test]
fn allocates_through_the_allocator() {
    let mut cctx = ZstdCompressor::new().unwrap();
    let before = cctx.live_bytes();
    assert!(before > 0);
    assert!(!cctx.set_parameter(ZSTD_C_WINDOW_LOG, 20).is_error());
    let input = b"zstd workspace allocation".repeat(4096);
    let mut compressed = vec![0; input.len() + 64];
    let step = cctx.compress(&input, (&mut compressed[..]).into(), ZSTD_E_END);
    assert!(!step.result.is_error());
    assert_eq!(step.result.value(), 0);
    compressed.truncate(step.produced);
    assert!(cctx.live_bytes() > before);
    assert!(cctx.live_bytes() > 1024 * 1024);

    let mut dctx = ZstdDecompressor::new().unwrap();
    let dctx_before = dctx.live_bytes();
    assert!(dctx_before > 0);
    // Decompress with a small output buffer so zstd allocates its streaming window buffer.
    let mut out = Vec::new();
    let mut chunk = [0; 1024];
    let mut pos = 0;
    loop {
        let step = dctx.decompress(&compressed[pos..], (&mut chunk[..]).into());
        assert!(!step.result.is_error());
        pos += step.consumed;
        out.extend_from_slice(&chunk[..step.produced]);
        if step.result.value() == 0 {
            break;
        }
    }
    assert_eq!(out, input);
    assert!(dctx.live_bytes() > dctx_before);
}
