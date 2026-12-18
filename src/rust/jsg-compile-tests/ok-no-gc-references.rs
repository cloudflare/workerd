// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// `NoGcReferences` follows the contents of the built-in wrappers and collections, including
// `kj_rs::LoopChecked`, and `#[jsg_no_gc_references]` derives it from the fields of a struct or an
// enum. A type that is also `Traced` is `HoldsNoGcReferences`.
use jsg_macros::jsg_no_gc_references;
use jsg_macros::jsg_traced;
use kj_rs::LoopChecked;

#[jsg_no_gc_references]
pub struct LoopBound {
    pub count: u32,
    pub checked: LoopChecked<String>,
    pub all: Vec<Option<LoopChecked<u64>>>,
}

#[jsg_no_gc_references]
pub enum State<T> {
    Idle,
    Busy(T, std::sync::Arc<LoopBound>),
}

#[jsg_traced]
pub struct Plain {
    pub name: String,
}

#[jsg_traced]
pub struct Wrapper<T>(pub T);

fn no_gc_references<T: ?Sized + jsg::NoGcReferences>() {}
fn holds_no_gc_references<T: jsg::HoldsNoGcReferences>() {}

pub fn check() {
    no_gc_references::<LoopBound>();
    no_gc_references::<State<LoopChecked<u8>>>();
    no_gc_references::<std::collections::HashMap<String, LoopBound>>();
    no_gc_references::<str>();
    no_gc_references::<Plain>();
    holds_no_gc_references::<Plain>();
    holds_no_gc_references::<std::cell::Cell<Option<Plain>>>();
    // A generic `#[jsg_traced]` type is `NoGcReferences` wherever its parameter is, as the
    // containers are, though `Traced` only where it is `HoldsNoGcReferences`.
    no_gc_references::<Wrapper<LoopChecked<u32>>>();
    holds_no_gc_references::<Wrapper<u32>>();
}
