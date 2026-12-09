// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

use super::*;

#[test]
fn a_udp_address_names_a_port_unless_the_system_chooses_one() {
    assert!(names_port("127.0.0.1:8080"));
    assert!(names_port("*:53"));
    assert!(names_port("[::1]:8080"));
    assert!(names_port("localhost:007"));
    // Port 0, however it is written, or none.
    assert!(!names_port("127.0.0.1:0"));
    assert!(!names_port("127.0.0.1:000"));
    assert!(!names_port("127.0.0.1"));
    assert!(!names_port("[::1]:0"));
    assert!(!names_port("[::1]"));
    // A bare IPv6 address has colons of its own.
    assert!(!names_port("::1"));
    assert!(!names_port("fe80::1:2"));
}

#[test]
fn a_jsg_errors_message_has_no_prefixes_and_no_type() {
    assert_eq!(message_of("jsg.Error: it broke"), "it broke");
    assert_eq!(message_of("jsg.TypeError: Bad: value"), "Bad: value");
    assert_eq!(message_of("remote.jsg.Error: far away"), "far away");
    assert_eq!(
        message_of("expected x == y; jsg.Error: not equal"),
        "not equal"
    );
    assert_eq!(message_of("jsg-internal.Error: hidden"), "hidden");
    assert_eq!(
        message_of("remote exception: jsg.Error: over RPC"),
        "over RPC"
    );
    assert_eq!(message_of("expected a; b; jsg.Error: deep"), "deep");
    assert_eq!(message_of("broken.reset; jsg.Error: gone"), "gone");
    // Any other description is what is left once the prefixes are peeled.
    assert_eq!(message_of("internal error"), "internal error");
    assert_eq!(message_of("remote.internal error"), "internal error");
    assert_eq!(message_of("expected a; b; c"), "c");
    assert_eq!(message_of("expected a"), "expected a");
    assert_eq!(message_of("broken.reset; internal"), "internal");
    // A JSG error counts only at the start or after the prefixes.
    assert_eq!(message_of("a; jsg.Error: b"), "a; jsg.Error: b");
}
