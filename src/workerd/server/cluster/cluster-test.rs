// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

use std::cell::Cell;
use std::path::Path;
use std::rc::Rc;
use std::sync::mpsc;
use std::time::Duration;

use cluster_logic::cache;
use cluster_logic::lease::Timing;
use futures::executor::block_on;
use percent_encoding::percent_decode_str;

use super::Cluster;
use super::Setup;
use super::check_conditional_writes;
use crate::Bucket;
use crate::Entry;
use crate::Error;
use crate::Guard;
use crate::Payload;
use crate::Result;
use crate::Store;
use crate::Version;
use crate::bucket::memory::Memory;
use crate::fake_http::Answer;
use crate::fake_http::Server;
use crate::fake_http::reply;
use crate::gcs::Gcs;
use crate::s3::S3;
use crate::testing::no_env;
use crate::testing::options;

/// Linking, after `join`, opens storage, which on a slow disk takes longer
/// than a lease, in turns of the loop that let nothing else run: the lease
/// thread's rounds, which `join` starts, keep the lease held throughout,
/// and watch the loop only once the node serves (`Cluster::watch`).
#[test]
fn the_lease_holds_however_long_startup_takes_after_join() {
    // Rounds that fence only once the lease thread got no time for most of
    // the lease, and a loop that stands still for less than linking takes.
    let timing = Timing {
        lease_ms: 400,
        interval_ms: 10,
        renew_timeout_ms: 20,
        list_timeout_ms: 20,
        retry_ms: 5,
        renew_attempt_ms: 10,
        list_attempt_ms: 10,
        contended_pause_ms: 5,
        max_skew_ms: 5,
        stall_ms: 50,
    };
    let setup = Setup {
        url: String::new(),
        options: Vec::new(),
        node: "a".into(),
        address: "a:1".into(),
        timing,
        key: vec![0; 32],
    };
    let (fenced, fence) = mpsc::channel();
    let cluster = Cluster::threaded(
        Bucket::memory(""),
        || Ok(Bucket::memory("")),
        setup,
        Box::new(move |reason, _| {
            let _ = fenced.send(reason);
        }),
        Box::new(|body| body()),
    )
    .unwrap();
    block_on(cluster.join()).unwrap();
    // Linking, as one turn of the loop thread that outlasts the lease.
    std::thread::sleep(Duration::from_millis(2 * timing.lease_ms));
    // What an actor database checks before it opens (`require_lease`).
    assert!(cluster.lease_holds());
    assert!(fence.try_recv().is_err());
    // Serving, the loop that stands still from here on fences the node.
    cluster.watch(Box::new(|| 0));
    let reason = fence
        .recv_timeout(Duration::from_millis(10 * timing.lease_ms))
        .unwrap();
    assert!(
        reason.starts_with("its event loop made no progress for "),
        "{reason}"
    );
}

#[test]
fn a_bucket_that_ignores_preconditions_is_refused() {
    block_on(async {
        assert!(
            check_conditional_writes(&Bucket::memory(""), "n.probe", Duration::ZERO)
                .await
                .is_ok()
        );
        let message = |store: Memory| async {
            let bucket = Bucket::new(store, "");
            match check_conditional_writes(&bucket, "n.probe", Duration::ZERO).await {
                Err(Error::Config(message)) => message,
                other => panic!("expected a config error, not {other:?}"),
            }
        };
        let lax = Memory::default();
        lax.ignores_guards.set(true);
        assert!(
            message(lax)
                .await
                .starts_with("the bucket ignores conditional writes")
        );
        let weak = Memory::default();
        weak.never_matches.set(true);
        assert!(
            message(weak)
                .await
                .starts_with("the bucket refused a conditional write whose condition held")
        );
    });
}

