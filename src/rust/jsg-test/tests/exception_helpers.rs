// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

//! Rust JSG's functions for the description of a failure, which reimplement C++ JSG's, checked
//! against the C++ functions themselves on the same descriptions, and composed as
//! `JsRpcTargetBase::call()` composes them.

use cxx::KjError;
use cxx::KjException;
use cxx::KjExceptionType;

use crate::ffi;

/// The descriptions checked: tunneled or not, with each prefix C++ peels, nested or not, ended by
/// a delimiter or not, and bytes that aren't UTF-8.
const DESCRIPTIONS: &[&[u8]] = &[
    b"",
    b"internal",
    b"jsg.TypeError: m",
    b"jsg.Error",
    b"jsg.",
    b"jsg-internal.Error: m",
    b"jsg-internal.",
    b"worker_do_not_log; jsg.Error: m",
    // Cap'n Proto RPC's prefixes, and `remote.`.
    b"remote exception: jsg.Error: m",
    b"remote exception: remote exception: jsg.Error: m",
    b"remote exception: remote exception: remote.jsg.Error: m",
    b"remote exception: remote.jsg.Error: m",
    b"remote exception: jsg-internal.Error: m",
    b"remote exception: internal",
    b"remote exception: ",
    b"remote exception:jsg.Error: m",
    b"remote.jsg.Error: m",
    b"remote.remote.jsg.Error: m",
    b"remote.remote exception: jsg.Error: m",
    b"remote.jsg-internal.Error: m",
    b"remote.",
    b"remote.internal",
    // `annotateBroken()`'s prefixes, ended by a delimiter or not.
    b"broken.inputGateBroken; jsg.Error: m",
    b"broken.inputGateBroken; jsg-internal.Error: m",
    b"broken.inputGateBroken; internal",
    b"broken.inputGateBroken; ",
    b"broken.inputGateBroken",
    b"broken.inputGateBroken;jsg.Error: m",
    b"broken.outputGateBroken; jsg.Error: m",
    b"broken.foo",
    b"broken.x; ",
    b"remote.broken.foo",
    b"broken.inputGateBroken; broken.outputGateBroken",
    b"broken.inputGateBroken; broken.outputGateBroken; jsg.Error: m",
    b"remote exception: broken.inputGateBroken; jsg-internal.Error: m",
    b"remote exception: remote exception: broken.inputGateBroken; jsg.Error: m",
    b"remote.broken.inputGateBroken; jsg.Error: m",
    b"remote exception: remote.broken.inputGateBroken; jsg.Error: m",
    b"broken.x; expected y; jsg.Error: m",
    // Failed `KJ_REQUIRE`s.
    b"expected x; jsg.RangeError: m",
    b"expected a; expected b; jsg.Error: m",
    b"expected x; jsg-internal.Error: m",
    b"expected x; jsg.Foo; jsg.Error: m",
    b"expected x; jsg-internal.Foo; jsg.Error: m",
    b"expected x; no tag",
    b"expected x",
    b"expected x; ",
    b"expected x; broken.inputGateBroken; jsg.Error: m",
    b"remote exception: expected x; jsg.Error: m",
    b"remote.expected x; jsg.Error: m",
    // Text that only looks like a prefix.
    b"jsg.Error: broken.inputGateBroken; m",
    b"internal; jsg.Error: m",
    b";",
    b"; ",
    // Bytes that aren't UTF-8, and embedded NULs.
    b"\0jsg.Error: m",
    b"jsg.Error: before\0after\xff",
    b"\xff\xfe",
    b"broken.\xff; jsg.Error: m",
    b"expected \xff; jsg.Error: m",
    b"remote exception: \0",
    b"remote.\xffjsg.Error: m",
];

/// The ids annotated with, `None` for none.
const DURABLE_OBJECT_IDS: [Option<&str>; 3] = [None, Some("abc123"), Some("")];

fn exception(description: &[u8]) -> KjException {
    let mut exception: KjException =
        KjError::new(KjExceptionType::Overloaded, String::new()).into();
    exception.set_description(description);
    exception.set_detail(7, b"kept");
    exception
}

fn case(description: &[u8]) -> String {
    description.escape_ascii().to_string()
}

fn assert_same_exception(rust: &KjException, cpp: &KjException, case: &str) {
    assert_eq!(rust.description_bytes(), cpp.description_bytes(), "{case}");
    assert_eq!(rust.details(), cpp.details(), "{case}");
    assert_eq!(rust.r#type(), cpp.r#type(), "{case}");
}

#[test]
fn is_tunneled_exception_matches_cpp() {
    for &description in DESCRIPTIONS {
        assert_eq!(
            jsg::is_tunneled_exception(description),
            ffi::cpp_is_tunneled_exception(description),
            "{}",
            case(description)
        );
    }
}

#[test]
fn strip_remote_exception_prefix_matches_cpp() {
    for &description in DESCRIPTIONS {
        assert_eq!(
            jsg::strip_remote_exception_prefix(description),
            ffi::cpp_strip_remote_exception_prefix(description).as_slice(),
            "{}",
            case(description)
        );
    }
}

#[test]
fn is_exception_from_input_gate_broken_matches_cpp() {
    for &description in DESCRIPTIONS {
        assert_eq!(
            jsg::is_exception_from_input_gate_broken(description),
            ffi::cpp_is_exception_from_input_gate_broken(description),
            "{}",
            case(description)
        );
    }
}

#[test]
fn add_remote_exception_prefix_if_tunneled_matches_cpp() {
    for &description in DESCRIPTIONS {
        let mut rust = exception(description);
        jsg::add_remote_exception_prefix_if_tunneled(&mut rust);
        let cpp = ffi::cpp_add_remote_exception_prefix_if_tunneled(exception(description));
        assert_same_exception(&rust, &cpp, &case(description));
    }
}

#[test]
fn maybe_add_durable_object_id_matches_cpp() {
    for &description in DESCRIPTIONS {
        for id in DURABLE_OBJECT_IDS {
            let mut rust = exception(description);
            jsg::maybe_add_durable_object_id(&mut rust, id);
            let cpp = ffi::cpp_maybe_add_durable_object_id(
                exception(description),
                id.is_some(),
                id.unwrap_or_default(),
            );
            assert_same_exception(&rust, &cpp, &format!("{}, {id:?}", case(description)));
        }
    }
}

/// The failure of a call `JsRpcTargetBase::call()` served: the id, then the `remote.` prefix.
#[test]
fn annotating_a_call_failure_matches_cpp() {
    for &description in DESCRIPTIONS {
        for id in DURABLE_OBJECT_IDS {
            let mut rust = exception(description);
            jsg::maybe_add_durable_object_id(&mut rust, id);
            jsg::add_remote_exception_prefix_if_tunneled(&mut rust);
            let cpp = ffi::cpp_add_remote_exception_prefix_if_tunneled(
                ffi::cpp_maybe_add_durable_object_id(
                    exception(description),
                    id.is_some(),
                    id.unwrap_or_default(),
                ),
            );
            assert_same_exception(&rust, &cpp, &format!("{}, {id:?}", case(description)));
        }
    }
}

#[test]
fn cpp_reads_the_durable_object_id() {
    let mut exception = exception(b"jsg.Error: m");
    jsg::maybe_add_durable_object_id(&mut exception, Some("abc123"));
    assert_eq!(ffi::cpp_durable_object_id(exception).unwrap(), "abc123");
}
