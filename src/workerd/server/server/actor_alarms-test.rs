// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

use std::rc::Rc;
use std::rc::Weak;
use std::time::Duration;
use std::time::SystemTime;

use futures::future::LocalBoxFuture;
use kj_rs::KjDate;
use sqlite_rs::Vfs;

use super::ensure_alarm;
use super::schedule_alarm;
use super::wake_alarm;
use crate::Result;
use crate::alarm_scheduler::ActorKey;
use crate::alarm_scheduler::AlarmEnv;
use crate::alarm_scheduler::AlarmScheduler;
use crate::alarm_scheduler::AlarmStorage;
use crate::alarm_scheduler::RETRY_MAX_TRIES;
use crate::alarm_scheduler::RETRY_START_SECONDS;
use crate::alarm_scheduler::StoredAlarm;
use crate::alarm_store::AlarmStore;
use crate::bridge::ffi;
use crate::channels::ActorAlarms;

#[test]
fn retries_as_often_and_as_soon_as_worker_interface_says() {
    assert_eq!(RETRY_START_SECONDS, ffi::alarm_retry_start_seconds());
    assert_eq!(RETRY_MAX_TRIES, ffi::alarm_retry_max_tries());
}

/// An env for a scheduler whose alarms never come due: its clock stays at the epoch and its
/// timer never fires.
struct IdleEnv;

impl AlarmEnv for IdleEnv {
    fn now(&self) -> SystemTime {
        SystemTime::UNIX_EPOCH
    }

    fn timer_now(&self) -> Duration {
        Duration::ZERO
    }

    fn sleep(&self, _delay: Duration) -> LocalBoxFuture<'static, ()> {
        Box::pin(std::future::pending())
    }

    fn spawn(&self, task: LocalBoxFuture<'static, ()>) {
        drop(task);
    }

    fn actor(&self, _actor: &ActorKey) -> Result<Box<dyn worker::Interface>> {
        unreachable!("no alarm comes due")
    }
}

/// A name with a lone surrogate, whose bytes C++ holds and are not UTF-8: the hooks' names
/// reach the scheduler and the store as those bytes.
const LONE_SURROGATE_NAME: &[u8] = b"my-\xED\xA0\x80name";

/// A root actor's storage hooks outlive its namespace while its last requests drain. An alarm
/// they set or delete then goes to the store, so that the next run schedules it.
#[test]
fn an_alarm_set_after_the_namespace_is_gone_is_stored_for_the_next_run() {
    let vfs = Vfs::in_memory().unwrap();
    let alarms = ActorAlarms::local(
        Weak::new(),
        Rc::new(AlarmStore::open(&vfs, "metadata.sqlite").unwrap()),
    );
    let time = SystemTime::UNIX_EPOCH + Duration::from_hours(1);
    let task = alarms
        .schedule(
            "named",
            Some(LONE_SURROGATE_NAME).into(),
            Some(KjDate::from(time).nanoseconds()).into(),
        )
        .unwrap();
    assert!(task.is_ready());
    let task = alarms
        .schedule(
            "deleted",
            None.into(),
            Some(KjDate::from(time).nanoseconds()).into(),
        )
        .unwrap();
    assert!(task.is_ready());
    let task = alarms
        .schedule("deleted", None.into(), None.into())
        .unwrap();
    assert!(task.is_ready());
    drop(alarms);

    let store = AlarmStore::open(&vfs, "metadata.sqlite").unwrap();
    assert_eq!(
        store.load().unwrap(),
        [StoredAlarm {
            actor: ActorKey {
                id: "named".to_owned(),
                name: Some(LONE_SURROGATE_NAME.to_vec()),
            },
            scheduled_time: time,
        }]
    );
    let scheduler = AlarmScheduler::new(Rc::new(IdleEnv), Box::new(store)).unwrap();
    assert_eq!(scheduler.get_alarm("named"), Some(time));
    assert_eq!(scheduler.get_alarm("deleted"), None);
}

fn open_scheduler() -> (Rc<AlarmStore>, AlarmScheduler) {
    let vfs = Vfs::in_memory().unwrap();
    let store = Rc::new(AlarmStore::open(&vfs, "metadata.sqlite").unwrap());
    let scheduler = AlarmScheduler::new(Rc::new(IdleEnv), Box::new(Rc::clone(&store))).unwrap();
    (store, scheduler)
}

fn stored(id: &str, name: Option<&[u8]>, scheduled_time: SystemTime) -> StoredAlarm {
    StoredAlarm {
        actor: ActorKey {
            id: id.to_owned(),
            name: name.map(<[u8]>::to_vec),
        },
        scheduled_time,
    }
}

fn sorted(mut alarms: Vec<StoredAlarm>) -> Vec<StoredAlarm> {
    alarms.sort_by(|a, b| a.actor.id.cmp(&b.actor.id));
    alarms
}

/// While the namespace lives, the hooks' alarms go to its scheduler, which stores them.
#[test]
fn an_alarm_set_while_the_namespace_lives_is_scheduled_and_stored() {
    let (store, scheduler) = open_scheduler();
    let time = SystemTime::UNIX_EPOCH + Duration::from_hours(1);
    schedule_alarm(
        Some(&scheduler),
        &store,
        "named",
        Some(LONE_SURROGATE_NAME),
        Some(time),
    )
    .unwrap();
    schedule_alarm(Some(&scheduler), &store, "deleted", None, Some(time)).unwrap();
    assert_eq!(scheduler.get_alarm("deleted"), Some(time));
    schedule_alarm(Some(&scheduler), &store, "deleted", None, None).unwrap();

    assert_eq!(scheduler.get_alarm("named"), Some(time));
    assert_eq!(scheduler.get_alarm("deleted"), None);
    assert_eq!(
        store.load().unwrap(),
        [stored("named", Some(LONE_SURROGATE_NAME), time)]
    );
}

