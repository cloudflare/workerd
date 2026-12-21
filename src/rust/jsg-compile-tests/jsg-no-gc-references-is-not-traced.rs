// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// A `NoGcReferences` type that is not `Traced`, such as a `kj_rs::LoopChecked` or a
// `#[jsg_no_gc_references]` struct holding one, may be something GC must not drop: a
// `LoopChecked` aborts if dropped where asynchronous destructors are forbidden. So it can't sit
// directly in a resource, or in a std cell of one, though it holds no GC references.
use jsg_macros::jsg_no_gc_references;
use jsg_macros::jsg_resource;
use kj_rs::LoopChecked;

#[jsg_no_gc_references]
struct LoopBound {
    count: u32,
    checked: LoopChecked<u32>,
}

#[jsg_resource] //~ ERROR E0277
struct DirectField {
    state: LoopBound,
}

#[jsg_resource]
impl DirectField {}

#[jsg_resource] //~ ERROR E0277
struct InStdCell {
    state: std::cell::RefCell<Option<LoopChecked<u32>>>,
}

#[jsg_resource]
impl InStdCell {}
