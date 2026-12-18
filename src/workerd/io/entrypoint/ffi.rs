// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

//! The bridge to the C++ calls in `ffi.h`, and the events that C++ hands to Rust through it.
//!
//! Each C++ call does its work when it is called, an async one included: it returns a future for
//! what remains to wait for. A panic in a Rust function that C++ calls reaches C++ as a KJ
//! exception, through the cxx bridge, and kj-rs turns a panic while polling or dropping a future
//! that C++ waits for into a KJ exception or a log line.

#![allow(
    unsafe_code,
    reason = "the cxx bridge expands to unsafe FFI glue, invocation_request() returns a reference, \
              and invocation_run_alarm_handler() returns a future that refers to the request"
)]

use std::future::Future;
use std::pin::Pin;

use cxx::KjException;
use kj_rs::KjDate;
use kj_rs::KjOwn;

#[cxx::bridge(namespace = "workerd::entrypoint")]
pub mod bridge {
    #[namespace = "workerd::rust::worker"]
    unsafe extern "C++" {
        include!("workerd/rust/worker/ffi.rs.h");

        type AlarmOutcome = worker::ffi::bridge::AlarmOutcome;
        type ScheduledResult = worker::ffi::bridge::ScheduledResult;
    }

    #[namespace = "workerd::io_context"]
    unsafe extern "C++" {
        include!("workerd/io/io-context/ffi.h");

        type IncomingRequest = io_context::IncomingRequest;
        type RunPrelude = io_context::RunPrelude;
    }

    #[namespace = "kj::rust"]
    unsafe extern "C++" {
        include!("workerd/rust/kj/ffi.h");

        type TaskSet = io_context::TaskSet;
    }

    unsafe extern "C++" {
        include!("workerd/io/entrypoint/ffi.h");

        type Invocation;

        /// # Safety
        /// The request has not been taken out of `invocation`.
        unsafe fn invocation_request<'a>(
            invocation: Pin<&'a mut Invocation>,
        ) -> Pin<&'a mut IncomingRequest>;
        fn invocation_take_request(invocation: Pin<&mut Invocation>) -> KjOwn<IncomingRequest>;
        fn invocation_start_scheduled_in_wait_until(
            invocation: Pin<&mut Invocation>,
            scheduled_time: KjDate,
            cron: &[u8],
        ) -> Result<()>;

        /// The C++ result of an alarm, which Rust hands back to C++ unchanged: see `AlarmResult`
        /// in `ffi.h`.
        type AlarmResult;

        /// Runs the alarm handler: see `invocation_run_alarm_handler()` in `ffi.h`.
        ///
        /// # Safety
        /// The request has not been taken out of `invocation`.
        async unsafe fn invocation_run_alarm_handler<'a>(
            invocation: Pin<&'a mut Invocation>,
            scheduled_time: KjDate,
            retry_count: u32,
        ) -> Result<KjOwn<AlarmResult>>;
        /// `AlarmResult::asOutcome()`.
        fn alarm_result_outcome(result: &AlarmResult) -> AlarmOutcome;
        /// The result of an alarm that got `outcome` from another alarm.
        fn alarm_result_from_outcome(outcome: AlarmOutcome) -> KjOwn<AlarmResult>;
        /// The result of an alarm that waited for another alarm for the same time.
        fn alarm_result_deduplicated(outcome: AlarmOutcome) -> KjOwn<AlarmResult>;

        fn invocation_take_test_handler_lookup(
            invocation: Pin<&mut Invocation>,
        ) -> KjOwn<RunPrelude>;
        fn invocation_take_bench_start(
            invocation: Pin<&mut Invocation>,
            params: &[u64],
        ) -> KjOwn<RunPrelude>;
        fn invocation_wait_until_tasks<'a>(
            invocation: Pin<&'a mut Invocation>,
        ) -> Pin<&'a mut TaskSet>;
    }

    extern "Rust" {
        type ScheduledEvent;

        /// Starts the scheduled event of `invocation`: see `runScheduled()` in `ffi.h`.
        fn scheduled_event_start(
            invocation: KjOwn<Invocation>,
            scheduled_time: KjDate,
            cron: &[u8],
        ) -> Result<Box<ScheduledEvent>>;
        async fn scheduled_event_finish(event: Box<ScheduledEvent>) -> Result<ScheduledResult>;

        type AlarmEvent;

        /// Starts the alarm event of `invocation`: see `runAlarm()` in `ffi.h`.
        fn alarm_event_start(
            invocation: KjOwn<Invocation>,
            scheduled_time: KjDate,
            retry_count: u32,
        ) -> Result<Box<AlarmEvent>>;
        async fn alarm_event_finish(event: Box<AlarmEvent>) -> Result<KjOwn<AlarmResult>>;

        type TestEvent;

        /// Starts the test event of `invocation`: see `runTest()` in `ffi.h`.
        fn test_event_start(invocation: KjOwn<Invocation>) -> Result<Box<TestEvent>>;
        async fn test_event_finish(event: Box<TestEvent>) -> Result<bool>;

        type BenchEvent;

        /// Starts the bench event of `invocation`: see `runBench()` in `ffi.h`.
        fn bench_event_start(
            invocation: KjOwn<Invocation>,
            params: &[u64],
        ) -> Result<Box<BenchEvent>>;
        async fn bench_event_finish(event: Box<BenchEvent>) -> Result<Vec<u64>>;
    }
}

