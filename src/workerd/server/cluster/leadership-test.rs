// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#![allow(clippy::unwrap_used)]

use std::cell::Cell;
use std::cell::RefCell;
use std::path::Path;
use std::rc::Rc;
use std::time::Duration;

use futures::executor::block_on;

use crate::Bucket;
use crate::Claim;
use crate::Entry;
use crate::Error;
use crate::Guard;
use crate::LeaderInfo;
use crate::Leadership;
use crate::Payload;
use crate::Registry;
use crate::Store;
use crate::Version;
use crate::bucket::SETTLE_WRITES;
use crate::bucket::memory::Memory;
use crate::leadership::LeaderRecord;
use crate::leadership::Led;
use crate::leadership::leader_key;

const TTL: u64 = 10_000;

/// Matches any `Led` claim at `epoch`.
fn led(epoch: u64) -> EpochOf {
    EpochOf(epoch)
}

#[derive(Debug)]
struct EpochOf(u64);

impl PartialEq<EpochOf> for Claim {
    fn eq(&self, other: &EpochOf) -> bool {
        matches!(self, Self::Led(o) if o.epoch == other.0)
    }
}

fn node(store: &Bucket, name: &str) -> (Rc<Registry>, Leadership) {
    let bucket = store.at("cluster");
    let registry = Rc::new(Registry::new(
        bucket.clone(),
        name,
        &format!("{name}:1"),
        TTL,
    ));
    (registry.clone(), Leadership::new(bucket, registry))
}

/// `lead` claims and opens a new object `x` at epoch 1: a new object's
/// record appears when its epoch opens.
async fn open_x(lead: &Leadership) {
    let claim = lead.acquire_or_route("ns", "x", 0).await;
    assert_eq!(claim.unwrap(), led(1));
    assert!(lead.open("ns", "x", 1).await.unwrap());
}

#[test]
fn peers_are_the_live_registrations() {
    block_on(async {
        let store = Bucket::memory("");
        let (a, _) = node(&store, "a");
        let (b, _) = node(&store, "b");
        a.renew(0).await.unwrap();
        b.renew(5_000).await.unwrap();
        let names = |peers: Vec<crate::NodeRecord>| {
            peers.into_iter().map(|peer| peer.node).collect::<Vec<_>>()
        };
        assert_eq!(names(a.peers(1_000).await.unwrap()), ["a", "b"]);
        // a's lease ran out at 10s; b's holds until 15s.
        assert_eq!(names(a.peers(12_000).await.unwrap()), ["b"]);
        b.deregister().await.unwrap();
        assert!(a.peers(12_000).await.unwrap().is_empty());
    });
}

#[test]
fn a_restart_never_routes_to_its_previous_instance() {
    block_on(async {
        let store = Bucket::memory("");
        let (a, a_lead) = node(&store, "a");
        a.renew(0).await.unwrap();
        open_x(&a_lead).await;
        // The process restarts at a's address with a fresh node id while
        // a's record is still live: routing there would reach itself.
        let bucket = store.at("cluster");
        let a_ = Rc::new(Registry::new(bucket.clone(), "a_", "a:1", TTL));
        a_.renew(1_000).await.unwrap();
        let a_lead_ = Leadership::new(bucket, a_);
        let claim = a_lead_.acquire_or_route("ns", "x", 1_000).await;
        assert!(matches!(claim, Err(Error::NotHere(_))), "{claim:?}");
        // Once a's lease ends, the restart takes it over.
        let claim = a_lead_.acquire_or_route("ns", "x", 11_000).await;
        assert_eq!(claim.unwrap(), led(2));
    });
}

#[test]
fn a_rewritten_node_record_fences_its_instance() {
    block_on(async {
        let store = Bucket::memory("");
        let (a, _) = node(&store, "a");
        let (impostor, _) = node(&store, "a");
        a.renew(0).await.unwrap();
        // A second process with the same identity cannot publish over it.
        assert!(matches!(impostor.renew(0).await, Err(Error::Fenced(_))));
        a.renew(1_000).await.unwrap();
    });
}

#[test]
fn a_claim_leads_a_leaderless_object_and_routes_to_a_live_leader() {
    block_on(async {
        let store = Bucket::memory("");
        let (a, a_lead) = node(&store, "a");
        let (b, b_lead) = node(&store, "b");
        a.renew(0).await.unwrap();
        b.renew(0).await.unwrap();
        open_x(&a_lead).await;
        // Asking again keeps it, at the same epoch.
        assert_eq!(a_lead.acquire_or_route("ns", "x", 1).await.unwrap(), led(1));
        assert_eq!(
            b_lead.acquire_or_route("ns", "x", 1).await.unwrap(),
            Claim::Route {
                node: "a".into(),
                address: "a:1".into(),
                stale: false,
            }
        );
    });
}

#[test]
fn a_stale_listing_keeps_a_route_to_a_live_leader() {
    block_on(async {
        let store = Bucket::memory("");
        let (a, a_lead) = node(&store, "a");
        let (b, b_lead) = node(&store, "b");
        a.renew(0).await.unwrap();
        b.renew(0).await.unwrap();
        open_x(&a_lead).await;
        let route = b_lead.acquire_or_route("ns", "x", 1).await;
        assert!(matches!(route.unwrap(), Claim::Route { .. }));
        // a renews, but b lists nothing more: what b knows of a expires.
        a.renew(8_000).await.unwrap();
        // With the record gone a reread would claim x, so a route shows
        // that only a's own record was read.
        store.delete("cluster/do/ns/x/leader.json").await.unwrap();
        assert_eq!(
            b_lead.acquire_or_route("ns", "x", 12_000).await.unwrap(),
            Claim::Route {
                node: "a".into(),
                address: "a:1".into(),
                stale: true,
            }
        );
    });
}

