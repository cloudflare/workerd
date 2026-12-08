// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

//! The bridge to the C++ `Worker::Actor` calls in `ffi.h`.

#![allow(unsafe_code, reason = "the cxx bridge expands to unsafe FFI glue")]

#[cxx::bridge(namespace = "workerd::worker_actor")]
pub mod bridge {
    #[namespace = "workerd::rust::worker"]
    unsafe extern "C++" {
        include!("workerd/rust/worker/ffi.rs.h");

        type AlarmOutcome = worker::ffi::bridge::AlarmOutcome;
        type ScheduleAlarmResult = worker::ffi::bridge::ScheduleAlarmResult;
    }

    #[namespace = "workerd::io_context"]
    unsafe extern "C++" {
        include!("workerd/io/io-context/ffi.h");

        type IoContext = io_context::IoContext;
    }

    unsafe extern "C++" {
        include!("workerd/io/worker-actor/ffi.h");

        /// The C++ `Worker::Actor` (`src/workerd/io/worker.h`). Rust holds it only by reference,
        /// from `IoContextActor::get_actor()`, which borrows the `IoContext`. Like the C++ object, it
        /// belongs to its thread, and is neither `Send` nor `Sync`.
        type Actor;
        /// The alarm that `Worker::Actor::getAlarm()` found, to wait for.
        type AlarmWait;

        /// `IoContext::getActor()`.
        fn io_context_actor<'a>(context: &'a IoContext) -> KjMaybe<&'a Actor>;

        /// `Worker::Actor::getAlarm()`.
        fn actor_get_alarm(actor: &Actor, scheduled_time: KjDate) -> KjMaybe<KjOwn<AlarmWait>>;
        /// The outcome of the alarm that `wait` stands for.
        async fn alarm_wait_outcome(wait: KjOwn<AlarmWait>) -> Result<AlarmOutcome>;
        /// The alarm that `Worker::Actor::scheduleAlarm()` scheduled, to wait for. It holds a
        /// reference to the actor.
        type ScheduleAlarmWait;

        /// `Worker::Actor::scheduleAlarm()`. An exception that it throws when it is called fails
        /// the wait.
        fn actor_schedule_alarm(actor: &Actor, scheduled_time: KjDate) -> KjOwn<ScheduleAlarmWait>;
        /// What the alarm that `wait` stands for resolves to.
        async fn schedule_alarm_wait_result(
            wait: KjOwn<ScheduleAlarmWait>,
        ) -> Result<KjOwn<ScheduleAlarmResult>>;
    }

    // Dropping a `KjOwn` of them is generated here, where they are declared.
    impl KjOwn<AlarmWait> {}
    impl KjOwn<ScheduleAlarmWait> {}
}
