// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#![allow(clippy::unwrap_used)]

use super::*;

fn block_on<F: std::future::Future>(f: F) -> F::Output {
    tokio::runtime::Builder::new_current_thread()
        .build()
        .unwrap()
        .block_on(f)
}

fn entry(at_ms: u64, actor: &str) -> Entry {
    Entry {
        at_ms,
        namespace: "ns".into(),
        actor: actor.into(),
        seq: 0,
    }
}

/// `node`'s entries as time and actor, earliest first.
async fn listed(alarms: &Alarms, node: &str) -> Vec<(u64, String)> {
    let entries = alarms.list(node).await.unwrap();
    entries.into_iter().map(|e| (e.at_ms, e.actor)).collect()
}

fn at(at_ms: u64, actor: &str) -> (u64, String) {
    (at_ms, actor.to_owned())
}

#[test]
fn a_node_lists_its_entries_earliest_first() {
    block_on(async {
        let alarms = Alarms::new(Bucket::memory(""));
        // 0x100 sorts after 0xff only by length: the key's prefix sees to it.
        for e in [entry(0x100, "a"), entry(0xff, "b"), entry(7, "c")] {
            alarms.put("n1", &e, None).await.unwrap();
        }
        alarms.put("n2", &entry(1, "d"), None).await.unwrap();
        let listed = alarms.list("n1").await.unwrap();
        assert_eq!(listed, [entry(7, "c"), entry(0xff, "b"), entry(0x100, "a")]);
        alarms.delete("n1", &entry(0xff, "b")).await.unwrap();
        assert_eq!(alarms.list("n1").await.unwrap().len(), 2);
    });
}

#[test]
fn the_nodes_with_entries_are_found_without_a_record() {
    block_on(async {
        let bucket = Bucket::memory("p");
        let index = Index::new(bucket.clone(), "n1", 0, 0);
        for node in ["n1", "n3", "n2"] {
            index.alarms.put(node, &entry(1, "a"), None).await.unwrap();
        }
        bucket.put("alarmsx/n4/1", Vec::new(), &[]).await.unwrap();
        let unknown = index.unknown(&["n1".to_owned()]).await.unwrap();
        assert_eq!(unknown, ["n2", "n3"]);
    });
}

#[test]
fn an_entry_carries_the_actors_name() {
    block_on(async {
        let alarms = Alarms::new(Bucket::memory(""));
        alarms
            .put("n1", &entry(1, "a"), Some(b"room".as_slice()))
            .await
            .unwrap();
        alarms.put("n1", &entry(1, "b"), None).await.unwrap();
        // A name with a lone surrogate, whose bytes are not UTF-8.
        let lone: &[u8] = b"lone \xED\xA0\x80 surrogate";
        alarms.put("n1", &entry(1, "c"), Some(lone)).await.unwrap();
        let name = alarms.name("n1", &entry(1, "a")).await.unwrap();
        assert_eq!(name.as_deref(), Some(b"room".as_slice()));
        let name = alarms.name("n1", &entry(1, "c")).await.unwrap();
        assert_eq!(name.as_deref(), Some(lone));
        assert_eq!(alarms.name("n1", &entry(1, "b")).await.unwrap(), None);
        assert_eq!(alarms.name("n1", &entry(2, "a")).await.unwrap(), None);
    });
}

#[test]
fn a_dead_nodes_entries_spread_and_only_its_share_moves() {
    let live: Vec<String> = ["a", "b", "c", "d"].map(String::from).into();
    let entries: Vec<_> = (0..400).map(|i| entry(1, &format!("{i:x}"))).collect();
    let before: Vec<_> = entries
        .iter()
        .map(|e| assignee(&live, e).unwrap())
        .collect();
    for node in &live {
        let share = before.iter().filter(|&&n| n == node).count();
        assert!((50..150).contains(&share), "{node} adopts {share} of 400");
    }
    // `d` dies too: only what it would have adopted moves.
    let fewer = &live[..3];
    for (e, was) in entries.iter().zip(&before) {
        let now = assignee(fewer, e).unwrap();
        assert!(*was == "d" || now == *was);
    }
    assert_eq!(assignee(&[], &entries[0]), None);
}

#[test]
fn arming_waits_only_for_new_or_earlier_alarms() {
    block_on(async {
        let bucket = Bucket::memory("");
        let alarms = Alarms::new(bucket.clone());
        let index = Index::new(bucket, "n1", 0, 0);
        index
            .arm("ns", "a", Some(b"room".as_slice()), Some(20))
            .await
            .unwrap();
        assert_eq!(listed(&alarms, "n1").await, [at(20, "a")]);
        // Earlier: indexed before arm resolves, the old entry gone on tidy.
        index
            .arm("ns", "a", Some(b"room".as_slice()), Some(10))
            .await
            .unwrap();
        assert_eq!(listed(&alarms, "n1").await, [at(10, "a"), at(20, "a")]);
        index.tidy().await;
        assert_eq!(listed(&alarms, "n1").await, [at(10, "a")]);
        // Later: the early entry stays until tidy moves it.
        index
            .arm("ns", "a", Some(b"room".as_slice()), Some(30))
            .await
            .unwrap();
        assert_eq!(listed(&alarms, "n1").await, [at(10, "a")]);
        index.tidy().await;
        assert_eq!(listed(&alarms, "n1").await, [at(30, "a")]);
        let entry = alarms.list("n1").await.unwrap().remove(0);
        let name = alarms.name("n1", &entry).await.unwrap();
        assert_eq!(name.as_deref(), Some(b"room".as_slice()));
        // Cleared.
        index.arm("ns", "a", None, None).await.unwrap();
        index.tidy().await;
        assert!(alarms.list("n1").await.unwrap().is_empty());
        assert!(index.armed.borrow().is_empty());
    });
}