#[test]
fn a_forgotten_route_is_read_again_from_its_node_record() {
    block_on(async {
        let store = Bucket::memory("");
        let (a, a_lead) = node(&store, "a");
        let (b, b_lead) = node(&store, "b");
        a.renew(0).await.unwrap();
        b.renew(0).await.unwrap();
        open_x(&a_lead).await;
        let route_to_a = Claim::Route {
            node: "a".into(),
            address: "a:1".into(),
            stale: false,
        };
        assert_eq!(
            b_lead.acquire_or_route("ns", "x", 1).await.unwrap(),
            route_to_a
        );
        // a drains and leaves. b's listing still shows it, and so does its
        // route, until a answers that it does not serve x.
        a.deregister().await.unwrap();
        assert_eq!(
            b_lead.acquire_or_route("ns", "x", 2).await.unwrap(),
            route_to_a
        );
        b_lead.forget_route("ns", "x", "a");
        assert_eq!(b_lead.acquire_or_route("ns", "x", 3).await.unwrap(), led(2));
    });
}

#[test]
fn a_route_refreshed_after_its_node_refused_is_not_used() {
    block_on(async {
        let store = Bucket::memory("");
        let (a, a_lead) = node(&store, "a");
        let (b, b_lead) = node(&store, "b");
        a.renew(0).await.unwrap();
        b.renew(0).await.unwrap();
        open_x(&a_lead).await;
        let route = b_lead.acquire_or_route("ns", "x", 1).await;
        assert!(matches!(route.unwrap(), Claim::Route { .. }));
        a.deregister().await.unwrap();
        b_lead.forget_route("ns", "x", "a");
        // A refresh that read the leader record before a answered puts the
        // route back, from the stale listing.
        b_lead.refresh_route("ns", "x", 2).await.unwrap();
        assert_eq!(b_lead.acquire_or_route("ns", "x", 3).await.unwrap(), led(2));
    });
}

#[test]
fn a_dead_leaders_object_is_taken_over_at_the_next_epoch() {
    block_on(async {
        let store = Bucket::memory("");
        let (a, a_lead) = node(&store, "a");
        let (b, b_lead) = node(&store, "b");
        a.renew(0).await.unwrap();
        b.renew(0).await.unwrap();
        open_x(&a_lead).await;
        // a stops renewing; b renews past a's expiry and takes x over.
        b.renew(9_000).await.unwrap();
        assert_eq!(
            b_lead.acquire_or_route("ns", "x", 11_000).await.unwrap(),
            led(2)
        );
        assert_eq!(
            a_lead.acquire_or_route("ns", "x", 11_000).await.unwrap(),
            Claim::Route {
                node: "b".into(),
                address: "b:1".into(),
                stale: false,
            }
        );
    });
}

#[test]
fn a_leader_advances_only_its_open_epoch() {
    block_on(async {
        let store = Bucket::memory("");
        let (a, a_lead) = node(&store, "a");
        a.renew(0).await.unwrap();
        open_x(&a_lead).await;
        // The next epoch recovers the one it left, and does not advance
        // until it opens.
        let next = a_lead.advance("ns", "x", 1).await.unwrap().unwrap();
        assert_eq!((next.epoch, next.recover), (2, Some(1)));
        assert!(a_lead.advance("ns", "x", 2).await.unwrap().is_none());
        assert!(a_lead.open("ns", "x", 2).await.unwrap());
        // A record changed since is not advanced over.
        vacate(&store).await;
        assert!(a_lead.advance("ns", "x", 2).await.unwrap().is_none());
    });
}

/// Clear the leader of `x`, as another writer might, under a cached read.
async fn vacate(store: &Bucket) {
    let bucket = store.at("cluster");
    let key = leader_key("ns", "x");
    let (body, _) = bucket.get(&key).await.unwrap().unwrap();
    let mut record: LeaderRecord = serde_json::from_slice(&body).unwrap();
    record.node = String::new();
    bucket
        .put(&key, serde_json::to_vec(&record).unwrap(), &[])
        .await
        .unwrap();
}

#[test]
fn concurrent_claims_open_exactly_one_epoch() {
    block_on(async {
        let store = Bucket::memory("");
        let nodes: Vec<_> = (0..8).map(|i| node(&store, &format!("n{i}"))).collect();
        for (registry, _) in &nodes {
            registry.renew(0).await.unwrap();
        }
        let claims = futures::future::join_all(
            nodes
                .iter()
                .map(|(_, lead)| lead.acquire_or_route("ns", "x", 0)),
        )
        .await;
        // A new object's claims all succeed; the conditional write that
        // opens the epoch has exactly one winner.
        assert!(claims.iter().all(|c| matches!(c, Ok(Claim::Led(_)))));
        let opens =
            futures::future::join_all(nodes.iter().map(|(_, lead)| lead.open("ns", "x", 1))).await;
        let leaders = opens.iter().filter(|o| matches!(o, Ok(true))).count();
        assert_eq!(leaders, 1);
    });
}

#[test]
fn a_takeover_recovers_the_last_epoch_that_opened() {
    block_on(async {
        let store = Bucket::memory("");
        let (a, a_lead) = node(&store, "a");
        let (b, b_lead) = node(&store, "b");
        let (c, c_lead) = node(&store, "c");
        for r in [&a, &b, &c] {
            r.renew(0).await.unwrap();
        }
        let Claim::Led(first) = a_lead.acquire_or_route("ns", "x", 0).await.unwrap() else {
            panic!("a should lead x")
        };
        assert_eq!(first.recover, Some(0));
        assert!(a_lead.open("ns", "x", 1).await.unwrap());
        // Only the claimant, at its epoch, opens.
        assert!(!b_lead.open("ns", "x", 1).await.unwrap());

        // a's lease runs out; b claims epoch 2 and dies before opening.
        b.renew(9_000).await.unwrap();
        c.renew(9_000).await.unwrap();
        let Claim::Led(second) = b_lead.acquire_or_route("ns", "x", 11_000).await.unwrap() else {
            panic!("b should lead x")
        };
        assert_eq!(second.recover, Some(1));

        // c takes over from b's unopened epoch: it still recovers epoch 1.
        c.renew(20_000).await.unwrap();
        let Claim::Led(third) = c_lead.acquire_or_route("ns", "x", 21_000).await.unwrap() else {
            panic!("c should lead x")
        };
        assert_eq!(third.epoch, 3);
        assert_eq!(third.recover, Some(1));
    });
}

