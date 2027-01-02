// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

use std::fmt::Write as _;
use std::pin::Pin;
use std::sync::Arc;

use futures::channel::oneshot;
use futures::executor::LocalPool;
use futures::executor::LocalSpawner;
use futures::task::LocalSpawnExt;
use kj::http::ConnectResponse;
use kj::http::ConnectSettings;
use kj::http::HeadersRef;
use kj::http::ServiceResponse;
use kj::http::ServiceResult;
use kj::io::AsyncInputStream;
use kj::io::AsyncIoStream;
use tracing::Level;
use tracing::field::Field;
use tracing::field::Visit;
use tracing::span;
use worker::Interface;

use super::*;

// =======================================================================================
// Logs

/// The log lines of one test's thread, as `log.rs` renders them.
#[derive(Clone, Default)]
struct Logs(Arc<Mutex<Vec<(Level, String)>>>);

impl Logs {
    fn take(&self) -> Vec<(Level, String)> {
        std::mem::take(&mut *self.0.lock().unwrap())
    }

    /// Asserts that `f` logs exactly one line, at `level` and containing `text`.
    fn expect<T>(&self, level: Level, text: &str, f: impl FnOnce() -> T) -> T {
        self.expect_all(level, &[text], f)
    }

    /// Asserts that `f` logs exactly one line, at `level` and containing each of `texts`.
    fn expect_all<T>(&self, level: Level, texts: &[&str], f: impl FnOnce() -> T) -> T {
        assert_eq!(self.take(), []);
        let result = f();
        let lines = self.take();
        assert!(
            matches!(&lines[..], [(l, line)]
                if *l == level && texts.iter().all(|text| line.contains(text))),
            "expected one {level} line with {texts:?}, got {lines:?}"
        );
        result
    }
}

#[derive(Default)]
struct Line(String);

impl Visit for Line {
    fn record_debug(&mut self, field: &Field, value: &dyn std::fmt::Debug) {
        if !self.0.is_empty() {
            self.0.push_str("; ");
        }
        if field.name() == "message" {
            let _ = write!(self.0, "{value:?}");
        } else {
            let _ = write!(self.0, "{} = {value:?}", field.name());
        }
    }
}

impl tracing::Subscriber for Logs {
    fn enabled(&self, _metadata: &tracing::Metadata<'_>) -> bool {
        true
    }
    fn new_span(&self, _span: &span::Attributes<'_>) -> span::Id {
        span::Id::from_u64(1)
    }
    fn record(&self, _span: &span::Id, _values: &span::Record<'_>) {}
    fn record_follows_from(&self, _span: &span::Id, _follows: &span::Id) {}
    fn event(&self, event: &tracing::Event<'_>) {
        let mut line = Line::default();
        event.record(&mut line);
        self.0
            .lock()
            .unwrap()
            .push((*event.metadata().level(), line.0));
    }
    fn enter(&self, _span: &span::Id) {}
    fn exit(&self, _span: &span::Id) {}
}

// =======================================================================================
// The loop: a manual timer, and a pool that polls the spawned tasks

#[derive(Default)]
struct Clock {
    now: Cell<Duration>,
    wakers: RefCell<Vec<Waker>>,
}

impl Clock {
    fn advance(&self, by: Duration) {
        self.now.set(self.now.get() + by);
        for waker in std::mem::take(&mut *self.wakers.borrow_mut()) {
            waker.wake();
        }
    }
}

struct TestDriver {
    clock: Rc<Clock>,
    spawner: LocalSpawner,
}

impl Driver for TestDriver {
    fn sleep(&self, delay: Duration) -> LocalBoxFuture<'static, ()> {
        let clock = Rc::clone(&self.clock);
        let deadline = clock.now.get() + delay;
        Box::pin(poll_fn(move |cx| {
            if clock.now.get() >= deadline {
                return Poll::Ready(());
            }
            clock.wakers.borrow_mut().push(cx.waker().clone());
            Poll::Pending
        }))
    }

