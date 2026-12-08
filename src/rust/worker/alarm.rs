// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

//! C++ `WorkerInterface::AlarmFulfiller` and `WorkerInterface::ScheduleAlarmResult`, through which
//! an actor deduplicates its alarms (`Worker::Actor::scheduleAlarm()`).

use cxx::KjException;
use kj_rs::KjOwn;

use crate::AlarmOutcome;
use crate::ffi::bridge;

/// What the alarm that got it from scheduling settles, for itself and the alarms that wait for it:
/// C++ `WorkerInterface::AlarmFulfiller`.
///
/// Settling consumes it. Dropping it unsettled destroys the C++ `AlarmFulfiller`, whose destructor
/// fails the waiting alarms with an exception. An alarm that is canceled while it runs calls
/// [`AlarmFulfiller::cancel`] instead, as C++ `WorkerEntrypoint::runAlarm()` does.
pub struct AlarmFulfiller(KjOwn<bridge::AlarmFulfiller>);

impl AlarmFulfiller {
    /// Gives the waiting alarms `outcome`: `AlarmFulfiller::fulfill()`.
    pub fn fulfill(mut self, outcome: AlarmOutcome) {
        bridge::alarm_fulfiller_fulfill(self.0.pin_mut(), outcome.into());
    }

    /// Fails the waiting alarms with `exception`: `AlarmFulfiller::reject()`.
    pub fn reject(mut self, exception: &KjException) {
        bridge::alarm_fulfiller_reject(self.0.pin_mut(), exception.clone());
    }

    /// Gives the waiting alarms the outcome of a canceled alarm, `EventOutcome::Canceled` with no
    /// retry: `AlarmFulfiller::cancel()`.
    pub fn cancel(mut self) {
        bridge::alarm_fulfiller_cancel(self.0.pin_mut());
    }
}

/// What scheduling an alarm resolves to: C++ `WorkerInterface::ScheduleAlarmResult`.
pub enum ScheduleAlarmResult {
    /// The alarm was displaced by another before it could run, or waited for a running alarm for
    /// the same time, and has this outcome.
    Outcome(AlarmOutcome),
    /// The alarm is to run now, and settles the fulfiller when it is done.
    Fulfiller(AlarmFulfiller),
}

impl From<KjOwn<bridge::ScheduleAlarmResult>> for ScheduleAlarmResult {
    fn from(result: KjOwn<bridge::ScheduleAlarmResult>) -> Self {
        if bridge::schedule_alarm_result_is_outcome(&result) {
            Self::Outcome(bridge::schedule_alarm_result_outcome(&result).into())
        } else {
            Self::Fulfiller(AlarmFulfiller(
                bridge::schedule_alarm_result_into_fulfiller(result),
            ))
        }
    }
}
