// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

use std::cell::Cell;
use std::cell::RefCell;
use std::collections::BTreeSet;
use std::collections::HashMap;

use super::*;

/// A visitor for a trace that never reaches it.
fn unused_visitor() -> v8::GcVisitor {
    v8::GcVisitor {
        handle: v8::ffi::GcVisitor { ptr: 0 },
        mode: v8::VisitMode::Visit,
    }
}

/// `HoldsNoGcReferences` follows the contents, and `Traced::holds_gc_references` agrees with it.
/// (That a `jsg::Rc` or a `TracedGlobal` does not qualify is checked by the
/// `gc-reference-in-std-cell-is-not-traced` compile test.)
#[test]
fn holds_no_gc_references_follows_the_contents() {
    fn holds_no_gc_references<T: HoldsNoGcReferences>() {
        assert!(!T::holds_gc_references());
    }
    holds_no_gc_references::<f64>();
    holds_no_gc_references::<()>();
    holds_no_gc_references::<String>();
    holds_no_gc_references::<Option<String>>();
    holds_no_gc_references::<crate::LenientOption<String>>();
    holds_no_gc_references::<Cell<Option<String>>>();
    holds_no_gc_references::<RefCell<Vec<String>>>();
    holds_no_gc_references::<HashMap<String, Nullable<String>>>();
    holds_no_gc_references::<BTreeSet<String>>();
    holds_no_gc_references::<crate::Cell<NonCoercible<String>>>();
    holds_no_gc_references::<crate::RefCell<Vec<String>>>();
}

/// `Traced::holds_gc_references` is true for a type that may hold a reference, and by default.
#[test]
fn holds_gc_references_follows_the_contents() {
    struct Custom;
    impl Traced for Custom {
        fn trace(&self, _visitor: &mut v8::GcVisitor) {}
    }

    assert!(<Custom as Traced>::holds_gc_references());
    assert!(<v8::TracedGlobal<v8::Value> as Traced>::holds_gc_references());
    assert!(<Option<v8::TracedGlobal<v8::Value>> as Traced>::holds_gc_references());
    assert!(<Vec<Option<v8::TracedGlobal<v8::Value>>> as Traced>::holds_gc_references());
    assert!(<crate::Cell<Vec<v8::TracedGlobal<v8::Value>>> as Traced>::holds_gc_references());
}

#[test]
fn mutably_borrowed_refcell_without_gc_references_is_skipped() {
    let cell = RefCell::new(String::from("label"));
    let _borrow = cell.borrow_mut();
    cell.trace(&mut unused_visitor());
}
