// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

//! The C++ `Worker::Actor` (`src/workerd/io/worker.h`), for the Rust code that delivers an
//! actor's events.
//!
//! Each method calls C++ when it is called. A method that waits returns a future for the wait
//! only.

mod ffi;

use std::future::Future;

use cxx::KjException;
use kj_rs::KjDate;
use worker::AlarmOutcome;
use worker::ScheduleAlarmResult;

use crate::ffi::bridge;
pub use crate::ffi::bridge::Actor;

/// The actor of an `io_context::IoContext`. This crate, not io-context, binds it, as it binds the
/// rest of `Worker::Actor`.
pub trait IoContextActor {
    /// The actor that the request runs in, or `None` if it runs in no actor:
    /// `IoContext::getActor()`.
    fn get_actor(&self) -> Option<&Actor>;
}

impl IoContextActor for io_context::IoContext {
    fn get_actor(&self) -> Option<&Actor> {
        bridge::io_context_actor(self).into()
    }
}

impl Actor {
    /// The alarm for `scheduled_time` that is scheduled or running, as a future of its outcome,
    /// or `None` if there is none: `Worker::Actor::getAlarm()`. The future holds a branch of the
    /// alarm's result, not the actor. Callers check for one before they call
    /// [`Actor::schedule_alarm`].
    pub fn get_alarm(
        &self,
        scheduled_time: KjDate,
    ) -> Option<impl Future<Output = Result<AlarmOutcome, KjException>> + use<>> {
        let wait = Option::from(bridge::actor_get_alarm(self, scheduled_time))?;
        let outcome = bridge::alarm_wait_outcome(wait);
        Some(async move { Ok(outcome.await?.into()) })
    }

    /// Schedules an alarm for `scheduled_time`: `Worker::Actor::scheduleAlarm()`. If an alarm for
    /// the same time is running, the future waits for its outcome. Otherwise the call displaces
    /// the alarm that is scheduled and not yet running, whose waiters get a canceled outcome, and
    /// the future waits for the running alarm to finish and then for `scheduled_time`, and
    /// resolves with the fulfiller that the alarm settles, or with the canceled outcome if a later
    /// call displaces it. The displacement happens when this is called, and dropping the future
    /// doesn't undo it.
    ///
    /// The future holds a reference to the actor, so it doesn't borrow it, and like the actor it
    /// is neither `Send` nor `Sync`.
    pub fn schedule_alarm(
        &self,
        scheduled_time: KjDate,
    ) -> impl Future<Output = Result<ScheduleAlarmResult, KjException>> + use<> {
        let result =
            bridge::schedule_alarm_wait_result(bridge::actor_schedule_alarm(self, scheduled_time));
        async move { Ok(result.await?.into()) }
    }
}