/// Every probe write's outcome unknown: what the object holds says which
/// landed, so a store that keeps preconditions passes and one that ignores
/// them does not. A store whose versions never match is refused even so:
/// its refusals of a write whose guard held read as a copy still in
/// progress, which the write waits out, `PAUSE` at a time, and is refused.
#[test]
fn probe_writes_of_unknown_outcome_are_settled_by_reading_the_probe() {
    const PAUSE: Duration = Duration::from_millis(1);
    let runtime = tokio::runtime::Builder::new_current_thread()
        .enable_time()
        .build()
        .unwrap();
    runtime.block_on(async {
        // More unknown outcomes than the probe's writes take, so that none
        // ends because they ran out; `check` counts the writes.
        const INJECTED: usize = 32;
        let check = |store: Memory| async {
            store
                .unknown
                .borrow_mut()
                .extend(["n.probe"; INJECTED].map(str::to_owned));
            let unknown = store.unknown.clone();
            let checked = check_conditional_writes(&Bucket::new(store, ""), "n.probe", PAUSE).await;
            let writes = INJECTED - unknown.borrow().len();
            (checked, writes)
        };
        let refused = |checked: &crate::Result<()>| match checked {
            Err(Error::Config(message)) => message.clone(),
            other => panic!("expected a config error, not {other:?}"),
        };
        let (checked, writes) = check(Memory::default()).await;
        checked.unwrap();
        assert_eq!(writes, 4);
        let lax = Memory::default();
        lax.ignores_guards.set(true);
        let (checked, writes) = check(lax).await;
        assert!(refused(&checked).starts_with("the bucket ignores conditional writes"));
        assert_eq!(writes, 4);
        // Each write whose guard held, the replacement and the stale one,
        // is written three times.
        let weak = Memory::default();
        weak.never_matches.set(true);
        let (checked, writes) = check(weak).await;
        assert!(
            refused(&checked)
                .starts_with("the bucket refused a conditional write whose condition held")
        );
        assert_eq!(writes, 8);
    });
}

/// A store that keeps each object under `b/` before its key, as one that
/// takes only virtual-hosted-style requests keeps a path-style request's,
/// whose listings under a key then show nothing, or with `fails` fail.
struct Misfiled {
    inner: Rc<Memory>,
    fails: bool,
}

#[async_trait::async_trait(?Send)]
impl Store for Misfiled {
    async fn get(&self, key: &str, to: Option<&Path>) -> Result<Option<(Vec<u8>, Version)>> {
        self.inner.get(&format!("b/{key}"), to).await
    }

    async fn put(
        &self,
        key: &str,
        body: Payload,
        guard: Option<Guard>,
        metadata: &[(&str, String)],
    ) -> Result<Option<Version>> {
        self.inner
            .put(&format!("b/{key}"), body, guard, metadata)
            .await
    }

    async fn list(&self, prefix: &str) -> Result<Vec<Entry>> {
        if self.fails {
            return Err(Error::Http(format!("LIST {prefix}: 404 NoSuchKey")));
        }
        self.inner.list(prefix).await
    }

    async fn delete(&self, key: &str) -> Result<()> {
        self.inner.delete(&format!("b/{key}")).await
    }
}

/// What the storage check says of a store that reads and writes each key
/// but lists it elsewhere: it names the likely cause and the option.
#[test]
fn a_bucket_that_does_not_list_the_probe_is_refused() {
    block_on(async {
        let addressing = " For an s3:// bucket, set aws_virtual_hosted_style_request or \
                          AWS_VIRTUAL_HOSTED_STYLE_REQUEST to the store's addressing style";
        for (fails, why) in [
            (
                false,
                "does not show the object just written there: the store may keep objects \
                 under other keys than requests name, as one that takes only \
                 virtual-hosted-style requests does with path-style ones.",
            ),
            (
                true,
                "failed (bucket: LIST n.probe: 404 NoSuchKey): the credentials may not allow \
                 listing it, which the cluster needs, or the store may take only \
                 virtual-hosted-style requests.",
            ),
        ] {
            let inner = Rc::new(Memory::default());
            let store = Misfiled {
                inner: inner.clone(),
                fails,
            };
            let bucket = Bucket::new(store, "");
            let checked = check_conditional_writes(&bucket, "n.probe", Duration::ZERO).await;
            let Err(Error::Config(message)) = checked else {
                panic!("a store that misfiles its objects passed");
            };
            assert_eq!(
                message,
                format!("a listing of the bucket under n.probe {why}{addressing}")
            );
            // The probe is gone all the same.
            assert!(inner.list("").await.unwrap().is_empty());
        }
    });
}

