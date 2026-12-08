// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

//! The alarm event of an actor, which C++ `WorkerEntrypoint::runAlarmImpl()` hands to Rust.
//!
//! The handler is run in C++, by `entrypoint::runAlarmHandler()`, which both paths call. Rust
//! deduplicates the alarm against the actor's other alarms, as `runAlarmImpl()` does:
//! - an alarm for the same time as one that is scheduled or running waits for that one's outcome;
//! - an alarm that arrives while one is running waits for it to finish;
//! - at most one alarm is scheduled: scheduling one displaces the alarm that was.
//!
//! An alarm that runs is not cancelled unless the whole actor is shut down. C++
//! `WorkerEntrypoint::runAlarm()` cancels it then, by dropping the future.
//!
//! The alarm's result stays the C++ `WorkerInterface::AlarmResult` that the handler's run resolves
//! with: Rust reads its outcome and hands it back to C++ unchanged.

use std::future::Future;
use std::pin::Pin;

use cxx::KjException;
use kj_rs::KjDate;
use kj_rs::KjOwn;
use outcome_capnp::EventOutcome;
use worker::AlarmFulfiller;
use worker::AlarmOutcome;
use worker::ScheduleAlarmResult;
use worker::exception::mark_as_delivered;
use worker_actor::Actor;
use worker_actor::IoContextActor;

use crate::DrainOnDrop;
use crate::Invocation;
use crate::bridge;
use crate::ffi;

/// The C++ result of an alarm event.
type AlarmResult = KjOwn<bridge::AlarmResult>;

/// The future of an alarm event, boxed so that its two kinds, waiting for another alarm and
/// running this one, have one type.
pub type AlarmFuture = Pin<Box<dyn Future<Output = Result<AlarmResult, KjException>>>>;

/// Starts the alarm event of `invocation`, for `scheduled_time` and the alarm's `retry_count`, as
/// `WorkerEntrypoint::runAlarmImpl()` does in C++, and returns the future for its result. What C++
/// does before its first wait happens before this returns:
///
/// - If the actor has an alarm for `scheduled_time` that is scheduled or running, the future
///   waits for its outcome. The event is not delivered, and its request is destroyed undrained
///   when the wait ends or the future is dropped.
/// - Otherwise, the event is reported to the tracer and delivered, and the alarm is scheduled on
///   the actor (`Worker::Actor::scheduleAlarm()`), which displaces the alarm that was scheduled.
///   From then on the request is drained however the event ends: when the alarm succeeds, fails
///   or is cancelled.
///
/// # Errors
/// Fails with the exception that finding the actor, reporting the event to the tracer or
/// delivering it fails with. Only a runtime bug reaches these. The request is then destroyed
/// undrained, as when an exception leaves the C++ coroutine before its `KJ_DEFER`, but before this
/// returns, where C++ destroys it with the coroutine.
pub fn start(
    mut invocation: Invocation,
    scheduled_time: KjDate,
    retry_count: u32,
) -> Result<AlarmFuture, KjException> {
    // Only the Rust path has this span, so a trace shows which path delivered the event.
    perfetto::trace_event!("entrypoint::runAlarm()");

    if let Some(outcome) = actor(invocation.ffi())?.get_alarm(scheduled_time) {
        // There is a pre-existing alarm for `scheduled_time`, we can just wait for its result.
        let waiting = Waiting {
            outcome,
            invocation: invocation.into_ffi(),
        };
        return Ok(Box::pin(waiting.wait()));
    }

    invocation.set_alarm_event_info(scheduled_time)?;
    let mut drain = invocation
        .deliver("alarm", io_context::delivered_location!())?
        .into_drain_on_drop();

    // From here on the request is drained however the event ends, as by the `KJ_DEFER` in C++.
    // The actor is the one found above: C++ keeps a reference to it, and Rust finds it again.
    let scheduled = actor(delivered(&mut drain))?.schedule_alarm(scheduled_time);
    let state = Scheduled {
        scheduled,
        finish: Finish {
            drain,
            fulfiller: None,
        },
    };
    Ok(Box::pin(state.run(scheduled_time, retry_count)))
}

/// The actor of `invocation`'s request.
///
/// # Errors
/// Fails if the request has no actor, as `KJ_REQUIRE_NONNULL()` does in C++. Alarms are only
/// delivered to actors, so only a runtime bug reaches this, and the exception's description
/// differs from C++'s, which no Worker can observe.
fn actor(invocation: Pin<&mut bridge::Invocation>) -> Result<&Actor, KjException> {
    let request = ffi::request(invocation).into_ref().get_ref();
    request
        .get_context()
        .get_actor()
        .ok_or_else(|| kj::failed!("alarm() should only work with actors").into())
}

/// The invocation of a delivered event whose request is not drained yet.
fn delivered(drain: &mut DrainOnDrop) -> Pin<&mut bridge::Invocation> {
    match drain.invocation() {
        Some(invocation) => invocation,
        None => unreachable!("the request is drained only when the event finishes"),
    }
}

/// An undelivered alarm event that waits for the outcome of another alarm for the same time. Its
/// fields are dropped in order: the wait first, then the request, as the C++ coroutine destroys
/// what it waits on before the request it owns.
struct Waiting<F> {
    outcome: F,
    invocation: KjOwn<bridge::Invocation>,
}

