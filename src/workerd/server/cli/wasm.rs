// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

//! Rewrites a WebAssembly module's `sourceMappingURL` custom section, for `DevTools`.

use std::path::Path;

/// `wasm`, read from `file`, with its relative `sourceMappingURL` resolved against `file`. The
/// inspector reports the module's script under its name in the bundle, against which `DevTools`
/// cannot find the map. Only a section after the code section is replaced: the map's columns are
/// offsets into the module, which must not move. `None` if there is no such section or its URL is
/// absolute. A Worker sees the new URL in `WebAssembly.Module.customSections()`.
pub fn with_absolute_source_map_url(wasm: &[u8], file: &Path) -> Option<Vec<u8>> {
    // The section's name, after its length.
    const NAME: &[u8] = b"\x10sourceMappingURL";
    const CODE: u8 = 10;
    if !wasm.starts_with(b"\0asm") {
        return None;
    }
    let mut at = 8;
    let mut after_code = false;
    while at < wasm.len() {
        let id = wasm[at];
        let (size, payload) = leb128(wasm, at + 1)?;
        let end = payload.checked_add(size)?;
        let section = wasm.get(payload..end)?;
        if id == 0 && after_code && section.starts_with(NAME) {
            let (len, start) = leb128(section, NAME.len())?;
            let url = std::str::from_utf8(section.get(start..start.checked_add(len)?)?).ok()?;
            if url::Url::parse(url) != Err(url::ParseError::RelativeUrlWithoutBase) {
                return None;
            }
            let url = url::Url::from_file_path(file).ok()?.join(url).ok()?;
            let mut body = NAME.to_vec();
            push_leb128(&mut body, url.as_str().len());
            body.extend_from_slice(url.as_str().as_bytes());
            let mut out = wasm[..at].to_vec();
            out.push(0);
            push_leb128(&mut out, body.len());
            out.extend(body);
            out.extend_from_slice(&wasm[end..]);
            return Some(out);
        }
        after_code |= id == CODE;
        at = end;
    }
    None
}

/// The unsigned LEB128 number at `at` in `bytes`, and the offset after it.
fn leb128(bytes: &[u8], mut at: usize) -> Option<(usize, usize)> {
    let mut value = 0;
    for shift in (0..32).step_by(7) {
        let byte = *bytes.get(at)?;
        at += 1;
        value |= usize::from(byte & 0x7f) << shift;
        if byte & 0x80 == 0 {
            return Some((value, at));
        }
    }
    None
}

fn push_leb128(out: &mut Vec<u8>, mut value: usize) {
    while value >= 0x80 {
        out.push((value & 0x7f) as u8 | 0x80);
        value >>= 7;
    }
    out.push(value as u8);
}

#[cfg(test)]
#[path = "wasm-test.rs"]
pub mod tests;