#[test]
fn a_listed_leaders_route_is_used_and_refreshed_in_the_background() {
    block_on(async {
        let store = Bucket::memory("");
        let (a, a_lead) = node(&store, "a");
        let (b, b_lead) = node(&store, "b");
        a.renew(0).await.unwrap();
        b.renew(0).await.unwrap();
        b.peers(0).await.unwrap();
        open_x(&a_lead).await;
        let to_a = |stale| Claim::Route {
            node: "a".into(),
            address: "a:1".into(),
            stale,
        };
        let route = async |now| b_lead.acquire_or_route("ns", "x", now).await.unwrap();
        assert_eq!(route(1_000).await, to_a(false));
        // x loses its leader; b still routes to a until it refreshes.
        vacate(&store).await;
        assert_eq!(route(5_000).await, to_a(false));
        // The first use past the interval is stale, and only the first.
        assert_eq!(route(6_000).await, to_a(true));
        assert_eq!(route(6_001).await, to_a(false));
        // The refresh finds no leader, so b claims x.
        b_lead.refresh_route("ns", "x", 6_002).await.unwrap();
        assert_eq!(route(6_003).await, led(2));
    });
}

#[test]
fn a_route_ends_with_its_leaders_listed_lease() {
    block_on(async {
        let store = Bucket::memory("");
        let (a, a_lead) = node(&store, "a");
        let (b, b_lead) = node(&store, "b");
        a.renew(0).await.unwrap();
        b.renew(0).await.unwrap();
        b.peers(0).await.unwrap();
        open_x(&a_lead).await;
        b_lead.acquire_or_route("ns", "x", 1).await.unwrap();
        // a dies; b's route goes when a's listed lease ends.
        b.renew(9_000).await.unwrap();
        assert_eq!(
            b_lead.acquire_or_route("ns", "x", 11_000).await.unwrap(),
            led(2)
        );
        // Taking over drops b's cached route to a, so even if a's lease is
        // renewed and listed again, b still resolves x to itself.
        a.renew(11_000).await.unwrap();
        b.peers(11_000).await.unwrap();
        assert_eq!(
            b_lead.acquire_or_route("ns", "x", 11_001).await.unwrap(),
            led(2)
        );
    });
}

/// A bucket that returns an error while `fail` is set (`Error::Refused`
/// 500 when `refused`, else `Error::Http`).
struct Down {
    inner: Memory,
    fail: Rc<Cell<bool>>,
    refused: bool,
}

impl Down {
    fn up(&self) -> crate::Result<()> {
        if self.fail.get() {
            if self.refused {
                return Err(Error::Refused {
                    what: "LIST nodes/".into(),
                    status: 500,
                    code: "InternalError".into(),
                });
            }
            return Err(Error::Http("the bucket is out of reach".into()));
        }
        Ok(())
    }
}

#[async_trait::async_trait(?Send)]
impl Store for Down {
    async fn get(&self, key: &str, to: Option<&Path>) -> crate::Result<Option<(Vec<u8>, Version)>> {
        self.up()?;
        self.inner.get(key, to).await
    }

    async fn put(
        &self,
        key: &str,
        body: Payload,
        guard: Option<Guard>,
        metadata: &[(&str, String)],
    ) -> crate::Result<Option<Version>> {
        self.up()?;
        self.inner.put(key, body, guard, metadata).await
    }

    async fn list(&self, prefix: &str) -> crate::Result<Vec<Entry>> {
        self.up()?;
        self.inner.list(prefix).await
    }

    async fn delete(&self, key: &str) -> crate::Result<()> {
        self.up()?;
        self.inner.delete(key).await
    }
}

/// While no listing answers (transport error or HTTP 500 `Error::Refused`),
/// a leader's lease lapsing is no reason to read its record, which would
/// fail too: its route stands. Once one answers, the route ends with the
/// lease.
#[test]
fn a_route_stands_while_the_bucket_is_out_of_reach() {
    for refused in [false, true] {
        block_on(async {
            let down = Rc::new(Cell::new(false));
            let store = Bucket::new(
                Down {
                    inner: Memory::default(),
                    fail: Rc::clone(&down),
                    refused,
                },
                "",
            );
            let (a, a_lead) = node(&store, "a");
            let (b, b_lead) = node(&store, "b");
            a.renew(0).await.unwrap();
            b.renew(0).await.unwrap();
            b.peers(0).await.unwrap();
            open_x(&a_lead).await;
            let at_a = |c: Claim| matches!(c, Claim::Route { node, .. } if node == "a");
            assert!(at_a(b_lead.acquire_or_route("ns", "x", 1).await.unwrap()));
            down.set(true);
            assert!(b.peers(1).await.is_err());
            assert!(at_a(
                b_lead.acquire_or_route("ns", "x", 2 * TTL).await.unwrap()
            ));
            down.set(false);
            b.peers(2 * TTL).await.unwrap();
            assert_eq!(
                b_lead.acquire_or_route("ns", "x", 2 * TTL).await.unwrap(),
                led(2)
            );
        });
    }
}

