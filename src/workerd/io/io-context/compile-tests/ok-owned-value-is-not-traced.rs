// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// A value an `IoContext` owns need not be `Traced`, since GC never reaches it, only
// `NoGcReferences`. Its `IoOwned` is `Traced`, so a resource holds a value GC must not drop, such
// as a `kj_rs::LoopChecked`, through it.
use io_context::IoContextRef;
use io_context::IoOwned;
use jsg_macros::jsg_no_gc_references;
use jsg_macros::jsg_resource;
use kj_rs::LoopChecked;

#[jsg_no_gc_references]
pub struct LoopBound {
    count: u32,
    checked: LoopChecked<u32>,
}

#[jsg_resource]
pub struct Holder {
    state: IoOwned<LoopBound>,
    checked: std::cell::RefCell<Option<IoOwned<LoopChecked<u32>>>>,
}

#[jsg_resource]
impl Holder {}

pub fn own(
    context: &IoContextRef<'_>,
    state: LoopBound,
    checked: LoopChecked<u32>,
) -> jsg::Result<Holder> {
    Ok(Holder {
        state: context.add_object(state)?,
        checked: std::cell::RefCell::new(Some(context.add_object(checked)?)),
    })
}
