// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// `#[jsg_no_gc_references]` derives `NoGcReferences` from the fields, so a field that can hold a
// GC reference fails to compile: put in an `IoOwned`, which nothing traces, a `TracedGlobal` or
// `jsg::Rc` would stay strong, and a cycle through it would never be collected.
use jsg::v8;
use jsg_macros::jsg_no_gc_references;
use jsg_macros::jsg_resource;

#[jsg_resource]
struct Leaf;

#[jsg_resource]
impl Leaf {}

#[jsg_no_gc_references]
struct HoldsGlobal {
    value: v8::TracedGlobal<v8::Value>, //~ ERROR E0277
}

#[jsg_no_gc_references]
struct HoldsRc(jsg::Rc<Leaf>); //~ ERROR E0277

#[jsg_no_gc_references]
enum HoldsRcInVariant {
    Plain(u32),
    Rc(Option<jsg::Rc<Leaf>>), //~ ERROR E0277
}