/// The request of `invocation`: see `invocation_request()` in `ffi.h`.
pub fn request(invocation: Pin<&mut bridge::Invocation>) -> Pin<&mut bridge::IncomingRequest> {
    // SAFETY: the typestates in `lib.rs` take the request out only when they finish or drain it,
    // after which nothing they call on the invocation reaches the request.
    unsafe { bridge::invocation_request(invocation) }
}

/// What a scheduled event that Rust has started finishes with.
type ScheduledFinish = Pin<Box<dyn Future<Output = Result<bridge::ScheduledResult, KjException>>>>;

/// A scheduled event that Rust has started, until it finishes.
pub struct ScheduledEvent(ScheduledFinish);

fn scheduled_event_start(
    invocation: KjOwn<bridge::Invocation>,
    scheduled_time: KjDate,
    cron: &[u8],
) -> Result<Box<ScheduledEvent>, KjException> {
    let finished =
        crate::scheduled::start(crate::Invocation::new(invocation), scheduled_time, cron)?;
    Ok(Box::new(ScheduledEvent(Box::pin(async move {
        Ok(finished.await?.into())
    }))))
}

async fn scheduled_event_finish(
    event: Box<ScheduledEvent>,
) -> Result<bridge::ScheduledResult, KjException> {
    event.0.await
}

/// The alarm handler's run for `invocation`: see `invocation_run_alarm_handler()` in `ffi.h`.
pub fn run_alarm_handler(
    invocation: Pin<&mut bridge::Invocation>,
    scheduled_time: KjDate,
    retry_count: u32,
) -> impl Future<Output = Result<KjOwn<bridge::AlarmResult>, KjException>> {
    // SAFETY: the alarm event takes the request out of the invocation only to drain it, which it
    // does after the run's future, which borrows the invocation, is gone.
    unsafe { bridge::invocation_run_alarm_handler(invocation, scheduled_time, retry_count) }
}

/// An alarm event that Rust has started, until it finishes.
pub struct AlarmEvent(crate::alarm::AlarmFuture);

fn alarm_event_start(
    invocation: KjOwn<bridge::Invocation>,
    scheduled_time: KjDate,
    retry_count: u32,
) -> Result<Box<AlarmEvent>, KjException> {
    let finished = crate::alarm::start(
        crate::Invocation::new(invocation),
        scheduled_time,
        retry_count,
    )?;
    Ok(Box::new(AlarmEvent(finished)))
}

async fn alarm_event_finish(
    event: Box<AlarmEvent>,
) -> Result<KjOwn<bridge::AlarmResult>, KjException> {
    event.0.await
}

/// What a test event that Rust has started finishes with: whether the test passed.
type TestFinish = Pin<Box<dyn Future<Output = Result<bool, KjException>>>>;

/// A test event that Rust has started, until it finishes.
pub struct TestEvent(TestFinish);

fn test_event_start(invocation: KjOwn<bridge::Invocation>) -> Result<Box<TestEvent>, KjException> {
    let finished = crate::test::start(crate::Invocation::new(invocation))?;
    Ok(Box::new(TestEvent(Box::pin(finished))))
}

async fn test_event_finish(event: Box<TestEvent>) -> Result<bool, KjException> {
    event.0.await
}

/// What a bench event that Rust has started finishes with: its group, encoded, in words.
type BenchFinish = Pin<Box<dyn Future<Output = Result<Vec<u64>, KjException>>>>;

/// A bench event that Rust has started, until it finishes.
pub struct BenchEvent(BenchFinish);

fn bench_event_start(
    invocation: KjOwn<bridge::Invocation>,
    params: &[u64],
) -> Result<Box<BenchEvent>, KjException> {
    let finished = crate::bench::start(crate::Invocation::new(invocation), params)?;
    Ok(Box::new(BenchEvent(Box::pin(finished))))
}

async fn bench_event_finish(event: Box<BenchEvent>) -> Result<Vec<u64>, KjException> {
    event.0.await
}
