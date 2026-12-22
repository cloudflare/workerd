// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

//! A simulation of one object served by a cluster's nodes over a bucket
//! whose every call may fail, before or after it applies. Requests write
//! the object's root and facet databases as `SQLite` does and commit;
//! facets are created, deleted, reset and cloned; nodes tier, evict, crash
//! and outlive their leases, and others take the object over. Whatever a
//! seed does:
//!
//! - an epoch inherits every lane as of one point of the epoch it
//!   recovers, at or past that epoch's last acknowledged commit;
//! - no commit is acknowledged once leader.json names a later epoch;
//! - once faults stop, the object is taken over again.
//!
//! The WAL frames are written by hand, as `capture-test.rs` writes them;
//! `log_tests.rs` checks those write patterns against SQLite itself.

use std::cell::RefCell;
use std::collections::BTreeMap;
use std::path::PathBuf;
use std::rc::Rc;

use cluster_logic::lease::Timing;

use crate::Cluster;
use crate::Layout;
use crate::Removal;
use crate::Route;
use crate::cluster::Setup;
use crate::dst::Harness;
use crate::dst::Rng;
use crate::dst::Store;
use crate::log::DB;
use crate::log::facet_prefix;

const NS: &str = "ns";
const ACTOR: &str = "o";
const LEASE: u64 = 10;
const PAGE: usize = 512;
const NAMES: [&str; 3] = ["a", "b", "%"];

/// Every database's contents by lane.
type Lanes = BTreeMap<String, Vec<u8>>;

/// One open database: its file, and the committed frames of its WAL since
/// the last checkpoint.
struct Db {
    path: PathBuf,
    file: Vec<u8>,
    wal: Vec<(u32, Vec<u8>)>,
    pages: u32,
    /// Where the next WAL write goes; 0 before the WAL header.
    offset: u64,
}

impl Db {
    /// A new database: `SQLite` writes its first page to the file.
    fn new(path: PathBuf, rng: &mut Rng) -> Self {
        Self::open(path, page(rng))
    }

    fn open(path: PathBuf, file: Vec<u8>) -> Self {
        std::fs::write(&path, &file).unwrap();
        let pages = (file.len() / PAGE) as u32;
        Self {
            path,
            file,
            wal: Vec::new(),
            pages,
            offset: 0,
        }
    }

    /// What a connection reads.
    fn state(&self) -> Vec<u8> {
        let mut db = self.file.clone();
        for (number, data) in &self.wal {
            let at = (*number as usize - 1) * PAGE;
            if db.len() < at + PAGE {
                db.resize(at + PAGE, 0);
            }
            db[at..at + PAGE].copy_from_slice(data);
        }
        db.resize(self.pages as usize * PAGE, 0);
        db
    }

    /// The WAL folded into the file, as a checkpoint or the last
    /// connection's close leaves it.
    fn checkpoint(&mut self) {
        self.file = self.state();
        self.wal.clear();
        self.offset = 0;
        std::fs::write(&self.path, &self.file).unwrap();
    }

    /// One transaction, its frames reported as `SQLite` writes them.
    fn commit(&mut self, cluster: &Cluster, rng: &mut Rng) {
        let old = self.pages;
        let pages = match rng.below(10) {
            0 => old.saturating_sub(1).max(1),
            1..4 => old + 1,
            _ => old,
        };
        let mut written = Vec::new();
        if pages > old {
            written.push((pages, page(rng)));
        }
        for _ in 0..=rng.below(2) {
            written.push((1 + rng.below(pages as usize) as u32, page(rng)));
        }
        let wal = format!("{}-wal", self.path.display());
        let fresh = self.offset == 0;
        let mut write = |data: &[u8]| {
            cluster.wal_write(NS, &wal, self.offset, data);
            self.offset += data.len() as u64;
        };
        if fresh {
            let mut header = vec![0; 32];
            header[8..12].copy_from_slice(&(PAGE as u32).to_be_bytes());
            write(&header);
        }
        for (k, (number, data)) in written.iter().enumerate() {
            let mut header = vec![0; 24];
            header[0..4].copy_from_slice(&number.to_be_bytes());
            let size = if k + 1 == written.len() { pages } else { 0 };
            header[4..8].copy_from_slice(&size.to_be_bytes());
            write(&[header, data.clone()].concat());
        }
        self.wal.extend(written);
        self.wal.retain(|(n, _)| *n <= pages);
        self.file.truncate(pages as usize * PAGE);
        self.pages = pages;
    }
}

fn page(rng: &mut Rng) -> Vec<u8> {
    vec![rng.next() as u8; PAGE]
}

/// A node's files: each lane's database numbered as first placed, as the
/// server's facet index numbers facets.
struct Files {
    dir: PathBuf,
    placed: RefCell<BTreeMap<String, PathBuf>>,
}

impl Layout for Files {
    fn place(&self, lane: &str) -> crate::Result<PathBuf> {
        let mut placed = self.placed.borrow_mut();
        let n = placed.len();
        let path = placed.entry(lane.to_owned()).or_insert_with(|| {
            let name = if lane == DB {
                format!("{ACTOR}.sqlite")
            } else {
                format!("{ACTOR}.{n}.sqlite")
            };
            self.dir.join(name)
        });
        Ok(path.clone())
    }

    fn clear(&self) -> crate::Result<Removal> {
        self.placed.borrow_mut().clear();
        let dir = self.dir.clone();
        Ok(Box::new(move || {
            std::fs::remove_dir_all(&dir)?;
            std::fs::create_dir_all(&dir)?;
            Ok(())
        }))
    }
}

impl Files {
    fn lanes(&self) -> Lanes {
        let placed = self.placed.borrow();
        let read =
            |(lane, path): (&String, &PathBuf)| Some((lane.clone(), std::fs::read(path).ok()?));
        placed.iter().filter_map(read).collect()
    }
}

/// The object's container on a node: its epoch, and its
/// databases once taken over.
struct Container {
    id: u64,
    epoch: u64,
    /// The epoch its takeover recovers.
    from: u64,
    dbs: Option<BTreeMap<String, Db>>,
    /// Commits in flight: an idle container has none.
    syncing: usize,
}

#[expect(clippy::struct_excessive_bools)]
struct Node {
    up: bool,
    joined: bool,
    lease_until: u64,
    leasing: bool,
    tiering: bool,
    container: Option<Container>,
}

#[derive(Default)]
struct World {
    now: u64,
    nodes: Vec<Node>,
    /// Each opened epoch's states in capture order, the first inherited.
    hist: BTreeMap<u64, Vec<Lanes>>,
    /// The last acknowledged state of each epoch, an index into `hist`.
    acked: BTreeMap<u64, usize>,
    containers: u64,
    /// Leaderships dropped, whose evictions `run` spawns.
    evictions: Vec<(usize, u64)>,
    /// Takeovers that opened a new epoch.
    opened: usize,
    trace: Vec<String>,
    violations: Vec<String>,
}

/// leader.json: the leader's epoch, and the last epoch that opened.
fn leader_record(store: &Store) -> Option<(u64, u64)> {
    let body = store.peek(&format!("{}/leader.json", crate::object_prefix(NS, ACTOR)))?;
    let v: serde_json::Value = serde_json::from_slice(&body).unwrap();
    Some((v["epoch"].as_u64().unwrap(), v["from"].as_u64().unwrap()))
}

impl World {
    fn trace(&mut self, line: &str) {
        let now = self.now;
        self.trace.push(format!("t{now} {line}"));
    }

    fn container(&mut self, n: usize, id: u64) -> Option<&mut Container> {
        self.nodes[n].container.as_mut().filter(|c| c.id == id)
    }

