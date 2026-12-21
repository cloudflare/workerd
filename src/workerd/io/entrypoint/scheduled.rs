// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

//! The scheduled event (a Cron Trigger), which C++ `WorkerEntrypoint::runScheduled()` hands to
//! Rust.
//!
//! The handler is started in C++, by `ServiceWorkerGlobalScope::startScheduled()`, which creates
//! the `ScheduledController` and `ScheduledEvent` it receives. Rust runs the event around it.

use std::future::Future;

use cxx::KjException;
use kj_rs::KjDate;

use crate::Invocation;

/// Starts the scheduled event of `invocation`, for `scheduled_time` and the cron pattern `cron`:
/// reports it to the tracer, delivers it, starts the handler in a waitUntil task and starts
/// finishing the request. Returns the future for the
/// result, which waits for the request's waitUntil tasks; dropping it cancels the request.
///
/// # Errors
/// Fails with the exception that one of the steps before the wait fails with.
pub fn start(
    mut invocation: Invocation,
    scheduled_time: KjDate,
    cron: &[u8],
) -> Result<impl Future<Output = Result<worker::ScheduledResult, KjException>> + 'static, KjException>
{
    // The span of the Rust half of the event, inside C++ `WorkerEntrypoint::runScheduled()`.
    perfetto::trace_event!("entrypoint::runScheduled()");
    invocation.set_scheduled_event_info(scheduled_time, cron)?;
    let delivered = invocation.deliver("scheduled", io_context::delivered_location!())?;
    let running = delivered.start_scheduled_in_wait_until(scheduled_time, cron)?;
    // The span for starting the wait, named as it was when C++ delivered the event, so that traces
    // keep their names: finish_scheduled() calls finishScheduled() before it returns the future,
    // so the slice ends before anything is awaited.
    let finished = {
        perfetto::trace_event!("WorkerEntrypoint::runScheduled() waitForFinished()");
        running.finish_scheduled()
    };
    Ok(finished)
}
