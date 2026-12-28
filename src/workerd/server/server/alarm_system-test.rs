// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

use std::sync::Arc;
use std::sync::atomic::AtomicUsize;
use std::sync::atomic::Ordering;

use cluster::AlarmMutation;
use cluster::ServedNamespaces;
use cluster::encode_alarm_name;
use sqlite_rs::Vfs;
use sqlite_rs::VfsOptions;
use sqlite_rs::WalObserver;

use super::*;

struct CountingObserver {
    writes: Arc<AtomicUsize>,
}

impl WalObserver for CountingObserver {
    fn wal_write(&self, _path: &str, _offset: u64, _data: &[u8]) {
        self.writes.fetch_add(1, Ordering::Relaxed);
    }
}

struct TempDir(PathBuf);

impl TempDir {
    fn new(tag: &str) -> Self {
        let dir = std::env::temp_dir().join(format!(
            "workerd-alarm-system-test-{tag}-{}-{}",
            std::process::id(),
            cluster::random_id()
        ));
        std::fs::create_dir_all(&dir).unwrap();
        Self(dir)
    }

    fn path_str(&self) -> &str {
        self.0.to_str().unwrap()
    }
}

impl Drop for TempDir {
    fn drop(&mut self) {
        let _ = std::fs::remove_dir_all(&self.0);
    }
}

fn open_observed(tag: &str) -> (TempDir, SystemAlarmsDb, Arc<AtomicUsize>) {
    let dir = TempDir::new(tag);
    let writes = Arc::new(AtomicUsize::new(0));
    let vfs = Vfs::on_disk_observed(
        dir.path_str(),
        VfsOptions::new().without_sync(),
        CountingObserver {
            writes: Arc::clone(&writes),
        },
    )
    .unwrap();
    let db = SystemAlarmsDb::open(&vfs).unwrap();
    (dir, db, writes)
}

#[test]
fn queries_and_backoff_emit_zero_wal_writes() {
    let (_dir, db, writes) = open_observed("zero-wal");
    let changed = db
        .apply_mutation(&AlarmMutation::Set {
            namespace: "ns1".into(),
            actor: "a1".into(),
            due_ms: Some(1_000),
            name_b64: encode_alarm_name(Some(b"hello")),
            epoch: 1,
            seq: 1,
            owner_node: Some("node-a".into()),
        })
        .unwrap();
    assert!(changed);
    assert!(writes.load(Ordering::Relaxed) > 0);

    // Reset counter after persistent write: all due-alarm queries, namespace
    // filtering, and wake-backoff bookkeeping must emit zero WAL writes.
    writes.store(0, Ordering::Relaxed);

    let served = ServedNamespaces::Only(vec!["ns1".into(), "ns2".into()]);
    let due = db
        .query_due(&served, 1_000, 10, |_, _, _, _| false)
        .unwrap();
    assert_eq!(due.len(), 1);
    assert_eq!(db.record_wake_attempt("ns1", "a1", 1_000, 2_000), 0);
    let next = db.next_wake_ms(&served, 1_000).unwrap();
    assert_eq!(next, Some(3_000));
    let served2 = ServedNamespaces::Only(vec!["ns2".into()]);
    assert!(
        db.query_due(&served2, 5_000, 10, |_, _, _, _| false)
            .unwrap()
            .is_empty()
    );

    assert_eq!(
        writes.load(Ordering::Relaxed),
        0,
        "wake queries and backoff updates must emit zero WAL writes"
    );
}