    /// Drops node `n`'s container `id`, its databases closed, as an idle
    /// eviction does: the leadership goes, and its eviction runs.
    fn release(&mut self, n: usize, id: u64, cluster: &Cluster) {
        let Some(c) = self.nodes[n].container.take_if(|c| c.id == id) else {
            return;
        };
        for mut db in c.dbs.into_iter().flat_map(BTreeMap::into_values) {
            db.checkpoint();
        }
        cluster.close_actor(NS, ACTOR);
        self.evictions.push((n, c.epoch));
        self.trace(&format!("release n{n} epoch {}", c.epoch));
    }

    /// Drops node `n`'s container `id` after a failure: leadership is
    /// discarded without evicting into dormancy.
    fn discard(&mut self, n: usize, id: u64, cluster: &Cluster) {
        let Some(c) = self.nodes[n].container.take_if(|c| c.id == id) else {
            return;
        };
        cluster.discard_actor(NS, ACTOR);
        self.trace(&format!("discard n{n} epoch {}", c.epoch));
    }

    /// Epoch `epoch`, claimed recovering `from`, took the object over on
    /// `n`, or failed to: what it inherited, if it opened, must be a state
    /// of the epoch it recovers at or past the last acknowledged.
    fn took_over(
        &mut self,
        n: usize,
        epoch: u64,
        from: u64,
        lanes: Lanes,
        ok: bool,
        store: &Store,
    ) {
        if let Some(states) = self.hist.get(&epoch) {
            // Resumed where it was evicted, or failed to.
            if ok && from == epoch && lanes != *states.last().unwrap() {
                let v = format!("n{n} resumed epoch {epoch} not as it left it");
                self.violations.push(v);
            }
            return;
        }
        if !leader_record(store).is_some_and(|(e, f)| e == epoch && f == epoch) {
            return;
        }
        // A new object, opened at its claim, recovers nothing.
        let source = if from == epoch { 0 } else { from };
        let empty = vec![Lanes::new()];
        let states = self.hist.get(&source).unwrap_or(&empty);
        let acked = self.acked.get(&source).copied().unwrap_or(0);
        if !states[acked..].contains(&lanes) {
            let s = states.iter().position(|s| *s == lanes);
            self.violations.push(format!(
                "epoch {epoch} on n{n} inherited epoch {source} as of {s:?} \
                 of {}, acked {acked}: {:?}",
                states.len(),
                lanes.iter().map(|(l, d)| (l, d.len())).collect::<Vec<_>>()
            ));
        }
        self.trace(&format!("open epoch {epoch} on n{n} from {source}"));
        self.hist.insert(epoch, vec![lanes]);
        self.opened += 1;
    }
}

struct Sim {
    dst: Harness,
    world: Rc<RefCell<World>>,
    clusters: Vec<Rc<Cluster>>,
    files: Vec<Rc<Files>>,
    root: PathBuf,
    faults: bool,
}

impl Sim {
    fn new(seed: u64) -> Self {
        let tmp = std::env::var_os("TEST_TMPDIR").map_or_else(std::env::temp_dir, PathBuf::from);
        let root = tmp.join(format!("leaders-{seed}-{}", std::process::id()));
        let _ = std::fs::remove_dir_all(&root);
        let mut sim = Self {
            dst: Harness::new(seed),
            world: Rc::default(),
            clusters: Vec::new(),
            files: Vec::new(),
            root,
            faults: true,
        };
        sim.world.borrow_mut().hist.insert(0, vec![Lanes::new()]);
        for _ in 0..3 {
            sim.start();
        }
        sim
    }

    fn trace(&self, line: &str) {
        self.world.borrow_mut().trace(line);
    }

    fn start(&mut self) {
        let n = self.dst.node();
        let node = format!("n{n}");
        let dir = self.root.join(&node);
        std::fs::create_dir_all(&dir).unwrap();
        let setup = Setup {
            url: String::new(),
            options: Vec::new(),
            address: format!("{node}:1"),
            node,
            timing: Timing {
                lease_ms: LEASE,
                ..Timing::DEFAULT
            },
            key: Vec::new(),
        };
        self.clusters
            .push(Cluster::over(self.dst.bucket.clone(), setup));
        let placed = RefCell::default();
        self.files.push(Rc::new(Files { dir, placed }));
        self.world.borrow_mut().nodes.push(Node {
            up: true,
            joined: false,
            lease_until: 0,
            leasing: false,
            tiering: false,
            container: None,
        });
        self.trace(&format!("start n{n}"));
    }

    fn crash(&mut self, n: usize) {
        self.dst.crash(n);
        let mut world = self.world.borrow_mut();
        world.nodes[n].up = false;
        // A takeover cut short may have opened its epoch over the files it
        // placed.
        let c = world.nodes[n].container.take();
        if let Some(c) = c.filter(|c| c.epoch != 0 && c.dbs.is_none()) {
            let lanes = self.files[n].lanes();
            world.took_over(n, c.epoch, c.from, lanes, true, &self.dst.store);
        }
        world.trace(&format!("crash n{n}"));
    }

    fn up(&self) -> Vec<usize> {
        let world = self.world.borrow();
        (0..world.nodes.len())
            .filter(|&n| world.nodes[n].up)
            .collect()
    }

    /// Nodes that noticed their lease lapsed stop, and start again.
    fn lapse(&mut self) {
        for n in self.up() {
            let lapsed = {
                let world = self.world.borrow();
                let node = &world.nodes[n];
                node.joined && world.now >= node.lease_until
            };
            if lapsed {
                self.trace(&format!("lapse n{n}"));
                self.crash(n);
                self.start();
            }
        }
    }

    fn lease(&mut self, n: usize) {
        let cluster = Rc::clone(&self.clusters[n]);
        let world = Rc::clone(&self.world);
        let now = {
            let mut world = world.borrow_mut();
            if std::mem::replace(&mut world.nodes[n].leasing, true) {
                return;
            }
            world.now
        };
        self.dst.spawn(n, async move {
            let renewed = cluster.renew(now).await;
            let mut world = world.borrow_mut();
            let node = &mut world.nodes[n];
            if let Ok(until) = renewed {
                node.lease_until = until;
            }
            node.joined = true;
            node.leasing = false;
        });
    }

    fn tier(&mut self, n: usize) {
        let cluster = Rc::clone(&self.clusters[n]);
        let world = Rc::clone(&self.world);
        if std::mem::replace(&mut world.borrow_mut().nodes[n].tiering, true) {
            return;
        }
        self.dst.spawn(n, async move {
            cluster.tier().await;
            world.borrow_mut().nodes[n].tiering = false;
        });
    }

    /// A request on `n`: run where the object is open, else claim it.
    fn request(&mut self, n: usize) {
        let ready = {
            let world = self.world.borrow();
            let c = world.nodes[n].container.as_ref();
            c.map(|c| c.dbs.is_some())
        };
        match ready {
            Some(true) => self.write(n),
            Some(false) => {}
            None => self.claim(n),
        }
    }

    /// Resolve the object on `n`, and take it over if `n` leads it, as one
    /// cold resolution does while the node's lease holds.
    fn claim(&mut self, n: usize) {
        let cluster = Rc::clone(&self.clusters[n]);
        let files = Rc::clone(&self.files[n]);
        let world = Rc::clone(&self.world);
        let store = Rc::clone(&self.dst.store);
        let (id, now) = {
            let mut world = world.borrow_mut();
            let now = world.now;
            if now >= world.nodes[n].lease_until {
                return;
            }
            world.containers += 1;
            let id = world.containers;
            world.nodes[n].container = Some(Container {
                id,
                epoch: 0,
                from: 0,
                dbs: None,
                syncing: 0,
            });
            (id, now)
        };
        self.dst.spawn(n, async move {
            let route = cluster.acquire_or_route(NS, ACTOR, now).await;
            let epoch = match route {
                Ok(Route::Led(epoch)) => epoch,
                route => {
                    let mut world = world.borrow_mut();
                    let why = match route {
                        Err(e) => e.to_string(),
                        _ => "remote".into(),
                    };
                    world.trace(&format!("claim n{n}: {why}"));
                    world.nodes[n].container.take_if(|c| c.id == id);
                    return;
                }
            };
            let (claimed, from) = leader_record(&store).unwrap();
            assert_eq!(claimed, epoch);
            if let Some(c) = world.borrow_mut().container(n, id) {
                (c.epoch, c.from) = (epoch, from);
            }
            let restored = cluster.restore_actor(NS, ACTOR, epoch, &*files).await;
            let mut world = world.borrow_mut();
            world.trace(&format!(
                "take over n{n} epoch {epoch} from {from}: {:?}",
                restored.as_ref().err().map(ToString::to_string)
            ));
            world.took_over(n, epoch, from, files.lanes(), restored.is_ok(), &store);
            if restored.is_err() {
                return world.release(n, id, &cluster);
            }
            let placed = files.placed.borrow();
            let open = |(lane, data): (String, Vec<u8>)| {
                let db = Db::open(placed[&lane].clone(), data);
                (lane, db)
            };
            let dbs = files.lanes().into_iter().map(open).collect();
            world.container(n, id).unwrap().dbs = Some(dbs);
        });
    }

