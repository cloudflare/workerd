// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

use super::*;

/// A custom section named `name` holding `payload`.
fn custom_section(name: &str, payload: &[u8]) -> Vec<u8> {
    let mut body = vec![u8::try_from(name.len()).unwrap()];
    body.extend_from_slice(name.as_bytes());
    body.extend_from_slice(payload);
    let mut section = vec![0];
    push_leb128(&mut section, body.len());
    section.extend(body);
    section
}

/// A module with an empty code section and `sections` around it.
pub fn module(before_code: &[u8], after_code: &[u8]) -> Vec<u8> {
    let mut wasm = b"\0asm\x01\0\0\0".to_vec();
    wasm.extend_from_slice(before_code);
    wasm.extend_from_slice(&[10, 1, 0]);
    wasm.extend_from_slice(after_code);
    wasm
}

/// A `sourceMappingURL` section holding `url`.
pub fn source_mapping_url(url: &str) -> Vec<u8> {
    let mut payload = Vec::new();
    push_leb128(&mut payload, url.len());
    payload.extend_from_slice(url.as_bytes());
    custom_section("sourceMappingURL", &payload)
}

#[cfg(unix)]
#[test]
fn a_relative_source_map_url_is_resolved_against_the_wasm_file() {
    let file = Path::new("/home/me/my app/build/index_bg.wasm");
    let name = custom_section("name", b"\0\x01x");
    let rewritten = |url: &str| {
        with_absolute_source_map_url(
            &module(&[], &[source_mapping_url(url), name.clone()].concat()),
            file,
        )
    };
    // 128 bytes and more take a second byte of length.
    let long = "m".repeat(200);
    for (url, expected) in [
        (
            "index_bg.wasm.map",
            "file:///home/me/my%20app/build/index_bg.wasm.map",
        ),
        (
            "../maps/a b#1.map",
            "file:///home/me/my%20app/maps/a%20b#1.map",
        ),
        (&long, &format!("file:///home/me/my%20app/build/{long}")),
    ] {
        assert_eq!(
            rewritten(url),
            Some(module(
                &[],
                &[source_mapping_url(expected), name.clone()].concat()
            ))
        );
    }
    for url in [
        "http://localhost/a.map",
        "file:///a.map",
        "data:application/json,{}",
    ] {
        assert_eq!(rewritten(url), None, "{url}");
    }
    // Before the code section, moving the code would break the map's columns.
    let before = module(&source_mapping_url("index_bg.wasm.map"), &[]);
    assert_eq!(with_absolute_source_map_url(&before, file), None);
    assert_eq!(
        with_absolute_source_map_url(&module(&[], &name), file),
        None
    );
    assert_eq!(with_absolute_source_map_url(b"not wasm", file), None);
}
