// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

use std::path::Path;
use std::sync::Arc;
use std::sync::atomic::AtomicBool;
use std::sync::atomic::AtomicU8;
use std::sync::mpsc::Receiver;

use futures::executor::block_on;

use super::*;
use crate::bucket::Entry;
use crate::bucket::Guard;
use crate::bucket::Payload;
use crate::bucket::Store;
use crate::bucket::Version;
use crate::bucket::memory::Memory;

/// A lease of `lease_ms`, short enough for a test to wait out, renewed
/// every 10 ms, a failed renewal retried every 5 ms. Half a lease bounds a
/// round, so that a lease thread that cannot renew fences with most of a
/// round to spare: a loaded machine may run it late by that much. A loop
/// that makes no progress for two leases fences the node.
fn timing(lease_ms: u64) -> Timing {
    Timing {
        lease_ms,
        interval_ms: 10,
        renew_timeout_ms: lease_ms / 2,
        list_timeout_ms: lease_ms / 2,
        retry_ms: 5,
        renew_attempt_ms: lease_ms / 4,
        list_attempt_ms: lease_ms / 4,
        contended_pause_ms: 5,
        max_skew_ms: lease_ms / 20,
        stall_ms: 2 * lease_ms,
    }
}

/// A bucket that refuses every write once `down` is `DOWN`, and has no
/// node record once it is `GONE`.
struct Flaky {
    store: Memory,
    down: Arc<AtomicU8>,
}

const DOWN: u8 = 1;
const GONE: u8 = 2;

#[async_trait::async_trait(?Send)]
impl Store for Flaky {
    async fn get(&self, key: &str, to: Option<&Path>) -> Result<Option<(Vec<u8>, Version)>> {
        if self.down.load(Ordering::Relaxed) == GONE {
            return Ok(None);
        }
        self.store.get(key, to).await
    }

    async fn put(
        &self,
        key: &str,
        body: Payload,
        guard: Option<Guard>,
        metadata: &[(&str, String)],
    ) -> Result<Option<Version>> {
        match self.down.load(Ordering::Relaxed) {
            DOWN => return Err(Error::Http("the bucket is down".into())),
            GONE => return Ok(None),
            _ => {}
        }
        self.store.put(key, body, guard, metadata).await
    }

    async fn list(&self, prefix: &str) -> Result<Vec<Entry>> {
        self.store.list(prefix).await
    }

    async fn delete(&self, key: &str) -> Result<()> {
        self.store.delete(key).await
    }
}

/// A lease thread for node `a` with `timing`, over a bucket that works
/// until the flag is set, and what it fenced with and when.
fn start(timing: Timing) -> (Thread, Arc<AtomicU8>, Receiver<(String, u64, Duration)>) {
    start_within(timing, here())
}

/// As `start`, its body run `within`.
fn start_within(
    timing: Timing,
    within: Within,
) -> (Thread, Arc<AtomicU8>, Receiver<(String, u64, Duration)>) {
    let down = Arc::new(AtomicU8::new(0));
    let (fenced, fence) = std::sync::mpsc::channel();
    let open = {
        let down = Arc::clone(&down);
        move || {
            let store = Memory::default();
            Ok(Bucket::new(Flaky { store, down }, ""))
        }
    };
    let fenced = Box::new(move |reason, remaining| {
        let _ = fenced.send((reason, now_ms(), remaining));
    });
    let thread = Thread::spawn(open, "a".into(), "a:1".into(), timing, fenced, within).unwrap();
    (thread, down, fence)
}

/// Runs the lease thread's body as it is.
fn here() -> Within {
    Box::new(|body| body())
}

fn until_ms(thread: &Thread) -> u64 {
    thread.held().until_ms.load(Ordering::Acquire)
}

/// Nothing on the caller's thread drives the renewals, which it would if
/// they ran on its executor: it only reads the expiry they publish.
#[test]
fn the_lease_thread_renews_the_lease_by_itself() {
    let timing = Timing {
        interval_ms: 10,
        ..Timing::DEFAULT
    };
    let (thread, _, fence) = start(timing);
    assert!(!thread.held().holds(now_ms()));
    block_on(thread.take_lease()).unwrap();
    assert!(thread.held().holds(now_ms()));
    let taken = until_ms(&thread);
    thread.maintain();
    let deadline = now_ms() + 10_000;
    while until_ms(&thread) == taken {
        assert!(now_ms() < deadline, "the lease was not renewed");
        std::thread::sleep(ms(1));
    }
    assert!(thread.held().holds(now_ms()));
    assert!(fence.try_recv().is_err());
}

