// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

//! The server as the tests drive it: `TestServer` and `TestStream`, as `server-test.c++` has them,
//! over the in-process server (`server/in_process.rs`).
//!
//! The test drives the event loop itself, as the C++ tests do with `promise.poll(ws)`: a step
//! polls what it waits for and runs the loop until nothing is left to run (`Loop::poll`), and only
//! then is anything missing. Time is the test's: it moves only in `TestServer::wait`, and only once
//! the loop has nothing else to run.

use std::cell::Cell;
use std::cell::RefCell;
use std::future::Future;
use std::pin::Pin;
use std::pin::pin;
use std::rc::Rc;
use std::sync::Arc;
use std::sync::Mutex;
use std::sync::OnceLock;
use std::sync::PoisonError;
use std::task::Context;
use std::task::Poll;
use std::task::Wake;
use std::task::Waker;

use kj_rs::KjArc;
use kj_rs::KjOwn;
use kj_rs::KjRc;
use server_test_support::LoopTask;
use server_test_support::NetworkHost;
pub use server_test_support::expect_failed;
use server_test_support::ffi;
pub use server_test_support::run_test;
use workerd_capnp::config;
use workerd_capnp::service;
use workerd_capnp::socket;
use workerd_capnp::worker;
use workerd_server::bridge::ffi as server_ffi;
use workerd_server::in_process::InProcessServer;
use workerd_server::in_process::close_in_process_server;
use workerd_server::in_process::new_in_process_server;

/// `KJ_EXPECT`: fails the test, which goes on, unless `condition` holds.
#[macro_export]
macro_rules! expect {
    ($condition:expr) => {
        if !$condition {
            $crate::harness::expect_failed(concat!("failed: expected ", stringify!($condition)));
        }
    };
}

/// The process's state, which every test's server shares: V8 starts once a process.
static PROCESS: OnceLock<KjArc<server_ffi::ProcessState>> = OnceLock::new();

/// Starts the process, on the main thread before any test runs (the test main's setup), as
/// server-test.c++'s `v8System`, a global, does. V8 then starts before any test's config sets the
/// autogates (`TestServer::new`), and the main thread can read V8's memory, as the exit check of
/// `LeakSanitizer` must (`wd_test_main`).
pub fn start_process() {
    PROCESS.get_or_init(|| {
        let text = |text: &str| server_ffi::ConfigText {
            bytes: text.as_bytes().to_vec(),
        };
        server_ffi::process_start(&server_ffi::ProcessOptions {
            perfetto_trace_path: None.into(),
            perfetto_trace_categories: None.into(),
            async_trace_path: None.into(),
            autogates: Vec::new(),
            v8_flags: vec![text("--expose-gc")],
            all_autogates: false,
            // TODO(beta): Improve uncaught exception reporting so that we don't have to do this.
            info_logging: true,
            predictable: false,
            gc_stress: false,
            bench_mode: false,
            v8_background_threads: 0,
        })
        .expect("starting the process")
    });
}

fn process() -> &'static server_ffi::ProcessState {
    PROCESS
        .get()
        .expect("the test main starts the process before any test")
}

/// Accepts an indented block of text and removes the indentation: from each line, as many spaces
/// as the first line is indented by, at most. A leading newline is ignored, so that the text can
/// start on the line after the literal's opening quote.
pub fn blockquote(text: &str) -> String {
    let text = text.strip_prefix('\n').unwrap_or(text);
    let indent = text.len() - text.trim_start_matches(' ').len();
    let mut result = String::with_capacity(text.len());
    for line in text.split_inclusive('\n') {
        let skip = line.len() - line.trim_start_matches(' ').len();
        result.push_str(&line[skip.min(indent)..]);
    }
    result
}

/// A config with one worker, `hello`, defined by `def`, served on `test-addr`.
pub fn single_worker(def: &str) -> String {
    format!(
        r#"(
    services = [
      ( name = "hello",
        worker = {def}
      )
    ],
    sockets = [
      ( name = "main",
        address = "test-addr",
        service = "hello"
      )
    ]
  )"#
    )
}

/// What a poll's waker records: whether it was woken, and the waker of the loop's wait for that.
#[derive(Default)]
struct Signal(Mutex<(bool, Option<Waker>)>);

