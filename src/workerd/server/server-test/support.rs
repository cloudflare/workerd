// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

//! The C++ the server tests need (server-test-support.h): the I/O their server runs on, the
//! config's text format, and the KJ test runner's rule that a logged error fails the test.

#![allow(
    unsafe_code,
    reason = "holds a cxx bridge, which expands to unsafe FFI glue"
)]

use std::any::Any;
use std::cell::RefCell;
use std::future::Future;
use std::panic::AssertUnwindSafe;
use std::pin::Pin;
use std::rc::Rc;

use kj_rs::KjOwn;

#[cxx::bridge(namespace = "workerd::server::test")]
pub mod ffi {
    #[namespace = "kj::rust"]
    unsafe extern "C++" {
        type AsyncInputStream = kj::io::ffi::AsyncInputStream;
        type AsyncIoStream = kj::io::ffi::AsyncIoStream;
        type AsyncOutputStream = kj::io::ffi::AsyncOutputStream;
    }

    #[namespace = "workerd::server"]
    unsafe extern "C++" {
        include!("workerd/server/factory/loop-io.h");
        type LoopIo = workerd_server::bridge::ffi::LoopIo;
    }

    unsafe extern "C++" {
        include!("workerd/server/server-test-support.h");

        /// The I/O of a test's server: a timer only the test moves, a network of names, entropy
        /// that is the same byte, and the disk.
        type TestIo;

        fn test_io_new(host: Box<NetworkHost>) -> KjRc<TestIo>;
        /// `io`, as the `LoopIo` of a factory, which keeps it alive.
        fn test_io_loop_io(io: &TestIo) -> KjRc<LoopIo>;
        async fn test_io_after_delay(io: &TestIo, seconds: u64) -> Result<()>;
        /// Jumps the timer to its next event; false if there is none.
        fn test_io_advance_to_next_event(io: &TestIo) -> bool;

        /// A `Config` struct in Cap'n Proto's text format as an encoded message, in 8-byte
        /// words. Initializes the autogates from the config's.
        fn parse_config(text: &str) -> Result<Vec<u64>>;

        fn stream_input<'a>(stream: Pin<&'a mut AsyncIoStream>) -> Pin<&'a mut AsyncInputStream>;
        fn stream_output<'a>(stream: Pin<&'a mut AsyncIoStream>) -> Pin<&'a mut AsyncOutputStream>;

        /// Runs `body`, returning the errors it logged.
        fn run_test(body: Box<TestBody>) -> Vec<String>;

        /// A future the event loop polls as a KJ promise, as `promise.eagerlyEvaluate()` has one
        /// polled; dropping it drops the future.
        type EagerTask;
        fn eagerly_evaluate(task: Box<LoopTask>) -> KjOwn<EagerTask>;
    }

    extern "Rust" {
        type NetworkHost;
        /// A connection to the loopback name `address`.
        fn connect(self: &NetworkHost, address: &str) -> Result<KjOwn<AsyncIoStream>>;

        type TestBody;
        fn test_body_run(body: Box<TestBody>);

        type LoopTask;
        async fn loop_task_run(task: Box<LoopTask>);
    }

    impl KjOwn<EagerTask> {}
}

/// How the factory's network connects to a name: through the test's server, once it has one.
pub type Connect = dyn Fn(&str) -> Result<KjOwn<ffi::AsyncIoStream>, cxx::KjError>;

/// What the factory's network connects through, which the test sets once its server exists.
pub struct NetworkHost(Rc<RefCell<Option<Box<Connect>>>>);

impl NetworkHost {
    #[must_use]
    pub fn new(connect: Rc<RefCell<Option<Box<Connect>>>>) -> Box<Self> {
        Box::new(Self(connect))
    }

    fn connect(&self, address: &str) -> Result<KjOwn<ffi::AsyncIoStream>, cxx::KjError> {
        match &*self.0.borrow() {
            Some(connect) => connect(address),
            None => Err(cxx::KjError::new(
                cxx::KjExceptionType::Failed,
                "the test's server was not started".to_owned(),
            )),
        }
    }
}

thread_local! {
    /// The expectations the running test failed (`expect_failed`).
    static FAILURES: RefCell<Vec<String>> = const { RefCell::new(Vec::new()) };
}

/// `KJ_FAIL_EXPECT`: fails the running test, which goes on.
#[track_caller]
pub fn expect_failed(message: &str) {
    let location = std::panic::Location::caller();
    let failure = format!("{}:{}: {message}", location.file(), location.line());
    eprintln!("{failure}");
    FAILURES.with_borrow_mut(|failures| failures.push(failure));
}

/// A future for `eagerly_evaluate`.
pub struct LoopTask(pub Pin<Box<dyn Future<Output = ()>>>);

async fn loop_task_run(task: Box<LoopTask>) {
    task.0.await;
}

pub struct TestBody {
    body: Box<dyn FnOnce()>,
    panic: Rc<RefCell<Option<Box<dyn Any + Send>>>>,
}

#[expect(
    clippy::boxed_local,
    reason = "C++ hands the body over as the bridge's Box"
)]
fn test_body_run(body: Box<TestBody>) {
    let TestBody { body, panic } = *body;
    if let Err(payload) = std::panic::catch_unwind(AssertUnwindSafe(body)) {
        *panic.borrow_mut() = Some(payload);
    }
}

/// Runs `body` as the KJ test runner runs a test: an error logged meanwhile, on this thread or one
/// it starts, fails it, and so does an expectation it fails (`expect_failed`).
///
/// # Panics
///
/// If `body` panics, logged an error, or failed an expectation.
pub fn run_test(body: impl FnOnce() + 'static) {
    FAILURES.with_borrow_mut(Vec::clear);
    let panic = Rc::new(RefCell::new(None));
    let mut errors = ffi::run_test(Box::new(TestBody {
        body: Box::new(body),
        panic: Rc::clone(&panic),
    }));
    if let Some(payload) = panic.take() {
        std::panic::resume_unwind(payload);
    }
    errors.extend(FAILURES.take());
    assert!(
        errors.is_empty(),
        "the test logged errors, which fails it (expect them instead):\n{}",
        errors.join("\n")
    );
}
