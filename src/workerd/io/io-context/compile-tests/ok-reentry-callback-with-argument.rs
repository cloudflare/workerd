// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// A callback that serves calls arriving over RPC, as a JS RPC target's does: it holds its request
// open, tops up the Durable Object before each call, and takes each call's state as its argument.
// The state belongs to the event loop and is not `Send`, so it goes in a `LoopChecked`.
use std::rc::Rc;

use io_context::IoContextRef;
use io_context::ReentryCallback;
use io_context::ReentryHold;
use io_context::ReentryTopUp;
use kj_rs::LoopChecked;

/// A call's state, which only the event loop may touch.
pub struct CallState(pub Rc<String>);

pub fn serve(
    context: &IoContextRef<'_>,
) -> jsg::Result<ReentryCallback<usize, LoopChecked<CallState>>> {
    context.make_reentry_callback(
        ReentryHold::Open,
        ReentryTopUp::Yes,
        |_lock, _context, call: LoopChecked<CallState>| {
            let length = call.with(|call| call.0.len()).map_err(jsg::Error::from)?;
            Ok(async move { Ok(length) })
        },
    )
}

pub async fn call(
    callback: &ReentryCallback<usize, LoopChecked<CallState>>,
    state: CallState,
) -> Option<usize> {
    // SAFETY: the state's `Rc` has no other clone, and it keeps no thread-local state.
    let state = unsafe { LoopChecked::new(state) };
    callback.call_with(state).await.ok()
}