impl Signal {
    fn take(&self) -> bool {
        std::mem::take(&mut self.0.lock().unwrap_or_else(PoisonError::into_inner).0)
    }

    /// Resolves once the signal is woken.
    fn woken(self: Arc<Self>) -> impl Future<Output = ()> + 'static {
        std::future::poll_fn(move |cx| {
            let mut state = self.0.lock().unwrap_or_else(PoisonError::into_inner);
            if state.0 {
                Poll::Ready(())
            } else {
                state.1 = Some(cx.waker().clone());
                Poll::Pending
            }
        })
    }
}

impl Wake for Signal {
    fn wake(self: Arc<Self>) {
        let waiting = {
            let mut state = self.0.lock().unwrap_or_else(PoisonError::into_inner);
            state.0 = true;
            state.1.take()
        };
        if let Some(waiting) = waiting {
            waiting.wake();
        }
    }
}

/// The thread's event loop, which the test turns.
pub struct Loop {
    runtime: RefCell<kj_rs_tokio::Runtime>,
}

impl Loop {
    fn new() -> Self {
        Self {
            runtime: RefCell::new(kj_rs_tokio::Runtime::new().expect("starting the event loop")),
        }
    }

    /// `promise.poll(ws)`, then `promise.wait(ws)` if it was ready: `future`'s output, if the
    /// loop had run everything it could and `future` had not finished, none.
    pub fn poll<F: Future>(&self, future: Pin<&mut F>) -> Option<F::Output> {
        self.drive(future, false)
    }

    /// `promise.wait(ws)`.
    pub fn wait<F: Future>(&self, future: Pin<&mut F>) -> F::Output {
        match self.drive(future, true) {
            Some(output) => output,
            None => unreachable!("a blocking drive ends with the output"),
        }
    }

    fn drive<F: Future>(&self, mut future: Pin<&mut F>, block: bool) -> Option<F::Output> {
        let signal = Arc::new(Signal::default());
        let waker = Waker::from(Arc::clone(&signal));
        let mut cx = Context::from_waker(&waker);
        loop {
            signal.take();
            if let Poll::Ready(output) = future.as_mut().poll(&mut cx) {
                return Some(output);
            }
            let mut runtime = self.runtime.borrow_mut();
            run_until_idle(&mut runtime);
            if signal.take() {
                // Woken while the loop ran: poll again.
                continue;
            }
            if !block {
                return None;
            }
            runtime
                .block_on(Arc::clone(&signal).woken())
                .expect("waiting on the event loop");
        }
    }

    /// `ws.poll()`: runs the loop without blocking, as `run_until_idle()` describes.
    fn run_until_idle(&self) {
        run_until_idle(&mut self.runtime.borrow_mut());
    }
}

/// `ws.poll()`: runs the loop until it is idle, without blocking. After a blocking wait that ended
/// with KJ events still queued, `kj_rs_tokio::Runtime::run_until_idle()` gives tokio a single yield
/// once KJ's queue empties, unless a wall-clock interval has passed, so whether a tokio task that
/// needs more than one has finished would depend on the time. Its second call always gives tokio
/// its full pass. The C++ harness's `promise.poll(ws)` has the first call's behaviour only.
fn run_until_idle(runtime: &mut kj_rs_tokio::Runtime) {
    for _ in 0..2 {
        runtime.run_until_idle().expect("turning the event loop");
    }
}

/// A future the loop polls as a KJ promise, as `eagerlyEvaluate()` has a promise polled, with
/// another attached; dropped, it drops both.
struct Background {
    _task: KjOwn<ffi::EagerTask>,
    /// Whether the first future has finished, as `promise.poll(ws)` reports.
    finished: Rc<Cell<bool>>,
}

impl Background {
    fn spawn(
        future: impl Future<Output = ()> + 'static,
        attached: impl Future<Output = ()> + 'static,
    ) -> Self {
        let finished = Rc::new(Cell::new(false));
        let task = ffi::eagerly_evaluate(Box::new(LoopTask(Box::pin({
            let finished = Rc::clone(&finished);
            async move {
                let future = async move {
                    future.await;
                    finished.set(true);
                };
                futures::future::join(future, attached).await;
            }
        }))));
        Self {
            _task: task,
            finished,
        }
    }
}

