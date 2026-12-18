// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

//! Worker interface crate.
//!
//! This crate contains Rust's counterpart of `workerd::WorkerInterface`, necessary ffi bindings
//! and several simple interface implementations.
//!
//! The intended way to use this crate is to `use worker` and reference `worker::Interface` trait
//! in your code.
//!
//! Current limitations:
//! - most parameters are opaque c++ types

mod alarm;
pub mod cxx_worker;
pub mod error;
pub mod exception;
pub mod failure;
pub mod ffi;
pub mod kill_switch;
pub mod ok;
pub mod promised;

use std::time::SystemTime;

use cxx::KjException;
pub use kj::http::ConnectResponse;
pub use kj::http::ConnectSettings;
pub use kj::http::HeaderId;
pub use kj::http::Headers;
pub use kj::http::HeadersRef;
pub use kj::http::Method;
pub use kj::http::Service;
pub use kj::http::ServiceResponse;
pub use kj::io::AsyncInputStream;
pub use kj::io::AsyncIoStream;
pub use kj_rs::KjOwn;
use outcome_capnp::EventOutcome;

pub use crate::alarm::AlarmFulfiller;
pub use crate::alarm::ScheduleAlarmResult;
pub use crate::cxx_worker::CxxWorkerInterface;
pub use crate::ffi::Wrapper;
pub use crate::ffi::bridge::CustomEvent;
pub use crate::ffi::bridge::WorkerInterface;
pub use crate::promised::PromisedInterface;

pub type Result<T> = std::result::Result<T, KjException>;

/// An interface representing the services made available by a worker/pipeline to handle a request.
/// Corresponds to `workerd::WorkerInterface`
#[async_trait::async_trait(?Send)]
pub trait Interface: kj::http::Service {
    /// Hints that this worker will likely be invoked in the near future, so should be warmed up now.
    /// This method should also call `prewarm()` on any subsequent pipeline stages that are expected
    /// to be invoked.
    ///
    /// If `prewarm()` has to do anything asynchronous, it should use "waitUntil" tasks.
    async fn prewarm(&mut self, _url: &str) -> Result<()> {
        Ok(())
    }

    /// Trigger a scheduled event with the given scheduled (unix timestamp) time and cron string.
    /// The cron string must be valid until the returned promise completes.
    /// Async work is queued in a "waitUntil" task set.
    async fn run_scheduled(
        &mut self,
        scheduled_time: &SystemTime,
        cron: &str,
    ) -> Result<ScheduledResult>;

    /// Trigger an alarm event with the given scheduled (unix timestamp) time.
    async fn run_alarm(
        &mut self,
        scheduled_time: &SystemTime,
        retry_count: u32,
    ) -> Result<AlarmResult>;

    /// Called when the alarm manager has given up retrying an alarm after too many counted
    /// failures. The actor should clear its alarm state so `getAlarm()` reflects the deletion.
    /// Returns the actor's stored alarm time if it differs from `scheduled_time` (the user set a
    /// new alarm), or `None` if the alarm was cleared or no alarm was stored.
    ///
    /// The default does nothing, so implementors that do not host actors need not override it.
    async fn abandon_alarm(&mut self, _scheduled_time: &SystemTime) -> Result<Option<SystemTime>> {
        Ok(None)
    }

    /// Run the test handler. The returned promise resolves to true or false to indicate that the test
    /// passed or failed. In the case of a failure, information should have already been written to
    /// stderr and to the devtools; there is no need for the caller to write anything further. (If the
    /// promise rejects, this indicates a bug in the test harness itself.)
    async fn test(&mut self) -> Result<bool> {
        Ok(false)
    }

    /// Run the bench handler with `params`, an encoded `BenchParams` message (bench.capnp) in
    /// words. Returns the `BenchReport.Group` the handler filled in, encoded in words, without its
    /// name, which the caller sets. Failures in user code are recorded in the group; an error
    /// means the handler couldn't be run at all. Only `workerd bench` calls this.
    ///
    /// The default fails as C++ `WorkerInterface::bench()` does, for a service without a bench
    /// handler.
    async fn bench(&mut self, _params: &[u64]) -> Result<Vec<u64>> {
        Err(kj::not_implemented!("this service doesn't support bench()").into())
    }

