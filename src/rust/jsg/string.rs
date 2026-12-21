// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

use std::ops::Deref;

use crate::Error;
use crate::FromJS;
use crate::Lock;
use crate::ToJS;
use crate::Type;
use crate::UnionMember;
use crate::UnionTypes;
use crate::v8;

/// A JavaScript string that stays on the V8 heap, like C++ JSG's `JsString`.
///
/// A method parameter converts any value with JavaScript's `ToString`, running JavaScript
/// where needed and rejecting symbols. Unlike a Rust [`String`], this does not copy or decode
/// the string, so lone UTF-16 surrogates are preserved. Returning it passes the string back
/// unchanged. A [`v8::Local<'s, v8::String>`] parameter, in contrast, accepts only strings.
///
/// Dereferences to the string handle for operations such as `length()`, `write()` and
/// `to_string(lock)`. Convert a string handle with [`JsString::from`]. Like the handle, it
/// cannot outlive its scope. Through `Deref`, `to_global(lock)` creates a [`v8::Global`]
/// for Rust-owned state, and `to_traced_global(lock)` creates a [`v8::TracedGlobal`] for a
/// resource field.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct JsString<'s>(v8::Local<'s, v8::String>);

impl<'s> Deref for JsString<'s> {
    type Target = v8::Local<'s, v8::String>;

    fn deref(&self) -> &Self::Target {
        &self.0
    }
}

impl<'s> From<v8::Local<'s, v8::String>> for JsString<'s> {
    fn from(value: v8::Local<'s, v8::String>) -> Self {
        Self(value)
    }
}

impl<'s> From<JsString<'s>> for v8::Local<'s, v8::String> {
    fn from(value: JsString<'s>) -> Self {
        value.0
    }
}

impl<'s> From<JsString<'s>> for v8::Local<'s, v8::Value> {
    fn from(value: JsString<'s>) -> Self {
        value.0.into()
    }
}

impl Type for JsString<'_> {
    const UNION_TYPES: UnionTypes = UnionTypes::STRING;

    /// `String`, as C++ JSG names a `jsg::JsString`; a `String` parameter is a `string`, as C++
    /// JSG names a `kj::String`.
    fn class_name() -> &'static str {
        "String"
    }
}

impl<'s> FromJS<'s> for JsString<'s> {
    type ResultType = Self;

    const UNION_MEMBER: UnionMember = UnionMember::String;

    fn type_name() -> String {
        Self::class_name().to_owned()
    }

    fn from_js(lock: &mut Lock<'s>, value: v8::Local<'s, v8::Value>) -> Result<Self, Error> {
        value.to_js_string(lock).map(Self)
    }
}

impl<'s> ToJS<'s> for JsString<'s> {
    fn to_js(self, _lock: &mut Lock<'s>) -> Result<v8::Local<'s, v8::Value>, Error> {
        Ok(self.into())
    }
}

/// A string as C++ JSG converts a `kj::String`, which keeps lone surrogates.
///
/// From JavaScript, it converts with `ToString`, then to UTF-8 in which each lone UTF-16
/// surrogate is kept as its three WTF-8 bytes, where a Rust [`String`] has U+FFFD. Strings that
/// differ only in a lone surrogate stay different, as they do in C++.
///
/// To JavaScript, it is decoded as UTF-8, as C++ JSG creates a string from a `kj::String`:
/// each byte of a lone surrogate becomes a U+FFFD.
#[derive(Clone, Debug, Default, PartialEq, Eq, Hash)]
pub struct Wtf8String(Vec<u8>);

impl Wtf8String {
    /// The bytes: UTF-8, but for any lone surrogates.
    #[must_use]
    pub fn as_bytes(&self) -> &[u8] {
        &self.0
    }

    /// Takes the bytes.
    #[must_use]
    pub fn into_bytes(self) -> Vec<u8> {
        self.0
    }

    /// The bytes it has room for without growing, which heap snapshots report.
    #[must_use]
    pub fn capacity(&self) -> usize {
        self.0.capacity()
    }

    /// The number of bytes.
    #[must_use]
    pub fn len(&self) -> usize {
        self.0.len()
    }

    /// Whether the string is empty.
    #[must_use]
    pub fn is_empty(&self) -> bool {
        self.0.is_empty()
    }

    /// Drops the first NUL and everything after it, as C++ JSG's copying a string out of V8 as a
    /// C string does.
    pub(crate) fn truncate_at_nul(&mut self) {
        if let Some(nul) = self.0.iter().position(|&byte| byte == 0) {
            self.0.truncate(nul);
        }
    }

    /// The string, with each byte of a lone surrogate replaced by U+FFFD, as V8 decodes the
    /// bytes. A message that C++ formats from a `kj::String` reads so in JavaScript.
    #[must_use]
    pub fn to_string_lossy(&self) -> std::borrow::Cow<'_, str> {
        std::string::String::from_utf8_lossy(&self.0)
    }
}

impl From<std::string::String> for Wtf8String {
    fn from(value: std::string::String) -> Self {
        Self(value.into_bytes())
    }
}

impl From<&str> for Wtf8String {
    fn from(value: &str) -> Self {
        Self(value.as_bytes().to_vec())
    }
}

impl Type for Wtf8String {
    const UNION_TYPES: UnionTypes = UnionTypes::STRING;

    fn class_name() -> &'static str {
        "string"
    }
}

impl<'s> FromJS<'s> for Wtf8String {
    type ResultType = Self;

    const UNION_MEMBER: UnionMember = UnionMember::String;

    fn type_name() -> std::string::String {
        "string".to_owned()
    }

    fn from_js(lock: &mut Lock<'s>, value: v8::Local<'s, v8::Value>) -> Result<Self, Error> {
        crate::wrappable::unwrap_string_wtf8(lock, value).map(Self)
    }
}

impl<'s> ToJS<'s> for Wtf8String {
    /// Fails with [`Error::invalid_string_length`] if the string is longer than
    /// [`v8::String::MAX_LENGTH`] bytes.
    fn to_js(self, lock: &mut Lock<'s>) -> Result<v8::Local<'s, v8::Value>, Error> {
        v8::String::new_from_utf8(lock, &self.0)
            .map(Into::into)
            .ok_or_else(Error::invalid_string_length)
    }
}
