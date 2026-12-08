// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

use cxx::KjError;
use cxx::KjException;
use cxx::KjExceptionType;

use super::WORKER_REQUEST_DELIVERED_DETAIL_ID as DELIVERED_DETAIL_ID;
use super::mark_as_delivered;

/// Some other detail, which marking must keep.
const OTHER_DETAIL_ID: u64 = 0x1234_5678_9abc_def0;

fn details(exception: &KjException) -> Vec<(u64, Vec<u8>)> {
    exception.details().unwrap_or_default()
}

#[test]
fn marking_adds_an_empty_delivered_detail() {
    let exception: KjException = KjError::new(KjExceptionType::Failed, "boom".to_owned()).into();
    assert!(details(&exception).is_empty());

    let marked = mark_as_delivered(exception);

    assert_eq!(details(&marked), [(DELIVERED_DETAIL_ID, Vec::new())]);
}

#[test]
fn marking_twice_adds_the_detail_once() {
    let exception: KjException = KjError::new(KjExceptionType::Failed, "boom".to_owned()).into();

    let marked = mark_as_delivered(mark_as_delivered(exception));

    assert_eq!(details(&marked), [(DELIVERED_DETAIL_ID, Vec::new())]);
}

#[test]
fn marking_keeps_the_rest_of_the_exception() {
    let exception: KjException = KjError::new(KjExceptionType::Overloaded, "boom".to_owned())
        .with_location("somewhere.c++".to_owned(), 42)
        .with_details(vec![(OTHER_DETAIL_ID, vec![1, 2, 3])])
        .into();

    let marked = mark_as_delivered(exception);

    assert_eq!(marked.r#type(), KjExceptionType::Overloaded);
    assert_eq!(marked.what(), "boom");
    assert_eq!(marked.file().to_str(), Ok("somewhere.c++"));
    assert_eq!(marked.line(), 42);
    let mut details = details(&marked);
    details.sort_unstable();
    assert_eq!(
        details,
        [
            (OTHER_DETAIL_ID, vec![1, 2, 3]),
            (DELIVERED_DETAIL_ID, Vec::new())
        ]
    );
}