/// Which store `fake_store` serves.
#[derive(Clone, Copy, PartialEq, Eq)]
enum Fake {
    /// S3's dialect, path-style: an object's key is its path after `/b/`.
    S3,
    /// S3's dialect, from a store that takes only virtual-hosted-style
    /// requests: an object's key is its whole path, and a listing is a GET
    /// of `/`.
    VirtualHostedS3,
    /// Cloud Storage's XML API, path-style.
    Gcs,
}

/// The objects of a `fake_store`, each with its version.
type Objects = std::sync::Arc<std::sync::Mutex<std::collections::BTreeMap<String, u64>>>;

/// A store of the calls the storage check makes: a PUT on a precondition,
/// a DELETE and a `ListObjectsV2` of a prefix. It reads no object.
async fn fake_store(fake: Fake) -> (Server, Objects) {
    let objects = Objects::default();
    let stored = objects.clone();
    let writes = std::sync::atomic::AtomicU64::new(0);
    let server = Server::serving(move |request, _| {
        let n = || writes.fetch_add(1, std::sync::atomic::Ordering::SeqCst) + 1;
        fake_answer(fake, request, &mut stored.lock().unwrap(), n)
    })
    .await;
    (server, objects)
}

/// How a `fake_store` of `objects` answers `request`; `next` numbers a
/// write's version.
fn fake_answer(
    fake: Fake,
    request: &crate::fake_http::Request,
    objects: &mut std::collections::BTreeMap<String, u64>,
    next: impl Fn() -> u64,
) -> Answer {
    let path = percent_decode_str(&request.path).decode_utf8_lossy();
    let key = match fake {
        Fake::VirtualHostedS3 => path.strip_prefix('/'),
        Fake::S3 | Fake::Gcs => path.strip_prefix("/b/"),
    };
    let key = key.unwrap_or_default().to_owned();
    let query: Vec<(&str, String)> = request
        .query
        .split('&')
        .filter_map(|pair| pair.split_once('='))
        .map(|(name, value)| (name, percent_decode_str(value).decode_utf8_lossy().into()))
        .collect();
    let param = |name| {
        query
            .iter()
            .find(|(n, _)| *n == name)
            .map(|(_, v)| v.as_str())
    };
    match request.method.as_str() {
        "GET" if key.is_empty() && param("list-type") == Some("2") => {
            let prefix = param("prefix").unwrap_or_default();
            let listed = objects.iter().filter(|(key, _)| key.starts_with(prefix));
            let contents = listed.fold(String::new(), |xml, (key, n)| {
                xml + &format!(
                    "<Contents><Key>{key}</Key><Size>1</Size>\
                     <LastModified>2026-10-12T23:10:55.123Z</LastModified>\
                     <ETag>\"{n}\"</ETag><Generation>{n}</Generation></Contents>"
                )
            });
            reply(
                200,
                &format!("<ListBucketResult>{contents}</ListBucketResult>"),
            )
        }
        "PUT" if !holds(fake, request, objects.get(&key).copied()) => {
            reply(412, "<Error><Code>PreconditionFailed</Code></Error>")
        }
        "PUT" => {
            let n = next();
            objects.insert(key, n);
            let version = match fake {
                Fake::Gcs => ("x-goog-generation".to_owned(), n.to_string()),
                Fake::S3 | Fake::VirtualHostedS3 => ("etag".to_owned(), format!("\"{n}\"")),
            };
            Answer::Reply {
                status: 200,
                headers: vec![version],
                body: String::new(),
            }
        }
        "DELETE" => {
            objects.remove(&key);
            reply(204, "")
        }
        _ => reply(404, "<Error><Code>NoSuchKey</Code></Error>"),
    }
}