#[test]
fn wakes_an_alarm_only_if_it_is_earlier_than_the_actors_own() {
    let (store, scheduler) = open_scheduler();
    let hour = SystemTime::UNIX_EPOCH + Duration::from_hours(1);
    let hour_ms = 3_600_000;

    // An actor with no alarm takes the woken one; an empty name (`idFromName("")`)
    // is preserved distinctly from `None`.
    wake_alarm(&scheduler, "new", Some(b"my-name"), hour_ms).unwrap();
    wake_alarm(&scheduler, "empty", Some(b""), hour_ms).unwrap();
    wake_alarm(&scheduler, "nameless", None, hour_ms).unwrap();
    assert_eq!(scheduler.get_alarm("new"), Some(hour));
    assert_eq!(scheduler.get_alarm("empty"), Some(hour));
    assert_eq!(scheduler.get_alarm("nameless"), Some(hour));

    // The same time or a later one leaves the alarm as it is.
    wake_alarm(&scheduler, "new", None, hour_ms).unwrap();
    wake_alarm(&scheduler, "new", None, hour_ms + 1).unwrap();
    assert_eq!(scheduler.get_alarm("new"), Some(hour));

    // An earlier one replaces it, keeping the name the actor was created with.
    wake_alarm(&scheduler, "new", None, hour_ms - 1).unwrap();
    let earlier = hour - Duration::from_millis(1);
    assert_eq!(scheduler.get_alarm("new"), Some(earlier));

    assert_eq!(
        sorted(store.load().unwrap()),
        [
            stored("empty", Some(b""), hour),
            stored("nameless", None, hour),
            stored("new", Some(b"my-name"), earlier),
        ]
    );
}

#[test]
fn refuses_to_wake_an_alarm_past_the_range_of_a_kj_date() {
    let (store, scheduler) = open_scheduler();
    let last_ms = u64::try_from(i64::MAX / 1_000_000).unwrap();
    wake_alarm(&scheduler, "last", None, last_ms).unwrap();
    assert_eq!(
        scheduler.get_alarm("last"),
        Some(SystemTime::UNIX_EPOCH + Duration::from_millis(last_ms))
    );

    for at_ms in [last_ms + 1, u64::MAX] {
        let error = wake_alarm(&scheduler, "past", None, at_ms).unwrap_err();
        assert!(
            error.description().contains("out of range"),
            "{}",
            error.description()
        );
    }
    assert_eq!(scheduler.get_alarm("past"), None);
    assert_eq!(store.load().unwrap().len(), 1);
}

#[test]
fn ensure_alarm_reconciles_missing_and_earlier_alarms() {
    let (store, scheduler) = open_scheduler();
    let hour = SystemTime::UNIX_EPOCH + Duration::from_hours(1);
    let earlier = hour - Duration::from_secs(60);
    let later = hour + Duration::from_secs(60);

    ensure_alarm(
        Some(&scheduler),
        &store,
        "a",
        Some(LONE_SURROGATE_NAME),
        hour,
    )
    .unwrap();
    assert_eq!(scheduler.get_alarm("a"), Some(hour));

    // Equal or later time leaves the scheduled alarm untouched.
    ensure_alarm(Some(&scheduler), &store, "a", None, hour).unwrap();
    ensure_alarm(Some(&scheduler), &store, "a", None, later).unwrap();
    assert_eq!(scheduler.get_alarm("a"), Some(hour));

    // Earlier time moves it earlier and preserves the stored name.
    ensure_alarm(Some(&scheduler), &store, "a", None, earlier).unwrap();
    assert_eq!(scheduler.get_alarm("a"), Some(earlier));
    assert_eq!(
        store.load().unwrap(),
        [stored("a", Some(LONE_SURROGATE_NAME), earlier)]
    );

    // Without a live namespace, `ActorAlarms::ensure` stores synchronously, returns ready, and
    // matches the scheduler's invariant by keeping any earlier stored alarm.
    let alarms = ActorAlarms::local(Weak::new(), Rc::clone(&store));
    let task = alarms
        .ensure(
            "detached",
            Some(LONE_SURROGATE_NAME).into(),
            KjDate::from(hour).nanoseconds(),
        )
        .unwrap();
    assert!(task.is_ready());
    alarms
        .ensure("detached", None.into(), KjDate::from(later).nanoseconds())
        .unwrap();
    assert_eq!(
        sorted(store.load().unwrap()),
        [
            stored("a", Some(LONE_SURROGATE_NAME), earlier),
            stored("detached", Some(LONE_SURROGATE_NAME), hour),
        ]
    );
    alarms
        .ensure("detached", None.into(), KjDate::from(earlier).nanoseconds())
        .unwrap();
    assert_eq!(
        sorted(store.load().unwrap()),
        [
            stored("a", Some(LONE_SURROGATE_NAME), earlier),
            stored("detached", Some(LONE_SURROGATE_NAME), earlier),
        ]
    );
}
