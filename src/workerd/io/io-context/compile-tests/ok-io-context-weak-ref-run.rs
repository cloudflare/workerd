// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// A call of an entrypoint's JS RPC target, which holds its IoContext weakly and no request, as C++
// `EntrypointJsRpcTarget` enters with `ctx.run()`: it runs a function in the IoContext, then waits
// for the output gate outside the lock. The function and its future are `Send`, as the run holds
// them across turns of the event loop, so the state they share with the call is in an `Arc`.
use std::sync::Arc;
use std::sync::atomic::AtomicU32;
use std::sync::atomic::Ordering;

use io_context::IoContextWeakRef;
use io_context::RunError;
use io_context::RunPrelude;

pub struct Entrypoint {
    pub context: IoContextWeakRef,
    // From `IoContextRef::has_output_gate()`, read in the IoContext as the target was made.
    pub has_output_gate: bool,
    pub calls: Arc<AtomicU32>,
}

impl Entrypoint {
    /// Whether the call, and its wait for the output gate, succeeded.
    pub async fn call(&self) -> bool {
        let calls = Arc::clone(&self.calls);
        let run = self
            .context
            .run(RunPrelude::empty(c"jsRpcCall"), move |_lock, _handles| {
                calls.fetch_add(1, Ordering::Relaxed);
                Ok::<_, RunError>(std::future::ready(Ok(())))
            });
        let Ok(run) = run else {
            return false;
        };
        let succeeded = run.await.is_ok();
        if !self.has_output_gate {
            return succeeded;
        }
        // Whether the call succeeded or failed, as C++ JS RPC does: an exception can carry state
        // whose write is not confirmed yet as easily as a result can.
        let confirmed = match self.context.try_wait_for_output_locks() {
            Some(wait) => wait.await.is_ok(),
            None => false,
        };
        succeeded && confirmed
    }
}