    /// One request on `n`'s open container: its writes, then its commit.
    fn write(&mut self, n: usize) {
        let cluster = Rc::clone(&self.clusters[n]);
        let files = Rc::clone(&self.files[n]);
        let (id, epoch, mut dbs) = {
            let mut world = self.world.borrow_mut();
            let c = world.nodes[n].container.as_mut().unwrap();
            (c.id, c.epoch, c.dbs.take().unwrap())
        };
        let (what, wrote) = op(&mut self.dst.rng, &cluster, &files, &mut dbs);
        let state: Lanes = dbs.iter().map(|(l, d)| (l.clone(), d.state())).collect();
        let idx = {
            let mut world = self.world.borrow_mut();
            world.trace(&format!("n{n} epoch {epoch}: {what}"));
            let c = world.container(n, id).unwrap();
            c.dbs = Some(dbs);
            if !wrote {
                return;
            }
            c.syncing += 1;
            let states = world.hist.get_mut(&epoch).unwrap();
            if *states.last().unwrap() != state {
                states.push(state);
            }
            states.len() - 1
        };
        let world = Rc::clone(&self.world);
        let store = Rc::clone(&self.dst.store);
        self.dst.spawn(n, async move {
            let synced = cluster.sync_actor(NS, ACTOR).await;
            let mut world = world.borrow_mut();
            if let Some(c) = world.container(n, id) {
                c.syncing -= 1;
            }
            match synced {
                Ok(()) => {
                    let acked = world.acked.entry(epoch).or_default();
                    let more = idx > *acked;
                    *acked = idx.max(*acked);
                    let named = leader_record(&store).map(|o| o.0);
                    if more && named != Some(epoch) {
                        world.violations.push(format!(
                            "epoch {epoch} acknowledged {idx} on n{n} with leader.json at {named:?}"
                        ));
                    }
                    world.trace(&format!("ack n{n} epoch {epoch} {idx}"));
                }
                Err(e) => {
                    world.trace(&format!("commit n{n} epoch {epoch} {idx}: {e}"));
                    world.discard(n, id, &cluster);
                }
            }
        });
    }

    /// Workerd evicts `n`'s container once it is idle.
    fn evict(&self, n: usize) {
        let mut world = self.world.borrow_mut();
        let c = world.nodes[n].container.as_ref();
        if let Some(c) = c.filter(|c| c.dbs.is_some() && c.syncing == 0) {
            let id = c.id;
            world.release(n, id, &self.clusters[n]);
        }
    }

    /// Drive every task until each waits on the store, evictions included.
    fn run(&mut self) {
        self.dst.run();
        let evictions = std::mem::take(&mut self.world.borrow_mut().evictions);
        for (n, epoch) in evictions {
            let cluster = Rc::clone(&self.clusters[n]);
            self.dst.spawn(n, async move {
                cluster.evict_actor(NS, ACTOR, epoch).await;
            });
        }
        self.dst.run();
    }

    fn step(&mut self) {
        self.run();
        let up = self.up();
        let any = up[self.dst.rng.below(up.len())];
        // Most requests reach the leader, as routing sends them there.
        let open = {
            let world = self.world.borrow();
            let open = |&&n: &&usize| world.nodes[n].container.is_some();
            up.iter().find(open).copied()
        };
        let to = open.filter(|_| self.dst.rng.chance(80)).unwrap_or(any);
        match self.dst.rng.below(100) {
            0..40 if self.dst.pending() > 0 => {
                let faults = self.faults && self.dst.rng.chance(50);
                let decided = self.dst.decide(faults);
                self.trace(&decided);
            }
            40..65 => self.request(to),
            65..68 => self.evict(to),
            68..73 => self.tier(to),
            73..83 => self.lease(any),
            83..84 if up.len() > 1 => {
                self.crash(any);
                self.start();
            }
            84..85 => self.lapse(),
            _ => self.world.borrow_mut().now += 1,
        }
    }

    /// Stop faults, restart every node, and run until the object is taken
    /// over again and commits.
    fn settle(&mut self) -> bool {
        self.faults = false;
        self.trace("faults stop");
        for n in self.up() {
            self.crash(n);
            self.start();
        }
        let opened = self.world.borrow().opened;
        for _ in 0..200 {
            loop {
                self.run();
                if self.dst.pending() == 0 {
                    break;
                }
                let decided = self.dst.decide(false);
                self.trace(&decided);
            }
            if self.world.borrow().opened > opened {
                return true;
            }
            self.lapse();
            for n in self.up() {
                self.lease(n);
            }
            self.run();
            let up = self.up();
            let n = up[self.dst.rng.below(up.len())];
            self.request(n);
            self.world.borrow_mut().now += 2;
        }
        false
    }
}

/// One request's writes to `dbs`: a commit, or a facet created, deleted,
/// reset or cloned, then written. Answers what it did, and whether it
/// wrote: a request that did not commits nothing.
fn op(
    rng: &mut Rng,
    cluster: &Cluster,
    files: &Files,
    dbs: &mut BTreeMap<String, Db>,
) -> (String, bool) {
    if !dbs.contains_key(DB) {
        let db = Db::new(files.place(DB).unwrap(), rng);
        dbs.entry(DB.into()).or_insert(db).commit(cluster, rng);
        return ("create the root".into(), true);
    }
    let lanes: Vec<String> = dbs.keys().cloned().collect();
    let lane = lanes[rng.below(lanes.len())].clone();
    let prefix = lane.strip_suffix(DB).unwrap().to_owned();
    let remove = |dbs: &mut BTreeMap<String, Db>, doomed: &dyn Fn(&str) -> bool| {
        dbs.retain(|l, db| {
            if doomed(l) {
                let _ = std::fs::remove_file(&db.path);
            }
            !doomed(l)
        });
    };
    let name = NAMES[rng.below(NAMES.len())];
    match rng.below(100) {
        0..12 if prefix.matches('/').count() < 2 => {
            let new = prefix + &facet_prefix([name]) + DB;
            if dbs.contains_key(&new) {
                return (format!("{new} exists"), false);
            }
            let path = files.place(&new).unwrap();
            let path_ = path.display().to_string();
            cluster.open_lane(NS, ACTOR, &path_, &new).unwrap();
            let db = dbs.entry(new.clone()).or_insert_with(|| Db::new(path, rng));
            db.commit(cluster, rng);
            (format!("new {new}"), true)
        }
        12..20 if !prefix.is_empty() => {
            remove(dbs, &|l| l.starts_with(&prefix));
            cluster.delete_lanes(NS, ACTOR, &prefix).unwrap();
            (format!("delete {prefix}"), true)
        }
        20..28 => {
            let path = dbs[&lane].path.clone();
            cluster.database_reset(NS, &path.display().to_string());
            let below = |l: &str| l.starts_with(&prefix) && l[prefix.len()..].contains('/');
            remove(dbs, &below);
            let db = Db::new(path, rng);
            dbs.insert(lane.clone(), db);
            dbs.get_mut(&lane).unwrap().commit(cluster, rng);
            (format!("reset {lane}"), true)
        }
        28..38 if !prefix.is_empty() => {
            let parent = prefix.strip_suffix('/').unwrap();
            let parent = parent.rsplit_once('/').map_or("", |(p, _)| p);
            let parent = if parent.is_empty() {
                String::new()
            } else {
                format!("{parent}/")
            };
            let dst = parent + &facet_prefix([name]);
            if dst == prefix {
                return (format!("clone {prefix} onto itself"), false);
            }
            remove(dbs, &|l| l.starts_with(&dst));
            let copies: Vec<_> = (dbs.iter())
                .filter_map(|(l, db)| {
                    Some((format!("{dst}{}", l.strip_prefix(&prefix)?), db.state()))
                })
                .collect();
            for (lane, state) in copies {
                let path = files.place(&lane).unwrap();
                dbs.insert(lane, Db::open(path, state));
            }
            cluster
                .clone_lanes(NS, ACTOR, &prefix, &dst, files)
                .unwrap();
            (format!("clone {prefix} {dst}"), true)
        }
        38..44 => {
            dbs.get_mut(&lane).unwrap().checkpoint();
            (format!("checkpoint {lane}"), false)
        }
        // A facet closed, and started again under the running root.
        44..48 if !prefix.is_empty() => {
            let db = dbs.get_mut(&lane).unwrap();
            db.checkpoint();
            let path = db.path.display().to_string();
            cluster.open_lane(NS, ACTOR, &path, &lane).unwrap();
            (format!("restart {lane}"), false)
        }
        _ => {
            dbs.get_mut(&lane).unwrap().commit(cluster, rng);
            (format!("commit {lane}"), true)
        }
    }
}

