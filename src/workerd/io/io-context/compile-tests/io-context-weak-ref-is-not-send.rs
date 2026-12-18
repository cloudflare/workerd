// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// The C++ IoContext::WeakRef's refcount is not atomic, so neither the weak reference nor the
// future of a wait or a run through it can leave the IoContext's event loop.
use io_context::IoContextWeakRef;
use io_context::RunError;
use io_context::RunPrelude;

fn require_send<T: Send>(_: T) {}

pub fn reference(weak_ref: IoContextWeakRef) {
    require_send(weak_ref); //~ ERROR E0277
}

pub fn wait(weak_ref: &IoContextWeakRef) {
    require_send(weak_ref.try_wait_for_output_locks()); //~ ERROR E0277
}

pub fn run(weak_ref: &IoContextWeakRef) {
    let run = weak_ref.run(RunPrelude::empty(c"run"), |_lock, _handles| {
        Ok::<_, RunError>(std::future::ready(Ok(())))
    });
    require_send(run); //~ ERROR E0277
}
