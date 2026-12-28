// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

use std::cell::Cell;
use std::cell::RefCell;
use std::collections::HashMap;
use std::collections::HashSet;
use std::rc::Rc;

use serde::Deserialize;
use serde::Serialize;

use crate::Bucket;
use crate::Error;
use crate::Guard;
use crate::Registry;
use crate::Result;
use crate::Version;
use crate::registry::NodeRecord;

/// One Durable Object's record in `do/<namespace>/<actor>/leader.json`, the only
/// authority for who leads it and whose log holds its latest commits.
///
/// A write of the record whose outcome is unknown is settled by reading it
/// back (`Bucket::put_if_settled`): a record that holds the bytes written
/// says what the write meant, whoever wrote them. Only this instance writes
/// those bytes: each of its writes names it, or, a release, the epoch only
/// it led, and an object's epochs only go up. Two of its writes may put
/// the same bytes under the same guard, as concurrent claims here do; one
/// lands, and both read back the same. Each write changes the record it
/// guards on, as `put_if_settled` requires.
#[derive(Clone, Debug, Default, PartialEq, Eq, Serialize, Deserialize)]
struct LeaderRecord {
    /// The leading instance (`NodeRecord::node`); empty for none.
    node: String,
    /// The leader's epoch: its session of the log.
    epoch: u64,
    /// The last epoch that opened. A claim writes the next `epoch` and
    /// copies `from` from the record it replaced; the opening write sets it
    /// to `epoch`. So an epoch is recovering while `from != epoch`, and
    /// recovers `from`'s log (none when 0).
    from: u64,
}

impl LeaderRecord {
    /// `node`'s claim on the next epoch. A claimant that died mid-recovery
    /// leaves `from` unchanged.
    fn successor(&self, node: &str) -> Self {
        Self {
            node: node.to_owned(),
            epoch: self.epoch + 1,
            from: self.from,
        }
    }

    fn led(self) -> Led {
        Led {
            recover: (self.from != self.epoch).then_some(self.from),
            epoch: self.epoch,
        }
    }
}

/// This instance's claim on an object.
#[derive(Debug, PartialEq, Eq)]
pub struct Led {
    pub epoch: u64,
    /// The epoch whose log a new leader recovers (0: none). `None` when this
    /// instance already opened the epoch.
    pub recover: Option<u64>,
}

/// Read-only view of an object's current live leader from `leader.json`.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct LeaderInfo {
    pub node: String,
    pub address: String,
    pub epoch: u64,
    pub draining: bool,
    /// `true` once the claimant finished opening `epoch` (`from == epoch`).
    pub opened: bool,
}

/// Who serves an object.
#[derive(Debug, PartialEq, Eq)]
pub enum Claim {
    Led(Led),
    /// A live peer leads it; send the request there. A `stale` route is
    /// still used, and the caller refreshes it in the background.
    Route {
        node: String,
        address: String,
        stale: bool,
    },
    /// This instance leads it at this epoch but drains: it hands the object
    /// off (`release`), and the request goes on to whoever claims it.
    Releasing(u64),
}

/// Claims, routes and releases Durable Objects through their leader records.
pub struct Leadership {
    bucket: Bucket,
    registry: Rc<Registry>,
    /// Whether this instance may claim objects: off once it drains.
    pub may_claim: Cell<bool>,
    /// Where each routed object's leader was, and when that was read.
    routes: RefCell<HashMap<String, Route>>,
    /// The peer each object's last route led to, which answered that it
    /// does not serve the object (`forget_route`): until a claim of the
    /// object succeeds, a route there is not used, and the claim reads that
    /// peer's own record, not the listing.
    refused: RefCell<HashMap<String, String>>,
    /// The record each claim wrote, and the guard that it is still the
    /// current one, so `open` changes it without reading it back. A claim
    /// of an object with no record writes nothing: `open` creates the
    /// record, open, in one conditional write, as celld claims a new cell.
    claimed: RefCell<HashMap<String, (LeaderRecord, Guard)>>,
    /// Objects this draining instance leads but failed to release: like the
    /// rest once it left, they go to whoever claims them.
    abandoned: RefCell<HashSet<String>>,
}

