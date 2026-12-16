// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// IoContextWeakRef::run() holds its function, and then the function's future, across turns of the
// IoContext's event loop, which may move between OS threads, so neither can hold a value that is
// not `Send`, such as an `std::rc::Rc`.
use std::rc::Rc;

use io_context::IoContextWeakRef;
use io_context::RunError;
use io_context::RunPrelude;

pub fn function(weak_ref: &IoContextWeakRef, shared: Rc<u32>) {
    let _run = weak_ref.run(RunPrelude::empty(c"test"), move |_lock, _handles| {
        //~^ ERROR cannot be sent between threads safely
        let _value = *shared;
        Ok::<_, RunError>(std::future::ready(Ok(())))
    });
}

pub fn future(weak_ref: &IoContextWeakRef) {
    let _run = weak_ref.run(RunPrelude::empty(c"test"), |_lock, _handles| {
        //~^ ERROR cannot be sent between threads safely
        let shared = Rc::new(1_u32);
        Ok::<_, RunError>(async move {
            let _value = *shared;
            Ok(())
        })
    });
}