#[test]
fn set_clear_and_opened_respect_epoch_seq_ordering() {
    let (_dir, db, _) = open_observed("ordering");
    let set = |due_ms, epoch, seq, owner: Option<&str>| AlarmMutation::Set {
        namespace: "ns".into(),
        actor: "a".into(),
        due_ms,
        name_b64: None,
        epoch,
        seq,
        owner_node: owner.map(str::to_owned),
    };
    let opened = |due_ms, epoch, owner: &str| AlarmMutation::Opened {
        namespace: "ns".into(),
        actor: "a".into(),
        due_ms,
        name_b64: None,
        epoch,
        owner_node: Some(owner.into()),
    };

    // Initial Set(epoch=1, seq=2, due=200) inserts.
    assert!(
        db.apply_mutation(&set(Some(200), 1, 2, Some("n1")))
            .unwrap()
    );
    assert_eq!(db.count().unwrap(), 1);

    // Stale Set/Clear(epoch=1, seq=1) and identical replay(epoch=1, seq=2) are ignored.
    assert!(
        !db.apply_mutation(&set(Some(100), 1, 1, Some("n1")))
            .unwrap()
    );
    assert!(!db.apply_mutation(&set(None, 1, 1, None)).unwrap());
    assert_eq!(db.count().unwrap(), 1);
    assert!(
        !db.apply_mutation(&set(Some(200), 1, 2, Some("n1")))
            .unwrap()
    );

    // Clear(epoch=1, seq=2) deletes; a redundant Clear(epoch=1, seq=3) is a no-op.
    assert!(db.apply_mutation(&set(None, 1, 2, None)).unwrap());
    assert_eq!(db.count().unwrap(), 0);
    assert!(!db.apply_mutation(&set(None, 1, 3, None)).unwrap());

    // Set at epoch=2, seq=1 -> stale Clear(epoch=1) is ignored, and stale
    // Opened(epoch=1), later Opened(epoch=2), AND earlier Opened(epoch=2) are
    // all ignored for due_ms because seq >= 1 already ran in epoch 2.
    assert!(
        db.apply_mutation(&set(Some(500), 2, 1, Some("n2")))
            .unwrap()
    );
    assert!(!db.apply_mutation(&set(None, 1, 99, None)).unwrap());
    assert!(!db.apply_mutation(&opened(50, 1, "n1")).unwrap());
    assert!(!db.apply_mutation(&opened(600, 2, "n2")).unwrap());
    assert!(!db.apply_mutation(&opened(400, 2, "n2")).unwrap());
    let due = db
        .query_due(&ServedNamespaces::All, 1_000, 10, |_, _, _, _| false)
        .unwrap();
    assert_eq!(due[0].due_ms, 500);

    // Opened at higher epoch=3 replaces even with a later due_ms=900 and resets seq to 0;
    // another Opened at epoch=3 (still seq=0) with an earlier due_ms=800 updates due_ms.
    assert!(db.apply_mutation(&opened(900, 3, "n3")).unwrap());
    assert!(db.apply_mutation(&opened(800, 3, "n3")).unwrap());
    let due = db
        .query_due(&ServedNamespaces::All, 1_000, 10, |_, _, _, _| false)
        .unwrap();
    assert_eq!(due[0].due_ms, 800);
    assert_eq!(due[0].owner_node.as_deref(), Some("n3"));
}

#[test]
fn name_blob_preserves_arbitrary_bytes_and_coalesces() {
    let (_dir, db, _) = open_observed("names");
    // Non-UTF-8 / WTF-8 lone surrogate bytes and empty byte slice.
    let raw_name: Vec<u8> = vec![0xed, 0xa0, 0x80, 0x00, 0xff];

    db.apply_mutation(&AlarmMutation::Set {
        namespace: "ns".into(),
        actor: "surrogate".into(),
        due_ms: Some(100),
        name_b64: encode_alarm_name(Some(&raw_name)),
        epoch: 1,
        seq: 1,
        owner_node: None,
    })
    .unwrap();
    // Subsequent nameless Set preserves the stored name.
    db.apply_mutation(&AlarmMutation::Set {
        namespace: "ns".into(),
        actor: "surrogate".into(),
        due_ms: Some(150),
        name_b64: None,
        epoch: 1,
        seq: 2,
        owner_node: None,
    })
    .unwrap();
    // Empty name (`idFromName("")`) is distinct from None.
    db.apply_mutation(&AlarmMutation::Set {
        namespace: "ns".into(),
        actor: "empty".into(),
        due_ms: Some(120),
        name_b64: encode_alarm_name(Some(b"")),
        epoch: 1,
        seq: 1,
        owner_node: None,
    })
    .unwrap();

    let due = db
        .query_due(&ServedNamespaces::All, 200, 10, |_, _, _, _| false)
        .unwrap();
    assert_eq!(due.len(), 2);
    assert_eq!(due[0].actor, "empty");
    assert_eq!(due[0].name.as_deref(), Some(&b""[..]));
    assert_eq!(due[1].actor, "surrogate");
    assert_eq!(due[1].name.as_deref(), Some(raw_name.as_slice()));
}