struct Route {
    node: String,
    address: String,
    read_ms: u64,
}

/// How old a route gets before a use of it also rereads the leader record.
/// A route is used while its node is in the registry listing — or while
/// listings fail to reach the bucket (`Registry::stalled`), until a later
/// listing answers — as celld does: rereading on the request path put a
/// bucket read on one request in every interval, and dropping the route at
/// a time limit does nothing a dead leader's lease does not already do. A
/// route to a live former leader costs a hop, which that leader routes on.
const ROUTE_REFRESH_MS: u64 = 5_000;

/// How many times a claim retries when another instance keeps winning.
const ATTEMPTS: usize = 8;

fn draining(key: &str) -> Error {
    Error::NotHere(format!("{key}: this node is draining"))
}

fn leader_key(namespace: &str, actor: &str) -> String {
    format!("{}/leader.json", crate::object_prefix(namespace, actor))
}

impl Leadership {
    pub fn new(bucket: Bucket, registry: Rc<Registry>) -> Self {
        Self {
            bucket,
            registry,
            may_claim: Cell::new(true),
            routes: RefCell::new(HashMap::new()),
            refused: RefCell::new(HashMap::new()),
            claimed: RefCell::new(HashMap::new()),
            abandoned: RefCell::new(HashSet::new()),
        }
    }

    fn can_claim(&self) -> bool {
        self.may_claim.get() && !self.registry.is_draining()
    }

    /// Forgets that `node` serves the object, after it answered that it does
    /// not. The route there goes, and the next claim reads the leader record
    /// and, if that still names `node`, `node`'s own record: the listing may
    /// predate its drain.
    pub fn forget_route(&self, namespace: &str, actor: &str, node: &str) {
        let key = leader_key(namespace, actor);
        let mut routes = self.routes.borrow_mut();
        if routes.get(&key).is_some_and(|route| route.node == node) {
            routes.remove(&key);
        }
        self.refused.borrow_mut().insert(key, node.to_owned());
    }

    /// Lead the object, or learn which live peer does. A record with no leader,
    /// or one naming an instance whose lease expired, is taken over with the
    /// next epoch; the conditional write makes exactly one claimant win.
    pub async fn acquire_or_route(
        &self,
        namespace: &str,
        actor: &str,
        now_ms: u64,
    ) -> Result<Claim> {
        let key = leader_key(namespace, actor);
        let refused = self.refused.borrow().get(&key).cloned();
        if let Some(node) = &refused {
            // Put back since by a concurrent claim or a refresh.
            let mut routes = self.routes.borrow_mut();
            if routes.get(&key).is_some_and(|route| &route.node == node) {
                routes.remove(&key);
            }
        }
        let claim = self.claim(key.clone(), refused.as_deref(), now_ms).await;
        // Led here: a route cached before the claim must not outlive it if
        // its previous node is listed live again.
        if let Ok(Claim::Led(_)) = &claim {
            self.routes.borrow_mut().remove(&key);
        }
        if claim.is_ok() && self.refused.borrow().get(&key) == refused.as_ref() {
            self.refused.borrow_mut().remove(&key);
        }
        claim
    }

