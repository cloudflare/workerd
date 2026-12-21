// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// A span holds no GC references, so a value an `IoContext` owns may hold one directly, and so may
// the handle `add_object` returns for the span itself. Neither the span nor the value is `Traced`:
// a resource holds them through their `IoOwned`.
use io_context::IoContextRef;
use io_context::IoOwned;
use io_context::SpanBuilder;
use io_context::TraceContext;
use jsg_macros::jsg_no_gc_references;
use jsg_macros::jsg_resource;

#[jsg_no_gc_references]
pub struct Fetching {
    span: SpanBuilder,
    user_span: Option<TraceContext>,
    attempts: u32,
}

#[jsg_resource]
pub struct Holder {
    state: IoOwned<Fetching>,
    span: IoOwned<SpanBuilder>,
}

#[jsg_resource]
impl Holder {}

pub fn own(context: &IoContextRef<'_>) -> jsg::Result<Holder> {
    let state = Fetching {
        span: context.make_trace_span(c"fetch")?,
        user_span: Some(context.make_user_trace_span(c"fetch")?),
        attempts: 0,
    };
    Ok(Holder {
        state: context.add_object(state)?,
        span: context.add_object(context.make_trace_span(c"read")?)?,
    })
}
