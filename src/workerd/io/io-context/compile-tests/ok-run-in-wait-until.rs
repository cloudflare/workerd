// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Best-effort cleanup that needs the isolate lock, scheduled from outside it once a call is
// canceled, as C++ JS RPC disposes of a canceled call's stubs: the cleanup's state is shared
// through a `kj_rs::WeakOwner`, so the waitUntil task does nothing if it is gone by then.
use io_context::IoContextRef;
use io_context::IoContextWeakRef;
use io_context::WaitUntilFailure;
use kj_rs::WeakRef;

pub fn cancel(context: &IoContextWeakRef, stubs: WeakRef<Vec<u32>>) {
    context.run_in_wait_until(
        c"dispose",
        WaitUntilFailure::Ignore,
        move |_lock, _context| {
            let _ = stubs.try_get(|stubs| stubs.len());
            Ok(())
        },
    );
}

pub fn later(context: &IoContextRef<'_>) -> jsg::Result<()> {
    context.run_in_wait_until(c"later", WaitUntilFailure::Report, |_lock, context| {
        context.now().map(|_| ())
    })
}
