// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

//! The events of a C++ `WorkerEntrypoint` that Rust delivers.
//!
//! `WorkerEntrypoint` (`src/workerd/io/worker-entrypoint.h`) delivers each event to its
//! Worker's exported handler. For an event that Rust implements, it hands Rust an
//! [`Invocation`]: the request it was made for, and what finds the handler. Rust then reports the
//! event to the tracer, delivers it, runs the handler, and finishes the request.
//!
//! An invocation goes through three types, each of which is consumed by the step that leads to the
//! next, so that each step happens once and in order: an [`Invocation`] is delivered into a
//! [`Delivered`], whose handler is run into a [`Running`], which is finished. Every step calls C++
//! when it is called, not when a future it returns is first polled, so that the request is in the
//! state the step leaves it in as soon as the step returns, as in C++.
//!
//! See `AGENTS.md` for how the crate fits together and what is left to port.

mod alarm;
mod bench;
mod ffi;
mod scheduled;
mod test;

use std::future::Future;
use std::pin::Pin;
use std::task::Context;
use std::task::Poll;

use cxx::KjException;
use ffi::bridge;
use io_context::RunError;
use jsg::v8;
use kj_rs::KjDate;
use kj_rs::KjOwn;

pub use crate::ffi::bridge::Invocation as InvocationFfi;

/// An invocation of a `WorkerEntrypoint` for an event, which it handed to Rust, not delivered yet.
/// Dropping it cancels the event before delivery, so that no JavaScript runs for it.
pub struct Invocation {
    invocation: KjOwn<bridge::Invocation>,
}

impl Invocation {
    #[must_use]
    pub fn new(invocation: KjOwn<bridge::Invocation>) -> Self {
        Self { invocation }
    }

    /// Tells the request's tracer, if it has one, that the event is a custom event.
    ///
    /// # Errors
    /// Fails with the exception the tracer throws.
    pub fn set_custom_event_info(&mut self) -> Result<(), KjException> {
        ffi::request(self.invocation.pin_mut()).set_custom_event_info()
    }

    /// Tells the request's tracer, if it has one, that the event is a scheduled event for
    /// `scheduled_time` and the cron pattern `cron`.
    ///
    /// # Errors
    /// Fails with the exception the tracer throws.
    pub fn set_scheduled_event_info(
        &mut self,
        scheduled_time: KjDate,
        cron: &[u8],
    ) -> Result<(), KjException> {
        ffi::request(self.invocation.pin_mut()).set_scheduled_event_info(scheduled_time, cron)
    }

    /// The invocation, for an event that reaches through its request, as the alarm event reaches
    /// the actor.
    fn ffi(&mut self) -> Pin<&mut bridge::Invocation> {
        self.invocation.pin_mut()
    }

    /// Takes the invocation undelivered, for an event that keeps the request without delivering
    /// it, as an alarm that waits for another alarm does. Dropping it destroys the request.
    fn into_ffi(self) -> KjOwn<bridge::Invocation> {
        self.invocation
    }

    /// Tells the request's tracer, if it has one, that the event is an alarm for
    /// `scheduled_time`.
    ///
    /// # Errors
    /// Fails with the exception the tracer throws.
    pub fn set_alarm_event_info(&mut self, scheduled_time: KjDate) -> Result<(), KjException> {
        ffi::request(self.invocation.pin_mut()).set_alarm_event_info(scheduled_time)
    }

    /// Delivers the event: `IoContext::IncomingRequest::delivered()`. `event_type`, such as
    /// `"scheduled"`, names the request's async trace resource, and `location`, from
    /// [`io_context::delivered_location!`], is recorded as where the event's code delivered it.
    ///
    /// # Errors
    /// Fails with the exception that `delivered()` throws. The event is then dropped undelivered.
    pub fn deliver(
        mut self,
        event_type: &str,
        location: &'static io_context::DeliveredLocation,
    ) -> Result<Delivered, KjException> {
        ffi::request(self.invocation.pin_mut()).delivered(event_type, location)?;
        Ok(Delivered(self.invocation))
    }
}

/// A delivered event, whose handler has not run.
///
/// Dropping it, as when a step fails, destroys the request without draining it, so that waitUntil
/// tasks the event started are cancelled. C++ does the same: when an exception leaves the event's
/// `WorkerEntrypoint` method, the request is destroyed with the `WorkerEntrypoint`.
pub struct Delivered(KjOwn<bridge::Invocation>);