#[test]
fn moving_back_to_a_stale_entrys_time_keeps_an_entry() {
    block_on(async {
        let bucket = Bucket::memory("");
        let alarms = Alarms::new(bucket.clone());
        let index = Index::new(bucket, "n1", 0, 0);
        index.arm("ns", "a", None, Some(59)).await.unwrap();
        index.arm("ns", "a", None, Some(50)).await.unwrap();
        // Back to 59: tidy writes 59 again and deletes the first 59 entry,
        // which must not be the new one.
        index.arm("ns", "a", None, Some(59)).await.unwrap();
        index.tidy().await;
        assert_eq!(listed(&alarms, "n1").await, [at(59, "a")]);
    });
}

#[test]
fn tidy_writes_again_what_failed() {
    block_on(async {
        let store = Flaky::default();
        let fail = std::rc::Rc::clone(&store.fail_puts);
        let bucket = Bucket::new(store, "");
        let alarms = Alarms::new(bucket.clone());
        let index = Index::new(bucket, "n1", 0, 0);
        fail.set(true);
        assert!(index.arm("ns", "a", None, Some(20)).await.is_err());
        fail.set(false);
        index.tidy().await;
        assert_eq!(listed(&alarms, "n1").await, [at(20, "a")]);
    });
}

#[test]
fn survivors_split_a_dead_nodes_alarms() {
    block_on(async {
        let bucket = Bucket::memory("");
        let alarms = Alarms::new(bucket.clone());
        let dead = Index::new(bucket.clone(), "d", 0, 0);
        for i in 0..40 {
            // Each name ends with a lone surrogate's bytes, which are not UTF-8.
            let name =
                (i % 2 == 0).then(|| [format!("name{i}").as_bytes(), b"\xED\xA0\x80"].concat());
            dead.arm("ns", &format!("{i:x}"), name.as_deref(), Some(100 + i))
                .await
                .unwrap();
        }
        let live: Vec<String> = ["a", "b"].map(String::from).into();
        let (a, b) = (
            Index::new(bucket.clone(), "a", 0, 0),
            Index::new(bucket, "b", 0, 0),
        );
        // `a` already leads object 0 with a later alarm: its index keeps
        // that, and the adopted one only wakes the object early.
        a.arm("ns", "0", Some(b"name0".as_slice()), Some(500))
            .await
            .unwrap();
        let dead_nodes = ["d".to_owned()];
        let (mut by_a, mut by_b) = (Vec::new(), Vec::new());
        a.adopt_for(|_| live.clone(), &dead_nodes, |x| by_a.push(x))
            .await;
        b.adopt_for(|_| live.clone(), &dead_nodes, |x| by_b.push(x))
            .await;
        assert!(alarms.list("d").await.unwrap().is_empty());
        let (in_a, in_b) = (
            alarms.list("a").await.unwrap(),
            alarms.list("b").await.unwrap(),
        );
        assert_eq!(by_a.len() + by_b.len(), 40);
        assert_eq!(in_a.len() + in_b.len(), 41);
        assert!(!by_a.is_empty() && !by_b.is_empty());
        let named = by_a.iter().chain(&by_b).find(|x| x.actor == "2").unwrap();
        assert_eq!(named.name.as_deref(), Some(b"name2\xED\xA0\x80".as_slice()));
        assert_eq!(named.at_ms, 102);
    });
}

/// The memory store, but `alarms/d/` DELETEs fail while `fail` is set, and
/// every PUT while `fail_puts` is.
#[derive(Default)]
struct Flaky {
    inner: crate::bucket::memory::Memory,
    fail: std::rc::Rc<std::cell::Cell<bool>>,
    fail_puts: std::rc::Rc<std::cell::Cell<bool>>,
}

#[async_trait::async_trait(?Send)]
impl crate::Store for Flaky {
    async fn get(
        &self,
        key: &str,
        to: Option<&std::path::Path>,
    ) -> Result<Option<(Vec<u8>, crate::Version)>> {
        self.inner.get(key, to).await
    }
    async fn put(
        &self,
        key: &str,
        body: crate::bucket::Payload,
        guard: Option<crate::Guard>,
        metadata: &[(&str, String)],
    ) -> Result<Option<crate::Version>> {
        if self.fail_puts.get() {
            return Err(crate::Error::Http("503".into()));
        }
        self.inner.put(key, body, guard, metadata).await
    }
    async fn list(&self, prefix: &str) -> Result<Vec<crate::bucket::Entry>> {
        self.inner.list(prefix).await
    }
    async fn delete(&self, key: &str) -> Result<()> {
        if self.fail.get() && key.contains("alarms/d/") {
            return Err(crate::Error::Http("503".into()));
        }
        self.inner.delete(key).await
    }
}

async fn adopt(index: &Index, live: &[String], dead: &[String]) -> usize {
    let mut n = 0;
    index.adopt_for(|_| live.to_vec(), dead, |_| n += 1).await;
    n
}