    fn spawn(&self, task: LocalBoxFuture<'static, ()>) {
        self.spawner.spawn_local(task).unwrap();
    }
}

// =======================================================================================
// The collector

#[derive(Default)]
struct CollectorState {
    requests: Vec<Vec<u8>>,
    pending: Vec<Option<oneshot::Sender<Result<()>>>>,
    on_complete: Option<Rc<dyn Fn()>>,
    active: u32,
    max_active: u32,
    active_at_destruction: u32,
    destroyed: bool,
    throw_next: bool,
}

struct MockTransport(Rc<RefCell<CollectorState>>);

impl Drop for MockTransport {
    fn drop(&mut self) {
        let mut state = self.0.borrow_mut();
        state.active_at_destruction = state.active;
        state.destroyed = true;
    }
}

/// Ends a request's activity, when it completes or is cancelled.
struct Complete(Rc<RefCell<CollectorState>>);

impl Drop for Complete {
    fn drop(&mut self) {
        let callback = {
            let mut state = self.0.borrow_mut();
            state.active -= 1;
            state.on_complete.clone()
        };
        if let Some(callback) = callback {
            callback();
        }
    }
}

impl Transport for MockTransport {
    /// Records the request when the future is first polled, so that a test sees only the POSTs
    /// the queue has started.
    fn post(&self, request: Vec<u8>) -> LocalBoxFuture<'_, Result<()>> {
        let state = Rc::clone(&self.0);
        Box::pin(async move {
            let (sender, receiver) = oneshot::channel();
            {
                let mut state = state.borrow_mut();
                if state.throw_next {
                    state.throw_next = false;
                    return Err(kj::failed!("collector setup failed"));
                }
                state.requests.push(request);
                state.active += 1;
                state.max_active = state.max_active.max(state.active);
                state.pending.push(Some(sender));
            }
            let _complete = Complete(state);
            receiver.await.unwrap_or(Ok(()))
        })
    }
}

/// An encoded export request of one `ResourceSpans` holding only a `schema_url`: a distinct
/// payload per index, `padding` bytes longer.
fn make_message(index: u32, padding: usize) -> Vec<u8> {
    fn varint(bytes: &mut Vec<u8>, mut value: usize) {
        while value >= 128 {
            bytes.push(u8::try_from(value & 127).unwrap() | 128);
            value >>= 7;
        }
        bytes.push(u8::try_from(value).unwrap());
    }
    let name = index.to_string();
    let mut payload = vec![b'x'; name.len() + padding];
    payload[..name.len()].copy_from_slice(name.as_bytes());
    let mut resource = vec![0x1a];
    varint(&mut resource, payload.len());
    resource.extend_from_slice(&payload);
    let mut request = vec![0x0a];
    varint(&mut request, resource.len());
    request.extend_from_slice(&resource);
    request
}

fn concat(messages: impl IntoIterator<Item = Vec<u8>>) -> Vec<u8> {
    messages.into_iter().flatten().collect()
}

struct Fixture {
    pool: LocalPool,
    clock: Rc<Clock>,
    collector: Rc<RefCell<CollectorState>>,
    queue: Rc<Queue>,
    logs: Logs,
    _logging: tracing::subscriber::DefaultGuard,
}

impl Fixture {
    fn new(linger: Duration) -> Self {
        let logs = Logs::default();
        let logging = tracing::subscriber::set_default(logs.clone());
        let pool = LocalPool::new();
        let clock = Rc::new(Clock::default());
        let collector = Rc::new(RefCell::new(CollectorState::default()));
        let driver = TestDriver {
            clock: Rc::clone(&clock),
            spawner: pool.spawner(),
        };
        // A limiter of its own, so that whether a full queue warns does not depend on the
        // tests that ran before.
        let full_warning = Arc::new(FullWarning::new());
        let queue = Queue::new(
            Rc::new(MockTransport(Rc::clone(&collector))),
            Rc::new(driver),
            linger,
            full_warning,
        );
        Self {
            pool,
            clock,
            collector,
            queue,
            logs,
            _logging: logging,
        }
    }

