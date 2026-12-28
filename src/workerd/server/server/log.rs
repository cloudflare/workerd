// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

//! The server's `tracing` events as KJ log lines, so that Rust and C++ log through one logger
//! with one set of levels and one structured-logging format.

use std::fmt::Write as _;
use std::sync::Once;
use std::sync::atomic::AtomicBool;
use std::sync::atomic::Ordering;
use std::time::SystemTime;
use std::time::UNIX_EPOCH;

use tracing::Level;
use tracing::field::Field;
use tracing::field::Visit;
use tracing::span;

use crate::bridge::ffi;

/// `kj::LogSeverity`, without `FATAL`: an event is never fatal.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) enum Severity {
    Info = 0,
    Warning = 1,
    Error = 2,
    Dbg = 4,
}

impl Severity {
    fn of(level: Level) -> Self {
        match level {
            Level::ERROR => Self::Error,
            Level::WARN => Self::Warning,
            Level::INFO => Self::Info,
            Level::DEBUG | Level::TRACE => Self::Dbg,
        }
    }
}

/// Renders an event's fields the way `KJ_LOG` renders its arguments: the message first, then
/// `name = value` for every other field, separated by `; `.
#[derive(Default)]
struct Line {
    message: String,
    fields: String,
}

impl Visit for Line {
    fn record_debug(&mut self, field: &Field, value: &dyn std::fmt::Debug) {
        if field.name() == "message" {
            let _ = write!(self.message, "{value:?}");
        } else {
            if !self.fields.is_empty() {
                self.fields.push_str("; ");
            }
            let _ = write!(self.fields, "{} = {value:?}", field.name());
        }
    }

    fn record_str(&mut self, field: &Field, value: &str) {
        if field.name() == "message" {
            self.message.push_str(value);
        } else {
            self.record_debug(field, &value);
        }
    }
}

struct KjLogger;

impl tracing::Subscriber for KjLogger {
    /// KJ always prints its debug severity, which does not suit the chatter of the crates the
    /// server uses (hyper-util narrates every pooled connection): events are heard from INFO up.
    fn enabled(&self, metadata: &tracing::Metadata<'_>) -> bool {
        *metadata.level() <= Level::INFO
    }

    fn new_span(&self, _span: &span::Attributes<'_>) -> span::Id {
        span::Id::from_u64(1)
    }

    fn record(&self, _span: &span::Id, _values: &span::Record<'_>) {}

    fn record_follows_from(&self, _span: &span::Id, _follows: &span::Id) {}

    fn event(&self, event: &tracing::Event<'_>) {
        let mut line = Line::default();
        event.record(&mut line);
        if !line.fields.is_empty() {
            if !line.message.is_empty() {
                line.message.push_str("; ");
            }
            line.message.push_str(&line.fields);
        }
        let metadata = event.metadata();
        ffi::kj_log(
            Severity::of(*metadata.level()) as u8,
            metadata.file().unwrap_or("<rust>"),
            metadata.line().unwrap_or(0),
            &line.message,
        );
    }

    fn enter(&self, _span: &span::Id) {}

    fn exit(&self, _span: &span::Id) {}
}

/// A line at KJ's debug severity, as `KJ_LOG(DBG, ...)` writes it, for lines that are an
/// interface (the test runner's results, which test harnesses match). Not a `tracing` event: a
/// build that caps `tracing`'s level (`release_max_level_info`) compiles `debug!` out.
#[track_caller]
pub(crate) fn debug(message: &str) {
    let location = std::panic::Location::caller();
    ffi::kj_log(
        Severity::Dbg as u8,
        location.file(),
        location.line(),
        message,
    );
}

static STRUCTURED: AtomicBool = AtomicBool::new(false);

/// Records whether the process's logging is structured, as the command learns it.
pub fn set_structured(structured: bool) {
    STRUCTURED.store(structured, Ordering::Relaxed);
}

/// An error that ends the process without the command's own report of its failure, on stderr,
/// where what supervises the process looks for why it ended. KJ's logger already writes it there
/// unless logging is structured, when it goes to stdout as a JSON line: this writes one to stderr
/// too.
#[track_caller]
pub(crate) fn fatal(message: &str) {
    if STRUCTURED.load(Ordering::Relaxed) {
        let location = std::panic::Location::caller();
        ffi::json_log_to_stderr(
            Severity::Error as u8,
            location.file(),
            location.line(),
            message,
        );
    }
    tracing::error!("{message}");
}

/// As `fatal`, for a process that ends at once and cannot wait for a write to finish: one line on
/// stderr that does not block (`ffi::write_stderr_nonblocking`), so that it may be cut short or
/// lost. Under structured logging, a line of the JSON logger's format; otherwise, a line as KJ's
/// logger writes it.
#[track_caller]
pub(crate) fn fatal_nonblocking(message: &str) {
    let location = std::panic::Location::caller();
    let line = if STRUCTURED.load(Ordering::Relaxed) {
        let timestamp = SystemTime::now()
            .duration_since(UNIX_EPOCH)
            .map_or(0, |since| since.as_millis());
        let source = format!("{}:{}", location.file(), location.line());
        let json = |text: &str| serde_json::Value::from(text).to_string();
        format!(
            "{{\"timestamp\":\"{timestamp}\",\"level\":\"error\",\"source\":{},\"message\":{}}}\n",
            json(&source),
            json(message),
        )
    } else {
        format!(
            "{}:{}: error: {message}\n",
            location.file(),
            location.line()
        )
    };
    ffi::write_stderr_nonblocking(&line);
}

/// Routes every `tracing` event of the process to KJ's logger. Idempotent.
pub fn install() {
    static INSTALLED: Once = Once::new();
    INSTALLED.call_once(|| {
        // A failure means another subscriber is already in place, which is what a test harness
        // embedding the server would want.
        let _ = tracing::subscriber::set_global_default(KjLogger);
    });
}

/// Runs a thread's body inside the logger of the thread that called this.
///
/// KJ's logger is the thread's, and under structured logging the JSON logger is installed only on
/// the thread that runs the command; this installs it as KJ does on a thread of its own
/// (`kj::ExceptionCallback::getThreadInitializer`).
pub fn within_thread() -> cluster::Within {
    let logger = ffi::thread_logger();
    Box::new(move |body| ffi::run_with_logger(logger, Box::new(ThreadBody(body))))
}

/// A thread's body, as `ffi::run_with_logger` runs it.
pub struct ThreadBody(Box<dyn FnOnce() + Send>);

#[expect(
    clippy::boxed_local,
    reason = "the bridge hands an opaque Rust type to C++ and back as a Box"
)]
pub fn thread_body_run(body: Box<ThreadBody>) {
    (body.0)();
}