/// Without its rounds, a lease taken once runs out.
#[test]
fn a_lease_nobody_renews_runs_out() {
    let timing = timing(100);
    let (thread, _, _fence) = start(timing);
    block_on(thread.take_lease()).unwrap();
    std::thread::sleep(ms(timing.lease_ms));
    assert!(!thread.held().holds(now_ms()));
}

#[test]
fn a_lease_that_cannot_be_renewed_fences_before_it_expires() {
    let timing = timing(1000);
    let (thread, down, fence) = start(timing);
    block_on(thread.take_lease()).unwrap();
    thread.maintain();
    down.store(DOWN, Ordering::Relaxed);
    // Nobody polls anything here either: the lease thread fences by itself.
    let (_, fenced_ms, remaining) = fence.recv_timeout(ms(10 * timing.lease_ms)).unwrap();
    // Before a peer whose clock is off from this one's by up to twice the
    // skew allowed may judge the lease expired.
    let until = until_ms(&thread);
    assert!(
        timing.holds(until, fenced_ms),
        "fenced at {fenced_ms}, the lease expiring at {until}"
    );
    // The fence is told it has time left to end the process in, as of
    // when it was called.
    assert!(remaining > Duration::ZERO);
    assert!(remaining >= ms(timing.remaining_ms(until, fenced_ms)));
}

#[test]
fn a_lease_whose_record_is_gone_fences_at_once() {
    let timing = timing(1000);
    let (thread, down, fence) = start(timing);
    block_on(thread.take_lease()).unwrap();
    thread.maintain();
    down.store(GONE, Ordering::Relaxed);
    let (reason, _, remaining) = fence.recv_timeout(ms(timing.lease_ms / 2)).unwrap();
    assert!(reason.contains("replaced or deleted"), "{reason}");
    assert!(remaining > ms(timing.lease_ms / 2), "{remaining:?}");
}

/// A bucket that pauses one renewal write in flight, then reports the node
/// record deleted (as when a peer cleans up a deregistered node's record).
struct PauseThenGone {
    store: Memory,
    pause_next: Rc<Cell<bool>>,
    paused: Rc<Cell<bool>>,
    release: Rc<tokio::sync::Notify>,
    gone: Rc<Cell<bool>>,
    saw_gone: Rc<Cell<bool>>,
}

#[async_trait::async_trait(?Send)]
impl Store for PauseThenGone {
    async fn get(&self, key: &str, to: Option<&Path>) -> Result<Option<(Vec<u8>, Version)>> {
        if self.gone.get() {
            self.saw_gone.set(true);
            return Ok(None);
        }
        self.store.get(key, to).await
    }

    async fn put(
        &self,
        key: &str,
        body: Payload,
        guard: Option<Guard>,
        metadata: &[(&str, String)],
    ) -> Result<Option<Version>> {
        if self.pause_next.replace(false) {
            self.paused.set(true);
            self.release.notified().await;
            return Ok(None);
        }
        self.store.put(key, body, guard, metadata).await
    }

    async fn list(&self, prefix: &str) -> Result<Vec<Entry>> {
        self.store.list(prefix).await
    }

    async fn delete(&self, key: &str) -> Result<()> {
        self.store.delete(key).await
    }
}

