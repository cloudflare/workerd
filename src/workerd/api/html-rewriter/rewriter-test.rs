// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

//! Tests of the rewriter that drive it from Rust. html-rewriter-test.c++ tests the handles as the
//! facade drives them.

use jsg_test::Harness;

/// A rewriter, with no handlers, made from Rust.
fn new_handle(
    lock: &mut jsg::Lock<'_>,
    ctx: &jsg_test::EvalContext<'_>,
) -> jsg::Rc<super::HtmlRewriterHandle> {
    let dispatcher = ctx.eval_raw(lock, "() => {}").unwrap();
    let dispatcher = jsg::v8::Local::<jsg::v8::Function>::try_from(dispatcher).unwrap();
    super::new_rewriter(lock, Vec::new(), Vec::new(), "utf-8", dispatcher).unwrap()
}

#[test]
fn the_output_buffer_counts_as_external_memory() {
    Harness::new().run_in_context(|lock, ctx| {
        let handle = new_handle(lock, ctx);
        let shared = std::sync::Arc::clone(&handle.get(lock).shared);
        let base = Harness::external_memory(lock);
        let mut output = super::Output(std::sync::Arc::clone(&shared));
        lol_html::OutputSink::handle_chunk(&mut output, &vec![b'x'; 100_000]);
        assert!(Harness::external_memory(lock) >= base + 100_000);
        assert_eq!(shared.take_output().len(), 100_000);
        assert_eq!(Harness::external_memory(lock), base);
        Ok(())
    });
}

#[test]
fn a_panic_within_a_call_fails_the_rewriter() {
    Harness::new().run_in_context(|lock, ctx| {
        let handle = new_handle(lock, ctx);
        let handle = handle.get(lock);
        // As a panic in lol-html or a handler leaves it, within `write()` or `end()`.
        let _ = std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| {
            let _state = handle.state.lock();
            panic!("a panic within a call");
        }));
        assert!(handle.state.is_poisoned());
        assert!(matches!(*handle.borrow_state()?, super::State::Failed));
        assert!(!handle.state.is_poisoned());
        Ok(())
    });
}
