// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

use std::panic::AssertUnwindSafe;
use std::panic::catch_unwind;

use super::*;

fn read_nothing<'s>(
    _lock: &mut Lock<'s>,
    _tag: u32,
    _deserializer: &mut Deserializer<'_>,
) -> Result<v8::Local<'s, v8::Value>, Error> {
    unreachable!("the tests only register readers")
}

fn reader<T: 'static>(replaces_cpp: bool) -> Reader {
    Reader {
        type_id: TypeId::of::<T>(),
        type_name: std::any::type_name::<T>(),
        read: read_nothing,
        replaces_cpp,
    }
}

fn tags_of(readers: &BTreeMap<u32, Reader>) -> Vec<(u32, &'static str)> {
    readers
        .iter()
        .map(|(tag, reader)| (*tag, reader.type_name))
        .collect()
}

fn with(registrations: &[(&[u32], Reader)]) -> BTreeMap<u32, Reader> {
    let mut readers = BTreeMap::new();
    for (tags, reader) in registrations {
        add_reader(&mut readers, tags.iter().copied(), *reader);
    }
    readers
}

#[test]
fn a_reader_is_registered_for_each_of_its_tags() {
    let mut readers = with(&[(&[7, 3], reader::<u8>(false))]);
    assert_eq!(tags_of(&readers), [(3, "u8"), (7, "u8")]);
    add_reader(&mut readers, [9].into_iter(), reader::<u16>(false));
    assert_eq!(tags_of(&readers), [(3, "u8"), (7, "u8"), (9, "u16")]);
}

#[test]
fn registering_a_type_again_changes_nothing() {
    let mut readers = with(&[(&[7, 3], reader::<u8>(false))]);
    assert!(!adds_reader(
        &readers,
        [7, 3].into_iter(),
        reader::<u8>(false)
    ));
    // A tag added to the type's old ones is added.
    assert!(adds_reader(
        &readers,
        [7, 3, 1].into_iter(),
        reader::<u8>(false)
    ));
    add_reader(&mut readers, [7, 3, 1].into_iter(), reader::<u8>(false));
    assert_eq!(tags_of(&readers), [(1, "u8"), (3, "u8"), (7, "u8")]);
}

#[test]
fn a_tag_of_another_type_panics_before_any_tag_is_added() {
    let mut readers = with(&[(&[3], reader::<u8>(false))]);
    // The new tag comes first, and is checked with the others before it is added.
    let result = catch_unwind(AssertUnwindSafe(|| {
        add_reader(&mut readers, [5, 3].into_iter(), reader::<u16>(false));
    }));
    let message = *result.unwrap_err().downcast::<String>().unwrap();
    assert_eq!(
        message,
        "serialization tag 3 is registered for both u8 and u16"
    );
    assert_eq!(tags_of(&readers), [(3, "u8")]);
}

#[test]
fn a_type_registered_both_ways_panics() {
    let readers = with(&[(&[3], reader::<u8>(false))]);
    let result = catch_unwind(AssertUnwindSafe(|| {
        adds_reader(&readers, [3].into_iter(), reader::<u8>(true))
    }));
    let message = *result.unwrap_err().downcast::<String>().unwrap();
    assert_eq!(
        message,
        "u8 is registered both to replace C++ readers and not to"
    );
}

#[test]
fn only_readers_that_do_not_replace_cpp_conflict_with_it() {
    let readers = with(&[(&[3], reader::<u8>(true)), (&[5, 4], reader::<u16>(false))]);
    // C++ reads 3 and 5, and nothing else.
    let cpp_reads = |tag| tag == 3 || tag == 5;
    assert_eq!(cpp_conflict(&readers, cpp_reads), Some((5, "u16")));
    assert_eq!(cpp_conflict(&readers, |tag| tag == 3), None);
    assert_eq!(cpp_conflict(&readers, |_| false), None);
}

#[test]
fn a_tag_named_twice_is_repeated() {
    assert!(!any_repeated(1000, &[]));
    assert!(!any_repeated(1000, &[999, 998]));
    assert!(any_repeated(1000, &[999, 1000]));
    assert!(any_repeated(1000, &[999, 998, 999]));
}

#[test]
fn the_tags_cpp_jsg_reads_itself_are_reserved() {
    for tag in RESERVED_TAGS {
        assert!(is_reserved(tag));
    }
    assert!(!is_reserved(1));
    assert!(!is_reserved(1000));
    assert!(any_reserved(&[1000, 23]));
    assert!(!any_reserved(&[1000, 999]));
    assert!(!any_reserved(&[]));
}