/// A normal in-flight listing does not stall routes: if the bucket is up
/// and a leader's listed lease lapsed, a request reads the leader's record
/// and takes over rather than dialing the dead node.
#[test]
fn a_dead_leader_is_taken_over_while_a_listing_is_in_flight() {
    struct HoldList {
        inner: Memory,
        hold: Rc<Cell<bool>>,
        gate: Rc<tokio::sync::Notify>,
    }

    #[async_trait::async_trait(?Send)]
    impl Store for HoldList {
        async fn get(
            &self,
            key: &str,
            to: Option<&Path>,
        ) -> crate::Result<Option<(Vec<u8>, Version)>> {
            self.inner.get(key, to).await
        }

        async fn put(
            &self,
            key: &str,
            body: Payload,
            guard: Option<Guard>,
            metadata: &[(&str, String)],
        ) -> crate::Result<Option<Version>> {
            self.inner.put(key, body, guard, metadata).await
        }

        async fn list(&self, prefix: &str) -> crate::Result<Vec<Entry>> {
            if self.hold.get() {
                self.gate.notified().await;
            }
            self.inner.list(prefix).await
        }

        async fn delete(&self, key: &str) -> crate::Result<()> {
            self.inner.delete(key).await
        }
    }

    block_on(async {
        let hold = Rc::new(Cell::new(false));
        let gate = Rc::new(tokio::sync::Notify::new());
        let store = Bucket::new(
            HoldList {
                inner: Memory::default(),
                hold: Rc::clone(&hold),
                gate: Rc::clone(&gate),
            },
            "",
        );
        let (a, a_lead) = node(&store, "a");
        let (b, b_lead) = node(&store, "b");
        a.renew(0).await.unwrap();
        b.renew(0).await.unwrap();
        b.peers(0).await.unwrap();
        open_x(&a_lead).await;
        let at_a = |c: Claim| matches!(c, Claim::Route { node, .. } if node == "a");
        assert!(at_a(b_lead.acquire_or_route("ns", "x", 1).await.unwrap()));

        // Start a listing and pause it mid-flight while the bucket is up.
        hold.set(true);
        let listing = b.peers(2 * TTL);
        futures::pin_mut!(listing);
        assert!(futures::poll!(&mut listing).is_pending());
        assert!(!b.stalled());

        // a's lease expired while the listing is in flight: b must still
        // check a's record and take over immediately.
        assert_eq!(
            b_lead.acquire_or_route("ns", "x", 2 * TTL).await.unwrap(),
            led(2)
        );
        hold.set(false);
        gate.notify_waiters();
        listing.await.unwrap();
    });
}

/// One unparseable node record fails `peers` with a codec error, not a
/// bucket outage: it neither stalls routes nor leaves an earlier outage
/// marked stalled once the bucket answers again.
#[test]
fn a_corrupt_node_record_does_not_stall_routes() {
    block_on(async {
        let down = Rc::new(Cell::new(false));
        let store = Bucket::new(
            Down {
                inner: Memory::default(),
                fail: Rc::clone(&down),
                refused: false,
            },
            "",
        );
        let (a, a_lead) = node(&store, "a");
        let (b, b_lead) = node(&store, "b");
        a.renew(0).await.unwrap();
        b.renew(0).await.unwrap();
        b.peers(0).await.unwrap();
        open_x(&a_lead).await;
        let at_a = |c: Claim| matches!(c, Claim::Route { node, .. } if node == "a");
        assert!(at_a(b_lead.acquire_or_route("ns", "x", 1).await.unwrap()));

        // An outage stalls routes; once the bucket answers again, even with
        // a corrupt node record, the outage is over and routes expire.
        down.set(true);
        assert!(b.peers(1).await.is_err());
        assert!(b.stalled());
        down.set(false);
        store
            .at("cluster")
            .put("nodes/corrupt.json", b"not json".to_vec(), &[])
            .await
            .unwrap();
        assert!(matches!(b.peers(2).await, Err(Error::Codec(_))));
        assert!(!b.stalled());
        assert_eq!(
            b_lead.acquire_or_route("ns", "x", 2 * TTL).await.unwrap(),
            led(2)
        );
    });
}

/// Overlapping listings order `stalled` by start sequence: a stale failure
/// after a newer success does not stall routes, a newer failure stays
/// stalled when a stale listing succeeds, and a timeout stalls until a
/// later listing succeeds.
#[test]
fn overlapping_listings_order_stalled_by_start() {
    block_on(async {
        let down = Rc::new(Cell::new(false));
        let store = Bucket::new(
            Down {
                inner: Memory::default(),
                fail: Rc::clone(&down),
                refused: false,
            },
            "",
        );
        let (b, _) = node(&store, "b");
        b.renew(0).await.unwrap();

        // Older seq fails after a newer seq succeeded -> not stalled.
        let older = b.start_list();
        let newer = b.start_list();
        b.peers_seq(1, newer).await.unwrap();
        down.set(true);
        assert!(b.peers_seq(1, older).await.is_err());
        assert!(!b.stalled());

        // Newer seq fails, then older seq succeeds -> still stalled.
        let older = b.start_list();
        let newer = b.start_list();
        assert!(b.peers_seq(2, newer).await.is_err());
        assert!(b.stalled());
        down.set(false);
        b.peers_seq(2, older).await.unwrap();
        assert!(b.stalled());

        // A later listing succeeding clears stalled.
        b.peers(3).await.unwrap();
        assert!(!b.stalled());

        // A timeout sets stalled until a later listing succeeds.
        let seq = b.start_list();
        b.list_timed_out(seq);
        assert!(b.stalled());
        b.peers(4).await.unwrap();
        assert!(!b.stalled());
    });
}

