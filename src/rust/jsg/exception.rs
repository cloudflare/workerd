// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

//! What C++ JSG reads from the description of a `kj::Exception`, and the annotations JS RPC gives
//! a failure it passes back to its caller (`JsRpcTargetBase::call()` in
//! `src/workerd/api/worker-rpc.c++`).
//!
//! These reimplement C++ JSG's (`src/workerd/jsg/exception.c++` and `util.c++`), byte for byte,
//! and jsg-test checks them against it. A description is bytes, as a `kj::Exception`'s is: take
//! it with `cxx::KjException::description_bytes()`.

use cxx::KjException;

use crate::v8::ffi;

/// The prefix Cap'n Proto RPC adds to the description of an exception it passes on.
const REMOTE_EXCEPTION_PREFIX: &str = "remote exception: ";
/// The prefix of a tunneled exception that came from another Worker or Durable Object.
const ERROR_REMOTE_PREFIX: &str = "remote.";
/// The delimiter C++ `KJ_REQUIRE`/`KJ_ASSERT` insert between a failed condition (or an
/// `annotateBroken()` reason) and the message.
const ERROR_PREFIX_DELIM: &str = "; ";
/// The prefix `annotateBroken()` gives a failure of a broken input gate.
const INPUT_GATE_BROKEN_PREFIX: &str = "broken.inputGateBroken; ";

/// A description, or the rest of one, as the prefix parser reads it: the bytes of a
/// `kj::Exception`'s description, or a `&str` for a caller that has it as UTF-8. The parser only
/// cuts it after an ASCII prefix or delimiter, so a `&str` stays one.
pub trait DescriptionText: Copy {
    fn has_prefix(self, prefix: &str) -> bool;
    fn without_prefix(self, prefix: &str) -> Option<Self>;
    /// What follows the first [`ERROR_PREFIX_DELIM`], if there is one.
    fn after_delimiter(self) -> Option<Self>;
}

impl DescriptionText for &str {
    fn has_prefix(self, prefix: &str) -> bool {
        str::starts_with(self, prefix)
    }

    fn without_prefix(self, prefix: &str) -> Option<Self> {
        str::strip_prefix(self, prefix)
    }

    fn after_delimiter(self) -> Option<Self> {
        self.split_once(ERROR_PREFIX_DELIM).map(|(_, rest)| rest)
    }
}

impl DescriptionText for &[u8] {
    fn has_prefix(self, prefix: &str) -> bool {
        <[u8]>::starts_with(self, prefix.as_bytes())
    }

    fn without_prefix(self, prefix: &str) -> Option<Self> {
        <[u8]>::strip_prefix(self, prefix.as_bytes())
    }

    fn after_delimiter(self) -> Option<Self> {
        let delimiter = ERROR_PREFIX_DELIM.as_bytes();
        let start = self
            .windows(delimiter.len())
            .position(|window| window == delimiter)?;
        self.get(start + delimiter.len()..)
    }
}

/// `description` without the `remote exception: ` prefixes, as C++
/// `jsg::stripRemoteExceptionPrefix()` strips them.
fn strip_remote_exception_prefixes<T: DescriptionText>(mut description: T) -> T {
    while let Some(rest) = description.without_prefix(REMOTE_EXCEPTION_PREFIX) {
        description = rest;
    }
    description
}

/// Finds the tunneled error in `description` as C++ `jsg::tunneledErrorType()` does: it peels
/// the `remote exception: ` and `remote.` prefixes, and then either the `expected <...>; `
/// segments, trying `extract` on what follows each until it returns `Some`, or the
/// `broken.<...>; ` prefixes, trying `extract` on what follows them.
///
/// Returns what `extract` returned, or else the text C++ passes to `makeDefaultError()`: what is
/// left after the prefixes.
pub fn find_tunneled_error<T: DescriptionText, R>(
    description: T,
    mut extract: impl FnMut(T) -> Option<R>,
) -> Result<R, T> {
    let mut rest = strip_remote_exception_prefixes(description);
    // A tunneled error may come back through several Workers.
    while let Some(after) = rest.without_prefix(ERROR_REMOTE_PREFIX) {
        rest = after;
    }

    if rest.has_prefix("expected ") {
        // A failed KJ_REQUIRE/KJ_ASSERT condition, maybe nested.
        while let Some(after) = rest.after_delimiter() {
            rest = after;
            if let Some(error) = extract(rest) {
                return Ok(error);
            }
        }
        return Err(rest);
    }

    // `annotateBroken()` reasons, which hold no delimiter. One that no delimiter ends has no
    // error after it.
    while rest.has_prefix("broken.") {
        match rest.after_delimiter() {
            Some(after) => rest = after,
            None => break,
        }
    }
    extract(rest).ok_or(rest)
}