    async fn claim(&self, key: String, refused: Option<&str>, now_ms: u64) -> Result<Claim> {
        let me = self.registry.node();
        // A route whose node a stale listing no longer shows: its own record
        // decides, not the object's. With the bucket out of reach, the route
        // stands: nobody can take the object over without the bucket, and its
        // leader decides itself whether it serves.
        let stalled = self.registry.stalled();
        let unlisted = self.routes.borrow().get(&key).map(|r| r.node.clone());
        if let Some(node) = unlisted
            && !stalled
            && !self.registry.listed_live(&node, now_ms)
        {
            self.registry.live(&node, now_ms).await?;
        }
        if let Some(route) = self.routes.borrow_mut().get_mut(&key)
            && (stalled || self.registry.listed_live(&route.node, now_ms))
        {
            // One refresh per interval: the first use past it takes it.
            let stale = now_ms >= route.read_ms + ROUTE_REFRESH_MS;
            if stale {
                route.read_ms = now_ms;
            }
            return Ok(Claim::Route {
                node: route.node.clone(),
                address: route.address.clone(),
                stale,
            });
        }
        for _ in 0..ATTEMPTS {
            let (previous, guard) = match self.bucket.get(&key).await? {
                None => (LeaderRecord::default(), Guard::Absent),
                Some((body, version)) => {
                    let record: LeaderRecord = serde_json::from_slice(&body)?;
                    if record.node == me && self.can_claim() {
                        return Ok(Claim::Led(record.led()));
                    }
                    // A draining node lets its objects go, its own too. One
                    // it failed to let go, or any once it left, it serves no
                    // more: whoever claims it next takes it over.
                    let let_go = self.registry.left() || self.abandoned.borrow().contains(&key);
                    if record.node == me && !let_go {
                        return Ok(Claim::Releasing(record.epoch));
                    }
                    let peer = if record.node.is_empty() || record.node == me {
                        None
                    } else if refused == Some(record.node.as_str()) {
                        self.registry.live_now(&record.node, now_ms).await?
                    } else {
                        self.registry.live(&record.node, now_ms).await?
                    };
                    if let Some(peer) = peer {
                        // An earlier process at our address, restarted
                        // before its lease ran out: a route there loops back
                        // here. Its lease, not a route, ends this.
                        if peer.address == self.registry.advertise() {
                            return Err(Error::NotHere(format!(
                                "{key}: led by this address's previous instance"
                            )));
                        }
                        return Ok(self.route(key, peer, now_ms));
                    }
                    (record, Guard::Match(version))
                }
            };
            // No live instance leads it, and a draining one claims nothing:
            // a peer does.
            if !self.can_claim() {
                return self.successor(&key, refused, now_ms).await;
            }
            let record = previous.successor(me);
            // A new object opens at its claim, where a loser still routes
            // (`open_fresh`).
            let fresh = matches!(guard, Guard::Absent);
            let written = if fresh {
                Some(Guard::Absent)
            } else {
                let version = self.write_record(&key, &record, guard).await?;
                version.map(Guard::Match)
            };
            // Draining may have started during the write: the object it
            // claimed is let go like the others this node leads.
            if !self.can_claim() && written.is_some() {
                return Ok(Claim::Releasing(record.epoch));
            }
            if let Some(guard) = written {
                self.claimed
                    .borrow_mut()
                    .insert(key, (record.clone(), guard));
                return Ok(Claim::Led(record.led()));
            }
        }
        Err(Error::Contended(key))
    }

    /// Where a draining instance sends a request for an object no live
    /// instance leads: the serving peer that `handoff::successor` picks,
    /// which claims it. Not cached: the peer may lose the claim to another.
    /// A peer that `refused` it, or could not be reached, is passed over
    /// while there is another, and its own record read, which drops it from
    /// the listing if it died. A listing that names no peer is read again,
    /// as it may predate them.
    async fn successor(&self, key: &str, refused: Option<&str>, now_ms: u64) -> Result<Claim> {
        if let Some(node) = refused {
            self.registry.live_now(node, now_ms).await?;
        }
        let mut pick = self.pick_successor(key, refused, now_ms);
        if pick.is_none() {
            self.registry.peers(now_ms).await?;
            pick = self.pick_successor(key, refused, now_ms);
        }
        // The only peer left may have refused for what it knew then.
        let pick = pick.or_else(|| self.pick_successor(key, None, now_ms));
        let (node, address) = pick.ok_or_else(|| draining(key))?;
        Ok(Claim::Route {
            node,
            address,
            stale: false,
        })
    }