    /// Another queue on the fixture's loop, with a collector of its own.
    fn another_queue(&self) -> (Rc<Queue>, Rc<RefCell<CollectorState>>) {
        let collector = Rc::new(RefCell::new(CollectorState::default()));
        let driver = TestDriver {
            clock: Rc::clone(&self.clock),
            spawner: self.pool.spawner(),
        };
        let queue = Queue::new(
            Rc::new(MockTransport(Rc::clone(&collector))),
            Rc::new(driver),
            Duration::ZERO,
            Arc::new(FullWarning::new()),
        );
        (queue, collector)
    }

    fn poll(&mut self) {
        self.pool.run_until_stalled();
    }

    fn submit(&self, index: u32) {
        self.queue.export(&make_message(index, 0), 1);
    }

    fn requests(&self) -> usize {
        self.collector.borrow().requests.len()
    }

    fn request(&self, i: usize) -> Vec<u8> {
        self.collector.borrow().requests[i].clone()
    }

    fn active(&self) -> u32 {
        self.collector.borrow().active
    }

    fn max_active(&self) -> u32 {
        self.collector.borrow().max_active
    }

    fn settle(&self, i: usize, result: Result<()>) {
        let sender = self.collector.borrow_mut().pending[i].take().unwrap();
        sender.send(result).unwrap();
    }

    fn fulfill(&self, i: usize) {
        self.settle(i, Ok(()));
    }

    fn is_waiting(&self, i: usize) -> bool {
        self.collector.borrow().pending[i]
            .as_ref()
            .is_some_and(|sender| !sender.is_canceled())
    }

    fn occupy_slots(&mut self) {
        for i in 0..16 {
            self.submit(10000 + i);
        }
        self.poll();
        assert_eq!(self.requests(), 16);
        assert_eq!(self.active(), 16);
    }
}

impl Drop for Fixture {
    fn drop(&mut self) {
        if !std::thread::panicking() {
            assert_eq!(self.logs.take(), [], "unexpected log lines");
        }
    }
}

// =======================================================================================
// Queue

#[test]
fn a_full_queue_drops_requests_and_admits_them_again_once_drained() {
    let mut f = Fixture::new(Duration::ZERO);
    f.occupy_slots();
    let mut expected = Vec::new();
    for i in 0..4096 {
        let request = make_message(i, 0);
        expected.extend_from_slice(&request);
        f.queue.export(&request, 1);
    }
    f.logs.expect(
        Level::WARN,
        "OTLP export queue is full; dropping spans; spanCount = 1",
        || f.submit(4096),
    );
    f.poll();
    assert_eq!(f.requests(), 16);

    f.fulfill(0);
    f.poll();
    assert_eq!(f.requests(), 17);
    // Exact body equality checks every accepted message's order and excludes the dropped one.
    assert_eq!(f.request(16), expected);
    assert_eq!(f.active(), 16);
    assert_eq!(f.max_active(), 16);

    f.fulfill(16);
    f.poll();
    f.submit(4097);
    f.poll();
    assert_eq!(f.requests(), 18);
    assert_eq!(f.request(17), make_message(4097, 0));
}

#[test]
fn a_request_is_posted_at_once_while_a_slot_is_free() {
    let mut f = Fixture::new(Duration::ZERO);
    f.submit(0);
    f.submit(1);
    // Each export polls its request within the call, before the loop runs, so neither waits to
    // join a batch.
    assert_eq!(f.requests(), 2);
    assert_eq!(f.request(0), make_message(0, 0));
    assert_eq!(f.request(1), make_message(1, 0));
    f.poll();
    assert_eq!(f.requests(), 2);
    assert_eq!(f.active(), 2);
}

