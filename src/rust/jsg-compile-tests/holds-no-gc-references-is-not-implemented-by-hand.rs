// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// `HoldsNoGcReferences` is exactly `Traced` + `NoGcReferences`, so it can't be implemented by
// hand: a type gets it by implementing `NoGcReferences`, which the macros derive.
pub struct Opaque;

impl jsg::Traced for Opaque {
    fn trace(&self, _visitor: &mut jsg::v8::GcVisitor) {}
}

impl jsg::NoGcReferences for Opaque {}

impl jsg::HoldsNoGcReferences for Opaque {} //~ ERROR E0119