#[test]
fn a_failed_adoption_still_schedules_and_retries() {
    block_on(async {
        let store = Flaky::default();
        let fail = std::rc::Rc::clone(&store.fail);
        let bucket = Bucket::new(store, "");
        let dead = Index::new(bucket.clone(), "d", 0, 0);
        for i in 0..8 {
            dead.arm("ns", &format!("{i:x}"), None, Some(100 + i))
                .await
                .unwrap();
        }
        let (live, dead_nodes) = (["a".to_owned()], ["d".to_owned()]);
        let a = Index::new(bucket.clone(), "a", 0, 0);
        fail.set(true);
        // Indexed here but still there: every one is scheduled once.
        assert_eq!(adopt(&a, &live, &dead_nodes).await, 8);
        assert_eq!(
            Alarms::new(bucket.clone()).list("d").await.unwrap().len(),
            8
        );
        fail.set(false);
        // Again, which only schedules what is scheduled already.
        assert_eq!(adopt(&a, &live, &dead_nodes).await, 8);
        assert!(Alarms::new(bucket).list("d").await.unwrap().is_empty());
    });
}

#[test]
fn adopting_an_earlier_alarm_of_a_known_object_keeps_it_earlier() {
    block_on(async {
        let bucket = Bucket::memory("");
        let alarms = Alarms::new(bucket.clone());
        let (d, c) = (
            Index::new(bucket.clone(), "d", 0, 0),
            Index::new(bucket.clone(), "c", 0, 0),
        );
        let a = Index::new(bucket, "a", 0, 0);
        let live = ["a".to_owned()];
        d.arm("ns", "x", None, Some(100)).await.unwrap();
        adopt(&a, &live, &["d".to_owned()]).await;
        // c claimed x and moved its alarm earlier, then died.
        c.arm("ns", "x", None, Some(50)).await.unwrap();
        adopt(&a, &live, &["c".to_owned()]).await;
        a.tidy().await;
        assert_eq!(listed(&alarms, "a").await, [at(50, "x")]);
    });
}

#[test]
fn adopt_skips_nodes_without_namespace_even_when_global_hash_picks_them() {
    block_on(async {
        let bucket = Bucket::memory("");
        let alarms = Alarms::new(bucket.clone());

        // Pick an actor in namespace "w" where global rendezvous hashing over
        // ["a", "c"] would assign it to "a" (which does not configure "w").
        let all_live = ["a".to_owned(), "c".to_owned()];
        let actor = (0u64..1000)
            .map(|i| format!("actor-{i}"))
            .find(|actor| {
                let probe = Entry {
                    at_ms: 100,
                    namespace: "w".into(),
                    actor: actor.clone(),
                    seq: 1,
                };
                assignee(&all_live, &probe) == Some("a")
            })
            .unwrap();

        let reg_a = Registry::new(bucket.clone(), "a", "a:1", 10_000);
        let reg_b =
            Registry::new(bucket.clone(), "b", "b:1", 10_000).with_namespaces(vec!["w".into()]);
        let reg_c =
            Registry::new(bucket.clone(), "c", "c:1", 10_000).with_namespaces(vec!["w".into()]);
        reg_a.renew(1_000).await.unwrap();
        reg_b.renew(1_000).await.unwrap();
        reg_c.renew(1_000).await.unwrap();

        let idx_a = Index::new(bucket.clone(), "a", 0, 100_000);
        let idx_b = Index::new(bucket.clone(), "b", 0, 100_000);
        let idx_c = Index::new(bucket, "c", 0, 100_000);
        idx_b.arm("w", &actor, None, Some(2_000)).await.unwrap();

        // b leaves cleanly; a and c list peers and run an alarms round.
        reg_b.deregister().await.unwrap();
        reg_a.peers(2_000).await.unwrap();
        reg_c.peers(2_000).await.unwrap();

        let mut adopted_a = Vec::new();
        idx_a.round(&reg_a, 2_000, |x| adopted_a.push(x)).await;
        assert!(adopted_a.is_empty());
        assert!(alarms.list("a").await.unwrap().is_empty());
        assert_eq!(listed(&alarms, "b").await, [at(2_000, &actor)]);

        let mut adopted_c = Vec::new();
        idx_c.round(&reg_c, 2_000, |x| adopted_c.push(x)).await;
        assert_eq!(adopted_c.len(), 1);
        assert_eq!(adopted_c[0].namespace, "w");
        assert_eq!(adopted_c[0].actor, actor);
        assert!(alarms.list("b").await.unwrap().is_empty());
        assert_eq!(listed(&alarms, "c").await, [at(2_000, &actor)]);
    });
}