#[test]
fn served_namespace_filtering_and_backoff_do_not_starve_due_queries() {
    let (_dir, db, _) = open_observed("filter-backoff");

    // Insert an overdue alarm in an unserved namespace, plus 3 alarms in a served namespace.
    for (ns, actor, due_ms) in [
        ("ns-unserved", "u1", 10),
        ("ns-served", "a1", 100),
        ("ns-served", "a2", 200),
        ("ns-served", "a3", 5_000),
    ] {
        db.apply_mutation(&AlarmMutation::Set {
            namespace: ns.into(),
            actor: actor.into(),
            due_ms: Some(due_ms),
            name_b64: None,
            epoch: 1,
            seq: 1,
            owner_node: Some("node-a".into()),
        })
        .unwrap();
    }

    // Empty served set skips everything and returns no next wake.
    let empty = ServedNamespaces::Only(vec![]);
    assert!(
        db.query_due(&empty, 10_000, 10, |_, _, _, _| false)
            .unwrap()
            .is_empty()
    );
    assert_eq!(db.next_wake_ms(&empty, 10_000).unwrap(), None);

    // Unserved namespace is invisible when only `ns-served` is served.
    let served = ServedNamespaces::Only(vec!["ns-served".into()]);
    let first = db.query_due(&served, 300, 1, |_, _, _, _| false).unwrap();
    assert_eq!(first.len(), 1);
    assert_eq!(first[0].actor, "a1");

    // Put `a1` into wake backoff (retry at 300 + 1000 = 1300). With `limit = 1`,
    // `a2` must NOT be starved behind `a1`!
    assert_eq!(db.record_wake_attempt("ns-served", "a1", 300, 1_000), 0);
    let second = db.query_due(&served, 300, 1, |_, _, _, _| false).unwrap();
    assert_eq!(second.len(), 1);
    assert_eq!(second[0].actor, "a2");

    // Put `a2` into backoff too (retry at 1300): nothing is due at 300, and
    // `next_wake_ms` returns 1300 (earlier than `a3`'s 5000).
    assert_eq!(db.record_wake_attempt("ns-served", "a2", 300, 1_000), 0);
    assert!(
        db.query_due(&served, 300, 10, |_, _, _, _| false)
            .unwrap()
            .is_empty()
    );
    assert_eq!(db.next_wake_ms(&served, 300).unwrap(), Some(1_300));

    // At t = 1300, expired backoff entries (retry_after_ms <= now_ms) do not cause
    // `next_wake_ms` to return <= now_ms (preventing a 0ms spin), and both are due.
    assert_eq!(db.next_wake_ms(&served, 1_300).unwrap(), Some(5_000));
    let retried = db
        .query_due(&served, 1_300, 10, |_, _, _, _| false)
        .unwrap();
    assert_eq!(retried.len(), 2);

    // Skipping an in-flight actor hides only that actor without starving siblings.
    let skipped = db
        .query_due(&served, 1_300, 10, |_, actor, _, _| actor == "a1")
        .unwrap();
    assert_eq!(skipped.len(), 1);
    assert_eq!(skipped[0].actor, "a2");

    // Updating `a1` clears its backoff immediately.
    assert_eq!(db.record_wake_attempt("ns-served", "a1", 1_300, 1_000), 1);
    assert!(
        db.query_due(&served, 1_300, 10, |_, _, _, _| false)
            .unwrap()
            .iter()
            .all(|d| d.actor != "a1")
    );
    db.apply_mutation(&AlarmMutation::Set {
        namespace: "ns-served".into(),
        actor: "a1".into(),
        due_ms: Some(1_250),
        name_b64: None,
        epoch: 1,
        seq: 2,
        owner_node: Some("node-a".into()),
    })
    .unwrap();
    assert!(
        db.query_due(&served, 1_300, 10, |_, _, _, _| false)
            .unwrap()
            .iter()
            .any(|d| d.actor == "a1")
    );

    // ServedNamespaces::All exposes `ns-unserved` too (legacy node compatibility).
    let all = db
        .query_due(&ServedNamespaces::All, 50, 10, |_, _, _, _| false)
        .unwrap();
    assert_eq!(all.len(), 1);
    assert_eq!(all[0].namespace, "ns-unserved");
}

