// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

//! The delivery of OTLP exports to the collector `tracing.otlp` names.
//!
//! Workers' span submitters (io/otlp-span-submitter.h) hand each encoded
//! `ExportTraceServiceRequest`, and with `exportLogs` each `ExportLogsServiceRequest`, to the
//! C++ `RustOtlpSpanExporter` that [`OtlpExporter`] builds, which passes it to [`otlp_export`]
//! here. The server passes that exporter with each request of a worker whose invocations it
//! exports.
//!
//! Each signal has its own [`Queue`], shared by every worker of the server: a queue joins
//! requests by concatenating them, which only works for requests of one message type. A queue
//! bounds what waits, how many POSTs are in flight and how long each may take; its [`Transport`]
//! makes the POST.
//!
//! Submitters may outlive the services, so the C++ side holds only a weak [`OtlpExportHandle`]:
//! once the server unlinks the exporter (or drops it), exports are dropped and the collector's
//! service graph is released.

use std::cell::Cell;
use std::cell::RefCell;
use std::collections::VecDeque;
use std::future::Future;
use std::future::poll_fn;
use std::rc::Rc;
use std::rc::Weak;
use std::sync::Arc;
use std::sync::LazyLock;
use std::sync::Mutex;
use std::sync::PoisonError;
use std::task::Context;
use std::task::Poll;
use std::task::Waker;
use std::time::Duration;
use std::time::Instant;

use futures::future::Either;
use futures::future::LocalBoxFuture;
use futures::future::select;
use kj::http::HeaderId;
use kj::http::HeaderTable;
use kj::http::Headers;
use kj::http::Method;
use kj::io::AsyncOutputStream;
use kj_rs::KjMaybe;
use kj_rs::KjOwn;
use kj_rs::KjRc;

use crate::Result;
use crate::bridge::ffi;
use crate::bridge::ffi::OtlpSignal;
use crate::channels::Channel;
use crate::channels::WorkerInterface;
use crate::config::Factory;
use crate::services::header_table;

/// Requests waiting to be posted, per queue. Shared across the server's workers.
const QUEUE_SIZE: usize = 4096;
/// POSTs in flight at once, per queue.
const MAX_CONCURRENT_REQUESTS: u32 = 16;
/// The size a batch grows to before it is posted.
const BATCH_SIZE_BYTES: usize = 1024 * 1024;
/// How long a POST may take, its response body included.
const REQUEST_TIMEOUT: Duration = Duration::from_secs(10);
/// How often a full queue says it drops requests.
const FULL_WARNING_INTERVAL: Duration = Duration::from_hours(1);

/// Where a queue's batches go.
pub trait Transport {
    /// Completes after the collector's response body has been consumed. Dropping the future
    /// cancels the request and releases its resources.
    fn post(&self, request: Vec<u8>) -> LocalBoxFuture<'_, Result<()>>;
}

/// The event loop a queue runs on: its timer and its background tasks.
pub trait Driver {
    /// Completes `delay` from now.
    fn sleep(&self, delay: Duration) -> LocalBoxFuture<'static, ()>;
    /// Runs `task` as a background task, starting on a later turn of the loop.
    fn spawn(&self, task: LocalBoxFuture<'static, ()>);
}

impl Driver for Rc<Factory> {
    fn sleep(&self, delay: Duration) -> LocalBoxFuture<'static, ()> {
        let factory = Self::clone(self);
        Box::pin(async move { Factory::sleep(&factory, delay).await })
    }

    fn spawn(&self, task: LocalBoxFuture<'static, ()>) {
        self.spawn_detached(task);
    }
}

/// A POST loop in flight: taken out and dropped to cancel it.
///
/// Not `Factory::spawn`'s `RemoteHandle`: that task's first poll waits for a later turn of the
/// loop, which would delay the first POST past the export, and dropping the handle drops the
/// future only at its next poll, so `unlink` could not cancel requests before it returns.
type Runner = RefCell<Option<LocalBoxFuture<'static, ()>>>;

/// Bounded delivery of encoded export requests of one message type. The transport owns the
/// collector connection; the queue owns batching, concurrent requests, and their timeouts.
pub struct Queue {
    driver: Rc<dyn Driver>,
    full_warning: Arc<FullWarning>,
    /// With a `linger`, a request waits up to that long to be batched with later ones: until
    /// then one POST at a time is made, and more only once a full batch is pending.
    linger: Duration,
    /// None once unlinked.
    transport: RefCell<Option<Rc<dyn Transport>>>,
    pending: RefCell<VecDeque<Vec<u8>>>,
    pending_bytes: Cell<usize>,
    running: Cell<u32>,
    runners: RefCell<Vec<Weak<Runner>>>,
}