#[test]
fn a_draining_leader_releases_its_object_to_the_next_claim() {
    block_on(async {
        let store = Bucket::memory("");
        let (a, a_lead) = node(&store, "a");
        let (b, b_lead) = node(&store, "b");
        a.renew(0).await.unwrap();
        b.renew(0).await.unwrap();
        open_x(&a_lead).await;
        a_lead.may_claim.set(false);
        // Its own object is to be handed off, not served.
        assert_eq!(
            a_lead.acquire_or_route("ns", "x", 1).await.unwrap(),
            Claim::Releasing(1)
        );
        // Only the epoch a holds is released.
        assert!(!a_lead.release("ns", "x", 2).await.unwrap());
        assert!(a_lead.release("ns", "x", 1).await.unwrap());
        assert!(!a_lead.release("ns", "x", 1).await.unwrap());
        // While a's lease still holds, b claims the next epoch, which
        // recovers a's.
        let Claim::Led(next) = b_lead.acquire_or_route("ns", "x", 2).await.unwrap() else {
            panic!("b should lead x")
        };
        assert_eq!((next.epoch, next.recover), (2, Some(1)));
    });
}

#[test]
fn a_draining_node_sends_an_object_nobody_leads_to_a_peer() {
    block_on(async {
        let store = Bucket::memory("");
        let (a, a_lead) = node(&store, "a");
        a.renew(0).await.unwrap();
        a.peers(0).await.unwrap();
        a_lead.may_claim.set(false);
        // With no peer to claim it, nothing can serve it.
        let claim = a_lead.acquire_or_route("ns", "x0", 1).await;
        assert!(matches!(claim, Err(Error::NotHere(_))), "{claim:?}");

        let peers: Vec<_> = ["b", "c"].iter().map(|n| node(&store, n)).collect();
        for (registry, _) in &peers {
            registry.renew(0).await.unwrap();
        }
        a.peers(1).await.unwrap();
        let mut routes = Vec::new();
        for i in 0..16 {
            let actor = format!("x{i}");
            let claim = a_lead.acquire_or_route("ns", &actor, 2).await.unwrap();
            // The same peer every time.
            assert_eq!(
                a_lead.acquire_or_route("ns", &actor, 2).await.unwrap(),
                claim
            );
            routes.push(claim);
        }
        for name in ["b", "c"] {
            let route = Claim::Route {
                node: name.into(),
                address: format!("{name}:1"),
                stale: false,
            };
            assert!(routes.contains(&route), "no object went to {name}");
        }
        // Nothing was claimed here; the peer a request goes to claims it.
        assert!(store.at("cluster").list("do/").await.unwrap().is_empty());
        let Claim::Route { node: peer, .. } = &routes[0] else {
            panic!("x0 should route to a peer")
        };
        let (_, lead) = &peers[usize::from(peer == "c")];
        assert_eq!(lead.acquire_or_route("ns", "x0", 3).await.unwrap(), led(1));
    });
}

fn route_to(node: &str) -> Claim {
    Claim::Route {
        node: node.into(),
        address: format!("{node}:1"),
        stale: false,
    }
}

#[test]
fn a_draining_node_routes_past_draining_and_refusing_peers() {
    block_on(async {
        let store = Bucket::memory("");
        let (a, a_lead) = node(&store, "a");
        let (b, _) = node(&store, "b");
        let (c, _) = node(&store, "c");
        for registry in [&a, &b, &c] {
            registry.renew(0).await.unwrap();
        }
        c.start_draining();
        c.renew(0).await.unwrap();
        a.peers(1).await.unwrap();
        a_lead.may_claim.set(false);
        // c drains too: every object goes to b.
        for i in 0..8 {
            let claim = a_lead.acquire_or_route("ns", &format!("x{i}"), 2).await;
            assert_eq!(claim.unwrap(), route_to("b"));
        }
        // b refused x0; with no other peer, it is asked again.
        a_lead.forget_route("ns", "x0", "b");
        let claim = a_lead.acquire_or_route("ns", "x0", 3).await;
        assert_eq!(claim.unwrap(), route_to("b"));
    });
}

#[test]
fn a_draining_node_sends_what_it_cannot_release_to_a_peer() {
    block_on(async {
        let store = Bucket::memory("");
        let (a, a_lead) = node(&store, "a");
        let (b, _) = node(&store, "b");
        a.renew(0).await.unwrap();
        b.renew(0).await.unwrap();
        a.peers(0).await.unwrap();
        open_x(&a_lead).await;
        assert_eq!(a_lead.acquire_or_route("ns", "y", 0).await.unwrap(), led(1));
        assert!(a_lead.open("ns", "y", 1).await.unwrap());
        a_lead.may_claim.set(false);
        for actor in ["x", "y"] {
            let claim = a_lead.acquire_or_route("ns", actor, 1).await;
            assert_eq!(claim.unwrap(), Claim::Releasing(1));
        }
        // One it failed to release, and all once it left, go to a peer.
        a_lead.abandon("ns", "x");
        assert_eq!(
            a_lead.acquire_or_route("ns", "x", 2).await.unwrap(),
            route_to("b")
        );
        a.deregister().await.unwrap();
        assert_eq!(
            a_lead.acquire_or_route("ns", "y", 2).await.unwrap(),
            route_to("b")
        );
    });
}

/// Handles on a memory store's faults: `Memory::unknown`,
/// `Memory::interloper`.
type Faults = (
    Rc<RefCell<Vec<String>>>,
    Rc<RefCell<Vec<(String, Vec<u8>)>>>,
);

/// A memory store and handles on its faults.
fn faulty() -> (Bucket, Faults) {
    let store = Memory::default();
    let faults = (store.unknown.clone(), store.interloper.clone());
    (Bucket::new(store, ""), faults)
}

/// The key of object `name`'s leader record in the store, as `node` lays it
/// out.
fn key_of(name: &str) -> String {
    format!("cluster/{}", leader_key("ns", name))
}

fn record(node: &str, epoch: u64, from: u64) -> LeaderRecord {
    LeaderRecord {
        node: node.into(),
        epoch,
        from,
    }
}

async fn record_of(store: &Bucket, name: &str) -> LeaderRecord {
    let (body, _) = store.get(&key_of(name)).await.unwrap().unwrap();
    serde_json::from_slice(&body).unwrap()
}

