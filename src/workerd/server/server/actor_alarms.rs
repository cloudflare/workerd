// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

//! A Durable Object namespace's alarm scheduler, as the server runs it.
//!
//! Alarms are persisted in the namespace's `AlarmStore`, wait on the factory's timer, and run on
//! actors the namespace starts for them.

use std::rc::Rc;
use std::rc::Weak;
use std::time::Duration;
use std::time::SystemTime;

use futures::future::LocalBoxFuture;
use worker::CxxWorkerInterface;

use crate::Result;
use crate::actor::ActorNamespace;
use crate::alarm_scheduler::ActorKey;
use crate::alarm_scheduler::AlarmEnv;
use crate::alarm_scheduler::AlarmScheduler;
use crate::alarm_scheduler::AlarmStorage;
use crate::alarm_store::AlarmStore;
use crate::bridge::ffi;
use crate::channels::ActorNamespaceHandle;
use crate::config::Factory;

/// The event loop, the clock and the actors of a namespace's alarms: the factory's timer and
/// task set, the system clock, and the namespace's actors.
pub struct NamespaceAlarmEnv {
    pub factory: Rc<Factory>,
    pub namespace: Weak<ActorNamespace>,
    pub unique_key: String,
}

impl AlarmEnv for NamespaceAlarmEnv {
    fn now(&self) -> SystemTime {
        SystemTime::now()
    }

    fn timer_now(&self) -> Duration {
        self.factory.now()
    }

    fn sleep(&self, delay: Duration) -> LocalBoxFuture<'static, ()> {
        let factory = Rc::clone(&self.factory);
        Box::pin(async move { factory.sleep(delay).await })
    }

    fn spawn(&self, task: LocalBoxFuture<'static, ()>) {
        self.factory.spawn_detached(task);
    }

    fn actor(&self, actor: &ActorKey) -> Result<Box<dyn worker::Interface>> {
        let id =
            ffi::actor_id_for_alarm(&self.unique_key, &actor.id, actor.name.as_deref().into())?;
        if let Some(namespace) = self.namespace.upgrade()
            && let Some(role) = namespace.multithread()
        {
            return Ok(role.pool().alarm_interface(&namespace, &id));
        }
        let namespace = ActorNamespaceHandle(Weak::clone(&self.namespace));
        Ok(Box::new(CxxWorkerInterface::new(
            namespace.actor_for_alarm(id)?,
        )))
    }
}

/// Sets root actor `actor`'s alarm to `time`, or deletes it for none, as its storage hooks ask.
///
/// While the namespace lives the alarm goes to its `scheduler`, which stores it in `store`; once
/// the namespace is gone it goes to `store` alone, for the next run to schedule.
pub fn schedule_alarm(
    scheduler: Option<&AlarmScheduler>,
    store: &AlarmStore,
    actor: &str,
    name: Option<&[u8]>,
    time: Option<SystemTime>,
) -> Result<()> {
    let key = || ActorKey {
        id: actor.to_owned(),
        name: name.map(<[u8]>::to_vec),
    };
    match (time, scheduler) {
        (Some(time), Some(scheduler)) => scheduler.set_alarm(&key(), time),
        (None, Some(scheduler)) => scheduler.delete_alarm(actor),
        (Some(time), None) => store.set(&key(), time),
        (None, None) => store.remove(actor),
    }?;
    Ok(())
}

/// Reconciles root actor `actor`'s alarm when opening an existing database that carries `time`.
///
/// While the namespace lives this delegates to [`AlarmScheduler::ensure_alarm`], which keeps any
/// waiting, running, or retrying alarm already covering `time`. Once the namespace is gone there
/// is no live scheduler, so it reconciles directly against `store` without moving an already
/// earlier stored alarm later.
pub fn ensure_alarm(
    scheduler: Option<&AlarmScheduler>,
    store: &AlarmStore,
    actor: &str,
    name: Option<&[u8]>,
    time: SystemTime,
) -> Result<()> {
    let key = ActorKey {
        id: actor.to_owned(),
        name: name.map(<[u8]>::to_vec),
    };
    match scheduler {
        Some(scheduler) => scheduler.ensure_alarm(&key, time)?,
        None => store.ensure(&key, time)?,
    };
    Ok(())
}

/// Schedules a due alarm wake hint delivered by the cluster System DO alarm index, unless the
/// actor's local scheduler already covers it (waiting, running, or retrying).
///
/// The alarm is root actor `actor`'s (created with `name`, if any), `at_ms` milliseconds
/// after the Unix epoch. Delegates to [`AlarmScheduler::wake_alarm`] so an alarm already running
/// or retrying is never double-queued or reset, and any sub-millisecond timestamp difference is
/// refined in place on open.
pub fn wake_alarm(
    scheduler: &AlarmScheduler,
    actor: &str,
    name: Option<&[u8]>,
    at_ms: u64,
) -> Result<()> {
    // A `kj::Date` is nanoseconds in an i64, so no peer wrote a later time.
    let since_epoch = Duration::from_millis(at_ms);
    let time = i64::try_from(since_epoch.as_nanos())
        .ok()
        .and_then(|_| SystemTime::UNIX_EPOCH.checked_add(since_epoch))
        .ok_or_else(|| kj::failed!("the woken alarm's time ({at_ms} ms) is out of range"))?;
    let actor = ActorKey {
        id: actor.to_owned(),
        name: name.map(<[u8]>::to_vec),
    };
    scheduler.wake_alarm(&actor, time)?;
    Ok(())
}

#[cfg(test)]
#[path = "actor_alarms-test.rs"]
mod tests;
