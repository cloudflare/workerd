// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// The function of a run_in_wait_until() may be dropped without the isolate lock, when the request
// ends before it runs, or when a weak reference finds no request to run it in. So it can't hold a
// value that is not `Send`, such as an `std::rc::Rc`, nor, through that, a V8 handle.
use std::rc::Rc;

use io_context::IoContextRef;
use io_context::IoContextWeakRef;
use io_context::WaitUntilFailure;

pub fn in_context(context: &IoContextRef<'_>, shared: Rc<u32>) -> jsg::Result<()> {
    context.run_in_wait_until(c"test", WaitUntilFailure::Report, move |_lock, _context| {
        //~^ ERROR cannot be sent between threads safely
        let _value = *shared;
        Ok(())
    })
}

pub fn through_weak_ref(weak_ref: &IoContextWeakRef, shared: Rc<u32>) {
    weak_ref.run_in_wait_until(c"test", WaitUntilFailure::Ignore, move |_lock, _context| {
        //~^ ERROR cannot be sent between threads safely
        let _value = *shared;
        Ok(())
    });
}
