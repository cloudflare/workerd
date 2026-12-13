// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// A `#[jsg_struct]` whose fields are named as JavaScript names its properties suppresses
// `non_snake_case` on itself, not on its module: the generated code binds no local of a field's
// name, so the lint reports only the fields, where the struct's attribute reaches.
#![deny(warnings)]

use jsg_macros::jsg_struct;

#[jsg_struct]
#[expect(
    non_snake_case,
    reason = "the field is the property name JavaScript uses"
)]
pub struct CamelCaseFields {
    pub contentType: Option<String>,
}

pub fn convert<'s>(
    lock: &mut jsg::Lock<'s>,
    value: jsg::v8::Local<'s, jsg::v8::Value>,
) -> jsg::Result<CamelCaseFields> {
    <CamelCaseFields as jsg::FromJS<'s>>::from_js(lock, value)
}