#[test]
fn batches_stop_at_the_threshold_and_keep_oversized_requests() {
    let mut f = Fixture::new(Duration::ZERO);
    f.occupy_slots();
    let first = make_message(0, 600 * 1024);
    let second = make_message(1, 600 * 1024);
    let exact = make_message(2, 1024 * 1024 - 9);
    assert_eq!(exact.len(), 1024 * 1024);
    let oversized = make_message(3, 1024 * 1024);
    let expected = concat([first.clone(), second.clone()]);
    f.queue.export(&first, 1);
    f.queue.export(&second, 1);
    f.queue.export(&exact, 1);
    f.queue.export(&oversized, 1);
    f.submit(4);

    f.fulfill(0);
    f.poll();
    assert_eq!(f.requests(), 17);
    assert_eq!(f.request(16), expected);
    f.fulfill(16);
    f.poll();
    assert_eq!(f.requests(), 18);
    assert_eq!(f.request(17), exact);
    f.fulfill(17);
    f.poll();
    assert_eq!(f.requests(), 19);
    assert_eq!(f.request(18), oversized);
    f.fulfill(18);
    f.poll();
    assert_eq!(f.requests(), 20);
    assert_eq!(f.request(19), make_message(4, 0));
    assert_eq!(f.max_active(), 16);
}

#[test]
fn failures_release_their_slot_and_are_not_retried() {
    let mut f = Fixture::new(Duration::ZERO);
    f.occupy_slots();
    f.queue.export(&make_message(0, 1024 * 1024), 1);
    f.submit(1);
    f.collector.borrow_mut().throw_next = true;
    let logs = f.logs.clone();
    logs.expect_all(
        Level::ERROR,
        &[
            "error exporting spans to the OTLP collector; exception = ",
            "collector setup failed",
        ],
        || {
            f.fulfill(0);
            f.poll();
        },
    );
    assert_eq!(f.requests(), 17);
    assert_eq!(f.request(16), make_message(1, 0));
    f.submit(2);
    logs.expect(Level::ERROR, "collector rejected request", || {
        f.settle(16, Err(kj::failed!("collector rejected request")));
        f.poll();
    });
    assert_eq!(f.requests(), 18);
    assert_eq!(f.request(17), make_message(2, 0));
    f.fulfill(17);
    f.poll();
    assert_eq!(f.requests(), 18);
    assert_eq!(f.active(), 15);
}

#[test]
fn a_timed_out_request_is_cancelled_and_not_retried() {
    let mut f = Fixture::new(Duration::ZERO);
    f.submit(10000);
    f.poll();
    f.clock.advance(Duration::from_secs(1));
    for i in 1..16 {
        f.submit(10000 + i);
    }
    f.poll();
    f.submit(0);
    f.submit(1);
    f.clock.advance(Duration::from_secs(8));
    f.poll();
    assert_eq!(f.requests(), 16);
    assert!(f.is_waiting(0));
    let logs = f.logs.clone();
    logs.expect(Level::ERROR, "overloaded: operation timed out", || {
        f.clock.advance(Duration::from_secs(1));
        f.poll();
    });
    assert_eq!(f.requests(), 17);
    assert!(!f.is_waiting(0));
    assert_eq!(
        f.request(16),
        concat([make_message(0, 0), make_message(1, 0)])
    );
    assert_eq!(f.active(), 16);
    assert_eq!(f.max_active(), 16);
    for i in 1..17 {
        f.fulfill(i);
    }
    f.poll();
    assert_eq!(f.requests(), 17);
    assert_eq!(f.active(), 0);
}

