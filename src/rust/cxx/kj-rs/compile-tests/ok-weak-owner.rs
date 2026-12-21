// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// A `WeakOwner` and its handles are `Send`, so a `Send` future can hold them, without `unsafe`.
use std::cell::Cell;

fn require_send<T: Send>(_: &T) {}

pub fn t() {
    let owner = kj_rs::WeakOwner::new(Cell::new(1_u32));
    let weak = owner.add_weak().unwrap();
    require_send(&owner);
    require_send(&weak);
    let future = async move {
        let _ = weak.try_get(Cell::get);
        drop(owner);
    };
    require_send(&future);
}
