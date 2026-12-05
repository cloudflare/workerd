// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// The C++ IoContext belongs to its thread, so neither a reference to it nor the future of a wait
// on it can leave that thread.
use io_context::IoContext;

fn require_send<T: Send>(_: T) {}

pub fn reference(context: &IoContext) {
    require_send(context); //~ ERROR E0277
}

pub fn wait(context: &IoContext) {
    require_send(context.wait_for_output_locks()); //~ ERROR E0277
}