#[test]
fn unlink_disables_exports_before_cancelling_requests_and_releasing_the_transport() {
    let mut f = Fixture::new(Duration::ZERO);
    f.occupy_slots();
    f.submit(0);
    let callbacks = Rc::new(Cell::new(0));
    f.collector.borrow_mut().on_complete = Some(Rc::new({
        let callbacks = Rc::clone(&callbacks);
        let collector = Rc::downgrade(&f.collector);
        let queue = Rc::downgrade(&f.queue);
        move || {
            callbacks.set(callbacks.get() + 1);
            assert!(!collector.upgrade().unwrap().borrow().destroyed);
            queue.upgrade().unwrap().export(&make_message(1, 0), 1);
        }
    }));
    f.queue.unlink();
    assert_eq!(callbacks.get(), 16);
    assert_eq!(f.active(), 0);
    assert!(f.collector.borrow().destroyed);
    assert_eq!(f.collector.borrow().active_at_destruction, 0);
    f.submit(2);
    f.queue.unlink();
    f.poll();
    assert_eq!(f.requests(), 16);
}

#[test]
fn a_linger_batches_requests_made_within_it() {
    let mut f = Fixture::new(Duration::from_secs(1));
    f.queue.export(&make_message(1, 0), 1);
    f.poll();
    f.queue.export(&make_message(2, 0), 1);
    f.poll();
    assert_eq!(f.requests(), 0);

    f.clock.advance(Duration::from_secs(1));
    f.poll();
    assert_eq!(f.requests(), 1);
    assert_eq!(
        f.request(0),
        concat([make_message(1, 0), make_message(2, 0)])
    );

    // A full batch goes at once, without waiting for the request in flight.
    f.queue.export(&make_message(3, 0), 1);
    f.queue.export(&make_message(4, 1024 * 1024), 1);
    f.poll();
    assert_eq!(f.requests(), 2);
}

// =======================================================================================
// post()

/// What `FakeCollector` received.
#[derive(Default)]
struct Received {
    method: Option<Method>,
    url: String,
    content_type: Option<String>,
    length: Option<u64>,
    body: Vec<u8>,
    response_read: bool,
}

/// A collector that records the request it gets and answers with `status` and `body`.
struct FakeCollector {
    status: u32,
    body: &'static str,
    received: Rc<RefCell<Received>>,
}

#[async_trait::async_trait(?Send)]
impl kj::http::Service for FakeCollector {
    async fn request<'a>(
        &'a mut self,
        method: Method,
        url: &'a [u8],
        headers: HeadersRef<'a>,
        mut request_body: Pin<&'a mut AsyncInputStream>,
        response: ServiceResponse<'a>,
    ) -> ServiceResult {
        {
            let mut received = self.received.borrow_mut();
            received.method = Some(method);
            received.url = String::from_utf8_lossy(url).into_owned();
            received.content_type = headers
                .get(HeaderId::CONTENT_TYPE)
                .map(|v| String::from_utf8_lossy(v).into_owned());
            received.length = request_body.as_mut().try_get_length();
        }
        let mut chunk = vec![0; 4096];
        loop {
            let read = request_body.as_mut().try_read(&mut chunk, 1).await?;
            if read == 0 {
                break;
            }
            self.received
                .borrow_mut()
                .body
                .extend_from_slice(&chunk[..read]);
        }
        let table = HeaderTable::builtin();
        let headers = Headers::new(&table);
        let length = u64::try_from(self.body.len()).unwrap();
        let mut stream = response.send(self.status, "Status", &headers, Some(length))?;
        stream.write(self.body.as_bytes()).await?;
        // The client has read the whole body: a write to the response completes once it is read.
        self.received.borrow_mut().response_read = true;
        Ok(())
    }

    async fn connect<'a>(
        &'a mut self,
        _host: &'a [u8],
        _headers: HeadersRef<'a>,
        _connection: Pin<&'a mut AsyncIoStream>,
        _response: ConnectResponse<'a>,
        _settings: ConnectSettings<'a>,
    ) -> ServiceResult {
        Err(kj::not_implemented!("connect").into())
    }
}

#[async_trait::async_trait(?Send)]
impl Interface for FakeCollector {
    async fn run_scheduled(
        &mut self,
        _scheduled_time: &std::time::SystemTime,
        _cron: &str,
    ) -> worker::Result<worker::ScheduledResult> {
        Err(kj::not_implemented!("scheduled").into())
    }