/// Whether the precondition of a PUT to a `fake_store` holds for the
/// object's version `current`.
fn holds(fake: Fake, request: &crate::fake_http::Request, current: Option<u64>) -> bool {
    let header = |name| request.header(name);
    let is = |version: &str| current.is_some_and(|c| c.to_string() == version);
    match fake {
        Fake::Gcs => match header("x-goog-if-generation-match") {
            Some("0") => current.is_none(),
            Some(generation) => is(generation),
            None => true,
        },
        Fake::S3 | Fake::VirtualHostedS3 => match (header("if-none-match"), header("if-match")) {
            (Some("*"), _) => current.is_none(),
            (_, Some(etag)) => is(etag.trim_matches('"')),
            _ => true,
        },
    }
}

/// The storage check of `bucket`, as a node runs it on its probe.
async fn check(bucket: &Bucket) -> Result<()> {
    check_conditional_writes(bucket, "nodes/n.probe", Duration::from_millis(1)).await
}

/// The listing of the probe passes on every dialect the check runs on.
#[test]
fn the_storage_check_passes_on_every_dialect() {
    use crate::azure_fake;

    let runtime = tokio::runtime::Builder::new_current_thread()
        .enable_all()
        .build()
        .unwrap();
    runtime.block_on(async {
        let (server, objects) = fake_store(Fake::S3).await;
        let endpoint = format!("http://{}", server.host);
        let given = options(&[
            ("aws_endpoint", &endpoint),
            ("aws_access_key_id", "k"),
            ("aws_secret_access_key", "s"),
        ]);
        let (s3, prefix) = S3::with_env("s3://b/pre", &given, &no_env()).unwrap();
        check(&Bucket::new(s3, &prefix)).await.unwrap();
        assert!(objects.lock().unwrap().is_empty());
        let listings = server.take().into_iter().filter(|r| r.method == "GET");
        let listings: Vec<_> = listings.map(|r| (r.path, r.query)).collect();
        assert_eq!(
            listings,
            [(
                "/b/".to_owned(),
                "list-type=2&prefix=pre%2Fnodes%2Fn.probe".to_owned()
            )]
        );

        let (server, objects) = fake_store(Fake::Gcs).await;
        let host = server.host.clone();
        let env = move |name: &str| (name == "STORAGE_EMULATOR_HOST").then(|| host.clone());
        let (gcs, prefix) = Gcs::with_env("gs://b/pre", &[], &env, None).unwrap();
        check(&Bucket::new(gcs, &prefix)).await.unwrap();
        assert!(objects.lock().unwrap().is_empty());

        let azure = azure_fake::Fake::new(azure_fake::Auth::SharedKey).await;
        check(&azure.bucket("pre")).await.unwrap();
        assert!(azure.state().blobs.is_empty());
    });
}

/// A store that takes only virtual-hosted-style requests, at an endpoint
/// that names the bucket in its host: a path-style client reads and writes
/// keys under `b/` there, and its listing is a GET of the object `b/`. The
/// storage check refuses it, and passes once requests are virtual-hosted.
#[test]
fn the_storage_check_refuses_path_style_requests_to_a_virtual_hosted_store() {
    let runtime = tokio::runtime::Builder::new_current_thread()
        .enable_all()
        .build()
        .unwrap();
    runtime.block_on(async {
        let (server, objects) = fake_store(Fake::VirtualHostedS3).await;
        let port = server.host.rsplit_once(':').unwrap().1;
        let host = format!("b.check.test:{port}");
        server.alias(&host);
        let bucket = |style: &str| {
            let endpoint = format!("http://{host}");
            let given = options(&[
                ("aws_endpoint", &endpoint),
                ("aws_virtual_hosted_style_request", style),
                ("aws_access_key_id", "k"),
                ("aws_secret_access_key", "s"),
            ]);
            let (s3, prefix) = S3::with_env("s3://b/pre", &given, &no_env()).unwrap();
            Bucket::new(s3, &prefix)
        };
        let Err(Error::Config(message)) = check(&bucket("")).await else {
            panic!("a path-style client of a virtual-hosted store passed");
        };
        assert!(
            message.starts_with(
                "a listing of the bucket under nodes/n.probe failed (bucket: LIST \
                 pre/nodes/n.probe: 404 NoSuchKey)"
            ),
            "{message}"
        );
        assert!(
            message.contains("aws_virtual_hosted_style_request"),
            "{message}"
        );
        let written = server.take().into_iter().find(|r| r.method == "PUT");
        assert_eq!(written.unwrap().path, "/b/pre/nodes/n.probe");
        assert!(objects.lock().unwrap().is_empty());
        check(&bucket("true")).await.unwrap();
        let written = server.take().into_iter().find(|r| r.method == "PUT");
        assert_eq!(written.unwrap().path, "/pre/nodes/n.probe");
        assert!(objects.lock().unwrap().is_empty());
    });
}