/// A renewal in flight when the node leaves may find its record already
/// deleted by a peer and return `Error::Fenced`; leaving discards it
/// rather than fencing mid-drain.
#[test]
fn a_node_that_left_while_a_renewal_was_in_flight_does_not_fence() {
    let rt = tokio::runtime::Builder::new_current_thread()
        .enable_time()
        .build()
        .unwrap();
    rt.block_on(async {
        let pause_next = Rc::new(Cell::new(false));
        let paused = Rc::new(Cell::new(false));
        let release = Rc::new(tokio::sync::Notify::new());
        let gone = Rc::new(Cell::new(false));
        let saw_gone = Rc::new(Cell::new(false));
        let store = PauseThenGone {
            store: Memory::default(),
            pause_next: Rc::clone(&pause_next),
            paused: Rc::clone(&paused),
            release: Rc::clone(&release),
            gone: Rc::clone(&gone),
            saw_gone: Rc::clone(&saw_gone),
        };
        let bucket = Bucket::new(store, "");
        let timing = timing(60_000);
        let registry = Rc::new(Registry::new(bucket.clone(), "a", "a:1", timing.lease_ms));
        let keeper = Keeper::new(bucket, registry, timing);
        keeper.take_lease().await.unwrap();

        pause_next.set(true);
        let maintain = keeper.maintain();
        futures::pin_mut!(maintain);
        // First poll starts a renewal round and suspends inside `put`.
        assert!(futures::poll!(&mut maintain).is_pending());
        assert!(paused.get(), "renewal did not reach put");

        // Leave while the renewal is paused in flight, then simulate a peer
        // deleting the expired record before the renewal rereads it.
        keeper.deregister().await.unwrap();
        gone.set(true);
        release.notify_one();
        // Next poll completes the renewal with `Error::Fenced`; with `left`
        // checked first, `maintain` discards it and parks in `pending()`.
        assert!(futures::poll!(&mut maintain).is_pending());
        assert!(saw_gone.get(), "in-flight renewal did not reread");
    });
}

#[test]
fn a_node_that_left_renews_no_more() {
    // Rounds that fence only once a lease thread got no time for most of
    // the lease, which this test waits out.
    let timing = Timing {
        renew_timeout_ms: 20,
        renew_attempt_ms: 10,
        max_skew_ms: 5,
        ..timing(300)
    };
    let (thread, _, fence) = start(timing);
    block_on(thread.take_lease()).unwrap();
    thread.maintain();
    thread.start_draining();
    block_on(thread.announce_draining());
    block_on(thread.deregister()).unwrap();
    assert!(matches!(
        block_on(thread.take_lease()),
        Err(Error::NotHere(_))
    ));
    // Leaving is no reason to fence, however long ago it was.
    std::thread::sleep(ms(timing.lease_ms + timing.interval_ms));
    assert!(fence.try_recv().is_err());
    assert!(!thread.held().holds(now_ms()));
}

#[test]
fn a_bucket_that_does_not_open_fails_the_start() {
    let open = || Err(Error::Config("no such bucket".into()));
    let fence = Box::new(|_, _| {});
    let started = Thread::spawn(open, "a".into(), "a:1".into(), timing(100), fence, here());
    assert!(matches!(started, Err(Error::Config(_))));
}

/// Dropping the thread ends it, and its rounds and their requests with
/// it, before the drop returns.
#[test]
fn dropping_the_lease_thread_waits_for_it_to_end() {
    let ended = Arc::new(AtomicBool::new(false));
    let within: Within = {
        let ended = Arc::clone(&ended);
        Box::new(move |body| {
            body();
            ended.store(true, Ordering::Release);
        })
    };
    let (thread, _, fence) = start_within(timing(1000), within);
    block_on(thread.take_lease()).unwrap();
    thread.maintain();
    drop(thread);
    assert!(ended.load(Ordering::Acquire));
    // A thread told to stop is no reason to fence.
    assert!(fence.try_recv().is_err());
}

/// Closes the lease thread's commands' channel without a `Command::Stop`,
/// which ends its body as no `Thread` dropped would.
fn close_commands(thread: &mut Thread) {
    thread.commands = mpsc::unbounded_channel().0;
}

/// Waits for the lease thread to end, by itself.
fn wait_for_end(thread: &Thread) {
    let handle = thread.handle.as_ref().unwrap();
    let deadline = now_ms() + 10_000;
    while !handle.is_finished() {
        assert!(now_ms() < deadline, "the lease thread did not end");
        std::thread::sleep(ms(1));
    }
}

