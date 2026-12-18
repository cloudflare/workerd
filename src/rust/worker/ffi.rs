// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#![allow(
    unsafe_code,
    reason = "holds a cxx bridge, which expands to unsafe FFI glue"
)]

use std::pin::Pin;

use kj::http::ConnectSettings;
use kj_rs::KjDate;
use kj_rs::KjMaybe;
use kj_rs::KjOwn;

use crate::CustomEvent;
use crate::Result;
use crate::ffi::bridge::AlarmResult;
use crate::ffi::bridge::CustomEventResult;
use crate::ffi::bridge::ScheduledResult;

#[cxx::bridge(namespace = "workerd::rust::worker")]
#[expect(
    clippy::missing_safety_doc,
    reason = "cxx bridge extern decls; safety is uniform"
)]
pub mod bridge {
    #[namespace = "kj::rust"]
    unsafe extern "C++" {
        type HttpMethod = kj::http::ffi::HttpMethod;
        type HttpHeaders = kj::http::ffi::HttpHeaders;
        type HttpServiceResponse = kj::http::ffi::HttpServiceResponse;
        type AsyncInputStream = kj::io::ffi::AsyncInputStream;
        type AsyncIoStream = kj::io::ffi::AsyncIoStream;
        type ConnectResponse = kj::http::ffi::ConnectResponse;
    }

    #[derive(Debug, Clone, PartialEq, Eq)]
    pub enum EventOutcome {
        Unknown = 0,
        Ok = 1,
        Exception = 2,
        ExceededCpu = 3,
        KillSwitch = 4,
        DaemonDown = 5,
        ScriptNotFound = 6,
        Canceled = 7,
        ExceededMemory = 8,
        LoadShed = 9,
        ResponseStreamDisconnected = 10,
        InternalError = 11,
        ExceededWallTime = 12,
        Aborted = 13,
    }

    #[derive(Debug, Clone, PartialEq, Eq)]
    // keep in sync with `src/workerd/io/worker-interface.h`
    pub struct ScheduledResult {
        pub retry: bool,
        pub outcome: EventOutcome,
    }

    #[derive(Debug)]
    // keep in sync with `src/workerd/io/worker-interface.h`
    pub struct AlarmResult {
        pub retry: bool,
        pub retry_counts_against_limit: bool,
        pub outcome: EventOutcome,
        pub error_description: KjMaybe<String>,
        pub deduplicated: bool,
    }

    #[derive(Debug, Clone, Copy, PartialEq, Eq)]
    // keep in sync with `src/workerd/io/worker-interface.h`
    pub struct AlarmOutcome {
        pub retry: bool,
        pub retry_counts_against_limit: bool,
        pub outcome: EventOutcome,
    }

    #[derive(Debug, Clone, PartialEq, Eq)]
    // keep in sync with `src/workerd/io/worker-interface.h`
    pub struct CustomEventResult {
        pub outcome: EventOutcome,
    }

    #[namespace = "kj::rust"]
    extern "C++" {
        type HttpConnectSettings<'a> = kj::http::ConnectSettings<'a>;
    }

