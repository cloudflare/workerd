// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// A `WeakOwner` is `Send` whatever it holds, so its value must have no affinity to the OS thread:
// it must be `Send`. A value of the loop that isn't goes in a `LoopChecked` inside it.
use std::rc::Rc;

pub fn t(value: Rc<u32>) -> kj_rs::WeakOwner<Rc<u32>> {
    kj_rs::WeakOwner::new(value) //~ ERROR E0277
}