/// A lease thread whose body ends without being told to stop renews no
/// more, while the node goes on serving under the lease it last renewed.
#[test]
fn a_lease_thread_that_ends_unasked_fences() {
    let timing = timing(1000);
    let (mut thread, _, fence) = start(timing);
    block_on(thread.take_lease()).unwrap();
    thread.maintain();
    close_commands(&mut thread);
    let (reason, _, remaining) = fence.recv_timeout(ms(timing.lease_ms)).unwrap();
    assert_eq!(reason, "its lease cannot be kept: the lease thread stopped");
    assert!(remaining > Duration::ZERO);
    wait_for_end(&thread);
    assert!(fence.try_recv().is_err());
}

/// A panic outside the thread's tasks fences as its body unwinds. The
/// lease is long because the fence comes only after the panic hook prints
/// its backtrace, which a sanitizer's debug build symbolizes slowly.
#[test]
fn a_lease_thread_that_panics_fences() {
    let timing = timing(10_000);
    let (thread, _, fence) = start(timing);
    block_on(thread.take_lease()).unwrap();
    thread.maintain();
    thread.send(Command::Panic);
    let (reason, _, remaining) = fence.recv_timeout(ms(timing.lease_ms)).unwrap();
    assert_eq!(reason, "its lease cannot be kept: the lease thread stopped");
    assert!(remaining > Duration::ZERO);
}

/// A node whose rounds have not started keeps no lease the thread's end
/// would leave unrenewed: its start fails instead.
#[test]
fn a_lease_thread_that_ends_before_its_rounds_does_not_fence() {
    let (mut thread, _, fence) = start(timing(1000));
    block_on(thread.take_lease()).unwrap();
    close_commands(&mut thread);
    wait_for_end(&thread);
    assert!(fence.try_recv().is_err());
}

#[test]
fn a_lease_thread_that_ends_after_the_node_left_does_not_fence() {
    let (mut thread, _, fence) = start(timing(1000));
    block_on(thread.take_lease()).unwrap();
    thread.maintain();
    block_on(thread.deregister()).unwrap();
    close_commands(&mut thread);
    wait_for_end(&thread);
    assert!(fence.try_recv().is_err());
}

/// Rounds that fenced leave nothing for the thread's end to fence with.
#[test]
fn a_lease_thread_fences_once() {
    let timing = timing(1000);
    let (mut thread, down, fence) = start(timing);
    block_on(thread.take_lease()).unwrap();
    thread.maintain();
    down.store(DOWN, Ordering::Relaxed);
    let (reason, _, _) = fence.recv_timeout(ms(10 * timing.lease_ms)).unwrap();
    assert!(reason.starts_with("its lease cannot be kept: "), "{reason}");
    assert_ne!(reason, "its lease cannot be kept: the lease thread stopped");
    close_commands(&mut thread);
    wait_for_end(&thread);
    assert!(fence.try_recv().is_err());
}

/// For the watchdog's tests: a lease that a loaded machine keeps, and a
/// stall shorter than it, so that they wait little.
fn watching() -> Timing {
    Timing {
        stall_ms: 200,
        ..timing(400)
    }
}

/// A loop that makes progress while `moving` is set.
#[derive(Default)]
struct Loop {
    moving: AtomicBool,
    /// When the loop last made progress.
    last_ms: std::sync::atomic::AtomicU64,
}

/// The progress of `the_loop`, whose count advances at each reading while
/// it moves.
fn progress(the_loop: &Arc<Loop>) -> Progress {
    let the_loop = Arc::clone(the_loop);
    let count = std::sync::atomic::AtomicU64::new(0);
    Box::new(move || {
        if the_loop.moving.load(Ordering::Relaxed) {
            the_loop.last_ms.store(now_ms(), Ordering::Relaxed);
            count.fetch_add(1, Ordering::Relaxed);
        }
        count.load(Ordering::Relaxed)
    })
}

fn moving() -> Arc<Loop> {
    let the_loop = Arc::new(Loop::default());
    the_loop.moving.store(true, Ordering::Relaxed);
    the_loop
}

#[test]
fn a_loop_that_makes_progress_keeps_the_lease() {
    let timing = watching();
    let the_loop = moving();
    let (thread, _, fence) = start(timing);
    block_on(thread.take_lease()).unwrap();
    thread.maintain();
    thread.watch(progress(&the_loop));
    std::thread::sleep(ms(2 * timing.stall_ms));
    assert!(fence.try_recv().is_err());
    assert!(thread.held().holds(now_ms()));
}

