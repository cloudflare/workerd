// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

use super::*;

fn pattern(size: usize) -> Vec<u8> {
    #[expect(clippy::cast_possible_truncation, reason = "the low byte")]
    (0..size)
        .map(|i| ((i * 7 + i / 251) & 0xff) as u8)
        .collect()
}

fn drain(stage: &mut CodecStage, piece_size: usize) -> Vec<u8> {
    let mut out = Vec::new();
    let mut piece = vec![0; piece_size];
    while stage.available() > 0 {
        let n = stage.pull(&mut piece);
        assert!(n > 0);
        out.extend_from_slice(&piece[..n]);
    }
    out
}

fn compress(format: Format, data: &[u8]) -> Vec<u8> {
    let mut stage = CodecStage::new(Direction::Compress, format, false).unwrap();
    stage.push(data).unwrap();
    stage.end().unwrap();
    drain(&mut stage, 4096)
}

#[test]
fn parses_the_spec_formats() {
    assert_eq!(Format::parse("gzip"), Some(Format::Gzip));
    assert_eq!(Format::parse("deflate"), Some(Format::Deflate));
    assert_eq!(Format::parse("deflate-raw"), Some(Format::DeflateRaw));
    assert_eq!(Format::parse("brotli"), Some(Format::Brotli));
    assert_eq!(Format::parse("zstd"), None);
    assert_eq!(Format::parse("GZIP"), None);
}

#[test]
fn output_is_pulled_in_production_order_across_pump_blocks() {
    // 1 MiB inflates in 64 pump steps; pieces of 1000 bytes straddle every block boundary.
    let data = pattern(1024 * 1024);
    let compressed = compress(Format::Gzip, &data);
    assert!(compressed.len() < data.len());

    let mut stage = CodecStage::new(Direction::Decompress, Format::Gzip, true).unwrap();
    stage.push(&compressed).unwrap();
    assert_eq!(stage.available(), data.len());

    let mut out = Vec::new();
    let mut small = [0; 1000];
    for _ in 0..100 {
        assert_eq!(stage.pull(&mut small), small.len());
        out.extend_from_slice(&small);
    }
    assert_eq!(stage.available(), data.len() - out.len());

    // A destination larger than everything buffered takes the rest exactly.
    let mut rest = vec![0; 2 * data.len()];
    let n = stage.pull(&mut rest);
    assert_eq!(n, data.len() - out.len());
    out.extend_from_slice(&rest[..n]);
    assert_eq!(stage.available(), 0);
    assert_eq!(stage.pull(&mut rest), 0);

    stage.end().unwrap();
    assert_eq!(stage.available(), 0);
    assert_eq!(out, data);
}

#[test]
fn buffers_successive_pushes_and_the_flush_tail_in_order() {
    let data = pattern(300 * 1000);
    let mut compressor = CodecStage::new(Direction::Compress, Format::Deflate, false).unwrap();
    let mut compressed = Vec::new();
    for chunk in data.chunks(1000) {
        compressor.push(chunk).unwrap();
        // Pulling part of the output between pushes leaves the rest in place.
        if compressor.available() > 3 {
            let mut few = [0; 3];
            assert_eq!(compressor.pull(&mut few), 3);
            compressed.extend_from_slice(&few);
        }
    }
    compressor.end().unwrap();
    compressor.end().unwrap();
    compressed.extend(drain(&mut compressor, 7));

    let mut decompressor = CodecStage::new(Direction::Decompress, Format::Deflate, true).unwrap();
    decompressor.push(&compressed).unwrap();
    decompressor.end().unwrap();
    assert_eq!(drain(&mut decompressor, 64 * 1024), data);
}

#[test]
fn clear_drops_the_buffered_output() {
    let compressed = compress(Format::Gzip, &pattern(100 * 1024));
    let mut stage = CodecStage::new(Direction::Decompress, Format::Gzip, false).unwrap();
    stage.push(&compressed).unwrap();
    assert_eq!(stage.available(), 100 * 1024);
    stage.clear();
    assert_eq!(stage.available(), 0);
    assert_eq!(stage.pull(&mut [0; 16]), 0);
}