    async fn run_alarm(
        &mut self,
        _scheduled_time: &std::time::SystemTime,
        _retry_count: u32,
    ) -> worker::Result<worker::AlarmResult> {
        Err(kj::not_implemented!("alarm").into())
    }
}

/// `post()`s a small request to a `FakeCollector` answering `status`.
fn post_to(status: u32, body: &'static str) -> (Result<()>, Rc<RefCell<Received>>) {
    let received = Rc::new(RefCell::new(Received::default()));
    let collector = FakeCollector {
        status,
        body,
        received: Rc::clone(&received),
    };
    let mut runtime = kj_rs_tokio::Runtime::new().unwrap();
    let result = runtime
        .block_on(async move {
            let table = HeaderTable::builtin();
            post(
                collector.into_kj(),
                &table,
                "http://localhost/v1/traces",
                &[0x0a, 0x00, 0xff, 0x12],
                "application/x-protobuf",
            )
            .await
        })
        .unwrap();
    (result, received)
}

#[test]
fn post_sends_the_request_as_its_content_type_and_reads_the_whole_response() {
    let (result, received) = post_to(200, "a response body to drain");
    result.unwrap();
    let received = received.borrow();
    assert_eq!(received.method, Some(Method::POST));
    assert_eq!(received.url, "http://localhost/v1/traces");
    assert_eq!(
        received.content_type.as_deref(),
        Some("application/x-protobuf")
    );
    // The body has a known length, so it is not chunked.
    assert_eq!(received.length, Some(4));
    assert_eq!(received.body, [0x0a, 0x00, 0xff, 0x12]);
    assert!(received.response_read);
}

#[test]
fn post_accepts_any_2xx_and_fails_on_any_other_status() {
    for status in [200, 204, 299] {
        post_to(status, "").0.unwrap();
    }
    for status in [302, 400, 503] {
        let error = post_to(status, "").0.unwrap_err();
        assert_eq!(
            error.description(),
            format!(
                "expected response.statusCode / 100 == 2; OTLP collector rejected spans; \
                 response.statusCode = {status}; response.statusText = Status"
            )
        );
    }
}

#[test]
fn http_call_reports_a_synchronous_throw_as_an_error() {
    // `kj::HttpMethod::parse()` throws, within `http_call`, on a method name kj refuses. A
    // collector whose request setup throws is logged rather than fatal.
    let refused = Method::Other("GE T".to_owned());
    let received = Rc::new(RefCell::new(Received::default()));
    let collector = FakeCollector {
        status: 200,
        body: "",
        received: Rc::clone(&received),
    };
    let table = HeaderTable::builtin();
    let headers = Headers::new(&table);
    let Err(error) = ffi::http_call(
        collector.into_kj(),
        refused.into(),
        "http://localhost/v1/traces",
        headers.as_ref().as_ffi(),
        0,
    ) else {
        panic!("http_call accepted a method name kj refuses");
    };
    let error = crate::Error::from(error);
    assert!(
        error.description().contains("invalid HTTP method"),
        "{}",
        error.description()
    );
    assert_eq!(received.borrow().method, None);
}

#[test]
fn a_full_queue_warns_once_per_limiter() {
    let warning = FullWarning::new();
    let logs = Logs::default();
    let _logging = tracing::subscriber::set_default(logs.clone());
    warning.log(3);
    warning.log(4);
    let lines = logs.take();
    assert!(
        matches!(&lines[..], [(Level::WARN, line)] if line.ends_with("spanCount = 3")),
        "{lines:?}"
    );
}

// =======================================================================================
// otlp_export()

/// An exporter whose traces go to `f.queue` and, with `logs`, logs to `logs`.
fn exporter(f: &Fixture, logs: Option<Rc<Queue>>, export_logs: bool) -> OtlpExporter {
    OtlpExporter::over(
        Rc::new(Queues {
            traces: Rc::clone(&f.queue),
            logs,
        }),
        &ffi::OtlpExportSettings {
            export_logs,
            sample_ratio: 1.0,
            instance_id: String::new(),
        },
    )
}

