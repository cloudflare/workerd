// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

use super::*;

#[test]
fn tail_starts_after_the_offset() {
    let mut bytes = [0u8; 8];
    let start = bytes.as_mut_ptr();
    let mut output = Output::from(&mut bytes[..]);
    let mut tail = output.tail(3);
    assert_eq!(tail.len(), 5);
    assert_eq!(tail.as_mut_ptr(), start.wrapping_add(3));
    assert!(output.tail(8).is_empty());
}

#[test]
#[should_panic(expected = "output offset past the end")]
fn tail_past_the_end_panics() {
    let mut bytes = [MaybeUninit::<u8>::uninit(); 4];
    let mut output = Output::from(&mut bytes[..]);
    let _ = output.tail(5);
}