/// The tag a tunneled error starts with.
#[derive(Clone, Copy, PartialEq, Eq)]
enum TunneledTag {
    /// `jsg.`: JavaScript sees the error's type and message.
    Jsg,
    /// `jsg-internal.`: JavaScript sees the error's type, but not its message.
    JsgInternal,
}

/// The tag `text` starts with, as C++ `tunneledErrorType()`'s `tryExtractError()` reads it.
fn tunneled_tag(text: &[u8]) -> Option<TunneledTag> {
    if text.starts_with(b"jsg.") {
        Some(TunneledTag::Jsg)
    } else if text.starts_with(b"jsg-internal.") {
        Some(TunneledTag::JsgInternal)
    } else {
        None
    }
}

/// Whether `description` is that of a tunneled exception, one whose message JavaScript may see:
/// C++ `jsg::isTunneledException()`.
pub fn is_tunneled_exception(description: &[u8]) -> bool {
    find_tunneled_error(description, tunneled_tag) == Ok(TunneledTag::Jsg)
}

/// `description` without the `remote exception: ` prefixes that Cap'n Proto RPC adds to an
/// exception it passes on: C++ `jsg::stripRemoteExceptionPrefix()`.
pub fn strip_remote_exception_prefix(description: &[u8]) -> &[u8] {
    strip_remote_exception_prefixes(description)
}

/// Whether `description` is that of a failure of a Durable Object's broken input gate: C++
/// `jsg::isExceptionFromInputGateBroken()`.
///
/// Only strips leading `remote exception: ` prefixes, not `remote.`, so a remote JS RPC
/// input-gate failure returns `false`.
pub fn is_exception_from_input_gate_broken(description: &[u8]) -> bool {
    strip_remote_exception_prefix(description).starts_with(INPUT_GATE_BROKEN_PREFIX.as_bytes())
}

/// Marks a tunneled exception as one from another Worker, as `JsRpcTargetBase::call()` marks
/// the failure of a call it served: C++ `jsg::addRemoteExceptionPrefixIfTunneled()`.
///
/// It prefixes the description, without the `remote exception: ` prefixes, with `remote.`. An
/// exception that already has `remote.` after those prefixes keeps its description, prefixes
/// included, as does an exception that isn't tunneled. The type, location and details are kept.
pub fn add_remote_exception_prefix_if_tunneled(exception: &mut KjException) {
    let description = exception.description_bytes();
    if !is_tunneled_exception(description) {
        return;
    }
    let description = strip_remote_exception_prefix(description);
    if description.starts_with(ERROR_REMOTE_PREFIX.as_bytes()) {
        return;
    }
    let annotated = [ERROR_REMOTE_PREFIX.as_bytes(), description].concat();
    exception.set_description(annotated);
}

/// Attaches the id of the Durable Object whose failure `exception` is, as C++
/// `jsg::addDurableObjectId()` does.
///
/// It replaces any id the exception had. A caller in another Worker reads it back as the error's
/// `durableObjectId`.
pub fn add_durable_object_id(exception: &mut KjException, durable_object_id: &str) {
    exception.set_detail(
        ffi::durable_object_exception_metadata_detail_id(),
        durable_object_id.as_bytes(),
    );
}

/// [`add_durable_object_id`], unless `exception` is a failure of a broken input gate.
///
/// As C++ `jsg::maybeAddDurableObjectId()`, which `JsRpcTargetBase::call()` calls, it adds
/// `durable_object_id`, if any, unless [`is_exception_from_input_gate_broken`] is true for the
/// exception's description.
pub fn maybe_add_durable_object_id(exception: &mut KjException, durable_object_id: Option<&str>) {
    if let Some(id) = durable_object_id
        && !is_exception_from_input_gate_broken(exception.description_bytes())
    {
        add_durable_object_id(exception, id);
    }
}

#[cfg(test)]
#[path = "exception-test.rs"]
mod tests;