/// A connection to or from the server.
pub struct TestStream<'a> {
    event_loop: &'a Loop,
    stream: KjOwn<ffi::AsyncIoStream>,
    /// `is_eof()` may read a byte early; it is kept here for the next actual read.
    premature: Option<u8>,
}

/// A text/plain 200 response with `body`.
fn http_200(body: &str) -> String {
    format!(
        "HTTP/1.1 200 OK\nContent-Length: {}\nContent-Type: text/plain;charset=UTF-8\n\n{body}",
        body.len()
    )
}

impl<'a> TestStream<'a> {
    fn new(event_loop: &'a Loop, stream: KjOwn<ffi::AsyncIoStream>) -> Self {
        Self {
            event_loop,
            stream,
            premature: None,
        }
    }

    pub fn send(&mut self, data: &str) {
        let mut output = kj::io::AsyncOutputStream::from(ffi::stream_output(self.stream.pin_mut()));
        let written = self.event_loop.wait(pin!(output.write(data.as_bytes())));
        written.expect("writing to the stream");
    }

    #[track_caller]
    pub fn recv(&mut self, expected: &str) {
        let actual = self.read_all_available();
        if actual.is_empty() {
            expect_failed("message never received");
        } else if actual != expected {
            expect_failed(&format!(
                "failed: expected actual == expected [{actual:?} == {expected:?}]"
            ));
        }
    }

    pub fn send_http_get(&mut self, path: &str) {
        self.send(&format!("GET {path} HTTP/1.1\nHost: foo\n\n"));
    }

    #[track_caller]
    pub fn recv_http_200(&mut self, expected_response: &str) {
        self.recv(&http_200(expected_response));
    }

    /// Sends the response `recv_http_200()` expects.
    pub fn send_http_200(&mut self, response: &str) {
        self.send(&http_200(response));
    }

    #[track_caller]
    pub fn http_get_200(&mut self, path: &str, expected_response: &str) {
        self.send_http_get(path);
        self.recv_http_200(expected_response);
    }

    /// Whether the stream is at EOF.
    pub fn is_eof(&mut self) -> bool {
        if self.premature.is_some() {
            // We still have unread data so we're definitely not at EOF.
            return false;
        }
        let mut byte = [0u8; 1];
        let read = {
            let input = ffi::stream_input(self.stream.pin_mut());
            self.event_loop.poll(pin!(input.try_read(&mut byte, 1)))
        };
        match read {
            // Read didn't complete immediately. We have no data available, but we're not at EOF.
            None => false,
            Some(read) => match read.expect("reading from the stream") {
                0 => true,
                n => {
                    // Oops, the stream had data available and we accidentally read a byte of it.
                    // Store that off to the side.
                    assert_eq!(n, 1);
                    self.premature = Some(byte[0]);
                    false
                }
            },
        }
    }

    /// Everything that has arrived once the loop has nothing left to run, without `\r`s.
    fn read_all_available(&mut self) -> String {
        let mut buffer: Vec<u8> = self
            .premature
            .take()
            .into_iter()
            .filter(|&byte| byte != b'\r')
            .collect();
        let mut chunk = vec![0u8; 256];
        loop {
            let read = {
                let input = ffi::stream_input(self.stream.pin_mut());
                self.event_loop.poll(pin!(input.try_read(&mut chunk, 1)))
            };
            // A tryRead() of 1 byte didn't resolve, there must be no data to read.
            let Some(read) = read else { break };
            let n = read.expect("reading from the stream");
            if n == 0 {
                break;
            }
            buffer.extend(chunk[..n].iter().filter(|&&byte| byte != b'\r'));
        }
        String::from_utf8_lossy(&buffer).into_owned()
    }
}

/// The factory's options as a test sets them, and the in-process server, once started.
pub struct Server {
    console_mode: server_ffi::ConsoleMode,
    experimental: Cell<bool>,
    default_compat_date: RefCell<Option<String>>,
    /// The started server, which the network reaches it through too.
    started: Rc<RefCell<Option<Rc<InProcessServer>>>>,
}