#[test]
fn alarm_waits_for_a_node_with_its_namespace_and_keeps_dead_record() {
    block_on(async {
        let bucket = Bucket::memory("");
        let alarms = Alarms::new(bucket.clone());

        let reg_a = Registry::new(bucket.clone(), "a", "a:1", 10_000);
        let reg_b =
            Registry::new(bucket.clone(), "b", "b:1", 10_000).with_namespaces(vec!["w".into()]);
        reg_a.renew(0).await.unwrap();
        reg_b.renew(0).await.unwrap();

        let idx_a = Index::new(bucket.clone(), "a", 0, 1_000_000);
        let idx_b = Index::new(bucket.clone(), "b", 0, 1_000_000);
        idx_b.arm("w", "wf1", None, Some(5_000)).await.unwrap();

        // b dies while only a (without "w") is live, even past DEAD_RECORD_TTLS.
        reg_b.deregister().await.unwrap();
        reg_a.renew(200_000).await.unwrap();
        reg_a.peers(200_000).await.unwrap();

        let mut adopted_a = Vec::new();
        idx_a.round(&reg_a, 200_000, |x| adopted_a.push(x)).await;
        assert!(adopted_a.is_empty());
        assert!(alarms.list("a").await.unwrap().is_empty());
        assert_eq!(listed(&alarms, "b").await, [at(5_000, "wf1")]);
        // nodes/b.json stays alive because alarms/b/ is non-empty.
        assert!(reg_a.recorded("b").await.unwrap());
        assert!(
            idx_a
                .unserved_warned
                .borrow()
                .contains(&("b".to_owned(), "w".to_owned()))
        );

        // Later, c joins with namespace "w" and adopts the overdue alarm.
        let reg_c =
            Registry::new(bucket.clone(), "c", "c:1", 10_000).with_namespaces(vec!["w".into()]);
        let idx_c = Index::new(bucket, "c", 0, 1_000_000);
        reg_c.renew(201_000).await.unwrap();
        reg_c.peers(201_000).await.unwrap();

        let mut adopted_c = Vec::new();
        idx_c.round(&reg_c, 201_000, |x| adopted_c.push(x)).await;
        assert_eq!(adopted_c.len(), 1);
        assert_eq!(adopted_c[0].namespace, "w");
        assert_eq!(adopted_c[0].actor, "wf1");
        assert_eq!(adopted_c[0].at_ms, 5_000);
        assert!(alarms.list("b").await.unwrap().is_empty());
        assert_eq!(listed(&alarms, "c").await, [at(5_000, "wf1")]);

        // Once alarms/b/ is empty, the long-dead record can be swept and a's
        // unserved-warning tracker clears.
        reg_c.peers(202_000).await.unwrap();
        assert!(!reg_c.recorded("b").await.unwrap());
        reg_a.peers(202_000).await.unwrap();
        idx_a.round(&reg_a, 202_000, |_| {}).await;
        assert!(idx_a.unserved_warned.borrow().is_empty());
    });
}

#[test]
fn legacy_node_without_namespaces_field_remains_eligible_for_adoption() {
    block_on(async {
        let bucket = Bucket::memory("");
        let alarms = Alarms::new(bucket.clone());

        let reg_a = Registry::new(bucket.clone(), "a", "a:1", 10_000);
        let reg_b =
            Registry::new(bucket.clone(), "b", "b:1", 10_000).with_namespaces(vec!["w".into()]);
        // Legacy node omits `namespaces` (`None`).
        let reg_l = Registry::new(bucket.clone(), "l", "l:1", 10_000).without_namespaces();
        reg_a.renew(1_000).await.unwrap();
        reg_b.renew(1_000).await.unwrap();
        reg_l.renew(1_000).await.unwrap();

        let idx_a = Index::new(bucket.clone(), "a", 0, 100_000);
        let idx_b = Index::new(bucket.clone(), "b", 0, 100_000);
        let idx_l = Index::new(bucket, "l", 0, 100_000);
        idx_b
            .arm("w", "wf-legacy", None, Some(2_000))
            .await
            .unwrap();

        reg_b.deregister().await.unwrap();
        reg_a.peers(2_000).await.unwrap();
        reg_l.peers(2_000).await.unwrap();

        let mut adopted_a = Vec::new();
        idx_a.round(&reg_a, 2_000, |x| adopted_a.push(x)).await;
        assert!(adopted_a.is_empty());
        assert_eq!(listed(&alarms, "b").await, [at(2_000, "wf-legacy")]);

        let mut adopted_l = Vec::new();
        idx_l.round(&reg_l, 2_000, |x| adopted_l.push(x)).await;
        assert_eq!(adopted_l.len(), 1);
        assert_eq!(adopted_l[0].actor, "wf-legacy");
        assert!(alarms.list("b").await.unwrap().is_empty());
        assert_eq!(listed(&alarms, "l").await, [at(2_000, "wf-legacy")]);
    });
}