fn cluster(bucket: &Bucket, node: &str) -> Rc<Cluster> {
    let setup = Setup {
        url: String::new(),
        options: Vec::new(),
        node: node.to_owned(),
        address: format!("{node}:1"),
        timing: Timing::DEFAULT,
        key: Vec::new(),
    };
    Cluster::over(bucket.clone(), setup)
}

/// A lease round's renewal, sent at `at`, as `Keeper::maintain` counts it.
async fn renew(cluster: &Cluster, at: u64) {
    let until = cluster.renew(at).await.unwrap();
    let super::Lessee::Here(keeper) = &cluster.lessee else {
        panic!("a test's cluster keeps its lease itself");
    };
    keeper.renewed_at(at, Ok(until));
}

/// `cache::Timing::view` of `membership` is `cache-test.rs`'s `Sim::leases`.
#[test]
fn the_cache_view_is_the_simulations() {
    block_on(async {
        let t = cache::Timing::DEFAULT;
        let bucket = Bucket::memory("");
        let (a, b) = (cluster(&bucket, "a"), cluster(&bucket, "b"));
        let none = (Vec::new(), false, false);
        let view = |at| t.view(at, a.membership());
        assert_eq!(view(super::now_ms()), none);
        a.join().await.unwrap();
        b.join().await.unwrap();
        // Registered, renewed, never listed.
        let r = a.registered.get().unwrap();
        assert_eq!(view(r), none);
        renew(&a, r).await;
        renew(&b, r).await;
        a.peers(r + 1).await.unwrap();
        let both = vec!["a".to_owned(), "b".to_owned()];
        assert_eq!(view(r + 1), (both.clone(), true, false));
        // Stale from the listing's start, the lease renewed meanwhile.
        renew(&a, r + 10_000).await;
        let stale = r + 1 + t.stale_ms;
        assert_eq!(view(stale - 1), (both.clone(), true, false));
        assert_eq!(view(stale), (both.clone(), false, false));
        // Active `join_ms` after the registration answered.
        renew(&a, r + 15_000).await;
        renew(&b, r + 15_000).await;
        a.peers(r + 20_000).await.unwrap();
        let joined = r + t.join_ms;
        assert_eq!(view(joined - 1), (both.clone(), true, false));
        assert_eq!(view(joined), (both.clone(), true, true));
        // Fenced a copy's lease before the lease's own margin: 20 s from
        // the renewal's send, less 4 s of skew and 1.04 s.
        a.peers(r + 28_000).await.unwrap();
        let fenced = r + 15_000 + 20_000 - 4_000 - t.lease_wait_ms();
        assert_eq!(view(fenced - 1), (both.clone(), true, true));
        assert_eq!(view(fenced), (both.clone(), false, false));
        // A listing has the live records: b's expired.
        renew(&a, r + 30_000).await;
        a.peers(r + 36_000).await.unwrap();
        let alone = vec!["a".to_owned()];
        assert_eq!(view(r + 36_000), (alone.clone(), true, true));
        // An older listing that ends later is not kept.
        a.peers(r + 30_000).await.unwrap();
        assert_eq!(view(r + 36_000), (alone.clone(), true, true));
        a.start_draining();
        assert_eq!(view(r + 36_000), (alone.clone(), true, false));
        a.deregister().await.unwrap();
        assert_eq!(view(r + 36_000), (alone, false, false));
    });
}

