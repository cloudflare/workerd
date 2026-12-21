// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// The future of `await_js` is polled without the isolate lock, and may take its output on another
// OS thread, so the output is `Send`, even if it holds no GC references.
use io_context::IoContextRef;
use jsg::v8;

pub struct NotSend(std::marker::PhantomData<*const ()>);

impl jsg::NoGcReferences for NotSend {}

fn convert(_lock: &mut jsg::Lock<'_>, _value: v8::Local<'_, v8::Value>) -> jsg::Result<NotSend> {
    unimplemented!()
}

pub fn wait<'s>(
    lock: &mut jsg::Lock<'s>,
    context: &IoContextRef<'s>,
    promise: v8::Local<'s, v8::Promise>,
) -> jsg::Result<()> {
    let _ = context.await_js(lock, promise, convert)?;
    //~^ ERROR cannot be sent between threads safely
    Ok(())
}