#[test]
fn mixed_version_nodes_leave_alarm_unadopted_until_old_node_upgrades() {
    block_on(async {
        let bucket = Bucket::memory("");
        let alarms = Alarms::new(bucket.clone());

        // `a` runs the new binary without namespace "w"; `l` runs the pre-change
        // binary that omits `namespaces` and hashes over all serving nodes.
        let reg_a = Registry::new(bucket.clone(), "a", "a:1", 10_000);
        let reg_b =
            Registry::new(bucket.clone(), "b", "b:1", 10_000).with_namespaces(vec!["w".into()]);
        let reg_l = Registry::new(bucket.clone(), "l", "l:1", 10_000).without_namespaces();
        reg_a.renew(1_000).await.unwrap();
        reg_b.renew(1_000).await.unwrap();
        reg_l.renew(1_000).await.unwrap();

        let idx_a = Index::new(bucket.clone(), "a", 0, 100_000);
        let idx_b = Index::new(bucket.clone(), "b", 0, 100_000);
        let idx_l = Index::new(bucket, "l", 0, 100_000);
        idx_b
            .arm("w", "wf-legacy", None, Some(2_000))
            .await
            .unwrap();

        reg_b.deregister().await.unwrap();
        reg_a.peers(2_000).await.unwrap();
        reg_l.peers(2_000).await.unwrap();

        // Confirm the mixed-version disagreement directly: unfiltered hashing
        // picks `a`, while namespace-filtered hashing for "w" picks `l`.
        let probe = Entry {
            at_ms: 2_000,
            namespace: "w".into(),
            actor: "wf-legacy".into(),
            seq: 1,
        };
        assert_eq!(assignee(&reg_l.serving_nodes(2_000), &probe), Some("a"));
        assert_eq!(
            assignee(&reg_a.serving_nodes_for("w", 2_000), &probe),
            Some("l")
        );

        // New `a` skips the alarm because `serving_nodes_for("w")` assigns `l`.
        let mut adopted_a = Vec::new();
        idx_a.round(&reg_a, 2_000, |x| adopted_a.push(x)).await;
        assert!(adopted_a.is_empty());
        assert!(alarms.list("a").await.unwrap().is_empty());
        assert_eq!(listed(&alarms, "b").await, [at(2_000, "wf-legacy")]);

        // Old `l` (simulated via unfiltered `serving_nodes`) also skips it
        // because global hashing assigns `a`, leaving the alarm unadopted.
        let dead_l = reg_l.dead();
        let mut adopted_l_old = Vec::new();
        idx_l
            .adopt_for(
                |_| reg_l.serving_nodes(2_000),
                &dead_l,
                |x| {
                    adopted_l_old.push(x);
                },
            )
            .await;
        idx_l.tidy().await;
        assert!(adopted_l_old.is_empty());
        assert!(alarms.list("l").await.unwrap().is_empty());
        assert_eq!(listed(&alarms, "b").await, [at(2_000, "wf-legacy")]);

        // Once `l` upgrades to the new binary (`round` using `serving_nodes_for`),
        // it immediately adopts the alarm.
        let mut adopted_l_new = Vec::new();
        idx_l.round(&reg_l, 2_000, |x| adopted_l_new.push(x)).await;
        assert_eq!(adopted_l_new.len(), 1);
        assert_eq!(adopted_l_new[0].namespace, "w");
        assert_eq!(adopted_l_new[0].actor, "wf-legacy");
        assert!(alarms.list("b").await.unwrap().is_empty());
        assert_eq!(listed(&alarms, "l").await, [at(2_000, "wf-legacy")]);
    });
}

/// Deterministic simulation (`crate::dst`): the real `Index` and `Registry`
/// on several nodes, among crashes, lapsed leases, lost records, takeovers,
/// arming, firing and alarms rounds. The server's part (leadership, the local
/// scheduler, commits, opening an object) is modelled here, simply: a claim
/// always opens the object at once, a restore never fails, and no actor has
/// a name. After every step, each alarm an object's database holds has an
/// index entry no later; once the faults stop, every one runs.
mod dst {
    use std::cell::RefCell;
    use std::collections::BTreeMap;
    use std::collections::BTreeSet;
    use std::rc::Rc;

    use super::*;
    use crate::Registry;
    use crate::dst::Harness;
    use crate::dst::Store;

    const NS: &str = "ns";
    const OBJECTS: usize = 8;
    /// A lease's lifetime from its renewal.
    const LEASE: u64 = 10;
    /// As the cluster sets it: twice the lease.
    const GRACE: u64 = 2 * LEASE;
    const ORPHANS_EVERY: u64 = 15;

    #[expect(clippy::struct_excessive_bools)]
    struct Node {
        id: String,
        /// The process runs.
        up: bool,
        /// It has held a lease, and serves while that lasts.
        joined: bool,
        /// Until when its last renewal holds, after it crashes too.
        lease_until: u64,
        /// Whether a renewal is running: the lease loop runs one at a time.
        leasing: bool,
        /// The local scheduler.
        local: BTreeMap<String, u64>,
        /// Objects with a call in flight here, as an actor's input gate
        /// serializes them.
        busy: BTreeSet<String>,
        /// Whether an alarms round is running: the loop runs one at a time.
        round: bool,
    }

    #[derive(Default)]
    struct World {
        now: u64,
        nodes: Vec<Node>,
        leader: BTreeMap<String, usize>,
        log: Vec<String>,
        /// Opens' index writes, for `run` to spawn on their nodes.
        opens: Vec<(usize, Task)>,
    }

    impl World {
        fn routable(&self, n: usize) -> bool {
            self.now < self.nodes[n].lease_until
        }
    }

    /// Where an alarm or request for `o` runs, seen from `n`.
    enum Route {
        Here,
        Claim,
        Remote(usize),
    }

    fn route(world: &World, n: usize, o: &str) -> Route {
        match world.leader.get(o) {
            Some(&m) if m == n => Route::Here,
            Some(&m) if world.routable(m) => Route::Remote(m),
            _ => Route::Claim,
        }
    }

    fn db_key(o: &str) -> String {
        format!("db/{o}")
    }

    struct Sim {
        dst: Harness,
        world: Rc<RefCell<World>>,
        indexes: Vec<Option<Rc<Index>>>,
        registries: Vec<Option<Rc<Registry>>>,
        faults: bool,
    }

    impl Sim {
        fn new(seed: u64) -> Self {
            let mut sim = Self {
                dst: Harness::new(seed),
                world: Rc::default(),
                indexes: Vec::new(),
                registries: Vec::new(),
                faults: true,
            };
            for _ in 0..3 {
                sim.start();
            }
            sim
        }

        fn log(&self, line: &str) {
            let mut world = self.world.borrow_mut();
            let now = world.now;
            world.log.push(format!("t{now} {line}"));
        }

