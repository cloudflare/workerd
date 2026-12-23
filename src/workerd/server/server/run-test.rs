// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

use super::*;

fn deadlines_from(
    start: tokio::time::Instant,
    leave_ms: u64,
    connections_ms: u64,
    stop_ms: u64,
) -> cluster::Deadlines {
    let at = |ms| start + Duration::from_millis(ms);
    cluster::Deadlines {
        in_flight: start,
        handoff: start,
        release: start,
        leave: at(leave_ms),
        grace: start,
        connections: at(connections_ms),
        stop: at(stop_ms),
    }
}

fn runtime() -> tokio::runtime::Runtime {
    tokio::runtime::Builder::new_current_thread()
        .enable_all()
        .build()
        .unwrap()
}

#[test]
fn deregister_deadline_keeps_connections_or_grants_min_wait() {
    let start = tokio::time::Instant::now();
    // Default budget: connections at 7200 ms, stop at 8000 ms.
    let default = deadlines_from(start, 0, 7_200, 8_000);
    // On time: keeps connections when it is still further out than DEREGISTER_MIN_WAIT.
    let early = start + Duration::from_millis(6_000);
    assert_eq!(deregister_deadline(early, default), default.connections);
    // Approaching, at, or past connections/stop: always grants DEREGISTER_MIN_WAIT.
    for offset_ms in [7_000, 7_200, 7_800, 8_100] {
        let now = start + Duration::from_millis(offset_ms);
        assert_eq!(deregister_deadline(now, default), now + DEREGISTER_MIN_WAIT);
    }

    // Tight budget (stop - connections < DEREGISTER_MIN_WAIT): keeps connections when on time,
    // and still grants DEREGISTER_MIN_WAIT when near or past connections/stop.
    let tight = deadlines_from(start, 0, 3_600, 4_000);
    let early_tight = start + Duration::from_millis(2_000);
    assert_eq!(deregister_deadline(early_tight, tight), tight.connections);
    for offset_ms in [3_400, 3_600, 4_100] {
        let now = start + Duration::from_millis(offset_ms);
        assert_eq!(deregister_deadline(now, tight), now + DEREGISTER_MIN_WAIT);
    }
}

#[test]
fn finish_cluster_connections_skips_flush_when_connections_finish_in_time() {
    use std::cell::Cell;

    let rt = runtime();
    rt.block_on(async {
        let now = tokio::time::Instant::now();
        let deadlines = deadlines_from(now, 0, 5_000, 6_000);
        let flushed = Cell::new(false);
        finish_cluster_connections_with(deadlines, async { Ok(()) }, || async {
            flushed.set(true);
        })
        .await
        .unwrap();
        assert!(!flushed.get());
    });
}

#[test]
fn finish_cluster_connections_grants_full_peer_flush_window_past_stop() {
    use std::cell::Cell;

    let rt = runtime();
    rt.block_on(async {
        let start = tokio::time::Instant::now();
        let past_stop = deadlines_from(start, 0, 0, 1);
        tokio::time::sleep(Duration::from_millis(5)).await;
        assert!(tokio::time::Instant::now() > past_stop.stop);

        // Even past `deadlines.stop`, a peer-session flush that takes async turns still completes
        // within `PEER_SESSION_FLUSH` instead of timing out immediately.
        let flushed = Cell::new(false);
        finish_cluster_connections_with(past_stop, std::future::pending(), || async {
            tokio::time::sleep(Duration::from_millis(50)).await;
            flushed.set(true);
        })
        .await
        .unwrap();
        assert!(flushed.get());

        // A flush that stalls past `PEER_SESSION_FLUSH` is still bounded and returns cleanly.
        let before = tokio::time::Instant::now();
        let called = Cell::new(false);
        tokio::time::timeout(
            PEER_SESSION_FLUSH + Duration::from_secs(5),
            finish_cluster_connections_with(past_stop, std::future::pending(), || {
                called.set(true);
                std::future::pending::<()>()
            }),
        )
        .await
        .expect("peer session flush should time out instead of hanging")
        .unwrap();
        assert!(called.get());
        // Allow small timer-wheel rounding slack while ensuring the full flush window was granted.
        assert!(
            before.elapsed() >= PEER_SESSION_FLUSH.saturating_sub(Duration::from_millis(50)),
            "flush timed out too early: {:?}",
            before.elapsed()
        );
    });
}

