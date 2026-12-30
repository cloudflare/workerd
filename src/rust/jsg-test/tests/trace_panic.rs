// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

//! A hand-written `Traced::trace` that panics while the garbage collector marks.
//!
//! `trace` runs inside cppgc marking, which is built without exceptions, so a panic must not
//! unwind into V8.

use std::cell::Cell;

use jsg::ToJS;
use jsg_macros::jsg_resource;

thread_local! {
    /// Set only around the collection, so that only the GC's visit panics.
    static PANIC_IN_TRACE: Cell<bool> = const { Cell::new(false) };
}

#[jsg_resource(custom_trace)]
struct PanicsInTrace {
    _unused: u32,
}

impl jsg::Traced for PanicsInTrace {
    fn trace(&self, _visitor: &mut jsg::GcVisitor) {
        assert!(
            !PANIC_IN_TRACE.get(),
            "Traced::trace panicked during GC marking"
        );
    }
}

#[jsg_resource]
impl PanicsInTrace {}

const CHILD_ENV: &str = "WORKERD_JSG_TEST_TRACE_PANIC_CHILD";

/// The process aborts at the panic, without unwinding through V8. If the panic unwound, cxx would
/// rethrow it from `jsgVisitForGc` through cppgc's marker and V8's mark-compact frames, skipping
/// V8's scope destructors, and V8 would abort later with `AllowGarbageCollection::IsAllowed()`.
/// The collection runs in a child process, since it takes the process down.
#[test]
fn panic_in_trace_during_gc_marking_aborts() {
    if std::env::var_os(CHILD_ENV).is_some() {
        // KJ's crash handler reports the abort and exits, so the signal never reaches the OS's
        // crash reporter, which can stall a macOS runner on a binary this large.
        crate::ffi::print_stack_trace_on_crash();
        let harness = crate::Harness::new();
        harness.run_in_context(|lock, _ctx| {
            let resource = jsg::Rc::new(lock, PanicsInTrace { _unused: 0 });
            // The wrapper stays alive through the collection, so marking reaches the resource.
            let _wrapper = resource.to_js(lock)?;
            PANIC_IN_TRACE.set(true);
            crate::Harness::request_gc(lock);
            PANIC_IN_TRACE.set(false);
            eprintln!("the GC returned after the panic in trace");
            Ok(())
        });
        return;
    }
    let module = module_path!().split_once("::").map_or("", |(_, rest)| rest);
    let output = std::process::Command::new(std::env::current_exe().expect("test executable path"))
        .args([
            "--exact",
            &format!("{module}::panic_in_trace_during_gc_marking_aborts"),
        ])
        .env(CHILD_ENV, "1")
        .output()
        .expect("spawn child test process");
    let stderr = String::from_utf8_lossy(&output.stderr);
    assert!(
        !output.status.success()
            && stderr.contains("Traced::trace panicked during GC marking")
            && !stderr.contains("the GC returned after the panic in trace")
            && !stderr.contains("AllowGarbageCollection"),
        "the child did not abort at the panic in trace: {:?}\n{stderr}",
        output.status,
    );
}