#[test]
fn each_zlib_format_round_trips() {
    let data = pattern(50_000);
    for format in [Format::Gzip, Format::Deflate, Format::DeflateRaw] {
        let compressed = compress(format, &data);
        let mut stage = CodecStage::new(Direction::Decompress, format, true).unwrap();
        stage.push(&compressed).unwrap();
        stage.end().unwrap();
        assert_eq!(drain(&mut stage, 4096), data, "{format:?}");
    }
}

#[test]
fn brotli_round_trips_across_pump_blocks_and_split_input() {
    let data = pattern(1024 * 1024);
    let mut compressor = CodecStage::new(Direction::Compress, Format::Brotli, false).unwrap();
    for chunk in data.chunks(10_000) {
        compressor.push(chunk).unwrap();
    }
    compressor.end().unwrap();
    compressor.end().unwrap();
    let compressed = drain(&mut compressor, 4096);
    assert!(compressed.len() < data.len());

    // Brotli gets the strict checks without the flag; a well-formed stream passes them.
    let mut decompressor = CodecStage::new(Direction::Decompress, Format::Brotli, false).unwrap();
    for chunk in compressed.chunks(333) {
        decompressor.push(chunk).unwrap();
    }
    decompressor.end().unwrap();
    assert_eq!(drain(&mut decompressor, 64 * 1024), data);
}

#[test]
fn brotli_rejects_corrupt_trailing_and_truncated_input() {
    let compressed = compress(Format::Brotli, &pattern(1000));

    let mut stage = CodecStage::new(Direction::Decompress, Format::Brotli, false).unwrap();
    assert_eq!(
        stage.push(&[0xff; 6]),
        Err(CodecError::TypeError("Decompression failed."))
    );

    let mut stage = CodecStage::new(Direction::Decompress, Format::Brotli, false).unwrap();
    let mut trailing = compressed.clone();
    trailing.push(0);
    assert_eq!(
        stage.push(&trailing),
        Err(CodecError::TypeError(
            "Trailing bytes after end of compressed data"
        ))
    );
    // The complete stream's output is still buffered ahead of the error.
    assert_eq!(stage.available(), 1000);

    let mut stage = CodecStage::new(Direction::Decompress, Format::Brotli, false).unwrap();
    stage.push(&compressed[..compressed.len() - 1]).unwrap();
    assert_eq!(
        stage.end(),
        Err(CodecError::TypeError(
            "Called close() on a decompression stream with incomplete data"
        ))
    );
}

#[test]
fn zlib_strict_checks_follow_the_flag() {
    let mut trailing = compress(Format::Gzip, b"data");
    trailing.extend(b"junk");

    let mut lenient = CodecStage::new(Direction::Decompress, Format::Gzip, false).unwrap();
    lenient.push(&trailing).unwrap();
    lenient.end().unwrap();
    assert_eq!(drain(&mut lenient, 64), b"data");

    let mut strict = CodecStage::new(Direction::Decompress, Format::Gzip, true).unwrap();
    assert_eq!(
        strict.push(&trailing),
        Err(CodecError::TypeError(
            "Trailing bytes after end of compressed data"
        ))
    );
    // The data after the end is checked again at close.
    assert_eq!(
        strict.end(),
        Err(CodecError::TypeError(
            "Trailing bytes after end of compressed data"
        ))
    );

    let truncated = compress(Format::Gzip, &pattern(10_000));
    let mut lenient = CodecStage::new(Direction::Decompress, Format::Gzip, false).unwrap();
    lenient.push(&truncated[..100]).unwrap();
    lenient.end().unwrap();
    let mut strict = CodecStage::new(Direction::Decompress, Format::Gzip, true).unwrap();
    strict.push(&truncated[..100]).unwrap();
    assert_eq!(
        strict.end(),
        Err(CodecError::TypeError(
            "Called close() on a decompression stream with incomplete data"
        ))
    );
}

#[test]
fn corrupt_zlib_input_fails_decompression() {
    let mut stage = CodecStage::new(Direction::Decompress, Format::Deflate, false).unwrap();
    assert_eq!(
        stage.push(b"not deflate"),
        Err(CodecError::TypeError("Decompression failed."))
    );
}

#[test]
fn reports_engine_allocations() {
    for format in [Format::Gzip, Format::Brotli] {
        let stage = CodecStage::new(Direction::Compress, format, false).unwrap();
        assert!(stage.live_bytes() > 0, "{format:?}");
    }
}
