// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

use super::*;

#[test]
fn zlib_modes_round_trip_their_numbers() {
    for mode in [
        Mode::Deflate,
        Mode::Inflate,
        Mode::Gzip,
        Mode::Gunzip,
        Mode::DeflateRaw,
        Mode::InflateRaw,
        Mode::Unzip,
    ] {
        assert_eq!(Mode::zlib_from_u8(mode as u8), Some(mode));
    }
    for value in [0, 8, 9, 10, 11, 12, 255] {
        assert_eq!(Mode::zlib_from_u8(value), None);
    }
}

#[test]
fn every_mode_round_trips_its_number() {
    for value in 0..=11 {
        assert_eq!(Mode::from_u8(value).map(|mode| mode as u8), Some(value));
    }
    for value in [12, 255] {
        assert_eq!(Mode::from_u8(value), None);
    }
}
