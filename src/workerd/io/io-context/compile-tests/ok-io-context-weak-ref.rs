// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// A call that runs JavaScript in a reentry callback, then waits for the output gate once it has
// left the isolate, as C++ JS RPC does: it takes a weak reference to the IoContext while in it,
// carries it out of the callback in a `LoopChecked`, and waits through it without the lock.
use io_context::IoContextRef;
use io_context::IoContextWeakRef;
use io_context::ReentryCallback;
use io_context::ReentryHold;
use io_context::ReentryTopUp;
use kj_rs::LoopChecked;

/// What the call carries out of the isolate: the weak reference, if the IoContext has an output
/// gate to wait for.
pub type Exit = Option<LoopChecked<IoContextWeakRef>>;

pub fn serve(context: &IoContextRef<'_>) -> jsg::Result<ReentryCallback<Exit>> {
    context.make_reentry_callback(
        ReentryHold::Open,
        ReentryTopUp::Yes,
        |_lock, context, ()| {
            let exit = if context.has_output_gate()? {
                // SAFETY: the weak reference is used and dropped only on this IoContext's event
                // loop.
                Some(unsafe { LoopChecked::new(context.weak_ref()?) })
            } else {
                None
            };
            Ok(async move { Ok(exit) })
        },
    )
}

/// Whether the call and its wait for the output gate succeeded.
pub async fn call(callback: &ReentryCallback<Exit>) -> bool {
    let Ok(exit) = callback.call().await else {
        return false;
    };
    let Some(weak_ref) = exit else {
        return true;
    };
    let Ok(weak_ref) = weak_ref.into_inner() else {
        unreachable!("the call completes on its IoContext's event loop")
    };
    match weak_ref.try_wait_for_output_locks() {
        Some(wait) => wait.await.is_ok(),
        // The IoContext is gone, as C++ JS RPC fails the call then.
        None => false,
    }
}