/// A write of the leader record whose outcome is unknown: landed, it is
/// this node's, and another writer's is not.
#[test]
fn a_claim_of_unknown_outcome_is_settled_by_reading_the_record() {
    block_on(async {
        let (store, (unknown, interloper)) = faulty();
        let (a, a_lead) = node(&store, "a");
        let (b, b_lead) = node(&store, "b");
        let (c, _) = node(&store, "c");
        a.renew(0).await.unwrap();
        for name in ["x", "y"] {
            assert_eq!(
                a_lead.acquire_or_route("ns", name, 0).await.unwrap(),
                led(1)
            );
            assert!(a_lead.open("ns", name, 1).await.unwrap());
        }
        // a's lease ran out at 10s.
        b.renew(11_000).await.unwrap();
        c.renew(11_000).await.unwrap();

        unknown.borrow_mut().push(key_of("x"));
        let claim = b_lead.acquire_or_route("ns", "x", 11_000).await;
        assert_eq!(claim.unwrap(), led(2));
        assert!(unknown.borrow().is_empty());
        // Settled as written: the claim keeps the version read back, which
        // the open guards on.
        assert!(b_lead.claimed.borrow().contains_key(&leader_key("ns", "x")));
        assert!(b_lead.open("ns", "x", 2).await.unwrap());
        assert_eq!(record_of(&store, "x").await, record("b", 2, 2));

        // c's claim lands first.
        let theirs = serde_json::to_vec(&record("c", 2, 1)).unwrap();
        interloper.borrow_mut().push((key_of("y"), theirs));
        unknown.borrow_mut().push(key_of("y"));
        let claim = b_lead.acquire_or_route("ns", "y", 11_000).await;
        assert_eq!(claim.unwrap(), route_to("c"));
        assert!(unknown.borrow().is_empty());
        assert_eq!(record_of(&store, "y").await, record("c", 2, 1));
    });
}

#[test]
fn an_open_of_unknown_outcome_is_settled_by_reading_the_record() {
    block_on(async {
        let (store, (unknown, interloper)) = faulty();
        let (a, a_lead) = node(&store, "a");
        a.renew(0).await.unwrap();
        assert_eq!(a_lead.acquire_or_route("ns", "x", 0).await.unwrap(), led(1));
        unknown.borrow_mut().push(key_of("x"));
        assert!(a_lead.open("ns", "x", 1).await.unwrap());
        assert_eq!(record_of(&store, "x").await, record("a", 1, 1));

        // b opened the new object first.
        assert_eq!(a_lead.acquire_or_route("ns", "y", 0).await.unwrap(), led(1));
        let theirs = serde_json::to_vec(&record("b", 1, 1)).unwrap();
        interloper.borrow_mut().push((key_of("y"), theirs));
        unknown.borrow_mut().push(key_of("y"));
        assert!(!a_lead.open("ns", "y", 1).await.unwrap());
        assert_eq!(record_of(&store, "y").await, record("b", 1, 1));
    });
}

#[test]
fn an_advance_of_unknown_outcome_is_settled_by_reading_the_record() {
    block_on(async {
        let (store, (unknown, interloper)) = faulty();
        let (a, a_lead) = node(&store, "a");
        a.renew(0).await.unwrap();
        for name in ["x", "y"] {
            assert_eq!(
                a_lead.acquire_or_route("ns", name, 0).await.unwrap(),
                led(1)
            );
            assert!(a_lead.open("ns", name, 1).await.unwrap());
        }
        unknown.borrow_mut().push(key_of("x"));
        let next = a_lead.advance("ns", "x", 1).await.unwrap();
        assert_eq!(
            next,
            Some(Led {
                epoch: 2,
                recover: Some(1),
            })
        );
        assert_eq!(record_of(&store, "x").await, record("a", 2, 1));

        let theirs = serde_json::to_vec(&record("b", 2, 1)).unwrap();
        interloper.borrow_mut().push((key_of("y"), theirs));
        unknown.borrow_mut().push(key_of("y"));
        assert_eq!(a_lead.advance("ns", "y", 1).await.unwrap(), None);
        assert_eq!(record_of(&store, "y").await, record("b", 2, 1));
    });
}

#[test]
fn a_release_of_unknown_outcome_is_settled_by_reading_the_record() {
    block_on(async {
        let (store, (unknown, interloper)) = faulty();
        let (a, a_lead) = node(&store, "a");
        a.renew(0).await.unwrap();
        for name in ["x", "y"] {
            assert_eq!(
                a_lead.acquire_or_route("ns", name, 0).await.unwrap(),
                led(1)
            );
            assert!(a_lead.open("ns", name, 1).await.unwrap());
        }
        unknown.borrow_mut().push(key_of("x"));
        assert!(a_lead.release("ns", "x", 1).await.unwrap());
        assert_eq!(record_of(&store, "x").await, record("", 1, 1));

        let theirs = serde_json::to_vec(&record("b", 2, 1)).unwrap();
        interloper.borrow_mut().push((key_of("y"), theirs));
        unknown.borrow_mut().push(key_of("y"));
        assert!(!a_lead.release("ns", "y", 1).await.unwrap());
        assert_eq!(record_of(&store, "y").await, record("b", 2, 1));
    });
}

/// How `Held` holds guarded writes of its key.
#[derive(Default)]
struct Hold {
    /// Guarded writes still to answer `Error::OutcomeUnknown` unapplied.
    writes: usize,
    /// Guarded writes after those still to fail unapplied, as a resend that
    /// times out does (`Error::Http`).
    fails: usize,
    /// Reads of the key until the first held copy lands; never if `None`.
    reads: Option<usize>,
    /// Another node's record, which lands just before the held copy.
    taken: Option<Vec<u8>>,
    /// The first held copy: its body and guard.
    copy: Option<(Vec<u8>, Guard)>,
}