    /// Allows delivery of a variety of event types by implementing a callback that delivers the
    /// event to a particular isolate. If and when the event is delivered to an isolate,
    /// `callback->run()` will be called inside a fresh `IoContext::IncomingRequest` to begin the
    /// event.
    ///
    /// If the event needs to return some sort of result, it's the responsibility of the callback to
    /// store that result in a side object that the event's invoker can inspect after the promise has
    /// resolved.
    ///
    /// Note that it is guaranteed that if the returned promise is canceled, `event` will be dropped
    /// immediately; if its callbacks have not run yet, they will not run at all. So, a `CustomEvent`
    /// implementation can hold references to objects it doesn't own as long as the returned promise
    /// will be canceled before those objects go away.
    ///
    /// The default answers the event with [`not_supported`], which is what a C++
    /// `WorkerInterface` does when it returns `event->notSupported()`.
    async fn custom_event(&mut self, event: KjOwn<CustomEvent>) -> Result<CustomEventResult> {
        not_supported(event).await
    }

    /// Convert `self` into the structure suitable for passing to C++ through the FFI layer. To get
    /// a C++ `workerd::WorkerInterface` instead, call [`Interface::into_kj`].
    fn into_ffi(self) -> Box<ffi::Wrapper>
    where
        Self: Sized + 'static,
    {
        Box::new(ffi::Wrapper::new(Box::new(self)))
    }

    /// Converts `self` into a C++ `WorkerInterface`.
    fn into_kj(self) -> KjOwn<WorkerInterface>
    where
        Self: Sized + 'static,
    {
        ffi::bridge::wrapper_into_kj(Interface::into_ffi(self))
    }
}

/// Answers `event` on behalf of a target that does not support it.
///
/// Calls `CustomEvent::notSupported()`, which each event type implements (typically by raising
/// an error), and keeps `event` alive until the result is ready.
pub async fn not_supported(event: KjOwn<CustomEvent>) -> Result<CustomEventResult> {
    let result = ffi::bridge::custom_event_not_supported(event).await?;
    Ok(result.into())
}

/// Result of a scheduled event.
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct ScheduledResult {
    pub retry: bool,
    pub outcome: EventOutcome,
}

/// Result of an alarm event.
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct AlarmResult {
    pub retry: bool,
    pub retry_counts_against_limit: bool,
    pub outcome: EventOutcome,
    pub error_description: Option<String>,
    /// Whether this delivery waited for another delivery of the alarm for the same scheduled
    /// time, rather than running the handler itself.
    pub deduplicated: bool,
}

impl AlarmResult {
    /// The outcome of the alarm, which the alarms that wait for it get: C++
    /// `AlarmResult::asOutcome()`.
    #[must_use]
    pub fn as_outcome(&self) -> AlarmOutcome {
        AlarmOutcome {
            retry: self.retry,
            retry_counts_against_limit: self.retry_counts_against_limit,
            outcome: self.outcome,
        }
    }
}

impl From<AlarmOutcome> for AlarmResult {
    /// The result of an alarm that got `outcome` from another alarm, with no error description.
    fn from(outcome: AlarmOutcome) -> Self {
        Self {
            retry: outcome.retry,
            retry_counts_against_limit: outcome.retry_counts_against_limit,
            outcome: outcome.outcome,
            error_description: None,
            deduplicated: false,
        }
    }
}

/// The outcome of an alarm: an [`AlarmResult`] without its error description, which every alarm
/// that waits for the alarm gets. C++ `WorkerInterface::AlarmOutcome`.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct AlarmOutcome {
    pub retry: bool,
    pub retry_counts_against_limit: bool,
    pub outcome: EventOutcome,
}

/// Result of a custom event.
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct CustomEventResult {
    pub outcome: EventOutcome,
}

#[cfg(test)]
#[path = "lib-test.rs"]
mod tests;
