// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#pragma once

#include <workerd/io/io-context.h>
#include <workerd/io/worker-interface.h>
#include <workerd/io/worker.h>
#include <workerd/rust/worker/ffi.h>

#include <kj/async.h>
#include <kj/time.h>

// The calls through which Rust reaches a C++ Worker::Actor (see `ffi.rs`). Rust holds the actor
// only by reference, and its &T of an opaque type is interior-mutable, so the calls take a const
// reference and call non-const methods, as the io-context crate's IoContext calls do.
namespace workerd::worker_actor {

using Actor = ::workerd::Worker::Actor;
using ::workerd::IoContext;

// The alarm that Worker::Actor::getAlarm() found, which Rust waits for with alarm_wait_outcome().
class AlarmWait {
 public:
  explicit AlarmWait(kj::Promise<WorkerInterface::AlarmOutcome> promise)
      : promise(kj::mv(promise)) {}

  kj::Promise<WorkerInterface::AlarmOutcome> promise;
};

// IoContext::getActor().
kj::Maybe<const Actor&> io_context_actor(const IoContext& context);

// Worker::Actor::getAlarm().
kj::Maybe<kj::Own<AlarmWait>> actor_get_alarm(const Actor& actor, kj::Date scheduledTime);

// The outcome of the alarm that `wait` stands for.
kj::Promise<rust::worker::AlarmOutcome> alarm_wait_outcome(kj::Own<AlarmWait> wait);

// The alarm that Worker::Actor::scheduleAlarm() scheduled, which Rust waits for with
// schedule_alarm_wait_result(). It holds a reference to the actor, which scheduleAlarm()'s promise
// uses, so that Rust can hold it apart from the request that the actor was reached through. The
// request holds one too, so this one is never the actor's last while the request is alive.
class ScheduleAlarmWait {
 public:
  ScheduleAlarmWait(kj::Own<Actor> actor, kj::Promise<WorkerInterface::ScheduleAlarmResult> promise)
      : actor(kj::mv(actor)),
        promise(kj::mv(promise)) {}

  // Declared before the promise, so that the promise is destroyed first.
  kj::Own<Actor> actor;
  kj::Promise<WorkerInterface::ScheduleAlarmResult> promise;
};

// Worker::Actor::scheduleAlarm(). An exception that it throws when it is called rejects the
// promise, as kj::evalNow() makes it in WorkerEntrypoint::runAlarmImpl().
kj::Own<ScheduleAlarmWait> actor_schedule_alarm(const Actor& actor, kj::Date scheduledTime);

// What the alarm that `wait` stands for resolves to.
kj::Promise<kj::Own<rust::worker::ScheduleAlarmResult>> schedule_alarm_wait_result(
    kj::Own<ScheduleAlarmWait> wait);

}  // namespace workerd::worker_actor