impl Queue {
    /// A full queue says so through `full_warning`, which the server's queues share
    /// ([`FULL_WARNING`]).
    pub fn new(
        transport: Rc<dyn Transport>,
        driver: Rc<dyn Driver>,
        linger: Duration,
        full_warning: Arc<FullWarning>,
    ) -> Rc<Self> {
        Rc::new(Self {
            driver,
            full_warning,
            linger,
            transport: RefCell::new(Some(transport)),
            pending: RefCell::default(),
            pending_bytes: Cell::new(0),
            running: Cell::new(0),
            runners: RefCell::default(),
        })
    }

    /// Queues `request`, which holds `count` spans or log records, or drops it when the queue is
    /// full or unlinked.
    pub fn export(self: &Rc<Self>, request: &[u8], count: u32) {
        if self.transport.borrow().is_none() {
            return;
        }
        if self.pending.borrow().len() >= QUEUE_SIZE {
            self.full_warning.log(count);
            return;
        }
        let request = request.to_vec();
        self.pending_bytes
            .set(self.pending_bytes.get() + request.len());
        self.pending.borrow_mut().push_back(request);
        let running = self.running.get();
        let batch =
            self.linger.is_zero() || running == 0 || self.pending_bytes.get() >= BATCH_SIZE_BYTES;
        if batch && running < MAX_CONCURRENT_REQUESTS {
            self.running.set(running + 1);
            self.start();
        }
    }

    /// Disables exports before cancelling requests, which may themselves close exported spans
    /// that come back to [`Queue::export`].
    pub fn unlink(&self) {
        let transport = self.transport.borrow_mut().take();
        self.pending.borrow_mut().clear();
        self.pending_bytes.set(0);
        let runners = std::mem::take(&mut *self.runners.borrow_mut());
        for runner in runners.iter().filter_map(Weak::upgrade) {
            // A runner being polled is the caller of this unlink; it ends on its own, as it finds
            // the transport gone.
            let future = runner
                .try_borrow_mut()
                .ok()
                .and_then(|mut slot| slot.take());
            drop(future);
        }
        drop(transport);
    }

    /// Starts a POST loop. Its first turn runs here, up to its first wait, as a KJ coroutine
    /// would: without a linger, or with a full batch, its POST starts within the export. The
    /// factory's task set polls it from then on.
    fn start(self: &Rc<Self>) {
        let runner: Rc<Runner> = Rc::new(RefCell::new(Some(Box::pin(Rc::clone(self).run()))));
        // The task polls the runner again before it can be woken, so a wake meanwhile is moot.
        if poll_runner(&runner, &mut Context::from_waker(Waker::noop())).is_ready() {
            return;
        }
        {
            let mut runners = self.runners.borrow_mut();
            runners.retain(|r| r.strong_count() > 0);
            runners.push(Rc::downgrade(&runner));
        }
        self.driver
            .spawn(Box::pin(poll_fn(move |cx| poll_runner(&runner, cx))));
    }

    /// Posts batches until none is pending. Failed batches are not retried: it keeps draining,
    /// so that a collector can recover.
    async fn run(self: Rc<Self>) {
        let _running = Running(Rc::clone(&self));
        loop {
            if self.pending.borrow().is_empty() {
                break;
            }
            if self.pending_bytes.get() < BATCH_SIZE_BYTES && !self.linger.is_zero() {
                self.driver.sleep(self.linger).await;
                if self.pending.borrow().is_empty() {
                    break;
                }
            }
            let request = self.take_batch();
            let Some(transport) = self.transport.borrow().clone() else {
                break;
            };
            let result = timeout(transport.post(request), self.driver.sleep(REQUEST_TIMEOUT)).await;
            if let Err(error) = result {
                let exception = ffi::exception_text(cxx::KjException::from(error));
                tracing::error!(exception = %exception, "error exporting spans to the OTLP collector");
            }
        }
    }

    /// The next batch: the first pending request, joined by those after it until the batch
    /// reaches the threshold, which it exceeds by at most one request. Concatenated export
    /// requests join their repeated top-level fields.
    fn take_batch(&self) -> Vec<u8> {
        let mut pending = self.pending.borrow_mut();
        let Some(mut batch) = pending.pop_front() else {
            return Vec::new();
        };
        self.pending_bytes
            .set(self.pending_bytes.get() - batch.len());
        if batch.len() >= BATCH_SIZE_BYTES {
            return batch;
        }
        while batch.len() < BATCH_SIZE_BYTES {
            let Some(next) = pending.pop_front() else {
                break;
            };
            self.pending_bytes
                .set(self.pending_bytes.get() - next.len());
            batch.extend_from_slice(&next);
        }
        batch
    }
}