/// The handles that [`Delivered::run_test_in_wait_until`] runs its function on.
pub struct TestHandler<'s> {
    /// The exported handler's `test()` function.
    pub test: v8::Local<'s, v8::Function>,
    /// The exported handler, which `test()` is a method of.
    pub handler: v8::Local<'s, v8::Value>,
    /// The Worker's env.
    pub env: v8::Local<'s, v8::Value>,
    /// The handler's ctx, or undefined if it has none.
    pub ctx: v8::Local<'s, v8::Value>,
}

impl Delivered {
    /// The event as one that drains its request when it is dropped, for an event that finishes
    /// its request itself, as the alarm event does.
    fn into_drain_on_drop(self) -> DrainOnDrop {
        DrainOnDrop(Some(self.0))
    }

    /// Runs `f` on the test event's [`TestHandler`] in a waitUntil task of the request, with
    /// [`io_context::IncomingRequest::run_in_wait_until`], then waits for the future that `f`
    /// returns. The handler and its `test()` function are found first, in the task, by the C++
    /// function `entrypoint::getTestHandles()`, as the run's C++ prelude, before Rust holds the
    /// lock: the task fails with what finding them throws, as when a class entrypoint's
    /// constructor throws, or what `ServiceWorkerGlobalScope::getTestHandler()` throws under
    /// Service Workers syntax or when there is no `test()` function. The prelude also names the
    /// run's Perfetto span, `WorkerEntrypoint::test() run`.
    ///
    /// # Errors
    /// Fails with the exception that keeps the task from being added.
    pub fn run_test_in_wait_until<F>(
        mut self,
        f: impl for<'s> FnOnce(&mut jsg::Lock<'s>, TestHandler<'s>) -> Result<F, RunError> + 'static,
    ) -> Result<Running, KjException>
    where
        F: Future<Output = Result<(), KjException>> + 'static,
    {
        let lookup = bridge::invocation_take_test_handler_lookup(self.0.pin_mut());
        ffi::request(self.0.pin_mut()).run_in_wait_until(lookup, move |lock, handles| {
            let &[test, handler, env, ctx] = handles else {
                unreachable!("the test handler lookup returns test(), the handler, env and ctx")
            };
            let Ok(test) = v8::Local::<v8::Function>::try_from(test) else {
                unreachable!("getTestHandler() returns a function")
            };
            f(
                lock,
                TestHandler {
                    test,
                    handler,
                    env,
                    ctx,
                },
            )
        })?;
        Ok(Running(self.0))
    }

    /// Starts the bench event's handler with `params`, an encoded `BenchParams` message, in
    /// `IoContext::run()`, with [`io_context::IncomingRequest::run`], and returns the future that
    /// runs `f` on the promise for its group, waits for the future that `f` returns, and drains
    /// the request. The handler is found and started first, in the run, by the C++ function
    /// `entrypoint::startBench()`, as the run's C++ prelude, before Rust holds the lock:
    /// `Worker::Api::runBench()`, which only `workerd bench` implements, calls its `bench()`. The
    /// run fails with what finding or starting it throws, as when a class entrypoint's constructor
    /// throws, or under Service Workers syntax. The prelude also names the run's Perfetto span,
    /// `WorkerEntrypoint::bench() run`.
    ///
    /// The run is started before this returns, and the request is drained whether the run
    /// succeeds, fails or is cancelled, even if the returned future is never polled:
    /// `IoContext::IncomingRequest::drain()` lets the request's waitUntil tasks continue in the
    /// `WorkerEntrypoint`'s task set, without waiting for them. Cancelling the run drops it before
    /// the request is drained.
    ///
    /// The returned future fails with the exception that starting the run fails with, or else
    /// with the error that the run fails with, or else with the exception that `drain()` throws.
    pub fn run_bench<F>(
        mut self,
        params: &[u64],
        f: impl for<'s> FnOnce(&mut jsg::Lock<'s>, v8::Local<'s, v8::Promise>) -> Result<F, RunError>
        + 'static,
    ) -> impl Future<Output = Result<(), KjException>> + 'static
    where
        F: Future<Output = Result<(), KjException>> + 'static,
    {
        let start = bridge::invocation_take_bench_start(self.0.pin_mut(), params);
        let run = ffi::request(self.0.pin_mut()).run(start, move |lock, handles| {
            let &[group] = handles else {
                return Err(jsg::Error::new_internal_error(format!(
                    "the bench start returned {} handles, not the group's promise",
                    handles.len()
                ))
                .into());
            };
            let group = v8::Local::<v8::Promise>::try_from(group).map_err(|_| {
                jsg::Error::new_internal_error("Worker::Api::runBench() returned no promise")
            })?;
            f(lock, group)
        });
        DrainAfterRun {
            run: Some(run.map(|run| -> RunFuture { Box::pin(run) })),
            drain: DrainOnDrop(Some(self.0)),
        }
    }