fn run(seed: u64, steps: usize) -> Result<(), String> {
    let mut sim = Sim::new(seed);
    for _ in 0..steps {
        sim.step();
        if !sim.world.borrow().violations.is_empty() {
            break;
        }
    }
    let settled = sim.world.borrow().violations.is_empty() && sim.settle();
    let world = sim.world.borrow();
    let _ = std::fs::remove_dir_all(&sim.root);
    if settled && world.violations.is_empty() {
        return Ok(());
    }
    let tail = world.trace.len().saturating_sub(80);
    Err(format!(
        "{}\n{}",
        if world.violations.is_empty() {
            "never taken over once faults stopped".into()
        } else {
            world.violations.join("\n")
        },
        world.trace[tail..].join("\n")
    ))
}

#[test]
fn every_takeover_inherits_what_was_acknowledged() {
    crate::dst::seeds(6, |seed| run(seed, 1500));
}

struct GateState {
    match_substr: &'static str,
    enabled: std::sync::atomic::AtomicBool,
    in_flight: std::sync::atomic::AtomicUsize,
    peak: std::sync::atomic::AtomicUsize,
    total: std::sync::atomic::AtomicUsize,
    entered: tokio::sync::watch::Sender<usize>,
    release: tokio::sync::watch::Sender<bool>,
}

impl GateState {
    fn new(match_substr: &'static str) -> std::sync::Arc<Self> {
        std::sync::Arc::new(Self {
            match_substr,
            enabled: std::sync::atomic::AtomicBool::new(false),
            in_flight: std::sync::atomic::AtomicUsize::new(0),
            peak: std::sync::atomic::AtomicUsize::new(0),
            total: std::sync::atomic::AtomicUsize::new(0),
            entered: tokio::sync::watch::channel(0).0,
            release: tokio::sync::watch::channel(false).0,
        })
    }
}

struct GateStore {
    inner: crate::bucket::memory::Memory,
    gate: std::sync::Arc<GateState>,
}

#[async_trait::async_trait(?Send)]
impl crate::Store for GateStore {
    async fn get(
        &self,
        key: &str,
        to: Option<&std::path::Path>,
    ) -> crate::Result<Option<(Vec<u8>, crate::Version)>> {
        self.inner.get(key, to).await
    }

    async fn put(
        &self,
        key: &str,
        body: crate::Payload,
        guard: Option<crate::Guard>,
        metadata: &[(&str, String)],
    ) -> crate::Result<Option<crate::Version>> {
        use std::sync::atomic::Ordering;
        if self.gate.enabled.load(Ordering::Acquire) && key.contains(self.gate.match_substr) {
            let cur = self.gate.in_flight.fetch_add(1, Ordering::AcqRel) + 1;
            self.gate.peak.fetch_max(cur, Ordering::AcqRel);
            let total = self.gate.total.fetch_add(1, Ordering::AcqRel) + 1;
            let _ = self.gate.entered.send(total);
            let mut rx = self.gate.release.subscribe();
            let _ = rx.wait_for(|&released| released).await;
            let result = self.inner.put(key, body, guard, metadata).await;
            self.gate.in_flight.fetch_sub(1, Ordering::AcqRel);
            return result;
        }
        self.inner.put(key, body, guard, metadata).await
    }

    async fn list(&self, prefix: &str) -> crate::Result<Vec<crate::Entry>> {
        self.inner.list(prefix).await
    }

    async fn delete(&self, key: &str) -> crate::Result<()> {
        self.inner.delete(key).await
    }
}

struct TempDir(PathBuf);

impl TempDir {
    fn new(tag: &str) -> Self {
        static NEXT: std::sync::atomic::AtomicU64 = std::sync::atomic::AtomicU64::new(0);
        let id = NEXT.fetch_add(1, std::sync::atomic::Ordering::Relaxed);
        let path = std::env::temp_dir().join(format!(
            "workerd-cluster-limits-{tag}-{}-{id}",
            std::process::id()
        ));
        let _ = std::fs::remove_dir_all(&path);
        std::fs::create_dir_all(&path).unwrap();
        Self(path)
    }
}

impl Drop for TempDir {
    fn drop(&mut self) {
        let _ = std::fs::remove_dir_all(&self.0);
    }
}

struct ActorLayout {
    dir: PathBuf,
    actor: String,
}

impl Layout for ActorLayout {
    fn place(&self, lane: &str) -> crate::Result<PathBuf> {
        let name = if lane == DB {
            format!("{}.sqlite", self.actor)
        } else {
            format!("{}.{}.sqlite", self.actor, lane.replace('/', "_"))
        };
        Ok(self.dir.join(name))
    }

    fn clear(&self) -> crate::Result<Removal> {
        let dir = self.dir.clone();
        Ok(Box::new(move || {
            if dir.exists() {
                std::fs::remove_dir_all(&dir)?;
            }
            std::fs::create_dir_all(&dir)?;
            Ok(())
        }))
    }
}

/// Writes one SQLite WAL transaction for `actor` and reports it to `leaders`.
fn write_single_wal_commit(leaders: &super::Leaders, actor: &str, db_path: &std::path::Path) {
    let page_data = vec![0x42u8; PAGE];
    std::fs::write(db_path, &page_data).unwrap();
    let file = format!("{actor}.sqlite");
    let mut header = vec![0u8; 32];
    header[8..12].copy_from_slice(&(PAGE as u32).to_be_bytes());
    leaders.wal_write(NS, actor, &file, 0, &header);
    let mut frame = vec![0u8; 24];
    frame[0..4].copy_from_slice(&1u32.to_be_bytes());
    frame[4..8].copy_from_slice(&1u32.to_be_bytes());
    frame.extend_from_slice(&page_data);
    leaders.wal_write(NS, actor, &file, 32, &frame);
}