#[test]
fn healthy_owner_rows_are_deferred_until_grace_while_orphans_wake_immediately() {
    let (_dir, db, _) = open_observed("healthy-owner-grace");
    let grace_ms = 20_000;
    for (actor, due_ms, owner) in [
        ("healthy", 1_000, Some("node-live")),
        ("orphan", 1_500, Some("node-dead")),
        ("unknown-owner", 1_600, None),
    ] {
        db.apply_mutation(&AlarmMutation::Set {
            namespace: "ns".into(),
            actor: actor.into(),
            due_ms: Some(due_ms),
            name_b64: None,
            epoch: 1,
            seq: 1,
            owner_node: owner.map(str::to_owned),
        })
        .unwrap();
    }

    let served = ServedNamespaces::Only(vec!["ns".into()]);
    let serving = vec!["node-live".to_owned(), "node-peer".to_owned()];

    // At t = 5_000 (within grace of `healthy`'s due_ms + 20_000 = 21_000),
    // `healthy` is skipped without consuming the wake limit, while `orphan` and
    // `unknown-owner` wake immediately and `earliest_deferred` records 21_000.
    let mut earliest_deferred: Option<u64> = None;
    let due = db
        .query_due(&served, 5_000, 1, |_, _, due_ms, owner| {
            if let Some(wake_at) =
                healthy_owner_deferred_until(&serving, owner, due_ms, grace_ms, 5_000)
            {
                earliest_deferred = Some(earliest_deferred.map_or(wake_at, |e| e.min(wake_at)));
                return true;
            }
            false
        })
        .unwrap();
    assert_eq!(due.len(), 1);
    assert_eq!(due[0].actor, "orphan");
    assert_eq!(earliest_deferred, Some(21_000));

    // If `node-live` dies or starts draining (drops out of `serving`), `healthy`
    // wakes immediately at t = 5_000 without waiting for `due_ms + grace_ms`.
    let after_death = vec!["node-peer".to_owned()];
    let mut deferred_after_death = None;
    let due = db
        .query_due(&served, 5_000, 10, |_, _, due_ms, owner| {
            if let Some(wake_at) =
                healthy_owner_deferred_until(&after_death, owner, due_ms, grace_ms, 5_000)
            {
                deferred_after_death = Some(wake_at);
                return true;
            }
            false
        })
        .unwrap();
    assert_eq!(deferred_after_death, None);
    assert_eq!(
        due.iter().map(|d| d.actor.as_str()).collect::<Vec<_>>(),
        vec!["healthy", "orphan", "unknown-owner"]
    );

    // Even if `node-live` stays in `serving`, once `now >= due_ms + grace_ms`
    // (t = 21_000), the fallback wakes `healthy`.
    let due = db
        .query_due(&served, 21_000, 10, |_, _, due_ms, owner| {
            healthy_owner_deferred_until(&serving, owner, due_ms, grace_ms, 21_000).is_some()
        })
        .unwrap();
    assert_eq!(due[0].actor, "healthy");
}

#[test]
fn invalid_base64_name_rejected_as_bad_request() {
    let (_dir, db, _) = open_observed("bad-b64");
    let err = db
        .apply_mutation(&AlarmMutation::Set {
            namespace: "ns".into(),
            actor: "a".into(),
            due_ms: Some(100),
            name_b64: Some("not!valid!base64!!!".into()),
            epoch: 1,
            seq: 1,
            owner_node: None,
        })
        .unwrap_err();
    match err {
        ApplyError::BadRequest(msg) => assert!(msg.contains("invalid alarm name_b64"), "{msg}"),
        ApplyError::Storage(e) => panic!("expected BadRequest, got Storage: {}", e.description()),
    }
    assert_eq!(db.count().unwrap(), 0);
}

#[test]
fn layout_uses_disk_root_and_reclaims_only_unlocked_siblings() {
    let root = TempDir::new("layout-disk");
    let parent = root.0.join(".workerd-system-alarms");
    let live = SystemAlarmsLayout::new("node-live", Some(parent.clone()));
    live.ensure_dir().unwrap();
    assert!(live.dir.starts_with(&parent));
    assert!(live.dir.join(".lock").is_file());

    // Simulate a crashed process whose `.lock` file carries LOCK_MARKER (with `alarms.sqlite`)
    // and is unlocked, a brand-new sibling mid-startup without `alarms.sqlite`, and a foreign
    // sibling with an unrecognized file that must never be deleted.
    let stale_dir = parent.join("node-crashed");
    std::fs::create_dir_all(stale_dir.join("alarms.sqlite.log/e1")).unwrap();
    std::fs::create_dir_all(stale_dir.join("alarms.sqlite.restore/1")).unwrap();
    std::fs::write(stale_dir.join(".lock"), LOCK_MARKER).unwrap();
    std::fs::write(stale_dir.join("alarms.sqlite"), b"torn").unwrap();
    std::fs::write(stale_dir.join("alarms.sqlite.log/e1/00000001.ltx"), b"ltx").unwrap();

    let starting_dir = parent.join("node-starting");
    std::fs::create_dir_all(&starting_dir).unwrap();
    std::fs::write(starting_dir.join(".lock"), LOCK_MARKER).unwrap();

    let foreign_dir = parent.join("node-foreign");
    std::fs::create_dir_all(&foreign_dir).unwrap();
    std::fs::write(foreign_dir.join(".lock"), LOCK_MARKER).unwrap();
    std::fs::write(foreign_dir.join("alarms.sqlite"), b"torn").unwrap();
    std::fs::write(foreign_dir.join("user-data.txt"), b"keep").unwrap();

    // Starting a new node on the same parent reclaims `node-crashed` without
    // touching `node-live` (locked), `node-starting` (fresh), or `node-foreign`
    // (contains an unrecognized file).
    let successor = SystemAlarmsLayout::new("node-next", Some(parent));
    successor.ensure_dir().unwrap();
    assert!(!stale_dir.exists());
    assert!(starting_dir.exists());
    assert!(foreign_dir.exists());
    assert!(live.dir.exists());
    assert!(successor.dir.exists());

    successor.release_and_remove();
    assert!(!successor.dir.exists());
    live.release_and_remove();
    assert!(!live.dir.exists());
}