/// A `list_round` that times out marks `registry.stalled()` so cached routes
/// stand while the bucket is blackholed, and a subsequent round clears it.
#[test]
fn a_timed_out_list_round_stalls_routes() {
    struct HangList {
        inner: Memory,
        hang: Rc<Cell<bool>>,
    }

    #[async_trait::async_trait(?Send)]
    impl Store for HangList {
        async fn get(&self, key: &str, to: Option<&Path>) -> Result<Option<(Vec<u8>, Version)>> {
            self.inner.get(key, to).await
        }

        async fn put(
            &self,
            key: &str,
            body: Payload,
            guard: Option<Guard>,
            metadata: &[(&str, String)],
        ) -> Result<Option<Version>> {
            self.inner.put(key, body, guard, metadata).await
        }

        async fn list(&self, prefix: &str) -> Result<Vec<Entry>> {
            if self.hang.get() {
                std::future::pending::<()>().await;
            }
            self.inner.list(prefix).await
        }

        async fn delete(&self, key: &str) -> Result<()> {
            self.inner.delete(key).await
        }
    }

    let rt = tokio::runtime::Builder::new_current_thread()
        .enable_time()
        .build()
        .unwrap();
    rt.block_on(async {
        let hang = Rc::new(Cell::new(false));
        let bucket = Bucket::new(
            HangList {
                inner: Memory::default(),
                hang: Rc::clone(&hang),
            },
            "",
        );
        let a = cluster(&bucket, "a");
        let timing = Timing {
            list_timeout_ms: 1,
            list_attempt_ms: 1,
            ..Timing::DEFAULT
        };
        assert!(a.list_round(&timing).await.unwrap().is_ok());
        assert!(!a.registry.stalled());

        hang.set(true);
        assert!(a.list_round(&timing).await.is_err());
        assert!(a.registry.stalled());

        hang.set(false);
        assert!(a.list_round(&timing).await.unwrap().is_ok());
        assert!(!a.registry.stalled());
    });
}

#[test]
fn shared_cluster_shares_leader_limits_with_workers() {
    let bucket = Bucket::memory("");
    let coord = cluster(&bucket, "a");
    let shared = coord.shared();
    let w1 = shared.open_worker_with_bucket(bucket.clone());
    let w2 = shared.open_worker_with_bucket(bucket);

    let coord_limits = coord.leaders.limits();
    let w1_limits = w1.leaders.limits();
    let w2_limits = w2.leaders.limits();

    assert!(std::sync::Arc::ptr_eq(
        coord_limits.tier_semaphore(),
        w1_limits.tier_semaphore()
    ));
    assert!(std::sync::Arc::ptr_eq(
        coord_limits.tier_semaphore(),
        w2_limits.tier_semaphore()
    ));
    assert!(std::sync::Arc::ptr_eq(
        coord_limits.evictions_semaphore(),
        w1_limits.evictions_semaphore()
    ));
    assert!(std::sync::Arc::ptr_eq(
        coord_limits.evictions_semaphore(),
        w2_limits.evictions_semaphore()
    ));

    let tier_before = w1_limits.tier_semaphore().available_permits();
    let evict_before = w1_limits.evictions_semaphore().available_permits();
    let _t = coord_limits.tier_semaphore().try_acquire().unwrap();
    let _e = coord_limits.evictions_semaphore().try_acquire().unwrap();
    assert_eq!(
        w2_limits.tier_semaphore().available_permits(),
        tier_before - 1
    );
    assert_eq!(
        w2_limits.evictions_semaphore().available_permits(),
        evict_before - 1
    );
}
