// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// What a JS RPC target captures as it is made, as C++ `JsRpcTargetBase`'s constructor does: the
// Durable Object's id, to annotate the exceptions of its calls, and the external pusher, to which
// it forwards pushes, carried in a `LoopChecked` so that the target can be `Send`.
use io_context::ExternalPusher;
use io_context::IoContextRef;
use kj_rs::LoopChecked;

pub struct Target {
    pub durable_object_id: Option<String>,
    pub external_pusher: LoopChecked<ExternalPusher>,
}

fn require_send<T: Send>(_: &T) {}

pub fn make(context: &IoContextRef<'_>) -> jsg::Result<Target> {
    // SAFETY: the target is used and dropped only on this IoContext's event loop.
    let external_pusher = unsafe { LoopChecked::new(context.external_pusher()?) };
    let target = Target {
        durable_object_id: context.actor_id()?,
        external_pusher,
    };
    require_send(&target);
    Ok(target)
}
