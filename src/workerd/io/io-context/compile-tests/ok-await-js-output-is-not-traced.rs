// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// GC never traces or drops what `await_js` returns, so the output need not be `Traced`, only
// `NoGcReferences` and `Send`: it may be something GC must not drop, such as a
// `kj_rs::LoopChecked` or a span.
use io_context::AwaitJs;
use io_context::IoContextRef;
use io_context::SpanBuilder;
use jsg::v8;
use jsg_macros::jsg_no_gc_references;
use kj_rs::LoopChecked;

#[jsg_no_gc_references]
pub struct Converted {
    checked: LoopChecked<u32>,
    span: Option<SpanBuilder>,
}

fn convert(_lock: &mut jsg::Lock<'_>, _value: v8::Local<'_, v8::Value>) -> jsg::Result<Converted> {
    unimplemented!()
}

fn checked(
    _lock: &mut jsg::Lock<'_>,
    _value: v8::Local<'_, v8::Value>,
) -> jsg::Result<LoopChecked<u32>> {
    unimplemented!()
}

pub fn wait<'s>(
    lock: &mut jsg::Lock<'s>,
    context: &IoContextRef<'s>,
    first: v8::Local<'s, v8::Promise>,
    second: v8::Local<'s, v8::Promise>,
) -> jsg::Result<(AwaitJs<Converted>, AwaitJs<LoopChecked<u32>>)> {
    Ok((
        context.await_js(lock, first, convert)?,
        context.await_js(lock, second, checked)?,
    ))
}
