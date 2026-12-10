// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

use capnp::MessageSize;
use capnp::data;

use super::DEFAULT_FIRST_SEGMENT_WORDS;
use super::MAX_FIRST_SEGMENT_WORDS;
use super::RustMessage;
use super::first_segment_words_for_hint;

#[test]
fn first_segment_words_respects_hint_and_clamps() {
    assert_eq!(
        first_segment_words_for_hint(None),
        DEFAULT_FIRST_SEGMENT_WORDS
    );
    assert_eq!(
        first_segment_words_for_hint(Some(MessageSize {
            word_count: 0,
            cap_count: 0,
        })),
        1
    );
    assert_eq!(
        first_segment_words_for_hint(Some(MessageSize {
            word_count: 100,
            cap_count: 2,
        })),
        101
    );
    assert_eq!(
        first_segment_words_for_hint(Some(MessageSize {
            word_count: u64::from(MAX_FIRST_SEGMENT_WORDS) + 10,
            cap_count: 0,
        })),
        MAX_FIRST_SEGMENT_WORDS
    );
    assert_eq!(
        first_segment_words_for_hint(Some(MessageSize {
            word_count: u64::MAX,
            cap_count: 0,
        })),
        MAX_FIRST_SEGMENT_WORDS
    );
}

#[test]
fn rust_message_grows_past_default_and_honors_size_hint() -> capnp::Result<()> {
    // Without a hint, a payload larger than the default first segment spills into multiple
    // segments.
    let mut default_msg = RustMessage::default();
    let payload = vec![0xAB; (DEFAULT_FIRST_SEGMENT_WORDS as usize + 64) * 8];
    default_msg.root()?.set_as::<data::Owned>(&payload[..])?;
    assert!(default_msg.segments().all.len() > 1);

    // With a size hint matching the payload (plus 1 for the root pointer), it fits in a single
    // segment.
    let payload_words = (payload.len() / 8) as u64;
    let mut hinted_msg = RustMessage::new(Some(MessageSize {
        word_count: payload_words,
        cap_count: 0,
    }));
    hinted_msg.root()?.set_as::<data::Owned>(&payload[..])?;
    assert!(hinted_msg.segments().all.is_empty());
    assert!(!hinted_msg.segments().first.is_empty());
    Ok(())
}