async fn open_actor_on_leader(
    bucket: &crate::Bucket,
    registry: &Rc<crate::Registry>,
    leaders: &super::Leaders,
    actor: &str,
    dir: &std::path::Path,
) -> (crate::Leadership, ActorLayout, u64) {
    let leadership = crate::Leadership::new(bucket.clone(), Rc::clone(registry));
    let crate::Claim::Led(led) = leadership.acquire_or_route(NS, actor, 1).await.unwrap() else {
        panic!("expected to claim {actor}");
    };
    assert!(
        leaders
            .open_fresh(&leadership, NS, actor, &led)
            .await
            .unwrap()
    );
    let layout = ActorLayout {
        dir: dir.to_path_buf(),
        actor: actor.to_owned(),
    };
    leaders
        .take_over(&leadership, NS, actor, &led, &layout)
        .await
        .unwrap();
    (leadership, layout, led.epoch)
}

#[test]
fn shared_leader_limits_cap_tier_concurrency_across_leaders() {
    use std::sync::atomic::Ordering;

    let rt = tokio::runtime::Builder::new_current_thread()
        .enable_all()
        .build()
        .unwrap();
    let local = tokio::task::LocalSet::new();
    local.block_on(&rt, async {
        let gate = GateState::new("/snapshot/");
        let bucket = crate::Bucket::new(
            GateStore {
                inner: crate::bucket::memory::Memory::default(),
                gate: std::sync::Arc::clone(&gate),
            },
            "",
        );
        let registry = Rc::new(crate::Registry::new(bucket.clone(), "node-a", "a:1", LEASE));
        registry.renew(1).await.unwrap();
        let limits = super::LeaderLimits::with_permits(2, 2);
        let root = TempDir::new("tier");
        let mut leaders = Vec::new();
        for i in 0..3 {
            let actor = format!("t{i}");
            let dir = root.0.join(&actor);
            std::fs::create_dir_all(&dir).unwrap();
            let leader = Rc::new(super::Leaders::with_limits(bucket.clone(), limits.clone()));
            let (leadership, layout, _) =
                open_actor_on_leader(&bucket, &registry, &leader, &actor, &dir).await;
            let db_path = layout.place(DB).unwrap();
            write_single_wal_commit(&leader, &actor, &db_path);
            leader.commit(&leadership, NS, &actor).await.unwrap();
            leaders.push(leader);
        }

        let idle_dir = root.0.join("idle");
        std::fs::create_dir_all(&idle_dir).unwrap();
        let idle_leader = super::Leaders::with_limits(bucket.clone(), limits.clone());
        open_actor_on_leader(&bucket, &registry, &idle_leader, "idle", &idle_dir).await;

        gate.enabled.store(true, Ordering::Release);
        let tasks: Vec<_> = leaders
            .iter()
            .map(|leader| {
                let leader = Rc::clone(leader);
                tokio::task::spawn_local(async move { leader.tier().await })
            })
            .collect();

        let mut entered = gate.entered.subscribe();
        tokio::time::timeout(
            std::time::Duration::from_secs(5),
            entered.wait_for(|&n| n >= 2),
        )
        .await
        .expect("timed out waiting for two tier compactions to enter gate")
        .unwrap();
        for _ in 0..32 {
            tokio::task::yield_now().await;
        }
        assert_eq!(gate.in_flight.load(Ordering::Acquire), 2);
        assert_eq!(gate.peak.load(Ordering::Acquire), 2);
        assert_eq!(gate.total.load(Ordering::Acquire), 2);
        assert_eq!(limits.tier_semaphore().available_permits(), 0);

        // An object with nothing to prune or compact must not wait on the shared tier permit.
        tokio::time::timeout(std::time::Duration::from_secs(5), idle_leader.tier())
            .await
            .expect("idle object should not wait for a tier permit");

        gate.release.send_replace(true);
        for task in tasks {
            task.await.unwrap();
        }
        assert_eq!(gate.total.load(Ordering::Acquire), 3);
        assert_eq!(gate.peak.load(Ordering::Acquire), 2);
        assert_eq!(gate.in_flight.load(Ordering::Acquire), 0);
        assert_eq!(limits.tier_semaphore().available_permits(), 2);
    });
}

#[test]
fn shared_leader_limits_cap_evict_concurrency_across_leaders() {
    use std::sync::atomic::Ordering;

    let rt = tokio::runtime::Builder::new_current_thread()
        .enable_all()
        .build()
        .unwrap();
    let local = tokio::task::LocalSet::new();
    local.block_on(&rt, async {
        let gate = GateState::new("/log/");
        let bucket = crate::Bucket::new(
            GateStore {
                inner: crate::bucket::memory::Memory::default(),
                gate: std::sync::Arc::clone(&gate),
            },
            "",
        );
        let registry = Rc::new(crate::Registry::new(bucket.clone(), "node-a", "a:1", LEASE));
        registry.renew(1).await.unwrap();
        let limits = super::LeaderLimits::with_permits(2, 2);
        let root = TempDir::new("evict");
        let mut leaders = Vec::new();
        for i in 0..3 {
            let actor = format!("e{i}");
            let dir = root.0.join(&actor);
            std::fs::create_dir_all(&dir).unwrap();
            let leader = Rc::new(super::Leaders::with_limits(bucket.clone(), limits.clone()));
            let (_, layout, epoch) =
                open_actor_on_leader(&bucket, &registry, &leader, &actor, &dir).await;
            let db_path = layout.place(DB).unwrap();
            write_single_wal_commit(&leader, &actor, &db_path);
            leader.retire(NS, &actor);
            leaders.push((leader, actor, epoch));
        }

        gate.enabled.store(true, Ordering::Release);
        let tasks: Vec<_> = leaders
            .iter()
            .map(|(leader, actor, epoch)| {
                let leader = Rc::clone(leader);
                let actor = actor.clone();
                let epoch = *epoch;
                tokio::task::spawn_local(async move { leader.evict(NS, &actor, epoch).await })
            })
            .collect();

        let mut entered = gate.entered.subscribe();
        tokio::time::timeout(
            std::time::Duration::from_secs(5),
            entered.wait_for(|&n| n >= 2),
        )
        .await
        .expect("timed out waiting for two evictions to enter gate")
        .unwrap();
        for _ in 0..32 {
            tokio::task::yield_now().await;
        }
        assert_eq!(gate.in_flight.load(Ordering::Acquire), 2);
        assert_eq!(gate.peak.load(Ordering::Acquire), 2);
        assert_eq!(gate.total.load(Ordering::Acquire), 2);
        assert_eq!(limits.evictions_semaphore().available_permits(), 0);

        gate.release.send_replace(true);
        for task in tasks {
            task.await.unwrap();
        }
        assert_eq!(gate.total.load(Ordering::Acquire), 3);
        assert_eq!(gate.peak.load(Ordering::Acquire), 2);
        assert_eq!(gate.in_flight.load(Ordering::Acquire), 0);
        assert_eq!(limits.evictions_semaphore().available_permits(), 2);
        for (leader, actor, epoch) in &leaders {
            assert_eq!(leader.dormant(NS, actor), Some(*epoch));
        }
    });
}

fn log_file(snapshot: bool, frame: crate::Sequence, size: u64) -> super::File {
    super::File {
        snapshot,
        session: 1,
        frame,
        size,
    }
}

#[test]
fn a_hold_is_forgotten_once_its_last_task_is_done() {
    let leaders = super::Leaders::new(crate::dst::Harness::new(0).bucket);
    let hold = futures::executor::block_on(super::Hold::new(&leaders, "ns/a"));
    // A takeover cancelled while its blocking task, which shares the hold,
    // runs on.
    let task = hold.share();
    drop(hold);
    assert_eq!(leaders.holds.lock().unwrap().len(), 1);
    std::thread::spawn(move || drop(task)).join().unwrap();
    assert!(leaders.holds.lock().unwrap().is_empty());
    // The next holder makes it anew, and forgets it in turn.
    drop(futures::executor::block_on(super::Hold::new(
        &leaders, "ns/a",
    )));
    assert!(leaders.holds.lock().unwrap().is_empty());
}

