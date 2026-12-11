// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

//! Rate-limited logging, mirroring C++ `LOG_PERIODICALLY` (`workerd/util/sentry.h`).

use std::sync::OnceLock;
use std::sync::atomic::AtomicU64;
use std::sync::atomic::Ordering;
use std::time::Duration;
use std::time::Instant;

/// The interval [`log_periodically!`](crate::log_periodically),
/// [`warn_periodically!`](crate::warn_periodically), and
/// [`error_periodically!`](crate::error_periodically) use when none is given, matching C++
/// `LOG_PERIODICALLY`.
pub const DEFAULT_LOG_INTERVAL: Duration = Duration::from_hours(1);

/// The value of [`LogPeriodically::last_logged`] before the first log.
const NEVER_LOGGED: u64 = u64::MAX;

/// Decides whether to log, at most once per interval. Mirrors C++ `workerd::LogPeriodically`.
///
/// Each instance keeps its own window, so storing one on a struct gives each owner its own window;
/// [`log_periodically!`](crate::log_periodically) keeps one per call site. It is lock-free: it
/// reads and writes a single atomic timestamp with relaxed ordering, so callers racing on
/// different threads may both log.
pub struct LogPeriodically {
    /// When this last logged, in nanoseconds since [`origin`], or [`NEVER_LOGGED`].
    last_logged: AtomicU64,
}

impl LogPeriodically {
    /// Creates a new limiter whose first [`should_log`](Self::should_log) call always succeeds.
    #[must_use]
    pub const fn new() -> Self {
        Self {
            last_logged: AtomicU64::new(NEVER_LOGGED),
        }
    }

    /// Returns whether to log now: `true` on the first call, then at most once per `interval`.
    ///
    /// Reads the monotonic clock on every call, so avoid calling on a tight hot path.
    pub fn should_log(&self, interval: Duration) -> bool {
        self.should_log_at(origin().elapsed(), interval)
    }

    /// Pure time-comparison core of [`should_log`](Self::should_log) for deterministic testing.
    ///
    /// Uses `saturating_sub` so a non-monotonic `now` or a race updating `last_logged` ahead of
    /// `now` suppresses rather than underflowing into an immediate re-log.
    fn should_log_at(&self, now: Duration, interval: Duration) -> bool {
        let now = nanos(now);
        let last = self.last_logged.load(Ordering::Relaxed);
        if last != NEVER_LOGGED && now.saturating_sub(last) < nanos(interval) {
            return false;
        }
        self.last_logged.store(now, Ordering::Relaxed);
        true
    }
}

impl Default for LogPeriodically {
    fn default() -> Self {
        Self::new()
    }
}

/// Returns the process-wide monotonic epoch from which [`LogPeriodically`] measures timestamps.
fn origin() -> Instant {
    static ORIGIN: OnceLock<Instant> = OnceLock::new();
    *ORIGIN.get_or_init(Instant::now)
}

/// Converts `duration` to nanoseconds, clamping at `NEVER_LOGGED - 1` so [`NEVER_LOGGED`] remains
/// reserved as the uninitialized sentinel.
fn nanos(duration: Duration) -> u64 {
    u64::try_from(duration.as_nanos()).unwrap_or(NEVER_LOGGED - 1)
}

/// Evaluates a logging expression at most once per interval. Mirrors C++ `LOG_PERIODICALLY`.
///
/// The state is per call site and per process. The first evaluation always logs. Under a race,
/// threads may log more than once in an interval (see [`LogPeriodically`]).
///
/// `log_periodically!(interval, expr)` takes the interval as a [`Duration`];
/// `log_periodically!(expr)` uses [`DEFAULT_LOG_INTERVAL`], one hour.
///
/// ```ignore
/// tracing::log_periodically!(Duration::from_secs(60), tracing::error!("cache error"));
/// ```
///
/// Each evaluation reads the clock, so avoid it in a hot loop.
#[macro_export]
macro_rules! log_periodically {
    ($interval:expr, $log:expr $(,)?) => {{
        static LOG_PERIODICALLY: $crate::periodic::LogPeriodically =
            $crate::periodic::LogPeriodically::new();
        if LOG_PERIODICALLY.should_log($interval) {
            $log;
        }
    }};
    ($log:expr $(,)?) => {
        $crate::log_periodically!($crate::periodic::DEFAULT_LOG_INTERVAL, $log)
    };
}

/// Emits a `WARN` event at most once per [`DEFAULT_LOG_INTERVAL`] per call site.
///
/// Mirrors C++ `LOG_WARNING_PERIODICALLY` and accepts the same arguments as [`tracing::warn!`].
/// For a custom interval, use [`log_periodically!`](crate::log_periodically) with `tracing::warn!`.
#[macro_export]
macro_rules! warn_periodically {
    ($($arg:tt)*) => {
        $crate::log_periodically!($crate::warn!($($arg)*))
    };
}

/// Emits an `ERROR` event at most once per [`DEFAULT_LOG_INTERVAL`] per call site.
///
/// Mirrors C++ `LOG_ERROR_PERIODICALLY` and accepts the same arguments as [`tracing::error!`].
/// For a custom interval, use [`log_periodically!`](crate::log_periodically) with `tracing::error!`.
#[macro_export]
macro_rules! error_periodically {
    ($($arg:tt)*) => {
        $crate::log_periodically!($crate::error!($($arg)*))
    };
}

#[cfg(test)]
#[path = "periodic-test.rs"]
mod tests;