    fn pick_successor(
        &self,
        key: &str,
        refused: Option<&str>,
        now_ms: u64,
    ) -> Option<(String, String)> {
        let me = self.registry.node();
        let serving = self.registry.serving_nodes(now_ms);
        let peers = serving
            .iter()
            .map(String::as_str)
            .filter(|node| *node != me && Some(*node) != refused);
        let node = cluster_logic::handoff::successor(key, peers)?;
        Some((node.to_owned(), self.registry.address(node)?))
    }

    /// Gives up on releasing an object this draining instance leads: requests
    /// for it go to whoever claims it, as once this instance left.
    pub fn abandon(&self, namespace: &str, actor: &str) {
        self.abandoned
            .borrow_mut()
            .insert(leader_key(namespace, actor));
    }

    /// Hand off an object this instance leads at `epoch` and no longer
    /// writes: the record keeps its epochs and names no leader, so the next
    /// claim anywhere takes the object over, recovering this epoch's log
    /// at the next. Answers whether the record still named this leader.
    pub async fn release(&self, namespace: &str, actor: &str, epoch: u64) -> Result<bool> {
        let key = leader_key(namespace, actor);
        self.claimed.borrow_mut().remove(&key);
        let Some((body, version)) = self.bucket.get(&key).await? else {
            return Ok(false);
        };
        let record: LeaderRecord = serde_json::from_slice(&body)?;
        if record.node != self.registry.node() || record.epoch != epoch {
            return Ok(false);
        }
        let released = LeaderRecord {
            node: String::new(),
            ..record
        };
        let written = self
            .write_record(&key, &released, Guard::Match(version))
            .await?;
        Ok(written.is_some())
    }

    fn route(&self, key: String, peer: NodeRecord, now_ms: u64) -> Claim {
        let claim = Claim::Route {
            node: peer.node.clone(),
            address: peer.address.clone(),
            stale: false,
        };
        let route = Route {
            node: peer.node,
            address: peer.address,
            read_ms: now_ms,
        };
        self.routes.borrow_mut().insert(key, route);
        claim
    }

    /// Which live peer, if any, currently leads `key` in the bucket, without claiming.
    async fn remote_leader(&self, key: &str, now_ms: u64) -> Result<Option<NodeRecord>> {
        let node = match self.bucket.get(key).await? {
            Some((body, _)) => serde_json::from_slice::<LeaderRecord>(&body)?.node,
            None => return Ok(None),
        };
        if node.is_empty() || node == self.registry.node() {
            return Ok(None);
        }
        self.registry.live(&node, now_ms).await
    }

    /// Whether a live peer currently leads `(namespace, actor)` in the bucket, without claiming.
    pub async fn led_elsewhere(&self, namespace: &str, actor: &str, now_ms: u64) -> Result<bool> {
        let key = leader_key(namespace, actor);
        Ok(self.remote_leader(&key, now_ms).await?.is_some())
    }

    /// Read-only inspection of `(namespace, actor)`'s current live leader without claiming it.
    ///
    /// Returns `None` when no record exists, when the leader released it (`node == ""`), or when
    /// the named leader's lease has expired.
    pub async fn inspect_leader(
        &self,
        namespace: &str,
        actor: &str,
        now_ms: u64,
    ) -> Result<Option<LeaderInfo>> {
        let key = leader_key(namespace, actor);
        let Some((body, _)) = self.bucket.get(&key).await? else {
            return Ok(None);
        };
        let record: LeaderRecord = serde_json::from_slice(&body)?;
        if record.node.is_empty() {
            return Ok(None);
        }
        let opened = record.from == record.epoch;
        if record.node == self.registry.node() {
            if self.registry.left() {
                return Ok(None);
            }
            return Ok(Some(LeaderInfo {
                node: record.node,
                address: self.registry.advertise().to_owned(),
                epoch: record.epoch,
                draining: self.registry.is_draining(),
                opened,
            }));
        }
        let Some(peer) = self.registry.live(&record.node, now_ms).await? else {
            return Ok(None);
        };
        Ok(Some(LeaderInfo {
            node: peer.node,
            address: peer.address,
            epoch: record.epoch,
            draining: peer.draining,
            opened,
        }))
    }

