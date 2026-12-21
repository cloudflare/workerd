// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

use cxx::KjError;
use cxx::KjExceptionType;

use super::*;

fn exception(description: &str) -> KjException {
    KjError::new(KjExceptionType::Failed, description.to_owned()).into()
}

#[test]
fn is_tunneled_exception_reads_the_prefixes() {
    for description in [
        "jsg.TypeError: m",
        "remote.jsg.Error: m",
        "remote exception: remote exception: jsg.Error: m",
        "expected x; jsg.Error: m",
        "broken.inputGateBroken; jsg.Error: m",
        "remote.broken.outputGateBroken; jsg.Error: m",
        "jsg.Error: before\0after",
    ] {
        assert!(
            is_tunneled_exception(description.as_bytes()),
            "{description}"
        );
    }
    for description in [
        "",
        "internal",
        "jsg-internal.Error: m",
        "broken.inputGateBroken; jsg-internal.Error: m",
        "broken.inputGateBroken",
        "\0jsg.Error: m",
    ] {
        assert!(
            !is_tunneled_exception(description.as_bytes()),
            "{description}"
        );
    }
}

#[test]
fn find_tunneled_error_reads_str_and_bytes_alike() {
    for description in [
        "jsg.Error: m",
        "remote exception: remote.remote.jsg.Error: m",
        "expected a; expected b; jsg.Error: m",
        "expected a; no tag",
        "expected a",
        "broken.inputGateBroken; broken.outputGateBroken; jsg.Error: m",
        "broken.inputGateBroken",
        "broken.inputGateBroken; broken.outputGateBroken",
        "",
    ] {
        let from_str = find_tunneled_error(description, |text: &str| {
            text.starts_with("jsg.").then_some(text.len())
        })
        .map_err(str::as_bytes);
        let from_bytes = find_tunneled_error(description.as_bytes(), |text: &[u8]| {
            text.starts_with(b"jsg.").then_some(text.len())
        });
        assert_eq!(from_str, from_bytes, "{description}");
    }
}

#[test]
fn find_tunneled_error_returns_what_follows_the_prefixes() {
    let rest = |description: &'static str| {
        find_tunneled_error(description, |_: &str| None::<()>).unwrap_err()
    };
    assert_eq!(rest("remote exception: remote.internal"), "internal");
    assert_eq!(rest("expected a; expected b; failed"), "failed");
    assert_eq!(rest("expected a"), "expected a");
    assert_eq!(rest("broken.x; broken.y; failed"), "failed");
    assert_eq!(rest("broken.x; broken.y"), "broken.y");
}

#[test]
fn strip_remote_exception_prefix_strips_every_rpc_prefix() {
    let cases: [(&[u8], &[u8]); 5] = [
        (b"remote exception: jsg.Error: m", b"jsg.Error: m"),
        (
            b"remote exception: remote exception: remote.jsg.Error: m",
            b"remote.jsg.Error: m",
        ),
        (b"remote.jsg.Error: m", b"remote.jsg.Error: m"),
        (b"remote exception: ", b""),
        (b"remote exception:\xff", b"remote exception:\xff"),
    ];
    for (description, stripped) in cases {
        assert_eq!(strip_remote_exception_prefix(description), stripped);
    }
}

#[test]
fn is_exception_from_input_gate_broken_reads_the_brokenness() {
    for description in [
        "broken.inputGateBroken; jsg.Error: m",
        "remote exception: broken.inputGateBroken; jsg-internal.Error: m",
    ] {
        assert!(
            is_exception_from_input_gate_broken(description.as_bytes()),
            "{description}"
        );
    }
    // C++ strips only `remote exception: `, so a `remote.` before the brokenness hides it.
    for description in [
        "remote.broken.inputGateBroken; jsg.Error: m",
        "broken.outputGateBroken; jsg.Error: m",
        "jsg.Error: broken.inputGateBroken; m",
        "broken.inputGateBroken",
    ] {
        assert!(
            !is_exception_from_input_gate_broken(description.as_bytes()),
            "{description}"
        );
    }
}

#[test]
fn add_remote_exception_prefix_if_tunneled_marks_a_tunneled_exception() {
    let cases = [
        ("jsg.TypeError: m", "remote.jsg.TypeError: m"),
        (
            "remote exception: remote exception: jsg.Error: m",
            "remote.jsg.Error: m",
        ),
        (
            "broken.inputGateBroken; jsg.Error: m",
            "remote.broken.inputGateBroken; jsg.Error: m",
        ),
        // Already marked: kept as it is, with its RPC prefix.
        (
            "remote exception: remote.jsg.Error: m",
            "remote exception: remote.jsg.Error: m",
        ),
        // Not tunneled: kept as it is.
        ("internal", "internal"),
        (
            "remote exception: jsg-internal.Error: m",
            "remote exception: jsg-internal.Error: m",
        ),
    ];
    for (description, annotated) in cases {
        let mut exception = exception(description);
        add_remote_exception_prefix_if_tunneled(&mut exception);
        assert_eq!(exception.what(), annotated);
    }
}

#[test]
fn add_remote_exception_prefix_if_tunneled_keeps_the_rest() {
    let mut exception: KjException =
        KjError::new(KjExceptionType::Overloaded, String::new()).into();
    exception.set_description(b"jsg.Error: \0\xff");
    exception.set_detail(7, b"kept");
    add_remote_exception_prefix_if_tunneled(&mut exception);
    assert_eq!(exception.description_bytes(), b"remote.jsg.Error: \0\xff");
    assert_eq!(exception.detail(7), Some(&b"kept"[..]));
    assert_eq!(exception.r#type(), KjExceptionType::Overloaded);
}

#[test]
fn add_durable_object_id_sets_the_detail() {
    let mut exception = exception("jsg.Error: m");
    let id = ffi::durable_object_exception_metadata_detail_id();
    add_durable_object_id(&mut exception, "first");
    add_durable_object_id(&mut exception, "abc123");
    assert_eq!(exception.detail(id), Some(&b"abc123"[..]));
    assert_eq!(exception.details().map(|details| details.len()), Some(1));
    assert_eq!(exception.what(), "jsg.Error: m");
}

#[test]
fn maybe_add_durable_object_id_skips_a_broken_input_gate() {
    let id = ffi::durable_object_exception_metadata_detail_id();
    let mut failure = exception("jsg.Error: m");
    maybe_add_durable_object_id(&mut failure, None);
    assert_eq!(failure.detail(id), None);
    maybe_add_durable_object_id(&mut failure, Some("abc123"));
    assert_eq!(failure.detail(id), Some(&b"abc123"[..]));

    let mut broken = exception("remote exception: broken.inputGateBroken; jsg.Error: m");
    maybe_add_durable_object_id(&mut broken, Some("abc123"));
    assert_eq!(broken.detail(id), None);
}