/// Retires a slot of object `ns/a` opened at `epoch`, with no files.
fn retire_at(leaders: &super::Leaders, epoch: crate::Epoch) -> Rc<super::Slot> {
    let object = super::Object {
        ns: "ns".to_owned(),
        actor: "a".to_owned(),
        epoch,
        replica: super::Replica {
            client: leaders.client("ns", "a"),
            cache: PathBuf::new(),
            session: 1,
        },
        tiered: 0,
        cursor: super::Cursor::default(),
        databases: Vec::new(),
        files: Vec::new(),
        prune: false,
    };
    let slot = super::Slot::opened(
        object,
        super::Capture::resume(super::Cursor::default(), &[]),
    );
    let key = super::object_key("ns", "a");
    leaders.retiring.borrow_mut().insert(key, Rc::clone(&slot));
    slot
}

#[test]
fn a_stale_eviction_leaves_a_later_epochs_slot() {
    use futures::FutureExt;
    let limits = super::LeaderLimits::with_permits(1, 1);
    let leaders = super::Leaders::with_limits(crate::dst::Harness::new(0).bucket, limits.clone());
    let busy = limits.evictions_semaphore().try_acquire().unwrap();
    retire_at(&leaders, 1);
    // Queued for a permit while a takeover at epoch 2 opens the object, and
    // workerd retires it in turn.
    let mut evict = std::pin::pin!(leaders.evict("ns", "a", 1));
    assert!(evict.as_mut().now_or_never().is_none());
    let later = retire_at(&leaders, 2);
    drop(busy);
    assert_eq!(evict.now_or_never(), Some(None));
    // Too late from the start, it waits for nothing.
    assert_eq!(leaders.evict("ns", "a", 1).now_or_never(), Some(None));
    assert!(leaders.retires(&super::object_key("ns", "a"), &later));
}

#[test]
fn a_task_sharing_a_hold_keeps_the_object_held() {
    use futures::FutureExt;
    let leaders = super::Leaders::new(crate::dst::Harness::new(0).bucket);
    let hold = futures::executor::block_on(super::Hold::new(&leaders, "ns/a"));
    // A restore's replay, still running when its takeover is cancelled.
    let replay = hold.share();
    drop(hold);
    let mut next = std::pin::pin!(super::Hold::new(&leaders, "ns/a"));
    assert!(next.as_mut().now_or_never().is_none());
    drop(replay);
    assert!(next.now_or_never().is_some());
}

#[test]
fn a_restore_spool_is_its_own() {
    let tmp = TempDir::new("spools");
    let spools = tmp.0.join("spools");
    // An earlier restore's, cancelled with its downloads in flight.
    std::fs::create_dir_all(spools.join("3/files")).unwrap();
    std::fs::write(spools.join("3/files/0"), "x").unwrap();
    let spool = super::open_spool(&spools, 4).unwrap();
    assert_eq!(spool, spools.join("4"));
    let left: Vec<_> = std::fs::read_dir(&spools)
        .unwrap()
        .map(|e| e.unwrap().file_name().into_string().unwrap())
        .collect();
    assert_eq!(left, ["4"]);
    assert_eq!(std::fs::read_dir(&spool).unwrap().count(), 0);
}

#[test]
fn an_epoch_dir_starts_empty_and_keeps_later_epochs() {
    let tmp = TempDir::new("epoch-dir");
    let root = tmp.0.join("epoch-dir");
    for (dir, file) in [("e3", "a"), ("e5", "b"), ("e7", "c")] {
        std::fs::create_dir_all(root.join(dir)).unwrap();
        std::fs::write(root.join(dir).join(file), "x").unwrap();
    }
    std::fs::write(root.join("junk"), "x").unwrap();
    let dir = super::open_epoch_dir(&root, 5).unwrap();
    assert_eq!(dir, root.join("e5"));
    assert_eq!(std::fs::read_dir(&dir).unwrap().count(), 0);
    let mut left: Vec<_> = std::fs::read_dir(&root)
        .unwrap()
        .map(|e| e.unwrap().file_name().into_string().unwrap())
        .collect();
    left.sort();
    assert_eq!(left, ["e5", "e7"]);
    assert!(root.join("e7/c").exists());
}

#[test]
fn a_snapshot_is_due_when_the_log_reaches_its_size() {
    let mut files = vec![log_file(true, 0, 1000), log_file(false, 3, 960)];
    assert!(
        !super::snapshot_due(&files),
        "960 bytes of log, a 1000-byte image"
    );
    files.push(log_file(false, 5, 40));
    assert!(super::snapshot_due(&files));
    files.push(log_file(true, 5, 1000));
    assert!(!super::snapshot_due(&files), "a snapshot covers the log");
    assert!(
        super::snapshot_due(&[log_file(false, 2, 1)]),
        "no snapshot yet"
    );
    assert!(!super::snapshot_due(&[]));
}

fn run_local(fut: impl std::future::Future<Output = ()>) {
    let rt = tokio::runtime::Builder::new_current_thread()
        .enable_all()
        .build()
        .unwrap();
    tokio::task::LocalSet::new().block_on(&rt, fut);
}

#[test]
fn dormant_epoch_advance_restores_from_bucket_instead_of_local_file() {
    run_local(async {
        let bucket = crate::Bucket::new(crate::bucket::memory::Memory::default(), "");
        let registry = Rc::new(crate::Registry::new(bucket.clone(), "node-a", "a:1", LEASE));
        registry.renew(1).await.unwrap();
        let leader = super::Leaders::new(bucket.clone());
        let root = TempDir::new("dormant-advance");
        let (leadership, layout, epoch) =
            open_actor_on_leader(&bucket, &registry, &leader, "a", &root.0).await;
        assert_eq!(epoch, 1);
        let db_path = layout.place(DB).unwrap();
        write_single_wal_commit(&leader, "a", &db_path);
        leader.commit(&leadership, NS, "a").await.unwrap();
        // Evict cleanly into dormancy at epoch 1.
        leader.retire(NS, "a");
        assert!(leader.evict(NS, "a", 1).await.is_some());
        assert_eq!(leader.dormant(NS, "a"), Some(1));

        // Corrupt the local database file while dormant. An epoch advance must
        // discard it and restore from the bucket so the corrupted bytes never
        // feed into epoch 2's bucket snapshot.
        let corrupt = vec![0xba_u8; 4096];
        std::fs::write(&db_path, &corrupt).unwrap();
        let next = leadership.advance(NS, "a", 1).await.unwrap().unwrap();
        assert_eq!(next.epoch, 2);
        assert_eq!(next.recover, Some(1));
        leader
            .take_over(&leadership, NS, "a", &next, &layout)
            .await
            .unwrap();

        // Both the local database and the snapshot restored from epoch 2 in the
        // bucket hold the committed page from epoch 1 (`0x42`), not the corrupt bytes.
        let expected = vec![0x42_u8; PAGE];
        let local_bytes = std::fs::read(&db_path).unwrap();
        assert_eq!(local_bytes, expected);
        let log = crate::log::Log::new(bucket.at(&format!(
            "{}{}",
            bucket.prefix(),
            crate::object_prefix(NS, "a")
        )));
        let spool = root.0.join("verify-epoch2");
        let (_, lanes) = crate::log::restore(&log, 2, &spool, &super::Share::none())
            .await
            .unwrap();
        assert_eq!(lanes.len(), 1);
        let bucket_bytes = std::fs::read(&lanes[0].1).unwrap();
        assert_eq!(bucket_bytes, expected);
    });
}