    extern "Rust" {
        type Wrapper;

        // Wrap a C++ WorkerInterface as a Rust worker::Interface (via CxxWorkerInterface), then
        // re-expose it to C++ as a WorkerInterface. On its own this is an identity decorator; it
        // exists so C++ can hand a worker to Rust for decoration and get a WorkerInterface back.
        #[expect(
            clippy::unnecessary_box_returns,
            reason = "c++ expects heap-allocation"
        )]
        fn new_cxx_worker(inner: KjOwn<WorkerInterface>) -> Box<Wrapper>;

        /// Creates a `PromisedInterface` for the C++ worker that `start` resolves to. `start` is
        /// not awaited until the first event arrives.
        #[expect(
            clippy::unnecessary_box_returns,
            reason = "c++ expects heap-allocation"
        )]
        fn new_promised_interface(start: KjOwn<WorkerPromise>) -> Box<Wrapper>;

        async unsafe fn request<'a>(
            self: &'a mut Wrapper,
            method: HttpMethod,
            url: &'a [u8],
            headers: &'a HttpHeaders,
            request_body: Pin<&'a mut AsyncInputStream>,
            response: Pin<&'a mut HttpServiceResponse>,
        ) -> Result<()>;

        async unsafe fn connect<'a>(
            self: &'a mut Wrapper,
            host: &'a [u8],
            headers: &'a HttpHeaders,
            connection: Pin<&'a mut AsyncIoStream>,
            response: Pin<&'a mut ConnectResponse>,
            settings: HttpConnectSettings<'a>,
        ) -> Result<()>;

        async unsafe fn prewarm<'a>(self: &'a mut Wrapper, url: &'a [u8]) -> Result<()>;

        async unsafe fn run_scheduled<'a>(
            self: &'a mut Wrapper,
            scheduled_time: KjDate,
            cron: &'a [u8],
        ) -> Result<ScheduledResult>;

        async unsafe fn run_alarm<'a>(
            self: &'a mut Wrapper,
            scheduled_time: KjDate,
            retry_count: u32,
        ) -> Result<AlarmResult>;

        /// Returns the alarm time the actor still has stored, if any, in nanoseconds since the
        /// Unix epoch.
        async unsafe fn abandon_alarm<'a>(
            self: &'a mut Wrapper,
            scheduled_time: KjDate,
        ) -> Result<KjMaybe<i64>>;

        async unsafe fn custom_event<'a>(
            self: &'a mut Wrapper,
            event: KjOwn<CustomEvent>,
        ) -> Result<CustomEventResult>;

        async unsafe fn test<'a>(self: &'a mut Wrapper) -> Result<bool>;

        /// `params` and the result are encoded messages in words; see `Interface::bench`.
        async unsafe fn bench<'a>(self: &'a mut Wrapper, params: &'a [u64]) -> Result<Vec<u64>>;
    }

    unsafe extern "C++" {
        include!("workerd/rust/worker/ffi.h");

        /// Converts a Rust `Interface` into a C++ `WorkerInterface`.
        fn wrapper_into_kj(wrapper: Box<Wrapper>) -> KjOwn<WorkerInterface>;
    }

    unsafe extern "C++" {
        type CustomEvent;
    }

    // `WorkerInterface::AlarmFulfiller` and `WorkerInterface::ScheduleAlarmResult`, which
    // `Worker::Actor::scheduleAlarm()` resolves to. See `crate::AlarmFulfiller`.
    unsafe extern "C++" {
        type AlarmFulfiller;
        type ScheduleAlarmResult;

        /// `AlarmFulfiller::fulfill()`.
        fn alarm_fulfiller_fulfill(fulfiller: Pin<&mut AlarmFulfiller>, outcome: AlarmOutcome);
        /// `AlarmFulfiller::reject()`.
        fn alarm_fulfiller_reject(fulfiller: Pin<&mut AlarmFulfiller>, exception: KjException);
        /// `AlarmFulfiller::cancel()`.
        fn alarm_fulfiller_cancel(fulfiller: Pin<&mut AlarmFulfiller>);

        /// Whether `result` holds an `AlarmOutcome` rather than an `AlarmFulfiller`.
        fn schedule_alarm_result_is_outcome(result: &ScheduleAlarmResult) -> bool;
        /// The `AlarmOutcome` that `result` holds.
        fn schedule_alarm_result_outcome(result: &ScheduleAlarmResult) -> AlarmOutcome;
        /// The `AlarmFulfiller` that `result` holds.
        fn schedule_alarm_result_into_fulfiller(
            result: KjOwn<ScheduleAlarmResult>,
        ) -> KjOwn<AlarmFulfiller>;
    }

    // Reverse direction: call a C++ `workerd::WorkerInterface` from Rust. Lets a Rust
    // `worker::Interface` decorate/delegate to a C++ worker (see `CxxWorkerInterface`).
    unsafe extern "C++" {
        type WorkerInterface;

        /// Fails for an `OTHER` method whose name `kj::HttpMethod::parse()` refuses.
        async unsafe fn worker_request<'a>(
            worker: Pin<&'a mut WorkerInterface>,
            method: HttpMethod,
            url: &'a [u8],
            headers: &'a HttpHeaders,
            request_body: Pin<&'a mut AsyncInputStream>,
            response: Pin<&'a mut HttpServiceResponse>,
        ) -> Result<()>;

        async unsafe fn worker_connect<'a>(
            worker: Pin<&'a mut WorkerInterface>,
            host: &'a [u8],
            headers: &'a HttpHeaders,
            connection: Pin<&'a mut AsyncIoStream>,
            response: Pin<&'a mut ConnectResponse>,
            settings: HttpConnectSettings<'a>,
        ) -> Result<()>;

        async unsafe fn worker_prewarm<'a>(
            worker: Pin<&'a mut WorkerInterface>,
            url: &'a [u8],
        ) -> Result<()>;

        // Dates cross as i64 nanoseconds since the Unix epoch (kj_rs::repr::{to,from}Nanos), to
        // avoid marshalling KjDate through an extern "C++" boundary.
        async unsafe fn worker_run_scheduled<'a>(
            worker: Pin<&'a mut WorkerInterface>,
            scheduled_time_nanos: i64,
            cron: &'a [u8],
        ) -> Result<ScheduledResult>;

        async unsafe fn worker_run_alarm<'a>(
            worker: Pin<&'a mut WorkerInterface>,
            scheduled_time_nanos: i64,
            retry_count: u32,
        ) -> Result<AlarmResult>;

        /// Returns the alarm time the actor still has stored, if any, in nanoseconds since the
        /// Unix epoch.
        async unsafe fn worker_abandon_alarm<'a>(
            worker: Pin<&'a mut WorkerInterface>,
            scheduled_time_nanos: i64,
        ) -> Result<KjMaybe<i64>>;

        // Takes ownership of the event and forwards it to the C++ worker.
        async unsafe fn worker_custom_event(
            worker: Pin<&mut WorkerInterface>,
            event: KjOwn<CustomEvent>,
        ) -> Result<CustomEventResult>;

        async unsafe fn worker_test<'a>(worker: Pin<&'a mut WorkerInterface>) -> Result<bool>;

        /// Runs `worker`'s bench handler. `params` is an encoded `BenchParams` message in words;
        /// returns the `BenchReport.Group` it filled in, encoded in words.
        async unsafe fn worker_bench<'a>(
            worker: Pin<&'a mut WorkerInterface>,
            params: &'a [u64],
        ) -> Result<Vec<u64>>;

        /// Calls `event->notSupported()`, which produces the event's result for a target that
        /// cannot handle it. Takes ownership of the event and keeps it alive until the result
        /// is ready.
        async fn custom_event_not_supported(event: KjOwn<CustomEvent>)
        -> Result<CustomEventResult>;

        /// Calls `event->failed(exception)` to tell an event why its target never ran it,
        /// before the event is dropped. Returns `Result` because `failed()` is virtual and may
        /// throw.
        fn custom_event_failed(event: KjOwn<CustomEvent>, exception: KjException) -> Result<()>;

        /// A `kj::Promise<kj::Own<WorkerInterface>>`: a worker that is still starting.
        type WorkerPromise;

        /// Awaits `promise` and returns the worker it resolves to, or its error.
        async fn worker_promise_await(
            promise: KjOwn<WorkerPromise>,
        ) -> Result<KjOwn<WorkerInterface>>;
    }

    impl Box<Wrapper> {}
}