#[test]
fn wait_until_leave_due_respects_leave_and_connections() {
    let rt = runtime();
    let now = tokio::time::Instant::now();

    // Leave already due, even if connections has also elapsed.
    let past = deadlines_from(now, 0, 0, 1_000);
    assert!(rt.block_on(wait_until_leave_due(past)));

    // Leave already due while connections is still in the future.
    let due_before_connections = deadlines_from(now, 0, 10_000, 11_000);
    assert!(rt.block_on(wait_until_leave_due(due_before_connections)));

    // Leave after connections (already elapsed): do not deregister early.
    let leave_after_elapsed = deadlines_from(now, 10_000, 0, 1_000);
    assert!(!rt.block_on(wait_until_leave_due(leave_after_elapsed)));

    // Leave after connections (both in the future): returns false without waiting.
    let leave_after_future = deadlines_from(now, 10_000, 5_000, 6_000);
    assert!(!rt.block_on(wait_until_leave_due(leave_after_future)));
}

#[test]
fn pre_reload_runs_registered_hook_once() {
    use std::cell::Cell;

    let count = Rc::new(Cell::new(0usize));
    let hook = PreReload::default();
    // Running before anything is registered is a no-op.
    hook.run();

    let cloned = hook.clone();
    let seen = Rc::clone(&count);
    cloned.set(move || seen.set(seen.get() + 1));

    hook.run();
    hook.run();
    assert_eq!(count.get(), 1);
}

#[derive(Default)]
struct MultithreadCheckOptions<'a> {
    in_memory: bool,
    inspector_local_dev: bool,
    lazy_single_thread: bool,
    inspector: Option<&'a str>,
    python_save_snapshot_flag: Option<&'static str>,
}

fn run_multithread_check(spec: &MultithreadCheckOptions<'_>) -> (bool, Vec<String>) {
    use std::cell::RefCell;

    use kj_rs::KjMaybe;

    let mut msg = capnp::message::Builder::new_default();
    {
        let mut services = msg.init_root::<config::Builder>().init_services(1);
        let mut svc = services.reborrow().get(0);
        svc.set_name("app");
        let mut worker = svc.init_worker();
        worker.set_compatibility_date("2025-01-01");
        if spec.inspector_local_dev {
            let mut flags = worker.reborrow().init_compatibility_flags(2);
            flags.set(0, "nodejs_compat");
            flags.set(1, "enable_nodejs_inspector_local_dev");
        }
        if spec.in_memory {
            worker
                .reborrow()
                .init_durable_object_storage()
                .set_in_memory(());
        }
        let mut mods = worker.init_modules(1);
        let mut m = mods.reborrow().get(0);
        m.set_name("index.js");
        m.set_es_module("export default { fetch() { return new Response('ok'); } };");
    }
    let words: Vec<u64> = capnp::serialize::write_message_to_words(&msg)
        .as_chunks::<8>()
        .0
        .iter()
        .copied()
        .map(u64::from_ne_bytes)
        .collect();

    let mut rt = kj_rs_tokio::Runtime::new().unwrap();
    let io = ffi::loop_io_new(rt.context()).unwrap();
    let raw = ffi::factory_new(
        &crate::config::tests::PROCESS,
        io.clone(),
        ffi::encoded_config_new(words),
        &ffi::FactoryOptions {
            console_mode: ffi::ConsoleMode::STDOUT,
            async_trace_stacks: KjMaybe::None,
            async_trace_promises: false,
            experimental: true,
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
            share_process_state: false,
            multithreaded: false,
        },
    )
    .unwrap();
    let factory = Rc::new(Factory::new(raw));
    let errors = Rc::new(RefCell::new(Vec::<String>::new()));
    let sink = Rc::clone(&errors);
    let report = Reporter::new(
        Box::new(move |e| sink.borrow_mut().push(e)),
        Box::new(|_| {}),
        false,
    );
    let options = RunOptions {
        lazy_single_thread: spec.lazy_single_thread,
        inspector: spec.inspector.map(str::to_owned),
        python_save_snapshot_flag: spec.python_save_snapshot_flag,
        ..RunOptions::default()
    };
    let refused = rt
        .block_on(async move {
            let message = factory.config().unwrap();
            let config = message.get_root::<config::Reader>().unwrap();
            let refused = check_multithread(&factory, config, &options, &report).unwrap();
            crate::entry::shutdown(factory).await.unwrap();
            drop(io);
            refused
        })
        .unwrap();
    let collected = errors.borrow().clone();
    (refused, collected)
}