#[test]
fn close_discards_dormant_and_retiring_state() {
    run_local(async {
        let bucket = crate::Bucket::new(crate::bucket::memory::Memory::default(), "");
        let registry = Rc::new(crate::Registry::new(bucket.clone(), "node-a", "a:1", LEASE));
        registry.renew(1).await.unwrap();
        let leader = super::Leaders::new(bucket.clone());
        let root = TempDir::new("close-discard");

        // 1. Active object in `objects`.
        let (_, layout, epoch) =
            open_actor_on_leader(&bucket, &registry, &leader, "active", &root.0).await;
        let db_path = layout.place(DB).unwrap();
        write_single_wal_commit(&leader, "active", &db_path);
        assert!(leader.holds(NS, "active"));
        leader.close(NS, "active");
        assert!(!leader.holds(NS, "active"));
        assert!(!leader.busy(NS, "active"));
        assert_eq!(leader.dormant(NS, "active"), None);
        assert_eq!(leader.evict(NS, "active", epoch).await, None);

        // 2. Retiring object in `retiring`.
        let (_, layout, epoch) =
            open_actor_on_leader(&bucket, &registry, &leader, "retiring", &root.0).await;
        let db_path = layout.place(DB).unwrap();
        write_single_wal_commit(&leader, "retiring", &db_path);
        leader.retire(NS, "retiring");
        assert!(!leader.holds(NS, "retiring"));
        assert!(leader.busy(NS, "retiring"));
        leader.close(NS, "retiring");
        assert!(!leader.busy(NS, "retiring"));
        assert_eq!(leader.dormant(NS, "retiring"), None);
        assert_eq!(leader.evict(NS, "retiring", epoch).await, None);

        // 3. Dormant object in `dormant`.
        let (leadership, layout, epoch) =
            open_actor_on_leader(&bucket, &registry, &leader, "dormant", &root.0).await;
        let db_path = layout.place(DB).unwrap();
        write_single_wal_commit(&leader, "dormant", &db_path);
        leader.commit(&leadership, NS, "dormant").await.unwrap();
        leader.retire(NS, "dormant");
        assert!(leader.evict(NS, "dormant", epoch).await.is_some());
        assert_eq!(leader.dormant(NS, "dormant"), Some(epoch));
        leader.close(NS, "dormant");
        assert_eq!(leader.dormant(NS, "dormant"), None);
        assert!(!leader.holds(NS, "dormant"));
        assert!(!leader.busy(NS, "dormant"));
    });
}

#[test]
fn is_cluster_directory_recognizes_only_cluster_trees() {
    let tmp = TempDir::new("cluster-dir");
    let id = "a".repeat(64);

    // Valid `.sqlite.log` with epoch dirs, regular files, and `compact/`.
    let log_dir = tmp.0.join(format!("{id}.sqlite.log"));
    std::fs::create_dir_all(log_dir.join("e1/compact")).unwrap();
    std::fs::write(log_dir.join("e1/log-00000001-00000001"), "x").unwrap();
    std::fs::write(log_dir.join("e1/compact/0"), "y").unwrap();
    std::fs::create_dir_all(log_dir.join("e2")).unwrap();
    assert!(super::is_cluster_directory(&log_dir).unwrap());

    // Valid `.sqlite.restore` with numbered spools containing `files/` and `lanes/`.
    let restore_dir = tmp.0.join(format!("{id}.sqlite.restore"));
    std::fs::create_dir_all(restore_dir.join("0/files")).unwrap();
    std::fs::create_dir_all(restore_dir.join("0/lanes")).unwrap();
    std::fs::write(restore_dir.join("0/files/0"), "x").unwrap();
    std::fs::write(restore_dir.join("0/lanes/0"), "y").unwrap();
    assert!(super::is_cluster_directory(&restore_dir).unwrap());

    // Legacy pre-spool `.sqlite.restore` with direct `files/` and `lanes/` dirs.
    let legacy_restore = tmp.0.join(format!("{}.sqlite.restore", "1".repeat(64)));
    std::fs::create_dir_all(legacy_restore.join("files")).unwrap();
    std::fs::create_dir_all(legacy_restore.join("lanes")).unwrap();
    std::fs::write(legacy_restore.join("files/0"), "x").unwrap();
    std::fs::write(legacy_restore.join("lanes/0"), "y").unwrap();
    assert!(super::is_cluster_directory(&legacy_restore).unwrap());

    // Empty cluster dirs (e.g. crash before creating subdirs) are accepted.
    let empty_log = tmp.0.join(format!("{}.sqlite.log", "0".repeat(64)));
    std::fs::create_dir_all(&empty_log).unwrap();
    assert!(super::is_cluster_directory(&empty_log).unwrap());
    let empty_restore = tmp.0.join(format!("{}.sqlite.restore", "0".repeat(64)));
    std::fs::create_dir_all(&empty_restore).unwrap();
    assert!(super::is_cluster_directory(&empty_restore).unwrap());

    // Non-hex prefix matching suffix is refused.
    let foreign_suffix = tmp.0.join("foo.sqlite.log");
    std::fs::create_dir_all(&foreign_suffix).unwrap();
    std::fs::write(foreign_suffix.join("bar.sqlite"), "keep").unwrap();
    assert!(!super::is_cluster_directory(&foreign_suffix).unwrap());

    // Uppercase hex or wrong length is refused.
    let upper = tmp.0.join(format!("{}.sqlite.log", "A".repeat(64)));
    std::fs::create_dir_all(&upper).unwrap();
    assert!(!super::is_cluster_directory(&upper).unwrap());

    // Hex-named `.sqlite.log` containing a non-`e<N>` foreign subdir or direct regular file is refused.
    let bad_log_subdir = tmp.0.join(format!("{}.sqlite.log", "b".repeat(64)));
    std::fs::create_dir_all(bad_log_subdir.join("other-ns")).unwrap();
    std::fs::write(bad_log_subdir.join("other-ns/bar.sqlite"), "keep").unwrap();
    assert!(!super::is_cluster_directory(&bad_log_subdir).unwrap());

    let bad_log_file = tmp.0.join(format!("{}.sqlite.log", "2".repeat(64)));
    std::fs::create_dir_all(&bad_log_file).unwrap();
    std::fs::write(bad_log_file.join("stray.txt"), "keep").unwrap();
    assert!(!super::is_cluster_directory(&bad_log_file).unwrap());

    let bad_log_nested = tmp.0.join(format!("{}.sqlite.log", "c".repeat(64)));
    std::fs::create_dir_all(bad_log_nested.join("e1/unexpected")).unwrap();
    assert!(!super::is_cluster_directory(&bad_log_nested).unwrap());

    // Subdirectory inside `compact/` is refused.
    let bad_compact_nested = tmp.0.join(format!("{}.sqlite.log", "3".repeat(64)));
    std::fs::create_dir_all(bad_compact_nested.join("e1/compact/nested")).unwrap();
    assert!(!super::is_cluster_directory(&bad_compact_nested).unwrap());

    // Hex-named `.sqlite.restore` with non-numeric spool, stray file, or unexpected subdir is refused.
    let bad_restore_name = tmp.0.join(format!("{}.sqlite.restore", "d".repeat(64)));
    std::fs::create_dir_all(bad_restore_name.join("other")).unwrap();
    assert!(!super::is_cluster_directory(&bad_restore_name).unwrap());

    let bad_restore_file = tmp.0.join(format!("{}.sqlite.restore", "4".repeat(64)));
    std::fs::create_dir_all(&bad_restore_file).unwrap();
    std::fs::write(bad_restore_file.join("stray.txt"), "keep").unwrap();
    assert!(!super::is_cluster_directory(&bad_restore_file).unwrap());

    let bad_spool_file = tmp.0.join(format!("{}.sqlite.restore", "5".repeat(64)));
    std::fs::create_dir_all(bad_spool_file.join("0")).unwrap();
    std::fs::write(bad_spool_file.join("0/stray.txt"), "keep").unwrap();
    assert!(!super::is_cluster_directory(&bad_spool_file).unwrap());

    let bad_restore_inner = tmp.0.join(format!("{}.sqlite.restore", "e".repeat(64)));
    std::fs::create_dir_all(bad_restore_inner.join("0/other")).unwrap();
    assert!(!super::is_cluster_directory(&bad_restore_inner).unwrap());

    // Subdirectories inside `files/` or `lanes/` (both numbered spool and legacy) are refused.
    let bad_files_nested = tmp.0.join(format!("{}.sqlite.restore", "6".repeat(64)));
    std::fs::create_dir_all(bad_files_nested.join("0/files/nested")).unwrap();
    assert!(!super::is_cluster_directory(&bad_files_nested).unwrap());

    let bad_lanes_nested = tmp.0.join(format!("{}.sqlite.restore", "7".repeat(64)));
    std::fs::create_dir_all(bad_lanes_nested.join("0/lanes/nested")).unwrap();
    assert!(!super::is_cluster_directory(&bad_lanes_nested).unwrap());

    let bad_legacy_nested = tmp.0.join(format!("{}.sqlite.restore", "8".repeat(64)));
    std::fs::create_dir_all(bad_legacy_nested.join("files/nested")).unwrap();
    assert!(!super::is_cluster_directory(&bad_legacy_nested).unwrap());

    // Symlink inside or at the top level of a cluster dir is refused.
    #[cfg(unix)]
    {
        let sym_log = tmp.0.join(format!("{}.sqlite.log", "f".repeat(64)));
        std::fs::create_dir_all(sym_log.join("e1")).unwrap();
        std::os::unix::fs::symlink(tmp.0.join("target"), sym_log.join("e1/link")).unwrap();
        assert!(!super::is_cluster_directory(&sym_log).unwrap());

        let top_symlink = tmp.0.join(format!("{}.sqlite.log", "9".repeat(64)));
        std::os::unix::fs::symlink(&log_dir, &top_symlink).unwrap();
        assert!(!super::is_cluster_directory(&top_symlink).unwrap());
    }
}