        fn start(&mut self) {
            let n = self.dst.node();
            let id = format!("n{n}");
            let bucket = self.dst.bucket.clone();
            let index = Index::new(bucket.clone(), &id, GRACE, ORPHANS_EVERY);
            self.indexes.push(Some(Rc::new(index)));
            let registry = Registry::new(bucket, &id, "", LEASE).with_namespaces(vec![NS.into()]);
            self.registries.push(Some(Rc::new(registry)));
            self.world.borrow_mut().nodes.push(Node {
                id,
                up: true,
                joined: false,
                lease_until: 0,
                leasing: false,
                local: BTreeMap::new(),
                busy: BTreeSet::new(),
                round: false,
            });
            self.log(&format!("start n{n}"));
        }

        fn crash(&mut self, n: usize) {
            self.dst.crash(n);
            self.indexes[n] = None;
            self.registries[n] = None;
            let mut world = self.world.borrow_mut();
            let node = &mut world.nodes[n];
            node.up = false;
            node.local.clear();
            node.busy.clear();
            drop(world);
            self.log(&format!("crash n{n}"));
        }

        /// The nodes whose process runs.
        fn up(&self) -> Vec<usize> {
            let world = self.world.borrow();
            (0..world.nodes.len())
                .filter(|&n| world.nodes[n].up)
                .collect()
        }

        /// The nodes that serve: up, with a lease.
        fn alive(&self) -> Vec<usize> {
            let world = self.world.borrow();
            let now = world.now;
            let serves = |n: &Node| n.up && n.joined && n.lease_until > now;
            (0..world.nodes.len())
                .filter(|&n| serves(&world.nodes[n]))
                .collect()
        }

        /// A node whose lease lapsed stops serving, and starts again.
        fn lapse(&mut self) {
            for n in self.up() {
                let lapsed = {
                    let world = self.world.borrow();
                    let node = &world.nodes[n];
                    node.joined && world.now >= node.lease_until
                };
                if lapsed {
                    self.log(&format!("lapse n{n}"));
                    self.crash(n);
                    self.start();
                }
            }
        }

        /// Renew `n`'s lease, then list its peers, as the lease loop does.
        fn lease(&mut self, n: usize) {
            let registry = Rc::clone(self.registries[n].as_ref().unwrap());
            let world = Rc::clone(&self.world);
            let now = {
                let mut world = world.borrow_mut();
                if std::mem::replace(&mut world.nodes[n].leasing, true) {
                    return;
                }
                world.now
            };
            self.dst.spawn(n, async move {
                let renewed = registry.renew(now).await;
                {
                    let node = &mut world.borrow_mut().nodes[n];
                    // A node that fails to join exits, as the server does:
                    // `joined` with no lease, so it lapses.
                    if let Ok(until) = renewed {
                        node.lease_until = until;
                    }
                    node.joined = true;
                }
                let listed = registry.peers(now).await.is_ok();
                let (live, dead) = (registry.listed_nodes(now), registry.dead());
                let trace = format!(
                    "lease n{n} at t{now}: {:?}, listed {listed}: live {live:?} dead {dead:?}",
                    renewed.ok()
                );
                world.borrow_mut().log.push(trace);
                world.borrow_mut().nodes[n].leasing = false;
            });
        }

        /// A crashed node's record goes, by hand or a store's fault: only
        /// the look for orphans finds its alarms then.
        fn lose_record(&mut self) {
            let down: Vec<_> = {
                let world = self.world.borrow();
                let down = world.nodes.iter().filter(|x| !x.up);
                down.map(|x| format!("nodes/{}.json", x.id)).collect()
            };
            let recorded: Vec<_> = down
                .into_iter()
                .filter(|k| self.dst.store.peek(k).is_some())
                .collect();
            if !recorded.is_empty() {
                let key = &recorded[self.dst.rng.below(recorded.len())];
                self.dst.store.forget(key);
                self.log(&format!("lose {key}"));
            }
        }

        /// Opening `o` on `n`, its leader now: the alarm its database holds
        /// is scheduled and indexed here, the index write detached, so
        /// nothing notices its failure but `tidy`.
        fn open(world: &mut World, store: &Store, index: &Rc<Index>, n: usize, o: &str) {
            world.leader.insert(o.to_owned(), n);
            let Some(at) = store.peek(&db_key(o)).map(|b| parse_at(&b)) else {
                return;
            };
            world.nodes[n].local.insert(o.to_owned(), at);
            world.log.push(format!("open {o} on n{n}"));
            let index = Rc::clone(index);
            let o = o.to_owned();
            let task = async move {
                let _ = index.opened(NS, &o, None, at).await;
            };
            world.opens.push((n, Box::pin(task)));
        }

        /// Drive every task until it waits on the store, opens' included.
        fn run(&mut self) {
            self.dst.run();
            let opens = std::mem::take(&mut self.world.borrow_mut().opens);
            for (n, task) in opens {
                self.dst.spawn(n, task);
            }
            self.dst.run();
        }