#[test]
fn check_multithread_enforces_obstacles_on_lazy_single_thread() {
    // Plain single-threaded skips multithreading compatibility checks.
    let (refused, errs) = run_multithread_check(&MultithreadCheckOptions {
        in_memory: true,
        inspector_local_dev: true,
        lazy_single_thread: false,
        inspector: Some("127.0.0.1:0"),
        python_save_snapshot_flag: Some("--python-save-snapshot"),
    });
    assert!(!refused, "unexpected errors: {errs:?}");

    // Auto single-threaded fallback (`--multithreaded` on a small container) still enforces them.
    let (refused, errs) = run_multithread_check(&MultithreadCheckOptions {
        lazy_single_thread: true,
        inspector: Some("127.0.0.1:0"),
        ..MultithreadCheckOptions::default()
    });
    assert!(refused);
    assert!(
        errs.iter().any(|e| e.contains("--inspector-addr")),
        "{errs:?}"
    );

    let (refused, errs) = run_multithread_check(&MultithreadCheckOptions {
        lazy_single_thread: true,
        python_save_snapshot_flag: Some("--python-save-snapshot"),
        ..MultithreadCheckOptions::default()
    });
    assert!(refused);
    assert!(
        errs.iter().any(|e| e.contains("--python-save-snapshot")),
        "{errs:?}"
    );

    let (refused, errs) = run_multithread_check(&MultithreadCheckOptions {
        lazy_single_thread: true,
        python_save_snapshot_flag: Some("--python-save-baseline-snapshot"),
        ..MultithreadCheckOptions::default()
    });
    assert!(refused);
    assert!(
        errs.iter()
            .any(|e| e.contains("--python-save-baseline-snapshot")),
        "{errs:?}"
    );

    let (refused, errs) = run_multithread_check(&MultithreadCheckOptions {
        inspector_local_dev: true,
        lazy_single_thread: true,
        ..MultithreadCheckOptions::default()
    });
    assert!(refused);
    assert!(
        errs.iter()
            .any(|e| e.contains("enable_nodejs_inspector_local_dev")),
        "{errs:?}"
    );

    // inMemory DO storage and other compatible configs pass under auto single-threaded fallback.
    let (refused, errs) = run_multithread_check(&MultithreadCheckOptions {
        in_memory: true,
        lazy_single_thread: true,
        ..MultithreadCheckOptions::default()
    });
    assert!(!refused, "unexpected errors: {errs:?}");

    let (refused, errs) = run_multithread_check(&MultithreadCheckOptions {
        lazy_single_thread: true,
        ..MultithreadCheckOptions::default()
    });
    assert!(!refused, "unexpected errors: {errs:?}");
}

#[test]
fn single_thread_auto_server_enforces_multithreaded_runtime_restrictions() {
    use kj_rs::KjMaybe;

    let run_server = |lazy_single_thread: bool| {
        let mut msg = capnp::message::Builder::new_default();
        {
            let mut services = msg.init_root::<config::Builder>().init_services(1);
            let mut svc = services.reborrow().get(0);
            svc.set_name("app");
            let mut worker = svc.init_worker();
            worker.set_compatibility_date("2025-01-01");
            let mut mods = worker.init_modules(1);
            let mut m = mods.reborrow().get(0);
            m.set_name("index.js");
            m.set_es_module("export default { fetch() { return new Response('ok'); } };");
        }
        let words: Vec<u64> = capnp::serialize::write_message_to_words(&msg)
            .as_chunks::<8>()
            .0
            .iter()
            .copied()
            .map(u64::from_ne_bytes)
            .collect();

        let mut rt = kj_rs_tokio::Runtime::new().unwrap();
        let io = ffi::loop_io_new(rt.context()).unwrap();
        let raw = ffi::factory_new(
            &crate::config::tests::PROCESS,
            io.clone(),
            ffi::encoded_config_new(words),
            &ffi::FactoryOptions {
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
                share_process_state: false,
                multithreaded: lazy_single_thread,
            },
        )
        .unwrap();
        let factory = Rc::new(Factory::new(raw));
        let options = RunOptions {
            lazy_single_thread,
            ..RunOptions::default()
        };
        rt.block_on(async move {
            let workers = single_thread_worker_configs(&factory, &options, false, HashMap::new());
            let report = Reporter::new(Box::new(|_| {}), Box::new(|_| {}), false);
            let server = Server::start(
                Rc::clone(&factory),
                &Overrides::default(),
                report,
                workers,
                None,
                None,
                &HashSet::new(),
            )
            .await
            .unwrap();
            let is_mt = server.is_multithreaded();
            drop(server);
            crate::entry::shutdown(factory).await.unwrap();
            drop(io);
            is_mt
        })
        .unwrap()
    };

    assert!(!run_server(false));
    assert!(run_server(true));
}