impl Server {
    fn new(console_mode: server_ffi::ConsoleMode) -> Self {
        Self {
            console_mode,
            experimental: Cell::new(false),
            default_compat_date: RefCell::new(None),
            started: Rc::default(),
        }
    }

    pub fn allow_experimental(&self) {
        self.experimental.set(true);
    }

    pub fn set_default_compatibility_date(&self, date: &str) {
        *self.default_compat_date.borrow_mut() = Some(date.to_owned());
    }

    fn get(&self) -> Rc<InProcessServer> {
        match &*self.started.borrow() {
            Some(server) => Rc::clone(server),
            None => panic!("the server was not started"),
        }
    }

    /// A server over a new factory on `config`, replacing the last.
    fn start(&self, io: &ffi::TestIo, config: Vec<u64>) -> Rc<InProcessServer> {
        let factory = server_ffi::factory_new(
            process(),
            ffi::test_io_loop_io(io),
            server_ffi::encoded_config_new(config),
            &server_ffi::FactoryOptions {
                console_mode: self.console_mode,
                async_trace_stacks: None.into(),
                async_trace_promises: false,
                experimental: self.experimental.get(),
                pyodide_bundle_disk_cache_dir: None.into(),
                python_save_snapshot: false,
                python_save_baseline_snapshot: false,
                python_load_snapshot: None.into(),
                python_snapshot_dir: None.into(),
                compat_date_override: None.into(),
                default_compat_date: self.default_compat_date.borrow().clone().into(),
                sync_storage: true,
                tail_workers: true,
                force_new_module_registry: false,
                startup_snapshots: true,
                python_preload: true,
                share_process_state: false,
                multithreaded: false,
            },
        )
        .expect("building the worker factory");
        let server: Rc<InProcessServer> = new_in_process_server(factory).into();
        server.mock_internet();
        *self.started.borrow_mut() = Some(Rc::clone(&server));
        server
    }
}

/// A fresh directory under the test's temp space, removed with the object.
struct TempDir {
    path: std::path::PathBuf,
}

impl TempDir {
    fn new() -> Self {
        let base = std::env::var_os("TEST_TMPDIR").map_or_else(std::env::temp_dir, Into::into);
        let nanos = std::time::SystemTime::now()
            .duration_since(std::time::UNIX_EPOCH)
            .map_or(0, |since| since.as_nanos());
        let path = base.join(format!("server-test-{nanos}"));
        std::fs::create_dir_all(&path).expect("creating the test's directory");
        Self { path }
    }
}

impl Drop for TempDir {
    fn drop(&mut self) {
        drop(std::fs::remove_dir_all(&self.path));
    }
}

pub struct TestServer {
    pub server: Server,
    config: Vec<u64>,
    run_task: RefCell<Option<Background>>,
    expected: Rc<Expected>,
    /// The test's filesystem: a real directory, since the server's disk services read the disk.
    root: TempDir,
    io: KjRc<ffi::TestIo>,
    event_loop: Loop,
}

impl TestServer {
    #[track_caller]
    pub fn new(config_text: &str) -> Self {
        Self::with_console_mode(config_text, server_ffi::ConsoleMode::INSPECTOR_ONLY)
    }

    #[track_caller]
    pub fn with_console_mode(config_text: &str, console_mode: server_ffi::ConsoleMode) -> Self {
        let event_loop = Loop::new();
        let config = match ffi::parse_config(config_text) {
            Ok(config) => rewrite_addresses(&config),
            Err(error) => panic!("{}", error.what()),
        };
        let server = Server::new(console_mode);
        let connect: Rc<RefCell<Option<Box<server_test_support::Connect>>>> = Rc::default();
        *connect.borrow_mut() = Some(Box::new({
            let started = Rc::clone(&server.started);
            move |address| match &*started.borrow() {
                Some(server) => server.connect(address),
                None => Err(cxx::KjError::new(
                    cxx::KjExceptionType::Failed,
                    "the server was not started".to_owned(),
                )),
            }
        }));
        let io = ffi::test_io_new(NetworkHost::new(connect));
        let root = TempDir::new();
        // The server's disk services resolve their paths against the process's working directory.
        let pwd = root.path.join("current").join("dir");
        std::fs::create_dir_all(&pwd).expect("creating the working directory");
        std::env::set_current_dir(&pwd).expect("entering the working directory");
        Self {
            server,
            config,
            run_task: RefCell::new(None),
            expected: Rc::default(),
            root,
            io,
            event_loop,
        }
    }

