// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

use kj_rs::KjMaybe;
use workerd_capnp::config;

use super::*;
pub(in crate::multithread) use crate::config::tests::PROCESS;

pub(in crate::multithread) fn test_factory_options() -> ffi::FactoryOptions {
    ffi::FactoryOptions {
        console_mode: ffi::ConsoleMode::STDOUT,
        async_trace_stacks: KjMaybe::None,
        async_trace_promises: false,
        experimental: false,
        pyodide_bundle_disk_cache_dir: KjMaybe::None,
        python_save_snapshot: false,
        python_save_baseline_snapshot: false,
        python_load_snapshot: KjMaybe::None,
        python_snapshot_dir: KjMaybe::None,
        compat_date_override: KjMaybe::None,
        default_compat_date: KjMaybe::None,
        sync_storage: false,
        tail_workers: false,
        force_new_module_registry: false,
        startup_snapshots: false,
        python_preload: false,
        share_process_state: true,
        multithreaded: false,
    }
}

pub(in crate::multithread) fn config_words(build: impl FnOnce(config::Builder<'_>)) -> Vec<u64> {
    let mut message = capnp::message::Builder::new_default();
    build(message.init_root::<config::Builder>());
    let words = capnp::serialize::write_message_to_words(&message);
    words
        .as_chunks::<8>()
        .0
        .iter()
        .copied()
        .map(u64::from_ne_bytes)
        .collect()
}

pub(in crate::multithread) const ECHO_WORKER: &str = r#"
export default {
  fetch() {
    return new Response("ok");
  },
};
"#;

#[test]
fn automatic_thread_count_explains_the_cap() {
    const MIB: u64 = 1024 * 1024;
    assert_eq!(
        auto_choice_message(4, 4, None),
        "Serving multithreaded on 4 worker threads (one per CPU this process may use)."
    );
    assert_eq!(
        auto_choice_message(64, 96, None),
        "Serving multithreaded on 64 worker threads (capped from 96 CPUs this process may use)."
    );
    assert_eq!(
        auto_choice_message(4, 16, Some(1024 * MIB)),
        "Serving multithreaded on 4 worker threads (capped from 16 CPUs by 1024 MiB cgroup memory limit)."
    );
    assert_eq!(
        auto_choice_message(64, 96, Some(32 * 1024 * MIB)),
        "Serving multithreaded on 64 worker threads (capped from 96 CPUs this process may use)."
    );
}

#[test]
fn multithread_role_predicates() {
    let worker_count = 8;
    let pool = WorkerPool::new(worker_count);
    let (alarm_hub, _rx) = AlarmHub::new();
    let sessions = Rc::new(LoopSessions::new());

    let coordinator = MultithreadRole::Coordinator {
        pool: Arc::clone(&pool),
        sessions: Rc::clone(&sessions),
    };
    assert!(coordinator.owns_alarm_store());
    assert!(coordinator.alarm_hub().is_none());
    assert!(!coordinator.is_local_actor("svc", "Cls", "id1"));

    let id1_worker = worker_for_actor("svc", "Cls", "id1", worker_count);
    let other_id = (0..100)
        .map(|i| format!("other-{i}"))
        .find(|candidate| worker_for_actor("svc", "Cls", candidate, worker_count) != id1_worker)
        .expect("should find a key on a different worker");

    let worker = MultithreadRole::Worker {
        worker_id: id1_worker,
        worker_count,
        pool,
        alarm_hub,
        sessions,
    };
    assert!(!worker.owns_alarm_store());
    assert!(worker.alarm_hub().is_some());
    assert!(worker.is_local_actor("svc", "Cls", "id1"));
    assert!(!worker.is_local_actor("svc", "Cls", &other_id));
}

#[test]
fn thread_cap_respects_cpu_and_cgroup_memory_limits() {
    const MIB: u64 = 1024 * 1024;
    const GIB: u64 = 1024 * MIB;

    // Without a memory limit, CPU parallelism governs (clamped to 1..=MAX_THREAD_CAP).
    assert_eq!(thread_cap_for(0, None), 1);
    assert_eq!(thread_cap_for(1, None), 1);
    assert_eq!(thread_cap_for(2, None), 2);
    assert_eq!(thread_cap_for(7, None), 7);
    assert_eq!(thread_cap_for(16, None), 16);
    assert_eq!(thread_cap_for(128, None), MAX_THREAD_CAP);

    // Tight memory limits cap the worker count to 1 per 256 MiB even on high-core hosts.
    assert_eq!(thread_cap_for(16, Some(0)), 1);
    assert_eq!(thread_cap_for(16, Some(128 * MIB)), 1);
    assert_eq!(thread_cap_for(16, Some(256 * MIB)), 1);
    assert_eq!(thread_cap_for(16, Some(511 * MIB)), 1);
    assert_eq!(thread_cap_for(16, Some(512 * MIB)), 2);
    assert_eq!(thread_cap_for(16, Some(GIB)), 4);
    assert_eq!(thread_cap_for(16, Some(2 * GIB)), 8);

    // Large pods (>= 16 GiB) are governed by CPU quota.
    assert_eq!(thread_cap_for(7, Some(26 * GIB)), 7);
    assert_eq!(thread_cap_for(14, Some(52 * GIB)), 14);
    assert_eq!(thread_cap_for(128, Some(u64::MAX)), MAX_THREAD_CAP);

    // CPU limit still wins when tighter than the memory budget.
    assert_eq!(thread_cap_for(1, Some(4 * GIB)), 1);
    assert_eq!(thread_cap_for(2, Some(4 * GIB)), 2);
}

#[test]
fn v8_background_threads_matches_cgroup_parallelism() {
    assert_eq!(v8_background_threads_for(0), 1);
    assert_eq!(v8_background_threads_for(1), 1);
    assert_eq!(v8_background_threads_for(2), 1);
    assert_eq!(v8_background_threads_for(4), 3);
    assert_eq!(v8_background_threads_for(7), 6);
    assert_eq!(v8_background_threads_for(14), 13);
    assert_eq!(v8_background_threads_for(17), MAX_V8_BACKGROUND_THREADS);
    assert_eq!(v8_background_threads_for(64), MAX_V8_BACKGROUND_THREADS);

    let default_threads = default_v8_background_threads();
    assert!((1..=MAX_V8_BACKGROUND_THREADS).contains(&default_threads));
}

#[test]
fn worker_max_blocking_threads_scales_and_clamps() {
    assert_eq!(worker_max_blocking_threads(0), 32);
    assert_eq!(worker_max_blocking_threads(1), 32);
    assert_eq!(worker_max_blocking_threads(2), 32);
    assert_eq!(worker_max_blocking_threads(4), 32);
    assert_eq!(worker_max_blocking_threads(7), 18);
    assert_eq!(worker_max_blocking_threads(14), 9);
    assert_eq!(worker_max_blocking_threads(16), 8);
    assert_eq!(worker_max_blocking_threads(64), 8);
}

#[test]
fn worker_for_actor_is_deterministic_and_bounded() {
    let cap = default_thread_cap();
    assert!((1..=MAX_THREAD_CAP).contains(&cap));

    assert_eq!(worker_for_actor("svc", "Cls", "actor-0", 0), 0);

    for worker_count in [1, 2, 8, 64] {
        let mut seen = std::collections::HashSet::new();
        for i in 0..128 {
            let key = format!("actor-{i}");
            let worker = worker_for_actor("svc", "Cls", &key, worker_count);
            assert!(worker < worker_count);
            assert_eq!(worker, worker_for_actor("svc", "Cls", &key, worker_count));
            seen.insert(worker);
        }
        if worker_count > 1 {
            assert!(seen.len() >= 2);
        }
    }

    // Distinct namespaces with the same key hash independently across the shared worker pool.
    let mut across_ns = std::collections::HashSet::new();
    for i in 0..32 {
        across_ns.insert(worker_for_actor(
            &format!("svc-{i}"),
            "Singleton",
            "same-key",
            8,
        ));
    }
    assert!(across_ns.len() >= 2);
}

#[test]
fn worker_for_actor_distributes_uniformly_across_workers() {
    const PER_WORKER: usize = 256;
    const MIN_BUCKET: usize = PER_WORKER / 2;
    const MAX_BUCKET: usize = PER_WORKER * 3 / 2;

    let assert_uniform = |label: &str, worker_count: usize, make_key: &dyn Fn(usize) -> String| {
        let mut counts = vec![0usize; worker_count];
        for i in 0..(worker_count * PER_WORKER) {
            let key = make_key(i);
            let worker = worker_for_actor("svc", "Cls", &key, worker_count);
            counts[worker] += 1;
        }
        for (worker, &count) in counts.iter().enumerate() {
            assert!(
                (MIN_BUCKET..=MAX_BUCKET).contains(&count),
                "{label} (worker_count={worker_count}): worker {worker} got {count} keys \
                 (expected {MIN_BUCKET}..={MAX_BUCKET}); counts={counts:?}",
            );
        }
    };

    for worker_count in [2, 4, 6, 8, 12, 16, 32, 64] {
        // Sequential keys.
        assert_uniform("sequential", worker_count, &|i| format!("actor-{i}"));

        // Even-parity sequential keys: plain FNV-1a leaves half of all even-count buckets empty
        // because FNV-1a's low bit depends only on the XOR parity of input bytes.
        assert_uniform("even-parity", worker_count, &|i| format!("actor-{i}-{i}"));

        // Keys differing only in bit 5 (ASCII case): without finalizer avalanche, a change in
        // input bit 5 only affects FNV-1a bits 5 and above, leaving low-bit buckets empty.
        assert_uniform("high-bit-only", worker_count, &|i| {
            let mut key = String::with_capacity(14);
            for bit in 0u8..14 {
                let base = if (i >> bit) & 1 == 1 { b'a' } else { b'A' };
                key.push(char::from(base + bit));
            }
            key
        });
    }
}

fn echo_worker_words() -> Vec<u64> {
    config_words(|root| {
        let mut services = root.init_services(1);
        let mut svc = services.reborrow().get(0);
        svc.set_name("svc");
        let mut worker = svc.init_worker();
        worker.set_compatibility_date("2025-01-01");
        let mut modules = worker.init_modules(1);
        modules.reborrow().get(0).set_name("worker.js");
        modules.reborrow().get(0).set_es_module(ECHO_WORKER);
    })
}

pub(in crate::multithread) async fn loop_get_status(
    factory: &Factory,
    entrypoint: &ffi::RpcClient,
    url: &str,
) -> u32 {
    let metadata = ffi::new_request_metadata(KjMaybe::None, KjMaybe::None);
    let interface = ffi::rpc_client_start_loop_request(entrypoint, metadata);
    let headers = kj::http::Headers::new(crate::services::header_table(factory));
    let call = ffi::http_call(
        interface,
        kj::http::Method::GET.into(),
        url,
        headers.as_ref().as_ffi(),
        0,
    )
    .expect("http_call");
    let answer = tokio::time::timeout(
        Duration::from_secs(2),
        ffi::http_call_response(call, "x-unused"),
    )
    .await
    .expect("loop port HTTP call should complete promptly")
    .expect("http_call_response");
    answer.status
}

async fn start_echo_server(factory: &Rc<Factory>) -> Rc<Server> {
    let report = Reporter::new(
        Box::new(|err| panic!("config error: {err}")),
        Box::new(drop),
        false,
    );
    Server::start(
        Rc::clone(factory),
        &Overrides::default(),
        report,
        WorkerConfigs::Eager(HashMap::new()),
        None,
        None,
        &HashSet::new(),
    )
    .await
    .expect("server start")
}

#[test]
fn serve_loop_port_cancels_accepted_session_on_stop_serving() {
    let mut runtime = kj_rs_tokio::Runtime::new().expect("runtime");
    let io = ffi::loop_io_new(runtime.context()).expect("loop io");
    let raw = ffi::factory_new(
        &PROCESS,
        io.clone(),
        ffi::encoded_config_new(echo_worker_words()),
        &test_factory_options(),
    )
    .expect("factory");
    let factory = Rc::new(Factory::new(raw));
    let result = runtime.block_on(async move {
        let server = start_echo_server(&factory).await;

        let (stop_tx, stop_rx) = watch::channel(false);
        let (client_stream, server_stream) = LoopbackStream::pair();
        factory.spawn_detached(serve_loop_port(
            Rc::clone(&factory),
            server_stream,
            ffi::LoopOrigin::Local,
            stop_rx.clone(),
            "test loop RPC session failed",
        ));

        let client = ffi::new_rpc_client(factory.raw(), Dialed::from(client_stream).into_kj());
        let entrypoint = ffi::rpc_client_debug_entrypoint(&client, "svc").expect("entrypoint");
        assert_eq!(
            loop_get_status(&factory, &entrypoint, "http://loop-test/").await,
            200
        );

        // Flipping `stop_serving` cancels the accepted `LoopPortImpl` session promptly while
        // `server` and `factory` remain alive.
        let _ = stop_tx.send_replace(true);
        let _ = tokio::time::timeout(
            Duration::from_secs(2),
            ffi::rpc_client_on_disconnect(&client),
        )
        .await
        .expect("accepted LoopPortImpl session should disconnect promptly on stop_serving");

        // A session passed to `serve_loop_port` after `stop_serving` is already true disconnects
        // immediately without accepting RPC traffic.
        let (late_client_stream, late_server_stream) = LoopbackStream::pair();
        factory.spawn_detached(serve_loop_port(
            Rc::clone(&factory),
            late_server_stream,
            ffi::LoopOrigin::Local,
            stop_rx,
            "late test loop RPC session failed",
        ));
        let late_client =
            ffi::new_rpc_client(factory.raw(), Dialed::from(late_client_stream).into_kj());
        let _ = tokio::time::timeout(
            Duration::from_secs(2),
            ffi::rpc_client_on_disconnect(&late_client),
        )
        .await
        .expect("late LoopPortImpl session should disconnect immediately");

        drop(late_client);
        drop(entrypoint);
        drop(client);
        factory.sleep(Duration::ZERO).await;
        drop(server);
        crate::entry::shutdown(factory).await.expect("shutdown");
        drop(io);
    });
    drop(runtime);
    result.expect("runtime block_on");
}

fn new_test_multithread_runtime(
    pool: Arc<WorkerPool>,
    factory: Weak<Factory>,
    server: Weak<Server>,
    alarm_drain: AlarmDrain,
    stop_tx: watch::Sender<bool>,
    pump_task: TaskHandle,
) -> MultithreadRuntime {
    let (acceptor_phase, acceptor_phase_rx) = watch::channel(AcceptorPhase::Starting);
    let acceptor = Acceptor::start(acceptor_phase_rx, 1).expect("acceptor");
    let draining = Rc::new(watch::channel(false).0);
    MultithreadRuntime::new(
        pool,
        Rc::new(LoopSessions::new()),
        acceptor,
        acceptor_phase,
        draining,
        factory,
        server,
        alarm_drain,
        stop_tx,
        pump_task,
    )
}

#[test]
fn graceful_shutdown_keeps_pump_alarms_and_loop_ports_alive_during_worker_drain() {
    let mut runtime = kj_rs_tokio::Runtime::new().expect("runtime");
    let io = ffi::loop_io_new(runtime.context()).expect("loop io");
    let raw = ffi::factory_new(
        &PROCESS,
        io.clone(),
        ffi::encoded_config_new(echo_worker_words()),
        &test_factory_options(),
    )
    .expect("factory");
    let factory = Rc::new(Factory::new(raw));
    let result = runtime.block_on(async move {
        let server = start_echo_server(&factory).await;

        let (hub, receivers) = AlarmHub::new();
        let alarm_drain = receivers.drain_handle();
        let (stop_tx, stop_rx) = watch::channel(false);
        let pump_task = factory.spawn(pump_alarms(Rc::downgrade(&server), receivers, stop_rx));
        let pool = WorkerPool::new(1);

        let (entered_tx, entered_rx) = tokio::sync::oneshot::channel::<()>();
        let (release_tx, release_rx) = std::sync::mpsc::channel::<()>();
        let (alarm_err_tx, alarm_err_rx) = tokio::sync::oneshot::channel();
        let worker_hub = Arc::clone(&hub);
        pool.spawn_test_worker(move || {
            let _ = entered_tx.send(());
            // While draining during `stop_async`, `pump_alarms` must still serve alarm updates
            // rather than returning `Disconnected`.
            let task = worker_hub
                .schedule("missing".to_owned(), "actor".to_owned(), None, None)
                .expect("pump_alarms should stay open during worker drain");
            let err = futures::executor::block_on(task.0.expect("pending schedule future"))
                .expect_err("unknown namespace should fail cleanly via pump_alarms");
            let _ = alarm_err_tx.send(err.exception_type());
            let _ = release_rx.recv();
        });

        let (client_stream, server_stream) = LoopbackStream::pair();
        hub.open_loop_port(server_stream).expect("open_loop_port");
        let client = ffi::new_rpc_client(factory.raw(), Dialed::from(client_stream).into_kj());
        let entrypoint = ffi::rpc_client_debug_entrypoint(&client, "svc").expect("entrypoint");

        let mt = new_test_multithread_runtime(
            Arc::clone(&pool),
            Rc::downgrade(&factory),
            Rc::downgrade(&server),
            alarm_drain,
            stop_tx,
            pump_task,
        );
        let shutdown_factory = Rc::clone(&factory);
        let (done_tx, done_rx) = tokio::sync::oneshot::channel();
        let _shutdown_task = factory.spawn(async move {
            let res = mt
                .shutdown(&shutdown_factory, ShutdownMode::Graceful, None)
                .await;
            let _ = done_tx.send(res);
        });

        // Wait until `stop_async` has signaled the worker and it is in its drain phase.
        tokio::time::timeout(Duration::from_secs(2), entered_rx)
            .await
            .expect("worker should enter drain phase")
            .expect("entered_tx");

        let alarm_err_type = tokio::time::timeout(Duration::from_secs(2), alarm_err_rx)
            .await
            .expect("pump_alarms should remain responsive during worker drain")
            .expect("alarm_err_tx");
        assert_eq!(alarm_err_type, cxx::KjExceptionType::Failed);

        // Coordinator-hosted loop ports must also remain responsive while the worker drains.
        assert_eq!(
            loop_get_status(&factory, &entrypoint, "http://drain-test/").await,
            200
        );

        // Once the worker exits, `MultithreadRuntime::shutdown` finishes and tears down
        // coordinator loop ports and `pump_alarms`.
        let _ = release_tx.send(());
        tokio::time::timeout(Duration::from_secs(2), done_rx)
            .await
            .expect("graceful shutdown should complete once worker exits")
            .expect("done_tx")
            .expect("graceful shutdown result");

        let _ = tokio::time::timeout(
            Duration::from_secs(2),
            ffi::rpc_client_on_disconnect(&client),
        )
        .await
        .expect("coordinator loop port should disconnect after worker teardown completes");

        let (_c, s) = LoopbackStream::pair();
        let err = hub
            .open_loop_port(s)
            .expect_err("open_loop_port should fail once shutdown finishes");
        assert_eq!(err.exception_type(), cxx::KjExceptionType::Disconnected);

        drop(entrypoint);
        drop(client);
        factory.sleep(Duration::ZERO).await;
        drop(server);
        crate::entry::shutdown(factory).await.expect("shutdown");
        drop(io);
    });
    drop(runtime);
    result.expect("runtime block_on");
}

#[test]
fn multithread_runtime_drop_drains_buffered_alarms() {
    use std::time::SystemTime;

    use futures::FutureExt;

    let pool = WorkerPool::new(2);
    let (hub, rx) = AlarmHub::new();
    let drain = rx.drain_handle();
    let (stop_tx, _stop_rx) = watch::channel(false);
    let (_pending_task, pump_task) = std::future::pending::<()>().remote_handle();

    let task = hub
        .schedule(
            "ns".to_owned(),
            "actor".to_owned(),
            Some(b"n".to_vec()),
            Some(SystemTime::UNIX_EPOCH + Duration::from_secs(10)),
        )
        .expect("coordinator open");
    let fut = task.0.expect("pending schedule future");

    let rt =
        new_test_multithread_runtime(pool, Weak::new(), Weak::new(), drain, stop_tx, pump_task);
    // Drop while `rx` is still alive: `MultithreadRuntime::drop` must synchronously close the
    // schedule outbox and drain buffered schedules before coordinator background tasks (`rx`)
    // are cleared.
    drop(rt);

    let err = fut
        .now_or_never()
        .expect("MultithreadRuntime::drop should have drained the queued schedule")
        .unwrap_err();
    assert_eq!(err.exception_type(), cxx::KjExceptionType::Disconnected);

    let late_err = hub
        .schedule("ns".to_owned(), "actor".to_owned(), None, None)
        .err()
        .expect("schedule should fail synchronously after MultithreadRuntime::drop");
    assert_eq!(
        late_err.exception_type(),
        cxx::KjExceptionType::Disconnected
    );
    drop(rx);
}

fn durable_do_config(storage_path: &str, unique_key: &str) -> KjArc<ffi::EncodedConfig> {
    ffi::encoded_config_new(config_words(|root| {
        let mut services = root.init_services(2);
        {
            let mut disk = services.reborrow().get(0);
            disk.set_name("storage");
            let mut dir = disk.init_disk();
            dir.set_path(storage_path);
            dir.set_writable(true);
        }
        {
            let mut svc = services.reborrow().get(1);
            svc.set_name("svc");
            let mut worker = svc.init_worker();
            worker.set_compatibility_date("2025-01-01");
            worker
                .reborrow()
                .init_durable_object_storage()
                .set_local_disk("storage");
            let mut ns = worker.reborrow().init_durable_object_namespaces(1).get(0);
            ns.set_class_name("Counter");
            ns.set_unique_key(unique_key);
            let mut modules = worker.init_modules(1);
            modules.reborrow().get(0).set_name("worker.js");
            modules.reborrow().get(0).set_es_module(
                r#"
                export class Counter {
                  fetch() { return new Response("ok"); }
                }
                export default {
                  fetch() { return new Response("ok"); }
                };
                "#,
            );
        }
    }))
}

#[test]
fn multithread_runtime_drop_persists_buffered_schedules_to_alarm_store() {
    use std::collections::HashMap;
    use std::collections::HashSet;
    use std::path::PathBuf;
    use std::time::SystemTime;

    use futures::FutureExt;

    use crate::alarm_scheduler::ActorKey as AlarmActorKey;
    use crate::alarm_scheduler::AlarmStorage;
    use crate::alarm_scheduler::StoredAlarm;
    use crate::alarm_store::AlarmStore;
    use crate::config::Overrides;
    use crate::config::Reporter;

    let root = std::env::var_os("TEST_TMPDIR").map_or_else(std::env::temp_dir, PathBuf::from);
    let storage_dir = root.join(format!("mt-drop-drain-alarm-{}", std::process::id()));
    let _ = std::fs::remove_dir_all(&storage_dir);
    std::fs::create_dir_all(&storage_dir).expect("create temp storage dir");
    let storage_path = storage_dir.to_str().expect("utf8 path").to_owned();
    let config = durable_do_config(&storage_path, "drop-drain-ns");

    let scheduled_time = SystemTime::UNIX_EPOCH + Duration::from_secs(1_700_000_000);
    let mut runtime = kj_rs_tokio::Runtime::new().expect("runtime");
    let io = ffi::loop_io_new(runtime.context()).expect("loop io");
    let raw =
        ffi::factory_new(&PROCESS, io.clone(), config, &test_factory_options()).expect("factory");
    let factory = Rc::new(Factory::new(raw));
    let result = runtime.block_on(async move {
        let report = Reporter::new(
            Box::new(|err| panic!("config error: {err}")),
            Box::new(drop),
            false,
        );
        let server = Server::start(
            Rc::clone(&factory),
            &Overrides::default(),
            report,
            WorkerConfigs::Eager(HashMap::new()),
            None,
            None,
            &HashSet::new(),
        )
        .await
        .expect("server start");

        let pool = WorkerPool::new(2);
        let (hub, rx) = AlarmHub::new();
        let drain = rx.drain_handle();
        let (stop_tx, _stop_rx) = watch::channel(false);
        let (_pending_task, pump_task) = std::future::pending::<()>().remote_handle();

        let task = hub
            .schedule(
                "drop-drain-ns".to_owned(),
                "0123456789abcdef0123456789abcdef".to_owned(),
                Some(b"persisted-name".to_vec()),
                Some(scheduled_time),
            )
            .expect("coordinator open");
        let fut = task.0.expect("pending schedule future");

        let rt = new_test_multithread_runtime(
            pool,
            Rc::downgrade(&factory),
            Rc::downgrade(&server),
            drain,
            stop_tx,
            pump_task,
        );
        // Dropping `MultithreadRuntime` while `server` is still alive must synchronously persist
        // buffered schedules into the live namespace's `metadata.sqlite` before closing.
        drop(rt);

        fut.now_or_never()
            .expect("MultithreadRuntime::drop should resolve buffered schedule")
            .expect("live namespace should persist alarm during drop drain");

        drop(rx);
        drop(server);
        crate::entry::shutdown(factory).await.expect("shutdown");
        drop(io);
    });
    drop(runtime);
    result.expect("runtime block_on");

    // Reopen `metadata.sqlite` on disk to prove the alarm row survived shutdown.
    let vfs = sqlite_rs::Vfs::on_disk(&storage_path).expect("os vfs");
    let store = AlarmStore::open(&vfs, "drop-drain-ns/metadata.sqlite").expect("open alarm store");
    assert_eq!(
        store.load().expect("load alarms"),
        [StoredAlarm {
            actor: AlarmActorKey {
                id: "0123456789abcdef0123456789abcdef".to_owned(),
                name: Some(b"persisted-name".to_vec()),
            },
            scheduled_time,
        }]
    );
    let _ = std::fs::remove_dir_all(&storage_dir);
}

#[test]
fn pre_reload_hook_persists_buffered_schedules_without_dropping_runtime() {
    use std::collections::HashMap;
    use std::collections::HashSet;
    use std::path::PathBuf;
    use std::time::SystemTime;

    use futures::FutureExt;

    use crate::alarm_scheduler::ActorKey as AlarmActorKey;
    use crate::alarm_scheduler::AlarmStorage;
    use crate::alarm_scheduler::StoredAlarm;
    use crate::alarm_store::AlarmStore;
    use crate::config::Overrides;
    use crate::config::Reporter;
    use crate::run::PreReload;

    let root = std::env::var_os("TEST_TMPDIR").map_or_else(std::env::temp_dir, PathBuf::from);
    let storage_dir = root.join(format!("mt-pre-reload-alarm-{}", std::process::id()));
    let _ = std::fs::remove_dir_all(&storage_dir);
    std::fs::create_dir_all(&storage_dir).expect("create temp storage dir");
    let storage_path = storage_dir.to_str().expect("utf8 path").to_owned();
    let config = durable_do_config(&storage_path, "reload-drain-ns");

    let scheduled_time = SystemTime::UNIX_EPOCH + Duration::from_secs(1_700_000_123);
    let mut runtime = kj_rs_tokio::Runtime::new().expect("runtime");
    let io = ffi::loop_io_new(runtime.context()).expect("loop io");
    let raw =
        ffi::factory_new(&PROCESS, io.clone(), config, &test_factory_options()).expect("factory");
    let factory = Rc::new(Factory::new(raw));
    let result = runtime.block_on(async move {
        let report = Reporter::new(
            Box::new(|err| panic!("config error: {err}")),
            Box::new(drop),
            false,
        );
        let server = Server::start(
            Rc::clone(&factory),
            &Overrides::default(),
            report,
            WorkerConfigs::Eager(HashMap::new()),
            None,
            None,
            &HashSet::new(),
        )
        .await
        .expect("server start");

        let (hub, rx) = AlarmHub::new();
        let alarm_drain = rx.drain_handle();
        let (stop_tx, stop_rx) = watch::channel(false);
        let pre_reload = PreReload::default();
        {
            let drain_server = Rc::downgrade(&server);
            let drain_handle = alarm_drain.clone();
            let drain_stop = stop_tx.clone();
            pre_reload.set(move || {
                let _ = drain_stop.send_replace(true);
                drain_handle.drain(&drain_server);
            });
        }

        let task = hub
            .schedule(
                "reload-drain-ns".to_owned(),
                "fedcba9876543210fedcba9876543210".to_owned(),
                Some(b"watch-reload-name".to_vec()),
                Some(scheduled_time),
            )
            .expect("coordinator open");
        let fut = task.0.expect("pending schedule future");

        // Simulate `--watch` firing while `server` is still alive: run the pre-reload hook
        // before `exec` (no `MultithreadRuntime::drop` or `pool.stop()`).
        pre_reload.run();
        assert!(*stop_rx.borrow(), "pre-reload must signal stop_serving");
        fut.now_or_never()
            .expect("pre-reload should resolve buffered schedule")
            .expect("live namespace should persist alarm before reload");
        assert!(
            hub.schedule(
                "reload-drain-ns".to_owned(),
                "fedcba9876543210fedcba9876543210".to_owned(),
                None,
                None,
            )
            .is_err(),
            "outbox must reject new schedules once pre-reload has closed it"
        );

        drop(rx);
        drop(server);
        crate::entry::shutdown(factory).await.expect("shutdown");
        drop(io);
    });
    drop(runtime);
    result.expect("runtime block_on");

    let vfs = sqlite_rs::Vfs::on_disk(&storage_path).expect("os vfs");
    let store =
        AlarmStore::open(&vfs, "reload-drain-ns/metadata.sqlite").expect("open alarm store");
    assert_eq!(
        store.load().expect("load alarms"),
        [StoredAlarm {
            actor: AlarmActorKey {
                id: "fedcba9876543210fedcba9876543210".to_owned(),
                name: Some(b"watch-reload-name".to_vec()),
            },
            scheduled_time,
        }]
    );
    let _ = std::fs::remove_dir_all(&storage_dir);
}

struct SharedConfigSync {
    // Sent once this thread's factory and server are live.
    notify_ready: Option<tokio::sync::oneshot::Sender<()>>,
    // Awaited before tearing down this thread's factory, ensuring the peer's factory is already
    // live while this one is destroyed.
    wait_peer_ready: Option<tokio::sync::oneshot::Receiver<()>>,
    // Awaited after this thread's factory is live, before reading the shared config again and
    // serving requests.
    wait_peer_dropped: Option<tokio::sync::oneshot::Receiver<()>>,
    // Sent after this thread's factory and runtime have been completely dropped.
    notify_dropped: Option<tokio::sync::oneshot::Sender<()>>,
}

fn run_shared_config_worker(
    config: KjArc<ffi::EncodedConfig>,
    sync: SharedConfigSync,
) -> (usize, usize) {
    let mut runtime = kj_rs_tokio::Runtime::new().expect("runtime");
    let io = ffi::loop_io_new(runtime.context()).expect("loop io");
    let raw =
        ffi::factory_new(&PROCESS, io.clone(), config, &test_factory_options()).expect("factory");
    let factory = Rc::new(Factory::new(raw));
    let slice = ffi::factory_config(factory.raw());
    let span = (slice.as_ptr() as usize, slice.len());
    assert!(span.1 > 0);

    let SharedConfigSync {
        notify_ready,
        wait_peer_ready,
        wait_peer_dropped,
        notify_dropped,
    } = sync;

    let result = runtime.block_on(async move {
        let message = factory.config().expect("read config");
        let root = message.get_root::<config::Reader>().expect("config root");
        assert_eq!(root.get_services().expect("services").len(), 1);

        let report = Reporter::new(
            Box::new(|err| panic!("config error: {err}")),
            Box::new(drop),
            false,
        );
        let server = Server::start(
            Rc::clone(&factory),
            &Overrides::default(),
            report,
            WorkerConfigs::Eager(HashMap::new()),
            None,
            None,
            &HashSet::new(),
        )
        .await
        .expect("server start");

        if let Some(tx) = notify_ready {
            let _ = tx.send(());
        }

        if let Some(rx) = wait_peer_dropped {
            // Wait until the peer thread has completely dropped its factory, then verify this
            // factory can still read the shared config and serve requests.
            rx.await.expect("peer should finish dropping");
            let after = factory.config().expect("read config after peer drop");
            let after_root = after.get_root::<config::Reader>().expect("config root");
            assert_eq!(
                after_root
                    .get_services()
                    .expect("services")
                    .get(0)
                    .get_name()
                    .expect("service name")
                    .to_str()
                    .expect("utf8"),
                "svc"
            );
        }

        let (stop_tx, stop_rx) = watch::channel(false);
        let (client_stream, server_stream) = LoopbackStream::pair();
        factory.spawn_detached(serve_loop_port(
            Rc::clone(&factory),
            server_stream,
            ffi::LoopOrigin::Local,
            stop_rx,
            "shared config test loop port failed",
        ));
        let client = ffi::new_rpc_client(factory.raw(), Dialed::from(client_stream).into_kj());
        let entrypoint = ffi::rpc_client_debug_entrypoint(&client, "svc").expect("entrypoint");
        assert_eq!(
            loop_get_status(&factory, &entrypoint, "http://shared-config/").await,
            200
        );

        if let Some(rx) = wait_peer_ready {
            rx.await.expect("peer factory should become live");
        }

        let _ = stop_tx.send_replace(true);
        drop(entrypoint);
        drop(client);
        factory.sleep(Duration::ZERO).await;
        drop(server);
        crate::entry::shutdown(factory).await.expect("shutdown");
        drop(io);
    });
    drop(runtime);
    result.expect("runtime block_on");
    if let Some(tx) = notify_dropped {
        let _ = tx.send(());
    }
    span
}

#[test]
fn shared_encoded_config_is_zero_copy_across_threads_and_drop_orders() {
    let words = echo_worker_words();
    let orig_ptr = words.as_ptr() as usize;
    let shared = ffi::encoded_config_new(words);
    let (peer_ready_tx, peer_ready_rx) = tokio::sync::oneshot::channel();
    let (first_dropped_tx, first_dropped_rx) = tokio::sync::oneshot::channel();

    // Transfer ownership into the worker threads so the caller retains no handle; once `t0`
    // drops its factory, `t1` is guaranteed to be the sole remaining owner.
    let cfg0 = shared.clone();
    let cfg1 = shared;
    let t0 = std::thread::spawn(move || {
        run_shared_config_worker(
            cfg0,
            SharedConfigSync {
                notify_ready: None,
                wait_peer_ready: Some(peer_ready_rx),
                wait_peer_dropped: None,
                notify_dropped: Some(first_dropped_tx),
            },
        )
    });
    let t1 = std::thread::spawn(move || {
        run_shared_config_worker(
            cfg1,
            SharedConfigSync {
                notify_ready: Some(peer_ready_tx),
                wait_peer_ready: None,
                wait_peer_dropped: Some(first_dropped_rx),
                notify_dropped: None,
            },
        )
    });

    let span0 = t0.join().expect("worker 0 panicked");
    let span1 = t1.join().expect("worker 1 panicked");
    assert_eq!(
        span0.0, orig_ptr,
        "encoded_config_new must retain the original Vec buffer without copying"
    );
    assert_eq!(
        span0, span1,
        "factories built from the same EncodedConfig must share the exact same buffer"
    );

    // Also verify dropping in the reverse order (second created dropped first) keeps the first
    // factory's view valid and zero-copy.
    let mut runtime = kj_rs_tokio::Runtime::new().expect("runtime");
    let io = ffi::loop_io_new(runtime.context()).expect("loop io");
    let shared2 = ffi::encoded_config_new(echo_worker_words());
    let first = ffi::factory_new(
        &PROCESS,
        io.clone(),
        shared2.clone(),
        &test_factory_options(),
    )
    .expect("first factory");
    let second = ffi::factory_new(&PROCESS, io.clone(), shared2, &test_factory_options())
        .expect("second factory");
    let ptr_first = ffi::factory_config(&first).as_ptr();
    let ptr_second = ffi::factory_config(&second).as_ptr();
    assert_eq!(ptr_first, ptr_second);
    drop(second);
    assert_eq!(ffi::factory_config(&first).as_ptr(), ptr_first);
    let first = Factory::new(first);
    let message = first
        .config()
        .expect("first config readable after second drop");
    let root = message.get_root::<config::Reader>().expect("config root");
    assert_eq!(root.get_services().expect("services").len(), 1);
    drop(first);
    drop(io);
    drop(runtime);
}