        /// One step: run, then do one thing.
        fn step(&mut self) {
            self.run();
            self.lapse();
            let (up, alive) = (self.up(), self.alive());
            let pending = self.dst.pending();
            let some = !alive.is_empty();
            match self.dst.rng.below(100) {
                0..40 if pending > 0 => self.decide(),
                40..44 if self.faults && up.len() > 1 => {
                    let n = up[self.dst.rng.below(up.len())];
                    self.crash(n);
                    self.start();
                }
                44..45 if self.faults => self.lose_record(),
                45..57 if self.faults && some => {
                    let n = alive[self.dst.rng.below(alive.len())];
                    let o = format!("o{}", self.dst.rng.below(OBJECTS));
                    let at = self.world.borrow().now + self.dst.rng.below(150) as u64;
                    if self.dst.rng.chance(15) {
                        self.set(n, &o, None);
                    } else {
                        self.set(n, &o, Some(at));
                    }
                }
                57..61 if self.faults && some => {
                    let n = alive[self.dst.rng.below(alive.len())];
                    let o = format!("o{}", self.dst.rng.below(OBJECTS));
                    self.request(n, &o);
                }
                61..73 => {
                    let n = up[self.dst.rng.below(up.len())];
                    self.lease(n);
                }
                73..83 if some => {
                    let n = alive[self.dst.rng.below(alive.len())];
                    self.round(n);
                }
                83..94 if some => {
                    let n = alive[self.dst.rng.below(alive.len())];
                    self.fire(n);
                }
                _ => self.world.borrow_mut().now += 1,
            }
        }

        fn decide(&mut self) {
            let decided = self.dst.decide(self.faults);
            self.log(&decided);
        }

        /// A request to `o` through `n`: claims it if its leader is gone.
        fn request(&self, n: usize, o: &str) {
            let index = Rc::clone(self.indexes[n].as_ref().unwrap());
            let mut world = self.world.borrow_mut();
            if matches!(route(&world, n, o), Route::Claim) {
                Self::open(&mut world, &self.dst.store, &index, n, o);
            }
        }

        /// `setAlarm(at)`, or `deleteAlarm()` for `None`, on `o`'s leader as
        /// `ActorSqlite` runs it.
        fn set(&mut self, n: usize, o: &str, at: Option<u64>) {
            let index = Rc::clone(self.indexes[n].as_ref().unwrap());
            {
                let mut world = self.world.borrow_mut();
                match route(&world, n, o) {
                    Route::Here => {}
                    Route::Claim => Self::open(&mut world, &self.dst.store, &index, n, o),
                    Route::Remote(_) => return,
                }
                if !world.nodes[n].busy.insert(o.to_owned()) {
                    return;
                }
            }
            self.log(&format!("set {o} {at:?} on n{n}"));
            let (world, bucket, store) = (
                Rc::clone(&self.world),
                self.dst.bucket.clone(),
                Rc::clone(&self.dst.store),
            );
            let o = o.to_owned();
            self.dst.spawn(n, async move {
                let current = store.peek(&db_key(&o)).map(|b| parse_at(&b));
                let earlier = at.is_some_and(|at| current.is_none_or(|c| at < c));
                let commit = async {
                    match at {
                        Some(at) => bucket.put(&db_key(&o), at.to_string().into(), &[]).await,
                        None => bucket.delete(&db_key(&o)).await,
                    }
                };
                if earlier {
                    world.borrow_mut().nodes[n]
                        .local
                        .insert(o.clone(), at.unwrap());
                    // Indexed before the commit starts.
                    if index.arm(NS, &o, None, at).await.is_ok() {
                        let _ = commit.await;
                    }
                } else if commit.await.is_ok() {
                    {
                        let local = &mut world.borrow_mut().nodes[n].local;
                        match at {
                            Some(at) => local.insert(o.clone(), at),
                            None => local.remove(&o),
                        };
                    }
                    let _ = index.arm(NS, &o, None, at).await;
                }
                world.borrow_mut().nodes[n].busy.remove(&o);
            });
        }

        /// The alarms loop: `Index::round` over the registry's last listing.
        fn round(&mut self, n: usize) {
            let index = Rc::clone(self.indexes[n].as_ref().unwrap());
            let registry = Rc::clone(self.registries[n].as_ref().unwrap());
            let now = {
                let mut world = self.world.borrow_mut();
                if std::mem::replace(&mut world.nodes[n].round, true) {
                    return;
                }
                world.now
            };
            let world = Rc::clone(&self.world);
            self.dst.spawn(n, async move {
                let schedule = |a: Adopted| {
                    let mut world = world.borrow_mut();
                    let adopted = format!("adopt {} {} on n{n}", a.actor, a.at_ms);
                    world.log.push(adopted);
                    let local = &mut world.nodes[n].local;
                    let at = local.get(&a.actor).map_or(a.at_ms, |&l| l.min(a.at_ms));
                    local.insert(a.actor, at);
                };
                index.round(&registry, now, schedule).await;
                world.borrow_mut().nodes[n].round = false;
            });
        }

