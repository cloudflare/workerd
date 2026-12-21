// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// A `#[jsg_struct]`'s property names: `rename_all` is written `rename_all = "camelCase"`, a field
// under it can't start with `_`, every field is `pub`, `#[jsg(...)]` takes only a `name` that is an
// identifier other than `__proto__`, and no two fields share a property name. Each mistake is
// the only error its struct reports: the struct's conversions are still generated, so converting
// one reports nothing more.

use jsg_macros::jsg_struct;

#[jsg_struct(rename_all = "snake_case")] //~ ERROR unknown `rename_all` rule
pub struct UnknownRule {
    pub value: String,
}

#[jsg_struct(rename_all)] //~ ERROR expected `rename_all = "camelCase"`
pub struct BareRule {
    pub value: String,
}

#[jsg_struct(rename_all = "camelCase")]
pub struct LeadingUnderscore {
    pub _value: String, //~ ERROR can't start with `_`
}

#[jsg_struct]
pub struct PrivateField {
    value: String, //~ ERROR so each must be `pub`
}

#[jsg_struct]
pub struct UnknownArgument {
    #[jsg(rename = "x")] //~ ERROR unknown `jsg` field argument
    pub value: String,
}

#[jsg_struct]
pub struct NotAnIdentifier {
    #[jsg(name = "data-id")] //~ ERROR must be an ASCII identifier
    pub value: String,
}

#[jsg_struct]
pub struct ProtoName {
    #[jsg(name = "__proto__")] //~ ERROR `__proto__` can't name a property
    pub value: String,
}

#[jsg_struct(rename_all = "camelCase")]
pub struct SameName {
    pub content_type: String,
    pub contentType: String, //~ ERROR already has the property name `contentType`
}

pub fn use_fields(a: UnknownRule, b: PrivateField, c: UnknownArgument, d: SameName) -> usize {
    a.value.len() + b.value.len() + c.value.len() + d.content_type.len() + d.contentType.len()
}

pub fn convert<'s>(
    lock: &mut jsg::Lock<'s>,
    value: jsg::v8::Local<'s, jsg::v8::Value>,
) -> jsg::Result<usize> {
    let a = <UnknownRule as jsg::FromJS<'s>>::from_js(lock, value)?;
    let b = <BareRule as jsg::FromJS<'s>>::from_js(lock, value)?;
    let c = <LeadingUnderscore as jsg::FromJS<'s>>::from_js(lock, value)?;
    let d = <PrivateField as jsg::FromJS<'s>>::from_js(lock, value)?;
    let e = <UnknownArgument as jsg::FromJS<'s>>::from_js(lock, value)?;
    let f = <SameName as jsg::FromJS<'s>>::from_js(lock, value)?;
    let g = <NotAnIdentifier as jsg::FromJS<'s>>::from_js(lock, value)?;
    let h = <ProtoName as jsg::FromJS<'s>>::from_js(lock, value)?;
    Ok(a.value.len()
        + b.value.len()
        + c._value.len()
        + d.value.len()
        + e.value.len()
        + f.content_type.len()
        + f.contentType.len()
        + g.value.len()
        + h.value.len())
}