/// A memory store that holds guarded writes of `key` as `hold` says: as
/// the client answers a write whose earlier copy the bucket is still
/// applying (R2's 409 to its resend). The copies after the first never
/// land; at most one copy of a write does.
struct Held {
    inner: Memory,
    key: String,
    hold: Rc<RefCell<Hold>>,
}

#[async_trait::async_trait(?Send)]
impl Store for Held {
    async fn get(&self, key: &str, to: Option<&Path>) -> crate::Result<Option<(Vec<u8>, Version)>> {
        let landing = if key == self.key {
            let mut hold = self.hold.borrow_mut();
            match hold.reads {
                Some(0) if hold.copy.is_some() => Some((hold.taken.take(), hold.copy.take())),
                Some(n) if hold.copy.is_some() => {
                    hold.reads = Some(n - 1);
                    None
                }
                _ => None,
            }
        } else {
            None
        };
        if let Some((taken, Some((body, guard)))) = landing {
            if let Some(taken) = taken {
                self.inner.put(key, bytes(&taken), None, &[]).await?;
            }
            self.inner.put(key, bytes(&body), Some(guard), &[]).await?;
        }
        self.inner.get(key, to).await
    }

    async fn put(
        &self,
        key: &str,
        body: Payload,
        guard: Option<Guard>,
        metadata: &[(&str, String)],
    ) -> crate::Result<Option<Version>> {
        if key == self.key
            && let Some(guard) = &guard
        {
            let mut hold = self.hold.borrow_mut();
            if hold.writes > 0 {
                hold.writes -= 1;
                if hold.copy.is_none() {
                    let Payload::Bytes(body) = body else {
                        panic!("a leader record from a file");
                    };
                    hold.copy = Some((body.to_vec(), guard.clone()));
                }
                return Err(Error::OutcomeUnknown(format!("PUT {key}: 409 (simulated)")));
            }
            if hold.fails > 0 {
                hold.fails -= 1;
                return Err(Error::Http(format!("PUT {key}: timed out (simulated)")));
            }
        }
        self.inner.put(key, body, guard, metadata).await
    }

    async fn list(&self, prefix: &str) -> crate::Result<Vec<Entry>> {
        self.inner.list(prefix).await
    }

    async fn delete(&self, key: &str) -> crate::Result<()> {
        self.inner.delete(key).await
    }
}

fn bytes(body: &[u8]) -> Payload {
    Payload::Bytes(bytes::Bytes::copy_from_slice(body))
}

/// A store that holds leader record `x`'s guarded writes, and a handle on
/// how.
fn held() -> (Bucket, Rc<RefCell<Hold>>) {
    let hold = Rc::new(RefCell::new(Hold::default()));
    let store = Held {
        inner: Memory::default(),
        key: key_of("x"),
        hold: hold.clone(),
    };
    (Bucket::new(store, ""), hold)
}

/// `node`, waiting little to write again (`Registry::pause_when_contended`).
fn hasty_node(store: &Bucket, name: &str) -> (Rc<Registry>, Leadership) {
    let bucket = store.at("cluster");
    let registry = Registry::new(bucket.clone(), name, &format!("{name}:1"), TTL)
        .contended_pause(Duration::from_millis(1));
    let registry = Rc::new(registry);
    (registry.clone(), Leadership::new(bucket, registry))
}

fn tokio_block_on<F: std::future::Future>(future: F) -> F::Output {
    let runtime = tokio::runtime::Builder::new_current_thread()
        .enable_time()
        .build()
        .unwrap();
    runtime.block_on(future)
}

/// A takeover whose write stays unsettled through every write of it, or
/// whose write sent again fails, reads the record again: the copy that
/// landed meanwhile is the claim; with none, the claim writes again; with
/// another node's claim there first, it routes there.
#[test]
fn a_claim_held_past_its_settling_writes_reads_the_record_again() {
    let theirs = serde_json::to_vec(&record("c", 2, 1)).unwrap();
    let ours = || {
        Claim::Led(Led {
            epoch: 2,
            recover: Some(1),
        })
    };
    let settle = SETTLE_WRITES as usize;
    // Writes held, writes failed after them, reads until the held copy
    // lands, another node's claim before it, and the outcome.
    let cases = [
        (settle, 0, Some(settle), None, ours(), record("b", 2, 1)),
        (settle, 0, None, None, ours(), record("b", 2, 1)),
        (
            settle,
            0,
            Some(settle),
            Some(theirs),
            route_to("c"),
            record("c", 2, 1),
        ),
        (1, 1, Some(1), None, ours(), record("b", 2, 1)),
        (1, 1, None, None, ours(), record("b", 2, 1)),
    ];
    for (writes, fails, reads, taken, claim, holds) in cases {
        tokio_block_on(async {
            let (store, hold) = held();
            let (a, a_lead) = hasty_node(&store, "a");
            let (b, b_lead) = hasty_node(&store, "b");
            let (c, _) = hasty_node(&store, "c");
            a.renew(0).await.unwrap();
            open_x(&a_lead).await;
            // a's lease ran out at 10s.
            b.renew(11_000).await.unwrap();
            c.renew(11_000).await.unwrap();
            let case = format!("writes {writes}, fails {fails}, reads {reads:?}");
            *hold.borrow_mut() = Hold {
                writes,
                fails,
                reads,
                taken,
                copy: None,
            };
            let claimed = b_lead.acquire_or_route("ns", "x", 11_000).await;
            assert_eq!(claimed.unwrap(), claim, "{case}");
            assert_eq!(record_of(&store, "x").await, holds, "{case}");
        });
    }
}

