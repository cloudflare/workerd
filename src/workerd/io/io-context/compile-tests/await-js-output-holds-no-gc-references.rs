// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Nothing traces what `await_js` returns while its future holds it, so the output holds no
// JavaScript handles: a `TracedGlobal` in it would stay strong, and a cycle through it would
// never be collected. `await_js_with_context` is for an output that holds one.
use io_context::IoContextRef;
use jsg::v8;

fn convert(
    _lock: &mut jsg::Lock<'_>,
    _value: v8::Local<'_, v8::Value>,
) -> jsg::Result<v8::TracedGlobal<v8::Value>> {
    unimplemented!()
}

pub fn wait<'s>(
    lock: &mut jsg::Lock<'s>,
    context: &IoContextRef<'s>,
    promise: v8::Local<'s, v8::Promise>,
) -> jsg::Result<()> {
    let _ = context.await_js(lock, promise, convert)?;
    //~^ ERROR E0277
    Ok(())
}