        /// The local scheduler fires `n`'s earliest due alarm, if any.
        fn fire(&mut self, n: usize) {
            let index = Rc::clone(self.indexes[n].as_ref().unwrap());
            let o = {
                let mut world = self.world.borrow_mut();
                let now = world.now;
                let node = &mut world.nodes[n];
                let due = node
                    .local
                    .iter()
                    .find(|(o, at)| **at <= now && !node.busy.contains(*o));
                let Some((o, _)) = due.map(|(o, at)| (o.clone(), *at)) else {
                    return;
                };
                node.local.remove(&o);
                match route(&world, n, &o) {
                    Route::Here => {}
                    Route::Claim => Self::open(&mut world, &self.dst.store, &index, n, &o),
                    Route::Remote(m) => {
                        world.log.push(format!("fire {o} on n{n}: on n{m}"));
                        let (now, leader) = (world.now, world.nodes[m].id.clone());
                        drop(world);
                        let world = Rc::clone(&self.world);
                        self.dst.spawn(n, async move {
                            // The scheduler retries it, unless dropped.
                            if index.elsewhere(NS, &o, &leader, now).await.unwrap_or(true) {
                                let mut world = world.borrow_mut();
                                let local = &mut world.nodes[n].local;
                                local.entry(o).or_insert(now + 2);
                            }
                        });
                        return;
                    }
                }
                // Opening may have rescheduled it.
                world.nodes[n].local.remove(&o);
                world.nodes[n].busy.insert(o.clone());
                o
            };
            let (world, bucket, store) = (
                Rc::clone(&self.world),
                self.dst.bucket.clone(),
                Rc::clone(&self.dst.store),
            );
            self.dst.spawn(n, async move {
                let now = world.borrow().now;
                match store.peek(&db_key(&o)).map(|b| parse_at(&b)) {
                    Some(at) if at <= now => {
                        world.borrow_mut().log.push(format!("run {o} {at} on n{n}"));
                        if bucket.delete(&db_key(&o)).await.is_ok() {
                            let _ = index.arm(NS, &o, None, None).await;
                        } else {
                            // The scheduler retries a failed alarm.
                            world.borrow_mut().nodes[n].local.insert(o.clone(), now + 1);
                        }
                    }
                    Some(at) => {
                        world.borrow_mut().nodes[n].local.insert(o.clone(), at);
                        let _ = index.arm(NS, &o, None, Some(at)).await;
                    }
                    None => {}
                }
                world.borrow_mut().nodes[n].busy.remove(&o);
            });
        }

        /// Each object whose database's alarm the bucket indexes only later,
        /// or not at all: the index may be early or stale, never late.
        fn late(&self) -> Vec<String> {
            let mut earliest = BTreeMap::new();
            for key in self.dst.store.keys("alarms/") {
                let parts: Vec<_> = key.split('/').collect();
                let at = crate::log::parse(parts[2], true).unwrap();
                let e = earliest.entry(parts[4].to_owned()).or_insert(at);
                *e = at.min(*e);
            }
            let late = |key: String| {
                let o = key.strip_prefix("db/").unwrap().to_owned();
                let at = parse_at(&self.dst.store.peek(&key).unwrap());
                let indexed = earliest.get(&o).copied();
                indexed
                    .is_none_or(|i| i > at)
                    .then(|| format!("{o} at {at}: {indexed:?}"))
            };
            self.dst
                .store
                .keys("db/")
                .into_iter()
                .filter_map(late)
                .collect()
        }

        /// Stop faults and requests, which would reopen objects and so
        /// reschedule their alarms, crash every node once things are quiet,
        /// and run until every alarm had its chance; answers the objects
        /// whose alarm never ran.
        fn settle(&mut self) -> Vec<String> {
            self.faults = false;
            self.log("faults stop");
            for i in 0..80 {
                if i == 1 {
                    // Quiet now: crash every node at once, which leaves
                    // only the index to find each alarm by.
                    for n in self.up() {
                        self.crash(n);
                        self.start();
                    }
                }
                // Drain every call, then let each node round and fire.
                loop {
                    self.run();
                    if self.dst.pending() == 0 {
                        break;
                    }
                    self.decide();
                }
                self.lapse();
                for n in self.up() {
                    self.lease(n);
                }
                for n in self.alive() {
                    self.round(n);
                    self.fire(n);
                }
                self.world.borrow_mut().now += 5;
            }
            self.dst
                .store
                .keys("db/")
                .into_iter()
                .map(|k| k.strip_prefix("db/").unwrap().to_owned())
                .collect()
        }
    }

    type Task = std::pin::Pin<Box<dyn std::future::Future<Output = ()>>>;

    fn parse_at(body: &[u8]) -> u64 {
        std::str::from_utf8(body).unwrap().parse().unwrap()
    }

    fn run(seed: u64, steps: usize) -> std::result::Result<(), String> {
        let mut sim = Sim::new(seed);
        for _ in 0..steps {
            sim.step();
            let late = sim.late();
            if !late.is_empty() {
                let log = sim.world.borrow().log.join("\n");
                return Err(format!("indexed late {late:?}\n{log}"));
            }
        }
        let missed = sim.settle();
        if missed.is_empty() {
            return Ok(());
        }
        let world = sim.world.borrow();
        let mut log = world.log.join("\n");
        for (n, index) in sim.indexes.iter().enumerate() {
            let Some(index) = index else { continue };
            for o in &missed {
                let armed = index.armed.borrow();
                let a = armed.get(&(NS.to_owned(), o.clone()));
                let a = a.map(|a| (a.indexed.as_ref().map(|i| i.at_ms), a.want));
                let local = world.nodes[n].local.get(o);
                log += &format!("\nn{n} {o}: indexed/want {a:?} local {local:?}");
            }
        }
        log += &format!("\nbucket {:?}", sim.dst.store.keys(""));
        Err(format!("never ran {missed:?}\n{log}"))
    }

    /// 20 seeds by default, to fit CI's slowest builds.
    #[test]
    fn every_alarm_runs_whatever_fails() {
        crate::dst::seeds(20, |seed| run(seed, 400));
    }
}