pub struct Wrapper {
    worker: Box<dyn crate::Interface>,
}

#[expect(
    clippy::unnecessary_box_returns,
    reason = "c++ expects heap-allocation"
)]
fn new_cxx_worker(inner: kj_rs::KjOwn<bridge::WorkerInterface>) -> Box<Wrapper> {
    crate::Interface::into_ffi(crate::CxxWorkerInterface::new(inner))
}

#[expect(
    clippy::unnecessary_box_returns,
    reason = "c++ expects heap-allocation"
)]
fn new_promised_interface(start: KjOwn<bridge::WorkerPromise>) -> Box<Wrapper> {
    crate::Interface::into_ffi(crate::PromisedInterface::new(bridge::worker_promise_await(
        start,
    )))
}

impl Wrapper {
    pub(crate) fn new(worker: Box<dyn crate::Interface>) -> Self {
        Self { worker }
    }

    async fn request<'a>(
        &'a mut self,
        method: bridge::HttpMethod,
        url: &'a [u8],
        headers: &'a bridge::HttpHeaders,
        request_body: Pin<&'a mut bridge::AsyncInputStream>,
        response: Pin<&'a mut bridge::HttpServiceResponse>,
    ) -> Result<()> {
        let method = kj::http::Method::from(method);
        let response = crate::ServiceResponse::from(response);
        self.worker
            .request(method, url, headers.into(), request_body, response)
            .await?;
        Ok(())
    }

    async fn connect<'a>(
        &'a mut self,
        host: &'a [u8],
        headers: &'a bridge::HttpHeaders,
        connection: Pin<&'a mut bridge::AsyncIoStream>,
        response: Pin<&'a mut bridge::ConnectResponse>,
        settings: ConnectSettings<'a>,
    ) -> Result<()> {
        let response = crate::ConnectResponse::from(response);
        self.worker
            .connect(host, headers.into(), connection, response, settings)
            .await?;
        Ok(())
    }

    async fn prewarm(&mut self, url: &[u8]) -> Result<()> {
        self.worker.prewarm(&String::from_utf8_lossy(url)).await?;
        Ok(())
    }

    async fn run_scheduled(
        &mut self,
        scheduled_time: KjDate,
        cron: &[u8],
    ) -> Result<ScheduledResult> {
        let scheduled_time = scheduled_time.into();
        let result = self
            .worker
            .run_scheduled(&scheduled_time, &String::from_utf8_lossy(cron))
            .await?;
        Ok(result.into())
    }

    async fn run_alarm(&mut self, scheduled_time: KjDate, retry_count: u32) -> Result<AlarmResult> {
        let scheduled_time = scheduled_time.into();
        let result = self.worker.run_alarm(&scheduled_time, retry_count).await?;
        Ok(result.into())
    }

    async fn abandon_alarm(&mut self, scheduled_time: KjDate) -> Result<KjMaybe<i64>> {
        let scheduled_time = scheduled_time.into();
        let stored = self.worker.abandon_alarm(&scheduled_time).await?;
        Ok(stored.map(|time| KjDate::from(time).nanoseconds()).into())
    }

    async fn custom_event(&mut self, event: KjOwn<CustomEvent>) -> Result<CustomEventResult> {
        let result = self.worker.custom_event(event).await?;
        Ok(result.into())
    }

    async fn test(&mut self) -> Result<bool> {
        let result = self.worker.test().await?;
        Ok(result)
    }

    async fn bench(&mut self, params: &[u64]) -> Result<Vec<u64>> {
        self.worker.bench(params).await
    }
}