/// A handle on `exporter`'s queues, as its C++ exporter holds.
fn export_handle(exporter: &OtlpExporter) -> OtlpExportHandle {
    OtlpExportHandle(Rc::downgrade(&exporter.queues))
}

#[test]
fn traces_and_logs_go_to_their_own_queues() {
    let mut f = Fixture::new(Duration::ZERO);
    let (logs, logs_collector) = f.another_queue();
    let exporter = exporter(&f, Some(logs), true);
    let handle = export_handle(&exporter);
    otlp_export(&handle, OtlpSignal::TRACES, &make_message(0, 0), 1);
    otlp_export(&handle, OtlpSignal::LOGS, &make_message(1, 0), 1);
    f.poll();
    assert_eq!(f.collector.borrow().requests, [make_message(0, 0)]);
    assert_eq!(logs_collector.borrow().requests, [make_message(1, 0)]);
}

#[test]
fn logs_are_dropped_unless_exported() {
    let mut f = Fixture::new(Duration::ZERO);
    let exporter = exporter(&f, None, false);
    let handle = export_handle(&exporter);
    otlp_export(&handle, OtlpSignal::LOGS, &make_message(0, 0), 1);
    f.poll();
    assert_eq!(f.requests(), 0);
    otlp_export(&handle, OtlpSignal::TRACES, &make_message(1, 0), 1);
    f.poll();
    assert_eq!(f.collector.borrow().requests, [make_message(1, 0)]);
}

#[test]
fn exports_are_dropped_once_the_exporter_is_unlinked() {
    let mut f = Fixture::new(Duration::ZERO);
    let (logs, logs_collector) = f.another_queue();
    let exporter = exporter(&f, Some(logs), true);
    let handle = export_handle(&exporter);
    exporter.unlink();
    assert!(f.collector.borrow().destroyed);
    assert!(logs_collector.borrow().destroyed);
    otlp_export(&handle, OtlpSignal::TRACES, &make_message(0, 0), 1);
    otlp_export(&handle, OtlpSignal::LOGS, &make_message(1, 0), 1);
    f.poll();
    assert_eq!(f.requests(), 0);
    assert_eq!(logs_collector.borrow().requests.len(), 0);
}

#[test]
fn exports_are_dropped_once_the_exporter_is_dropped() {
    let mut f = Fixture::new(Duration::ZERO);
    let (logs, logs_collector) = f.another_queue();
    let handle = {
        let exporter = exporter(&f, Some(logs), true);
        export_handle(&exporter)
    };
    // Dropping the exporter unlinks its queues.
    assert!(f.collector.borrow().destroyed);
    assert!(logs_collector.borrow().destroyed);
    otlp_export(&handle, OtlpSignal::TRACES, &make_message(0, 0), 1);
    otlp_export(&handle, OtlpSignal::LOGS, &make_message(1, 0), 1);
    f.poll();
    assert_eq!(f.requests(), 0);
    assert_eq!(logs_collector.borrow().requests.len(), 0);
}

#[test]
fn exports_are_dropped_once_the_queues_are_gone() {
    // The handle is weak: without its queues it drops exports, even to a queue still linked.
    let mut f = Fixture::new(Duration::ZERO);
    let queues = Rc::new(Queues {
        traces: Rc::clone(&f.queue),
        logs: None,
    });
    let handle = OtlpExportHandle(Rc::downgrade(&queues));
    drop(queues);
    assert!(!f.collector.borrow().destroyed);
    otlp_export(&handle, OtlpSignal::TRACES, &make_message(0, 0), 1);
    f.poll();
    assert_eq!(f.requests(), 0);
    f.submit(1);
    f.poll();
    assert_eq!(f.requests(), 1);
}
