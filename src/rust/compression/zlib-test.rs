// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

use super::*;

fn deflate_all(input: &[u8], options: Options) -> Vec<u8> {
    let mut engine = ZlibEngine::new();
    engine.init(Direction::Compress, options).unwrap();
    let mut out = vec![0; input.len() + 128];
    let step = engine.run(input, (&mut out[..]).into(), Z_FINISH);
    assert_eq!(step.code, Z_STREAM_END);
    assert_eq!(step.consumed, input.len());
    out.truncate(step.produced);
    out
}

fn inflate_all(input: &[u8], window_bits: c_int, capacity: usize) -> (c_int, Vec<u8>) {
    let mut engine = ZlibEngine::new();
    engine
        .init(
            Direction::Decompress,
            Options::with_window_bits(window_bits),
        )
        .unwrap();
    let mut out = vec![0; capacity];
    let step = engine.run(input, (&mut out[..]).into(), Z_FINISH);
    out.truncate(step.produced);
    (step.code, out)
}

#[test]
fn round_trips_each_format() {
    let input = b"hello hello hello hello zlib".repeat(20);
    for window_bits in [15, 15 + 16, -15] {
        let compressed = deflate_all(&input, Options::with_window_bits(window_bits));
        let (code, output) = inflate_all(&compressed, window_bits, input.len());
        assert_eq!(code, Z_STREAM_END, "windowBits {window_bits}");
        assert_eq!(output, input);
    }
}

#[test]
fn automatic_header_detection_reads_gzip_and_zlib() {
    let input = b"detect me".repeat(10);
    for window_bits in [15, 15 + 16] {
        let compressed = deflate_all(&input, Options::with_window_bits(window_bits));
        let (code, output) = inflate_all(&compressed, 15 + 32, input.len());
        assert_eq!(code, Z_STREAM_END);
        assert_eq!(output, input);
    }
}

#[test]
fn reports_corrupt_input_with_message() {
    let mut engine = ZlibEngine::new();
    engine
        .init(Direction::Decompress, Options::with_window_bits(15))
        .unwrap();
    let mut out = [0; 64];
    let step = engine.run(b"not zlib data", (&mut out[..]).into(), Z_FINISH);
    assert_eq!(step.code, Z_DATA_ERROR);
    assert_eq!(engine.msg().as_deref(), Some("incorrect header check"));
    assert_eq!(error_code_name(step.code), "Z_DATA_ERROR");
}

#[test]
fn small_output_buffers_resume() {
    let input = (0..10_000u32)
        .map(|i| (i * 7 % 251) as u8)
        .collect::<Vec<_>>();
    let compressed = deflate_all(&input, Options::with_window_bits(15));
    let mut engine = ZlibEngine::new();
    engine
        .init(Direction::Decompress, Options::with_window_bits(15))
        .unwrap();
    let mut output = Vec::new();
    let mut rest = compressed.as_slice();
    loop {
        let mut chunk = [0; 100];
        let step = engine.run(rest, (&mut chunk[..]).into(), Z_NO_FLUSH);
        rest = &rest[step.consumed..];
        output.extend_from_slice(&chunk[..step.produced]);
        if step.code == Z_STREAM_END {
            break;
        }
        assert_eq!(step.code, Z_OK);
    }
    assert_eq!(output, input);
}

#[test]
fn dictionary_round_trip() {
    let dictionary = b"common words in the dictionary";
    let input = b"words in the dictionary are common";
    let mut deflate = ZlibEngine::new();
    deflate
        .init(Direction::Compress, Options::with_window_bits(15))
        .unwrap();
    assert_eq!(deflate.deflate_set_dictionary(dictionary), Z_OK);
    let mut compressed = [0; 128];
    let step = deflate.run(input, (&mut compressed[..]).into(), Z_FINISH);
    assert_eq!(step.code, Z_STREAM_END);

    let mut inflate = ZlibEngine::new();
    inflate
        .init(Direction::Decompress, Options::with_window_bits(15))
        .unwrap();
    let mut out = [0; 128];
    let first = inflate.run(
        &compressed[..step.produced],
        (&mut out[..]).into(),
        Z_FINISH,
    );
    assert_eq!(first.code, Z_NEED_DICT);
    assert_eq!(inflate.inflate_set_dictionary(dictionary), Z_OK);
    let second = inflate.run(
        &compressed[first.consumed..step.produced],
        (&mut out[..]).into(),
        Z_FINISH,
    );
    assert_eq!(second.code, Z_STREAM_END);
    assert_eq!(&out[..second.produced], input);
}

#[test]
fn params_and_reset_after_a_write() {
    let mut engine = ZlibEngine::new();
    engine
        .init(Direction::Compress, Options::with_window_bits(15))
        .unwrap();
    let mut out = [0; 64];
    let _ = engine.run(b"abc", (&mut out[..]).into(), Z_NO_FLUSH);
    let code = engine.deflate_params(9, Z_FILTERED);
    assert!(code == Z_OK || code == Z_BUF_ERROR, "{code}");
    assert_eq!(engine.reset(), Z_OK);
}

#[test]
fn accounts_allocations_until_end() {
    let mut engine = ZlibEngine::new();
    assert_eq!(engine.live_bytes(), 0);
    engine
        .init(Direction::Compress, Options::with_window_bits(15))
        .unwrap();
    assert!(engine.live_bytes() > 0);
    assert_eq!(engine.end(), Z_OK);
    assert_eq!(engine.live_bytes(), 0);
    assert_eq!(engine.end(), Z_OK);
}

#[test]
fn uninitialized_stream_refuses_work() {
    let mut engine = ZlibEngine::new();
    let mut out = [0; 4];
    assert_eq!(
        engine.run(b"x", (&mut out[..]).into(), Z_FINISH).code,
        Z_STREAM_ERROR
    );
    assert_eq!(engine.reset(), Z_STREAM_ERROR);
    assert_eq!(engine.end(), Z_OK);
}

#[test]
fn invalid_parameters_fail_init() {
    let mut engine = ZlibEngine::new();
    let options = Options {
        level: 42,
        ..Options::with_window_bits(15)
    };
    assert_eq!(
        engine.init(Direction::Compress, options),
        Err(Z_STREAM_ERROR)
    );
    assert!(!engine.is_initialized());
}

#[test]
fn crc32_matches_known_value() {
    assert_eq!(crc32(0, b"hello"), 0x3610_a686);
    assert_eq!(crc32(crc32(0, b"hel"), b"lo"), 0x3610_a686);
    assert_eq!(crc32(0, b""), 0);
}