    /// Reread a stale route's leader record. The route goes if no live peer
    /// leads the object any more; the next request then claims or routes.
    pub async fn refresh_route(&self, namespace: &str, actor: &str, now_ms: u64) -> Result<()> {
        let key = leader_key(namespace, actor);
        match self.remote_leader(&key, now_ms).await? {
            Some(peer) => drop(self.route(key, peer, now_ms)),
            None => drop(self.routes.borrow_mut().remove(&key)),
        }
        Ok(())
    }

    /// Open the epoch this instance claimed and recovered. Answers whether
    /// the record still named this claim; if not, the epoch never opens.
    pub async fn open(&self, namespace: &str, actor: &str, epoch: u64) -> Result<bool> {
        let key = leader_key(namespace, actor);
        let claimed = self.claimed.borrow_mut().remove(&key);
        let (mut record, guard) = if let Some(claimed) = claimed {
            claimed
        } else {
            let Some((body, version)) = self.bucket.get(&key).await? else {
                return Ok(false);
            };
            (serde_json::from_slice(&body)?, Guard::Match(version))
        };
        if record.node != self.registry.node() || record.epoch != epoch || record.from == epoch {
            return Ok(false);
        }
        record.from = epoch;
        Ok(self.write_record(&key, &record, guard).await?.is_some())
    }

    /// Move this instance's open epoch to the next, which recovers the one
    /// it leaves like any other. `None` when the record no longer names this
    /// open epoch.
    pub async fn advance(&self, namespace: &str, actor: &str, epoch: u64) -> Result<Option<Led>> {
        let key = leader_key(namespace, actor);
        let Some((body, version)) = self.bucket.get(&key).await? else {
            return Ok(None);
        };
        let previous: LeaderRecord = serde_json::from_slice(&body)?;
        if previous.node != self.registry.node()
            || previous.epoch != epoch
            || previous.from != epoch
        {
            return Ok(None);
        }
        let record = previous.successor(&previous.node);
        let Some(version) = self
            .write_record(&key, &record, Guard::Match(version))
            .await?
        else {
            return Ok(None);
        };
        self.claimed
            .borrow_mut()
            .insert(key, (record.clone(), Guard::Match(version)));
        Ok(Some(record.led()))
    }

    /// Write `record` at `key` under `guard` (`Bucket::put_if_settled`). A
    /// write that `put_if_settled` leaves unsettled answers as refused, as
    /// one refused outright does: every caller answers a refusal by
    /// reading the record again, or leaves that to the next claim, which
    /// finds the write if a copy of it landed since. A copy lands only
    /// under `guard`, so before any other write of the record.
    async fn write_record(
        &self,
        key: &str,
        record: &LeaderRecord,
        guard: Guard,
    ) -> Result<Option<Version>> {
        let body = serde_json::to_vec(record)?;
        let pause = self.registry.pause_when_contended();
        match self.bucket.put_if_settled(key, body, guard, pause).await {
            Err(Error::OutcomeUnknown(_)) => Ok(None),
            written => written,
        }
    }

    /// The epoch leader.json names now: the re-read after a bucket upload that
    /// makes the upload an acknowledgement (spec: `TierAck`).
    pub async fn current_epoch(&self, namespace: &str, actor: &str) -> Result<Option<u64>> {
        Ok(
            match self.bucket.get(&leader_key(namespace, actor)).await? {
                None => None,
                Some((body, _)) => Some(serde_json::from_slice::<LeaderRecord>(&body)?.epoch),
            },
        )
    }
}

#[cfg(test)]
#[path = "leadership-test.rs"]
mod tests;