impl<F> Waiting<F>
where
    F: Future<Output = Result<AlarmOutcome, KjException>>,
{
    /// Waits for the other alarm's outcome, which becomes this alarm's result.
    async fn wait(self) -> Result<AlarmResult, KjException> {
        // Moved out field by field, so that the wait is still dropped first.
        let _invocation = self.invocation;
        let outcome = self.outcome;
        Ok(bridge::alarm_result_from_outcome(outcome.await?.into()))
    }
}

/// What a delivered alarm event finishes: it drains the request, and settles the alarm's
/// fulfiller once it holds one.
///
/// Dropping it unfinished, when the event is cancelled, drains the request, then gives the
/// fulfiller's waiting alarms a canceled outcome (`AlarmFulfiller::cancel()`), in the order in
/// which the C++ coroutine runs its `KJ_DEFER` and its cancellation guard.
struct Finish {
    drain: DrainOnDrop,
    fulfiller: Option<AlarmFulfiller>,
}

impl Finish {
    /// Drains the request, and returns `result`, or else the exception that draining it fails
    /// with. The fulfiller, if any, has been settled.
    fn finish(
        mut self,
        result: Result<AlarmResult, KjException>,
    ) -> Result<AlarmResult, KjException> {
        // The event's error, if any, is its result; drain() throws only on a runtime bug.
        let drained = self.drain.drain();
        result.and_then(|result| drained.map(|()| result))
    }
}

impl Drop for Finish {
    fn drop(&mut self) {
        // A no-op unless the event is cancelled: finish() has drained the request, and the
        // fulfiller has been settled.
        drop(DrainOnDrop(self.drain.0.take()));
        if let Some(fulfiller) = self.fulfiller.take() {
            // Our promise chain was cancelled, let's cancel our fulfiller for any other requests
            // that were waiting on us.
            fulfiller.cancel();
        }
    }
}

/// A delivered alarm event whose alarm has been scheduled on the actor. Its fields are dropped in
/// order: the scheduling first, then the request is drained, as the C++ coroutine destroys what it
/// waits on before it runs its `KJ_DEFER`.
struct Scheduled<F> {
    scheduled: F,
    finish: Finish,
}

impl<F> Scheduled<F>
where
    F: Future<Output = Result<ScheduleAlarmResult, KjException>>,
{
    /// Waits for the scheduling, then runs the alarm if it is to run, and finishes the event.
    async fn run(
        self,
        scheduled_time: KjDate,
        retry_count: u32,
    ) -> Result<AlarmResult, KjException> {
        // Moved out field by field, so that the scheduling is still dropped first.
        let mut finish = self.finish;
        let scheduled = self.scheduled;
        let result = match scheduled.await {
            Ok(result) => result,
            Err(exception) => return finish.finish(Err(mark_as_delivered(exception))),
        };
        match result {
            ScheduleAlarmResult::Outcome(outcome) => {
                // The alarm was cancelled while we were waiting to run, go ahead and return the
                // result.
                finish.finish(Ok(bridge::alarm_result_from_outcome(outcome.into())))
            }
            ScheduleAlarmResult::Fulfiller(fulfiller) => {
                // We're now in charge of running this alarm!
                finish.fulfiller = Some(fulfiller);
                let ran =
                    run_alarm(delivered(&mut finish.drain), scheduled_time, retry_count).await;
                let Some(fulfiller) = finish.fulfiller.take() else {
                    unreachable!("only the event settles its fulfiller")
                };
                match ran {
                    Ok(result) => {
                        // We succeeded, inform any other entrypoints that may be waiting upon us.
                        fulfiller.fulfill(bridge::alarm_result_outcome(&result).into());
                        finish.finish(Ok(result))
                    }
                    Err(exception) => {
                        let exception = mark_as_delivered(exception);
                        // We failed, inform any other entrypoints that may be waiting upon us.
                        fulfiller.reject(&exception);
                        finish.finish(Err(exception))
                    }
                }
            }
        }
    }
}

/// Runs the alarm handler with `entrypoint::runAlarmHandler()`, and, if it succeeds, waits for
/// the actor's output gate.
async fn run_alarm(
    mut invocation: Pin<&mut bridge::Invocation>,
    scheduled_time: KjDate,
    retry_count: u32,
) -> Result<AlarmResult, KjException> {
    let result = ffi::run_alarm_handler(invocation.as_mut(), scheduled_time, retry_count).await?;
    // The alarm handler was successfully complete. We must guarantee this same alarm does not run
    // again.
    if AlarmOutcome::from(bridge::alarm_result_outcome(&result)).outcome == EventOutcome::Ok {
        // When an alarm handler completes its execution, the alarm is marked ready for deletion
        // in actor-cache. This alarm change will only be reflected in the alarmsXX table, once
        // cache flushes and changes are written to storage. If there are any pending flushes,
        // they are locked with the actor output gate until they complete. We should wait until
        // the output gate locks are released. If we don't wait, it's possible for alarm manager
        // to pull the wrong alarm value (the same alarm that just completed) from storage before
        // these changes are actually made, rerunning it, when it shouldn't.
        let request = ffi::request(invocation).into_ref().get_ref();
        request.get_context().wait_for_output_locks().await?;
    }
    Ok(result)
}