    /// Starts the event's scheduled handler with a `ScheduledEvent` for `scheduled_time` and
    /// `cron`, in a waitUntil task of the request, with the C++ function that
    /// `WorkerEntrypoint::runScheduled()` also calls, `entrypoint::startScheduledInWaitUntil()`:
    /// `ServiceWorkerGlobalScope::startScheduled()` calls the exported handler's `scheduled()`, or
    /// under Service Workers syntax dispatches the event to its `scheduled` listeners, and makes
    /// the handler's promise a waitUntil task. The task fails with the
    /// exception that the handler throws, or, if there is no handler, with the KJ exception that
    /// `startScheduled()` throws, and the request then is not retried.
    ///
    /// # Errors
    /// Fails with the exception that keeps the task from being added. The request is then
    /// destroyed.
    pub fn start_scheduled_in_wait_until(
        mut self,
        scheduled_time: KjDate,
        cron: &[u8],
    ) -> Result<Running, KjException> {
        bridge::invocation_start_scheduled_in_wait_until(self.0.pin_mut(), scheduled_time, cron)?;
        Ok(Running(self.0))
    }
}

/// A delivered event that drains its request when it is dropped, if it hasn't been drained.
struct DrainOnDrop(Option<KjOwn<bridge::Invocation>>);

impl DrainOnDrop {
    /// The invocation, unless the request has been drained.
    fn invocation(&mut self) -> Option<Pin<&mut bridge::Invocation>> {
        self.0.as_mut().map(KjOwn::pin_mut)
    }

    /// Drains the request, unless it has been drained.
    fn drain(&mut self) -> Result<(), KjException> {
        let Some(mut invocation) = self.0.take() else {
            return Ok(());
        };
        let request = bridge::invocation_take_request(invocation.pin_mut());
        io_context::IncomingRequest::drain(
            request,
            bridge::invocation_wait_until_tasks(invocation.pin_mut()),
        )
    }
}

impl Drop for DrainOnDrop {
    fn drop(&mut self) {
        // Only when the event is cancelled, which leaves nothing to report an error to.
        if let Err(exception) = self.drain() {
            tracing::error!("draining a cancelled event's request failed: {exception}");
        }
    }
}

/// The future of a run, boxed so that [`DrainAfterRun`] needs no pin projection.
type RunFuture = Pin<Box<dyn Future<Output = Result<(), KjException>>>>;

/// The future that [`Delivered::run_bench`] returns: waits for the run, then drains the request.
struct DrainAfterRun {
    /// The run, or the exception that starting it failed with, until the future is ready.
    /// Declared before `drain`, so that dropping the future drops the run before it drains the
    /// request.
    run: Option<Result<RunFuture, KjException>>,
    drain: DrainOnDrop,
}

impl Future for DrainAfterRun {
    type Output = Result<(), KjException>;

    fn poll(mut self: Pin<&mut Self>, cx: &mut Context<'_>) -> Poll<Self::Output> {
        let ran = match self.run.take() {
            Some(Ok(mut run)) => match run.as_mut().poll(cx) {
                Poll::Ready(ran) => ran,
                Poll::Pending => {
                    self.run = Some(Ok(run));
                    return Poll::Pending;
                }
            },
            Some(Err(exception)) => Err(exception),
            None => Err(kj::failed!("the run was polled after it completed").into()),
        };
        // The run's error, if any, is the event's; drain() throws only on a runtime bug.
        let drained = self.drain.drain();
        Poll::Ready(ran.and(drained))
    }
}

/// A delivered event whose handler is running. Dropping it destroys the request, as for a
/// [`Delivered`].
pub struct Running(KjOwn<bridge::Invocation>);

impl Running {
    /// Finishes the event as a scheduled event, as `IoContext::IncomingRequest::finishScheduled()`
    /// does: waits for the request's waitUntil tasks, up to the time limit of scheduled events.
    /// Returns its result: whether the event should be retried, and its outcome.
    ///
    /// The request finishes in the returned future: dropping the future cancels it. An exception
    /// that `finishScheduled()` throws fails the future, where C++ throws it from
    /// `runScheduled()`: cxx can't carry a synchronous throw out of an async function. It asserts
    /// that the request has no actor and is the only one, so only a runtime bug reaches it.
    pub fn finish_scheduled(
        mut self,
    ) -> impl Future<Output = Result<worker::ScheduledResult, KjException>> + 'static {
        let finished = io_context::IncomingRequest::finish_scheduled(
            bridge::invocation_take_request(self.0.pin_mut()),
        );
        async move { Ok(finished.await?.into()) }
    }
}
