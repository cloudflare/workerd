// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#include "ffi.h"

#include <workerd/io/worker-actor/ffi.rs.h>
#include <workerd/rust/worker/bridge.h>

namespace workerd::worker_actor {

kj::Maybe<const Actor&> io_context_actor(const IoContext& context) {
  return const_cast<IoContext&>(context).getActor();
}

kj::Maybe<kj::Own<AlarmWait>> actor_get_alarm(const Actor& actor, kj::Date scheduledTime) {
  KJ_IF_SOME(promise, const_cast<Actor&>(actor).getAlarm(scheduledTime)) {
    return kj::heap<AlarmWait>(kj::mv(promise));
  }
  return kj::none;
}

kj::Promise<rust::worker::AlarmOutcome> alarm_wait_outcome(kj::Own<AlarmWait> wait) {
  co_return rust::worker::toRustAlarmOutcome(co_await wait->promise);
}

kj::Own<ScheduleAlarmWait> actor_schedule_alarm(const Actor& actor, kj::Date scheduledTime) {
  auto& mutableActor = const_cast<Actor&>(actor);
  // kj::addRef(), not Worker::Actor::addRef(), which would also start a request on the actor's
  // inactivity tracker.
  return kj::heap<ScheduleAlarmWait>(kj::addRef(mutableActor),
      kj::evalNow([&]() { return mutableActor.scheduleAlarm(scheduledTime); }));
}

kj::Promise<kj::Own<rust::worker::ScheduleAlarmResult>> schedule_alarm_wait_result(
    kj::Own<ScheduleAlarmWait> wait) {
  // A continuation rather than a coroutine, so that the result is ready for Rust as soon as the
  // scheduling resolves, with no coroutine to resume in between.
  auto promise = kj::mv(wait->promise);
  return promise
      .then([](WorkerInterface::ScheduleAlarmResult result) {
    return kj::heap<rust::worker::ScheduleAlarmResult>(kj::mv(result));
  }).attach(kj::mv(wait));
}

}  // namespace workerd::worker_actor
