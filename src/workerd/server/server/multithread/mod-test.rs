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
fn worker_for_actor_is_deterministic_and_bounded() {
    let cap = default_thread_cap();
    assert!((MIN_THREAD_CAP..=MAX_THREAD_CAP).contains(&cap));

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

#[test]
fn serve_loop_port_cancels_accepted_session_on_stop_serving() {
    let mut runtime = kj_rs_tokio::Runtime::new().expect("runtime");
    let io = ffi::loop_io_new(runtime.context()).expect("loop io");
    let raw = ffi::factory_new(
        &PROCESS,
        io.clone(),
        echo_worker_words(),
        &test_factory_options(),
    )
    .expect("factory");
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
            HashMap::new(),
            None,
            None,
            &HashSet::new(),
        )
        .await
        .expect("server start");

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
    factory: &Rc<Factory>,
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
        Rc::downgrade(factory),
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
        echo_worker_words(),
        &test_factory_options(),
    )
    .expect("factory");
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
            HashMap::new(),
            None,
            None,
            &HashSet::new(),
        )
        .await
        .expect("server start");

        let (hub, receivers) = AlarmHub::new();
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
            let err = worker_hub
                .schedule("missing".to_owned(), "actor".to_owned(), None, None)
                .expect_err("unknown namespace should fail cleanly via pump_alarms");
            let _ = alarm_err_tx.send(err.exception_type());
            let _ = release_rx.recv();
        });

        let (client_stream, server_stream) = LoopbackStream::pair();
        hub.open_loop_port(server_stream).expect("open_loop_port");
        let client = ffi::new_rpc_client(factory.raw(), Dialed::from(client_stream).into_kj());
        let entrypoint = ffi::rpc_client_debug_entrypoint(&client, "svc").expect("entrypoint");

        let mt = new_test_multithread_runtime(Arc::clone(&pool), &factory, stop_tx, pump_task);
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