/// Releases a runner's concurrency slot when it ends or is cancelled.
struct Running(Rc<Queue>);

impl Drop for Running {
    fn drop(&mut self) {
        self.0.running.set(self.0.running.get() - 1);
    }
}

fn poll_runner(runner: &Runner, cx: &mut Context<'_>) -> Poll<()> {
    let mut slot = runner.borrow_mut();
    let Some(future) = slot.as_mut() else {
        return Poll::Ready(());
    };
    if future.as_mut().poll(cx).is_pending() {
        return Poll::Pending;
    }
    *slot = None;
    Poll::Ready(())
}

/// `kj::Timer::timeoutAfter`: `post`, unless `expiry` comes first. Either way the other is
/// dropped, and so cancelled, by the time this returns. `expiry` comes from [`Driver::sleep`],
/// not `tokio::time`, so that it runs on the factory's KJ timer, and on a mock clock in tests.
async fn timeout(
    post: impl Future<Output = Result<()>>,
    expiry: impl Future<Output = ()>,
) -> Result<()> {
    let post = std::pin::pin!(post);
    let expiry = std::pin::pin!(expiry);
    match select(post, expiry).await {
        Either::Left((result, _)) => result,
        Either::Right(((), _)) => Err(kj::overloaded!("operation timed out")),
    }
}

/// The warning that a full queue dropped a request, logged at most once an hour, as
/// `LOG_WARNING_PERIODICALLY` does.
pub struct FullWarning(Mutex<Option<Instant>>);

/// The server's queues', shared across the process as the C++ macro's static was.
pub static FULL_WARNING: LazyLock<Arc<FullWarning>> =
    LazyLock::new(|| Arc::new(FullWarning::new()));

impl FullWarning {
    #[must_use]
    pub const fn new() -> Self {
        Self(Mutex::new(None))
    }

    fn log(&self, count: u32) {
        let now = Instant::now();
        {
            let mut last = self.0.lock().unwrap_or_else(PoisonError::into_inner);
            if last.is_some_and(|last| now.duration_since(last) < FULL_WARNING_INTERVAL) {
                return;
            }
            *last = Some(now);
        }
        tracing::warn!(
            spanCount = count,
            "OTLP export queue is full; dropping spans"
        );
    }
}

impl Default for FullWarning {
    fn default() -> Self {
        Self::new()
    }
}

// =======================================================================================
// The collector

/// POSTs each batch to the collector, at `/v1/traces` or `/v1/logs` under its path.
pub struct CollectorTransport {
    factory: Rc<Factory>,
    collector: Rc<dyn Channel>,
    url: String,
    logs: bool,
    /// Whether each batch is re-encoded as OTLP/JSON.
    json: bool,
}

impl Transport for CollectorTransport {
    fn post(&self, request: Vec<u8>) -> LocalBoxFuture<'_, Result<()>> {
        Box::pin(async move {
            let (body, content_type) = if self.json {
                let body =
                    otlp::encode_json(self.logs, &request).map_err(|e| kj::failed!("{e}"))?;
                (body, "application/json")
            } else {
                (request, "application/x-protobuf")
            };
            let metadata = ffi::new_request_metadata(KjMaybe::None, KjMaybe::None);
            let interface = self.collector.start_request(metadata)?;
            post(
                interface,
                header_table(&self.factory),
                &self.url,
                &body,
                content_type,
            )
            .await
        })
    }
}

/// POSTs `body` to `url`, a collector's `/v1/traces` or `/v1/logs`, as `content_type`, on
/// `interface`. Fails unless the collector answers 2xx; reads the whole response body.
pub async fn post(
    interface: KjOwn<WorkerInterface>,
    table: &HeaderTable,
    url: &str,
    body: &[u8],
    content_type: &str,
) -> Result<()> {
    let mut headers = Headers::new(table);
    headers.set(HeaderId::CONTENT_TYPE, content_type);
    let length = u64::try_from(body.len()).unwrap_or(u64::MAX);
    let mut call = ffi::http_call(
        interface,
        Method::POST.into(),
        url,
        headers.as_ref().as_ffi(),
        length,
    )?;
    AsyncOutputStream::from(ffi::http_call_body(call.as_mut()))
        .write(body)
        .await?;
    let mut answer = ffi::http_call_response(call, "").await?;
    if answer.status / 100 != 2 {
        // TODO(cleanup): This is the released text of the C++ `KJ_REQUIRE`, expression included;
        // it could be shortened to the message and the status.
        return Err(kj::failed!(
            "expected response.statusCode / 100 == 2; OTLP collector rejected spans; \
             response.statusCode = {}; response.statusText = {}",
            answer.status,
            answer.status_text
        ));
    }
    // Drain the body so the connection can be reused.
    let mut chunk = vec![0; 4096];
    while answer.body.as_mut().try_read(&mut chunk, 1).await? > 0 {}
    Ok(())
}