/// The lease thread renews the lease all the while, and fences with it
/// still held.
#[test]
fn a_loop_that_makes_no_progress_fences_the_node_while_its_lease_holds() {
    // A stall longer than the lease, which only renewals keep.
    let timing = Timing {
        stall_ms: 600,
        ..watching()
    };
    let the_loop = moving();
    let (thread, _, fence) = start(timing);
    block_on(thread.take_lease()).unwrap();
    thread.maintain();
    thread.watch(progress(&the_loop));
    std::thread::sleep(ms(timing.lease_ms / 2));
    the_loop.moving.store(false, Ordering::Relaxed);
    let (reason, fenced_ms, remaining) = fence.recv_timeout(ms(10 * timing.stall_ms)).unwrap();
    assert!(
        reason.starts_with("its event loop made no progress for "),
        "{reason}"
    );
    // The loop's last progress is stamped as the lease thread reads it,
    // just after the watchdog's clock: a lease thread descheduled between
    // the two opens a gap that `slack` allows for.
    let stuck_ms = the_loop.last_ms.load(Ordering::Relaxed);
    assert!(
        fenced_ms + slack(&timing) >= stuck_ms + timing.stall_ms,
        "fenced at {fenced_ms}, stuck since {stuck_ms}"
    );
    let until = until_ms(&thread);
    assert!(
        timing.holds(until, fenced_ms),
        "fenced at {fenced_ms}, the lease expiring at {until}"
    );
    assert!(remaining > Duration::ZERO);
}

/// Linking, between `join` and serving, runs in turns as long as itself:
/// the rounds watch no loop before `watch`, and time a loop that stands
/// still from then.
#[test]
fn the_rounds_watch_the_loop_only_from_watch_on() {
    let timing = watching();
    let (thread, _, fence) = start(timing);
    block_on(thread.take_lease()).unwrap();
    thread.maintain();
    // Startup, in one turn of a loop no one watches yet.
    std::thread::sleep(ms(2 * timing.stall_ms));
    assert!(fence.try_recv().is_err());
    assert!(thread.held().holds(now_ms()));
    let watched_ms = now_ms();
    thread.watch(progress(&Arc::new(Loop::default())));
    let (reason, fenced_ms, _) = fence.recv_timeout(ms(10 * timing.stall_ms)).unwrap();
    assert!(
        reason.starts_with("its event loop made no progress for "),
        "{reason}"
    );
    assert!(
        fenced_ms + slack(&timing) >= watched_ms + timing.stall_ms,
        "fenced at {fenced_ms}, watched since {watched_ms}"
    );
}

/// A secondary event loop watched through `WatchHandle` fences the node if
/// it stops making progress, even while the primary loop keeps moving.
#[test]
fn a_stalled_secondary_loop_fences_the_node() {
    let timing = watching();
    let primary = moving();
    let secondary = moving();
    let (thread, _, fence) = start(timing);
    block_on(thread.take_lease()).unwrap();
    thread.maintain();
    thread.watch(progress(&primary));
    let (sampled_tx, sampled_rx) = std::sync::mpsc::sync_channel(1);
    let secondary_progress = progress(&secondary);
    let _shard_watch = thread.watch_handle().watch(Box::new(move || {
        let n = secondary_progress();
        let _ = sampled_tx.try_send(());
        n
    }));
    sampled_rx
        .recv_timeout(ms(10 * timing.stall_ms))
        .expect("keeper should sample the secondary loop");
    assert!(fence.try_recv().is_err());

    secondary.moving.store(false, Ordering::Relaxed);
    let (reason, fenced_ms, remaining) = fence.recv_timeout(ms(10 * timing.stall_ms)).unwrap();
    assert!(
        reason.starts_with("its event loop made no progress for "),
        "{reason}"
    );
    let stuck_ms = secondary.last_ms.load(Ordering::Relaxed);
    assert!(
        fenced_ms + slack(&timing) >= stuck_ms + timing.stall_ms,
        "fenced at {fenced_ms}, stuck since {stuck_ms}"
    );
    assert!(remaining > Duration::ZERO);
}