impl From<crate::ScheduledResult> for bridge::ScheduledResult {
    fn from(value: crate::ScheduledResult) -> Self {
        Self {
            retry: value.retry,
            outcome: value.outcome.into(),
        }
    }
}

impl From<crate::AlarmResult> for bridge::AlarmResult {
    fn from(value: crate::AlarmResult) -> Self {
        Self {
            retry: value.retry,
            retry_counts_against_limit: value.retry_counts_against_limit,
            outcome: value.outcome.into(),
            error_description: value.error_description.into(),
            deduplicated: value.deduplicated,
        }
    }
}

impl From<crate::AlarmOutcome> for bridge::AlarmOutcome {
    fn from(value: crate::AlarmOutcome) -> Self {
        Self {
            retry: value.retry,
            retry_counts_against_limit: value.retry_counts_against_limit,
            outcome: value.outcome.into(),
        }
    }
}

impl From<crate::CustomEventResult> for bridge::CustomEventResult {
    fn from(value: crate::CustomEventResult) -> Self {
        Self {
            outcome: value.outcome.into(),
        }
    }
}

impl From<outcome_capnp::EventOutcome> for bridge::EventOutcome {
    fn from(value: outcome_capnp::EventOutcome) -> Self {
        match value {
            outcome_capnp::EventOutcome::Unknown => Self::Unknown,
            outcome_capnp::EventOutcome::Ok => Self::Ok,
            outcome_capnp::EventOutcome::Exception => Self::Exception,
            outcome_capnp::EventOutcome::ExceededCpu => Self::ExceededCpu,
            outcome_capnp::EventOutcome::KillSwitch => Self::KillSwitch,
            outcome_capnp::EventOutcome::DaemonDown => Self::DaemonDown,
            outcome_capnp::EventOutcome::ScriptNotFound => Self::ScriptNotFound,
            outcome_capnp::EventOutcome::Canceled => Self::Canceled,
            outcome_capnp::EventOutcome::ExceededMemory => Self::ExceededMemory,
            outcome_capnp::EventOutcome::LoadShed => Self::LoadShed,
            outcome_capnp::EventOutcome::ResponseStreamDisconnected => {
                Self::ResponseStreamDisconnected
            }
            outcome_capnp::EventOutcome::InternalError => Self::InternalError,
            outcome_capnp::EventOutcome::ExceededWallTime => Self::ExceededWallTime,
            outcome_capnp::EventOutcome::Aborted => Self::Aborted,
        }
    }
}
