// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

//! The options JavaScript passes to `KvHandle`'s methods, and the result of `getWithMetadata()`.

use jsg::JsString;
use jsg::NullOrUndefined;
use jsg::v8;
use jsg_macros::jsg_struct;

/// A string option that C++ takes as a `kj::String`: any value, converted with `ToString`, and
/// held as a JavaScript string, so that it reaches KV as WTF-8, a lone surrogate as itself, as
/// C++ sends it. Conversion errors name it `string`, as C++ JSG names a `kj::String`.
pub struct JsText(v8::TracedGlobal<v8::String>);

impl JsText {
    /// The string as C++ JSG converts it to a `kj::String`.
    pub fn wtf8(&self, lock: &mut jsg::Lock<'_>) -> Vec<u8> {
        let string = self.0.as_local(lock);
        crate::wtf8(lock, string)
    }
}

impl jsg::Type for JsText {
    const UNION_TYPES: jsg::UnionTypes = jsg::UnionTypes::STRING;

    fn class_name() -> &'static str {
        "string"
    }
}

impl jsg::rtti::TypeInfo for JsText {
    fn describe(_cx: &mut jsg::rtti::Context) -> jsg::rtti::Type {
        jsg::rtti::Type::String
    }
}

impl<'s> jsg::FromJS<'s> for JsText {
    type ResultType = Self;

    const UNION_MEMBER: jsg::UnionMember = jsg::UnionMember::String;

    fn type_name() -> String {
        <Self as jsg::Type>::class_name().to_owned()
    }

    fn from_js(lock: &mut jsg::Lock<'s>, value: v8::Local<'s, v8::Value>) -> jsg::Result<Self> {
        let string = *JsString::from_js(lock, value)?;
        Ok(Self(string.to_traced_global(lock)))
    }
}

impl<'s> jsg::ToJS<'s> for JsText {
    fn to_js(self, lock: &mut jsg::Lock<'s>) -> jsg::Result<v8::Local<'s, v8::Value>> {
        self.0.to_js(lock)
    }
}

impl jsg::Traced for JsText {
    fn trace(&self, visitor: &mut v8::GcVisitor) {
        self.0.trace(visitor);
    }
}

/// C++ `KvNamespace::GetOptions`.
#[jsg_struct(rename_all = "camelCase")]
pub struct GetOptions {
    pub r#type: Option<JsText>,
    pub cache_ttl: Option<i32>,
}

/// C++ `KvNamespace::ListOptions`.
#[jsg_struct(rename_all = "camelCase")]
pub struct ListOptions {
    pub limit: Option<i32>,
    pub prefix: NullOrUndefined<JsText>,
    pub cursor: NullOrUndefined<JsText>,
}

/// C++ `KvNamespace::PutOptions`.
#[jsg_struct(rename_all = "camelCase")]
pub struct PutOptions {
    pub expiration: Option<i32>,
    pub expiration_ttl: Option<i32>,
    pub metadata: NullOrUndefined<v8::TracedGlobal<v8::Value>>,
}

/// C++ `KvNamespace::GetWithMetadataResult`: what `getWithMetadata()` of one key resolves to.
#[jsg_struct(rename_all = "camelCase")]
pub struct GetWithMetadataResult {
    pub value: v8::TracedGlobal<v8::Value>,
    pub metadata: v8::TracedGlobal<v8::Value>,
    pub cache_status: v8::TracedGlobal<v8::Value>,
}
