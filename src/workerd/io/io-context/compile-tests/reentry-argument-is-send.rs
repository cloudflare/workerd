// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// The argument of a call of a reentry callback waits on the IoContext's event loop, which may move
// between OS threads, so it can't be a value that is not `Send`, such as an `std::rc::Rc`: a value
// that belongs to the event loop goes in a `kj_rs::LoopChecked`.
use std::rc::Rc;

use io_context::IoContextRef;
use io_context::ReentryCallback;
use io_context::ReentryHold;
use io_context::ReentryTopUp;

pub fn make(context: &IoContextRef<'_>) -> jsg::Result<ReentryCallback<u32, Rc<u32>>> {
    context.make_reentry_callback(
        //~^ ERROR cannot be sent between threads safely
        ReentryHold::Open,
        ReentryTopUp::No,
        |_lock, _context, value: Rc<u32>| {
            let value = *value;
            Ok(async move { Ok(value) })
        },
    )
}