/// An open, advance or release whose write stays unsettled answers as
/// refused, and the next claim reads the copy that landed meanwhile.
#[test]
fn a_record_write_held_past_its_settling_writes_answers_as_refused() {
    tokio_block_on(async {
        let (store, hold) = held();
        let (a, a_lead) = hasty_node(&store, "a");
        a.renew(0).await.unwrap();
        let arm = || {
            *hold.borrow_mut() = Hold {
                writes: SETTLE_WRITES as usize,
                reads: Some(SETTLE_WRITES as usize),
                ..Hold::default()
            };
        };
        let claim = a_lead.acquire_or_route("ns", "x", 0).await;
        assert_eq!(claim.unwrap(), led(1));
        arm();
        assert!(!a_lead.open("ns", "x", 1).await.unwrap());
        let claim = a_lead.acquire_or_route("ns", "x", 0).await.unwrap();
        let opened = Led {
            epoch: 1,
            recover: None,
        };
        assert_eq!(claim, Claim::Led(opened));

        arm();
        assert_eq!(a_lead.advance("ns", "x", 1).await.unwrap(), None);
        let claim = a_lead.acquire_or_route("ns", "x", 0).await.unwrap();
        let advanced = Led {
            epoch: 2,
            recover: Some(1),
        };
        assert_eq!(claim, Claim::Led(advanced));
        assert!(a_lead.open("ns", "x", 2).await.unwrap());

        arm();
        assert!(!a_lead.release("ns", "x", 2).await.unwrap());
        assert_eq!(record_of(&store, "x").await, record("", 2, 2));
    });
}

#[test]
fn led_elsewhere_checks_without_claiming() {
    block_on(async {
        let store = Bucket::memory("");
        let (a, a_lead) = node(&store, "a");
        let (b, b_lead) = node(&store, "b");
        a.renew(0).await.unwrap();
        b.renew(0).await.unwrap();

        // Cold object: neither node leads it, and probing writes no leader record.
        assert!(!a_lead.led_elsewhere("ns", "cold", 0).await.unwrap());
        assert!(
            store
                .at("cluster")
                .get(&leader_key("ns", "cold"))
                .await
                .unwrap()
                .is_none()
        );

        // Once b claims and opens the object, a sees it led elsewhere and b does not.
        assert_eq!(
            b_lead.acquire_or_route("ns", "cold", 0).await.unwrap(),
            led(1)
        );
        assert!(b_lead.open("ns", "cold", 1).await.unwrap());
        assert!(a_lead.led_elsewhere("ns", "cold", 0).await.unwrap());
        assert!(!b_lead.led_elsewhere("ns", "cold", 0).await.unwrap());

        // After b releases it, neither node sees it led elsewhere.
        assert!(b_lead.release("ns", "cold", 1).await.unwrap());
        assert!(!a_lead.led_elsewhere("ns", "cold", 0).await.unwrap());
    });
}

#[test]
fn inspect_leader_reads_without_claiming_and_reflects_draining_release_and_expiry() {
    block_on(async {
        let store = Bucket::memory("");
        let (a, a_lead) = node(&store, "a");
        let (b, b_lead) = node(&store, "b");
        a.renew(0).await.unwrap();
        b.renew(0).await.unwrap();

        let ns = crate::SYSTEM_ALARMS_NAMESPACE;
        let actor = crate::SYSTEM_ALARMS_ACTOR;
        assert_eq!(crate::object_prefix(ns, actor), "system/alarms");

        // Absent record returns None and does not create leader.json.
        assert_eq!(a_lead.inspect_leader(ns, actor, 0).await.unwrap(), None);
        assert!(
            store
                .at("cluster")
                .get("system/alarms/leader.json")
                .await
                .unwrap()
                .is_none()
        );

        // A fresh claim does not write leader.json until open(); once b opens,
        // both a and b see b as live non-draining opened leader.
        assert_eq!(b_lead.acquire_or_route(ns, actor, 0).await.unwrap(), led(1));
        assert_eq!(a_lead.inspect_leader(ns, actor, 0).await.unwrap(), None);
        assert!(b_lead.open(ns, actor, 1).await.unwrap());
        let expected = LeaderInfo {
            node: "b".into(),
            address: "b:1".into(),
            epoch: 1,
            draining: false,
            opened: true,
        };
        assert_eq!(
            a_lead.inspect_leader(ns, actor, 0).await.unwrap(),
            Some(expected.clone())
        );
        assert_eq!(
            b_lead.inspect_leader(ns, actor, 0).await.unwrap(),
            Some(expected)
        );

        // Once b marks itself draining and renews, inspect_leader reports draining = true.
        b.start_draining();
        b.renew(1_000).await.unwrap();
        a.peers(1_000).await.unwrap();
        assert_eq!(
            a_lead.inspect_leader(ns, actor, 1_000).await.unwrap(),
            Some(LeaderInfo {
                node: "b".into(),
                address: "b:1".into(),
                epoch: 1,
                draining: true,
                opened: true,
            })
        );

        // Once b releases, inspect_leader returns None.
        assert!(b_lead.release(ns, actor, 1).await.unwrap());
        assert_eq!(a_lead.inspect_leader(ns, actor, 1_000).await.unwrap(), None);

        // Claim by a (takeover writes leader.json with from < epoch until open()).
        assert_eq!(
            a_lead.acquire_or_route(ns, actor, 1_000).await.unwrap(),
            Claim::Led(Led {
                epoch: 2,
                recover: Some(1),
            })
        );
        assert_eq!(
            b_lead.inspect_leader(ns, actor, 1_000).await.unwrap(),
            Some(LeaderInfo {
                node: "a".into(),
                address: "a:1".into(),
                epoch: 2,
                draining: false,
                opened: false,
            })
        );
        assert!(a_lead.open(ns, actor, 2).await.unwrap());
        assert_eq!(
            b_lead.inspect_leader(ns, actor, 1_000).await.unwrap(),
            Some(LeaderInfo {
                node: "a".into(),
                address: "a:1".into(),
                epoch: 2,
                draining: false,
                opened: true,
            })
        );
        // Expire a's lease: inspect_leader from b returns None.
        assert_eq!(
            b_lead.inspect_leader(ns, actor, 50_000).await.unwrap(),
            None
        );
    });
}