// =======================================================================================
// The exporter

/// The server's OTLP exporter: a queue for spans and, with `exportLogs`, one for logs. Dropping
/// it unlinks it.
pub struct OtlpExporter {
    queues: Rc<Queues>,
    /// What workers' span submitters export through, with the settings their invocations are
    /// exported with.
    span_exporter: KjRc<ffi::RustOtlpSpanExporter>,
}

struct Queues {
    traces: Rc<Queue>,
    logs: Option<Rc<Queue>>,
}

/// What `OtlpExporter::new` is configured with.
pub struct ExporterOptions<'a> {
    /// The collector's path, which `/v1/traces` and `/v1/logs` follow.
    pub path: &'a str,
    pub export_logs: bool,
    pub json: bool,
    pub sample_ratio: f64,
    /// How long a request waits to be batched.
    pub batch_delay: Duration,
    pub instance_id: &'a str,
}

impl OtlpExporter {
    #[must_use]
    pub fn new(
        factory: &Rc<Factory>,
        collector: &Rc<dyn Channel>,
        options: &ExporterOptions<'_>,
    ) -> Self {
        let driver: Rc<dyn Driver> = Rc::new(Rc::clone(factory));
        let queue = |logs: bool| {
            let signal = if logs { "/v1/logs" } else { "/v1/traces" };
            let transport = CollectorTransport {
                factory: Rc::clone(factory),
                collector: Rc::clone(collector),
                // A service takes an absolute URL; an external server sends its path and sets
                // Host.
                url: format!("http://localhost{}{signal}", options.path),
                logs,
                json: options.json,
            };
            Queue::new(
                Rc::new(transport),
                Rc::clone(&driver),
                options.batch_delay,
                Arc::clone(&FULL_WARNING),
            )
        };
        let logs = options.export_logs.then(|| queue(true));
        let queues = Rc::new(Queues {
            traces: queue(false),
            logs,
        });
        Self::over(
            queues,
            &ffi::OtlpExportSettings {
                export_logs: options.export_logs,
                sample_ratio: options.sample_ratio,
                instance_id: options.instance_id.to_owned(),
            },
        )
    }

    fn over(queues: Rc<Queues>, settings: &ffi::OtlpExportSettings) -> Self {
        let handle = Box::new(OtlpExportHandle(Rc::downgrade(&queues)));
        Self {
            queues,
            span_exporter: ffi::new_rust_otlp_span_exporter(handle, settings),
        }
    }

    /// Disables export and releases the collector, before the server tears down its workers.
    pub fn unlink(&self) {
        self.queues.traces.unlink();
        if let Some(logs) = &self.queues.logs {
            logs.unlink();
        }
    }

    /// The exporter to pass with a request: another reference to the same one, so starting a
    /// request allocates nothing.
    #[must_use]
    pub fn span_exporter(&self) -> KjRc<ffi::RustOtlpSpanExporter> {
        self.span_exporter.clone()
    }
}

impl Drop for OtlpExporter {
    fn drop(&mut self) {
        self.unlink();
    }
}

/// The C++ `RustOtlpSpanExporter`'s weak reference to the server's export queues.
pub struct OtlpExportHandle(Weak<Queues>);

/// Exports `request`, an encoded export request of `signal` holding `count` spans or log
/// records.
///
/// Requests are dropped once the server's exporter is gone, and logs unless it exports them.
pub fn otlp_export(handle: &OtlpExportHandle, signal: OtlpSignal, request: &[u8], count: u32) {
    let Some(queues) = handle.0.upgrade() else {
        return;
    };
    let queue = match signal {
        OtlpSignal::LOGS => queues.logs.as_ref(),
        _ => Some(&queues.traces),
    };
    if let Some(queue) = queue {
        queue.export(request, count);
    }
}

#[cfg(test)]
#[path = "otlp_export-test.rs"]
mod tests;