/// Disarming a secondary `LoopWatch` unregisters its loop cleanly during
/// coordinated shutdown so it never trips the watchdog.
#[test]
fn disarming_a_loop_watch_unregisters_it() {
    let timing = watching();
    let primary = moving();
    let secondary = moving();
    let (thread, _, fence) = start(timing);
    block_on(thread.take_lease()).unwrap();
    thread.maintain();
    thread.watch(progress(&primary));
    let (sampled_tx, sampled_rx) = std::sync::mpsc::sync_channel(1);
    let secondary_progress = progress(&secondary);
    let shard_watch = thread.watch_handle().watch(Box::new(move || {
        let n = secondary_progress();
        let _ = sampled_tx.try_send(());
        n
    }));
    sampled_rx
        .recv_timeout(ms(10 * timing.stall_ms))
        .expect("keeper should sample the secondary loop");
    secondary.moving.store(false, Ordering::Relaxed);
    shard_watch.disarm();
    std::thread::sleep(ms(2 * timing.stall_ms));
    assert!(fence.try_recv().is_err());
    assert!(thread.held().holds(now_ms()));
}

/// Dropping an armed secondary `LoopWatch` without disarming (for example on an
/// unexpected worker thread panic) fences the node immediately.
#[test]
fn dropping_an_armed_loop_watch_fences_the_node() {
    let timing = watching();
    let primary = moving();
    let secondary = moving();
    let (thread, _, fence) = start(timing);
    block_on(thread.take_lease()).unwrap();
    thread.maintain();
    thread.watch(progress(&primary));
    let watch = thread.watch_handle().watch(progress(&secondary));
    drop(watch);
    let (reason, _, _) = fence.recv_timeout(ms(10 * timing.stall_ms)).unwrap();
    assert!(reason.contains("exited unexpectedly"), "{reason}");
}

/// How much earlier than `stall_ms` after a reading a fence may look, as
/// the tests' wall clock sees it: the watchdog times the stall on a clock
/// of its own, read apart from the count, by a thread a loaded machine may
/// delay in between. A quarter of the stall still tells a fence that waits
/// for the stall from one that does not.
const fn slack(timing: &Timing) -> u64 {
    timing.stall_ms / 4
}

async fn stored_namespaces(bucket: &Bucket) -> Option<Vec<String>> {
    let (body, _) = bucket.get("nodes/a.json").await.unwrap().unwrap();
    let record: crate::NodeRecord = serde_json::from_slice(&body).unwrap();
    record.namespaces
}

/// Updating namespaces wakes `maintain` out of its between-round sleep and
/// publishes through the normal guarded renewal path (updating `Held` too).
#[test]
fn set_namespaces_wakes_maintain_and_updates_record_and_held() {
    let rt = tokio::runtime::Builder::new_current_thread()
        .enable_time()
        .build()
        .unwrap();
    rt.block_on(async {
        let bucket = Bucket::memory("");
        let timing = Timing {
            interval_ms: 60_000,
            ..timing(120_000)
        };
        let registry = Rc::new(Registry::new(bucket.clone(), "a", "a:1", timing.lease_ms));
        let keeper = Keeper::new(bucket.clone(), registry, timing);
        keeper.take_lease().await.unwrap();

        let maintain = keeper.maintain();
        futures::pin_mut!(maintain);
        // First round runs immediately and parks in its between-round sleep.
        assert!(futures::poll!(&mut maintain).is_pending());
        assert_eq!(stored_namespaces(&bucket).await, Some(Vec::new()));
        // Clear `Held` to verify the woken guarded renewal updates it too.
        keeper.held().until_ms.store(0, Ordering::Release);

        assert!(keeper.set_namespaces(vec!["ns1".into()]));
        assert!(futures::poll!(&mut maintain).is_pending());
        assert_eq!(stored_namespaces(&bucket).await, Some(vec!["ns1".into()]));
        assert!(keeper.held().until_ms.load(Ordering::Acquire) > 0);
    });
}