    /// Declare the warnings the config is expected to produce, one per line. Unlike errors,
    /// warnings don't stop the server, so call this before `start()` or `expect_errors()`, which
    /// check that every declared warning was actually reported.
    pub fn expect_warnings(&self, expected: &str) {
        expected.clone_into(&mut self.expected.warnings.borrow_mut());
    }

    /// Start the server. Call before `connect()`.
    #[track_caller]
    pub fn start(&self) {
        assert!(
            self.run_task.borrow().is_none(),
            "the server was already started"
        );
        let server = self.server.start(&self.io, self.config.clone());
        let task = Background::spawn(
            {
                let server = Rc::clone(&server);
                async move {
                    if let Err(error) = server.run("").await {
                        expect_failed(error.description());
                    }
                }
            },
            hand_over_reports(server, Rc::clone(&self.expected)),
        );
        self.event_loop.run_until_idle();
        if task.finished.get() {
            expect_failed("failed: expected !task.poll(ws)");
        }
        if !self.expected.warnings.borrow().is_empty() {
            expect_failed("some expected warnings weren't seen");
        }
        *self.run_task.borrow_mut() = Some(task);
    }

    /// Call instead of `start()` when the config is expected to produce errors. The parameter is
    /// the expected list of errors messages, one per line.
    #[track_caller]
    pub fn expect_errors(&self, expected: &str) {
        expected.clone_into(&mut self.expected.errors.borrow_mut());
        let server = self.server.start(&self.io, self.config.clone());
        // `run().poll(ws)`: whether the run ended, and how, is not the test's concern, its errors
        // are.
        let run = Background::spawn(
            {
                let server = Rc::clone(&server);
                async move { drop(server.run("").await) }
            },
            hand_over_reports(server, Rc::clone(&self.expected)),
        );
        self.event_loop.run_until_idle();
        drop(run);
        if !self.expected.errors.borrow().is_empty() {
            expect_failed("some expected errors weren't seen");
        }
        if !self.expected.warnings.borrow().is_empty() {
            expect_failed("some expected warnings weren't seen");
        }
    }

    /// Connect to the server on the given address. The string just has to match what is in the
    /// config; the actual connection is in-memory with no network involved.
    pub fn connect(&self, addr: &str) -> TestStream<'_> {
        let stream = self
            .server
            .get()
            .connect(addr)
            .expect("connecting to the server");
        TestStream::new(&self.event_loop, stream)
    }

    /// Expect an incoming connection on the given address. (The C++ harness takes the allowed and
    /// denied peers the config leads the test to expect; the test stands in for every host, so
    /// they are not consulted, and this takes none.)
    #[track_caller]
    pub fn receive_subrequest(&self, addr: &str) -> TestStream<'_> {
        let server = self.server.get();
        let accepted = self.event_loop.poll(pin!(server.accept(addr)));
        let Some(accepted) = accepted else {
            panic!("never received expected subrequest {addr}");
        };
        TestStream::new(
            &self.event_loop,
            accepted.expect("accepting the subrequest"),
        )
    }

    #[track_caller]
    pub fn receive_internet_subrequest(&self, addr: &str) -> TestStream<'_> {
        self.receive_subrequest(addr)
    }

    /// Advance the timer through `seconds` seconds of virtual time.
    pub fn wait(&self, seconds: u64) {
        let mut delay = pin!(ffi::test_io_after_delay(&self.io, seconds));
        loop {
            if let Some(delayed) = self.event_loop.poll(delay.as_mut()) {
                delayed.expect("waiting for the delay");
                return;
            }
            // Only virtual time advances here: the loop has run every KJ event that was ready, so
            // jump to the next timer event. A tokio task can still be ready if it spent the loop's
            // whole yield budget (`run_until_idle()`) re-readying tasks without waking KJ; the
            // server's tokio work hands its results to KJ, which wakes it and buys another pass,
            // so only a task that spins without making progress is left behind.
            assert!(
                ffi::test_io_advance_to_next_event(&self.io),
                "the delay has no timer event"
            );
        }
    }
}