#[test]
fn is_cluster_directory_accepts_real_restore_and_compact_output() {
    run_local(async {
        let bucket = crate::Bucket::new(crate::bucket::memory::Memory::default(), "");
        let registry = Rc::new(crate::Registry::new(bucket.clone(), "node-a", "a:1", LEASE));
        registry.renew(1).await.unwrap();
        let leader = super::Leaders::new(bucket.clone());
        let root = TempDir::new("real-cluster-dir");
        let actor_id = "b".repeat(64);
        let (leadership, layout, epoch) =
            open_actor_on_leader(&bucket, &registry, &leader, &actor_id, &root.0).await;
        assert_eq!(epoch, 1);
        let db_path = layout.place(DB).unwrap();
        write_single_wal_commit(&leader, &actor_id, &db_path);
        leader.commit(&leadership, NS, &actor_id).await.unwrap();

        // Run compaction on the real epoch log directory.
        let log_dir = super::cache_root(&db_path);
        let epoch_dir = log_dir.join("e1");
        let log = crate::log::Log::new(bucket.at(&format!(
            "{}{}",
            bucket.prefix(),
            crate::object_prefix(NS, &actor_id)
        )));
        let files = log.files(1).await.unwrap();
        let local_files: Vec<_> = files
            .iter()
            .copied()
            .map(|f| (f, epoch_dir.join(f.name())))
            .collect();
        let _snapshot = crate::log::compact(&local_files, &epoch_dir).unwrap();
        assert!(super::is_cluster_directory(&log_dir).unwrap());

        // Run a real restore into a numbered spool under `<id>.sqlite.restore`.
        let restore_dir = super::restore_root(&db_path);
        let spool = super::open_spool(&restore_dir, 0).unwrap();
        let (_end, lanes) = crate::log::restore(&log, 1, &spool, &super::Share::none())
            .await
            .unwrap();
        assert_eq!(lanes.len(), 1);
        assert!(super::is_cluster_directory(&restore_dir).unwrap());
    });
}

#[test]
fn has_pending_tracks_unflushed_capture_entries() {
    run_local(async {
        let bucket = crate::Bucket::new(crate::bucket::memory::Memory::default(), "");
        let registry = Rc::new(crate::Registry::new(bucket.clone(), "node-a", "a:1", LEASE));
        registry.renew(1).await.unwrap();
        let leader = super::Leaders::new(bucket.clone());
        let root = TempDir::new("has-pending");

        // Unknown actor has nothing pending.
        assert!(!leader.has_pending(NS, "missing"));

        let (leadership, layout, epoch) =
            open_actor_on_leader(&bucket, &registry, &leader, "a", &root.0).await;
        assert!(!leader.has_pending(NS, "a"));

        // While the object lock is held, `has_pending` conservatively reports true.
        let locked_pending = leader
            .while_locked(NS, "a", async { leader.has_pending(NS, "a") })
            .await;
        assert!(locked_pending);
        assert!(!leader.has_pending(NS, "a"));

        // A WAL commit makes `has_pending` true until `commit()` uploads it.
        let db_path = layout.place(DB).unwrap();
        write_single_wal_commit(&leader, "a", &db_path);
        assert!(leader.has_pending(NS, "a"));
        leader.commit(&leadership, NS, "a").await.unwrap();
        assert!(!leader.has_pending(NS, "a"));

        // Open a facet lane, write a commit, and flush it.
        let facet_lane = "src/db";
        let facet_path = layout.place(facet_lane).unwrap();
        leader.open_lane(NS, "a", &facet_path, facet_lane).unwrap();
        let facet_file = facet_path.file_name().unwrap().to_str().unwrap().to_owned();
        let page_data = vec![0x77u8; PAGE];
        std::fs::write(&facet_path, &page_data).unwrap();
        let mut header = vec![0u8; 32];
        header[8..12].copy_from_slice(&(PAGE as u32).to_be_bytes());
        leader.wal_write(NS, "a", &facet_file, 0, &header);
        let mut frame = vec![0u8; 24];
        frame[0..4].copy_from_slice(&1u32.to_be_bytes());
        frame[4..8].copy_from_slice(&1u32.to_be_bytes());
        frame.extend_from_slice(&page_data);
        leader.wal_write(NS, "a", &facet_file, 32, &frame);
        assert!(leader.has_pending(NS, "a"));
        leader.commit(&leadership, NS, "a").await.unwrap();
        assert!(!leader.has_pending(NS, "a"));

        // `clone_lanes` queues a CloneLane record without uploading.
        leader
            .clone_lanes(NS, "a", "src/", "dst/", &layout)
            .unwrap();
        assert!(leader.has_pending(NS, "a"));
        leader.commit(&leadership, NS, "a").await.unwrap();
        assert!(!leader.has_pending(NS, "a"));

        // `delete_lanes` queues a DeleteLane record without uploading.
        leader.delete_lanes(NS, "a", "dst/").unwrap();
        assert!(leader.has_pending(NS, "a"));
        leader.commit(&leadership, NS, "a").await.unwrap();
        assert!(!leader.has_pending(NS, "a"));

        // `database_reset` queues DeleteLane records; `flush_and_discard` uploads them
        // and leaves the object neither held, retiring, nor dormant.
        leader.database_reset(NS, "a", "a.sqlite");
        assert!(leader.has_pending(NS, "a"));
        leader.retire(NS, "a");
        assert!(!leader.has_pending(NS, "a"));
        leader.flush_and_discard(NS, "a", epoch).await;
        assert!(!leader.holds(NS, "a"));
        assert!(!leader.busy(NS, "a"));
        assert_eq!(leader.dormant(NS, "a"), None);

        // Restoring from epoch 1 sees the flushed reset (no live lanes left).
        let log = crate::log::Log::new(bucket.at(&format!(
            "{}{}",
            bucket.prefix(),
            crate::object_prefix(NS, "a")
        )));
        let spool = root.0.join("verify-reset");
        let (_, lanes) = crate::log::restore(&log, epoch as u32, &spool, &super::Share::none())
            .await
            .unwrap();
        assert!(
            lanes.is_empty(),
            "expected reset lanes to be empty: {lanes:?}"
        );

        // A lost capture (`last()` is `Err`) cannot be staged, so `has_pending` is false.
        let (_, _, _) = open_actor_on_leader(&bucket, &registry, &leader, "lost", &root.0).await;
        leader.wal_write(NS, "lost", "uncaptured.sqlite", 0, &[0u8; 32]);
        assert!(!leader.has_pending(NS, "lost"));
    });
}
