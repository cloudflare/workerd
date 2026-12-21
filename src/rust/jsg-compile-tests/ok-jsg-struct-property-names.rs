// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// A `#[jsg_struct]` under `rename_all = "camelCase"` keeps Rust's snake_case fields, and a field's
// `#[jsg(name = "...")]` leaves nothing on the emitted struct, so neither warns.
#![deny(warnings)]

use jsg_macros::jsg_struct;

#[jsg_struct(rename_all = "camelCase")]
pub struct SendOptions {
    pub content_type: Option<String>,
    pub r#type: Option<String>,
    #[jsg(name = "cacheTTL")]
    pub cache_ttl: Option<f64>,
}

pub fn convert<'s>(
    lock: &mut jsg::Lock<'s>,
    value: jsg::v8::Local<'s, jsg::v8::Value>,
) -> jsg::Result<SendOptions> {
    <SendOptions as jsg::FromJS<'s>>::from_js(lock, value)
}