impl Drop for TestServer {
    fn drop(&mut self) {
        let unwinding = std::thread::panicking();
        if !unwinding && self.run_task.borrow().is_some() {
            // Make sure any errors are reported.
            self.event_loop.run_until_idle();
        }
        drop(self.run_task.take());
        if let Some(server) = self.server.started.take() {
            match Rc::try_unwrap(server) {
                Ok(server) => {
                    let closed = self
                        .event_loop
                        .runtime
                        .borrow_mut()
                        .block_on(close_in_process_server(Box::new(server)));
                    if !unwinding {
                        match closed {
                            Ok(Ok(())) => {}
                            Ok(Err(error)) | Err(error) => expect_failed(error.description()),
                        }
                    }
                }
                Err(_) => {
                    if !unwinding {
                        expect_failed("the server is still held when the test ends");
                    }
                }
            }
        }
        if let Some(parent) = self.root.path.parent() {
            drop(std::env::set_current_dir(parent));
        }
    }
}

/// The config errors and warnings a test expects, each list one per line, in the order the server
/// reports them.
#[derive(Default)]
struct Expected {
    errors: RefCell<String>,
    warnings: RefCell<String>,
}

impl Expected {
    /// Takes `report` off the front of its list, or fails the test.
    fn take(&self, report: &server_ffi::ConfigReport) {
        let mut expected = if report.error {
            self.errors.borrow_mut()
        } else {
            self.warnings.borrow_mut()
        };
        let rest = expected
            .strip_prefix(report.message.as_str())
            .and_then(|rest| rest.strip_prefix('\n'))
            .map(str::len);
        match rest {
            Some(rest) => {
                let consumed = expected.len() - rest;
                expected.drain(..consumed);
            }
            None => expect_failed(&format!("{}; expected = {:?}", report.message, *expected)),
        }
    }
}

/// Hands the config errors and warnings to the test's expectations as the server reports them,
/// for as long as the run it is attached to lives.
async fn hand_over_reports(server: Rc<InProcessServer>, expected: Rc<Expected>) {
    loop {
        expected.take(&server.next_report().await);
    }
}

/// The config with its addresses as the in-process server takes them: the names the test uses are
/// loopback names.
fn rewrite_addresses(original: &[u64]) -> Vec<u64> {
    let message = workerd_server::config::read_words(original).expect("reading the config");
    let mut builder = capnp::message::Builder::new_default();
    builder
        .set_root(
            message
                .get_root::<config::Reader>()
                .expect("reading the config"),
        )
        .expect("copying the config");
    let mut conf = builder
        .get_root::<config::Builder>()
        .expect("reading the config");
    let mut sockets = conf.reborrow().get_sockets().expect("reading the sockets");
    for index in 0..sockets.len() {
        let mut sock = sockets.reborrow().get(index);
        if let Ok(socket::Which::Udp(_)) = sock.reborrow().into_reader().which() {
            unimplemented!("UDP sockets need the kernel network, which this harness has not");
        }
        let address = text(sock.reborrow().into_reader().get_address());
        sock.set_address(format!("loopback:{address}"));
    }
    let mut services = conf.get_services().expect("reading the services");
    for index in 0..services.len() {
        let service = services.reborrow().get(index);
        match service.which().expect("reading a service") {
            service::Which::External(external) => {
                let mut external = external.expect("reading an external service");
                let address = text(external.reborrow().into_reader().get_address());
                external.set_address(format!("loopback:{address}"));
            }
            service::Which::Worker(worker) => {
                let worker = worker.expect("reading a worker");
                if let Ok(worker::container_engine::Which::LocalDocker(docker)) =
                    worker.get_container_engine().which()
                {
                    let mut docker = docker.expect("reading a docker engine");
                    let path = text(docker.reborrow().into_reader().get_socket_path());
                    docker.set_socket_path(format!("loopback:{path}"));
                }
            }
            _ => {}
        }
    }
    workerd_server::config::to_words(&builder)
}

fn text(text: capnp::Result<capnp::text::Reader<'_>>) -> String {
    text.and_then(|text| text.to_string().map_err(capnp::Error::from))
        .expect("reading a text field")
}

#[path = "harness-test.rs"]
pub mod tests;