/// A `set_namespaces` that arrives while `renew_round` is already in flight
/// with the previous body (and succeeds with it) still triggers an immediate
/// follow-up renewal rather than waiting out `interval_ms`.
#[test]
fn set_namespaces_during_in_flight_renewal_triggers_immediate_followup() {
    struct PausePut {
        store: Memory,
        pause_next: Rc<Cell<bool>>,
        paused: Rc<Cell<bool>>,
        release: Rc<tokio::sync::Notify>,
    }

    #[async_trait::async_trait(?Send)]
    impl Store for PausePut {
        async fn get(&self, key: &str, to: Option<&Path>) -> Result<Option<(Vec<u8>, Version)>> {
            self.store.get(key, to).await
        }
        async fn put(
            &self,
            key: &str,
            body: Payload,
            guard: Option<Guard>,
            metadata: &[(&str, String)],
        ) -> Result<Option<Version>> {
            if self.pause_next.replace(false) {
                self.paused.set(true);
                self.release.notified().await;
            }
            self.store.put(key, body, guard, metadata).await
        }
        async fn list(&self, prefix: &str) -> Result<Vec<Entry>> {
            self.store.list(prefix).await
        }
        async fn delete(&self, key: &str) -> Result<()> {
            self.store.delete(key).await
        }
    }

    let rt = tokio::runtime::Builder::new_current_thread()
        .enable_time()
        .build()
        .unwrap();
    rt.block_on(async {
        let pause_next = Rc::new(Cell::new(false));
        let paused = Rc::new(Cell::new(false));
        let release = Rc::new(tokio::sync::Notify::new());
        let store = PausePut {
            store: Memory::default(),
            pause_next: Rc::clone(&pause_next),
            paused: Rc::clone(&paused),
            release: Rc::clone(&release),
        };
        let bucket = Bucket::new(store, "");
        let timing = Timing {
            interval_ms: 60_000,
            ..timing(120_000)
        };
        let registry = Rc::new(Registry::new(bucket.clone(), "a", "a:1", timing.lease_ms));
        let keeper = Keeper::new(bucket.clone(), registry, timing);
        keeper.take_lease().await.unwrap();

        pause_next.set(true);
        let maintain = keeper.maintain();
        futures::pin_mut!(maintain);
        assert!(futures::poll!(&mut maintain).is_pending());
        assert!(paused.get(), "renewal did not reach put");

        // Update namespaces after round 1 already serialized `[]`, then let
        // round 1 succeed with `[]`.
        assert!(keeper.set_namespaces(vec!["ns2".into()]));
        release.notify_one();
        // Round 1 finishes with `[]`, consumes the stored wake permit, skips
        // the 60 s sleep, and immediately runs round 2 writing `["ns2"]`.
        assert!(futures::poll!(&mut maintain).is_pending());
        assert_eq!(stored_namespaces(&bucket).await, Some(vec!["ns2".into()]));
    });
}

/// Waking `maintain` for a namespace update on a lapsed lease must still fence
/// in `before_renew` rather than reviving the lapsed lease.
#[test]
fn set_namespaces_does_not_revive_a_lapsed_lease() {
    let rt = tokio::runtime::Builder::new_current_thread()
        .enable_time()
        .build()
        .unwrap();
    rt.block_on(async {
        let bucket = Bucket::memory("");
        let timing = Timing {
            interval_ms: 60_000,
            ..timing(120_000)
        };
        let registry = Rc::new(Registry::new(bucket.clone(), "a", "a:1", timing.lease_ms));
        let keeper = Keeper::new(bucket.clone(), registry, timing);
        keeper.take_lease().await.unwrap();

        let maintain = keeper.maintain();
        futures::pin_mut!(maintain);
        assert!(futures::poll!(&mut maintain).is_pending());

        // Expire the lease while `maintain` sleeps, then wake it via `set_namespaces`.
        keeper.renewed_at(now_ms(), Ok(1));
        assert!(keeper.set_namespaces(vec!["ns1".into()]));
        let reason = match futures::poll!(&mut maintain) {
            std::task::Poll::Ready(reason) => reason,
            std::task::Poll::Pending => panic!("set_namespaces did not wake maintain"),
        };
        assert!(reason.starts_with("its lease cannot be kept: "), "{reason}");
        assert_eq!(stored_namespaces(&bucket).await, Some(Vec::new()));
    });
}
