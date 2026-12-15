// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

use std::time::Duration;
use std::time::SystemTime;

use super::*;

#[test]
fn alarm_hub_forwards_updates_and_propagates_errors() {
    let (hub, mut rx) = AlarmHub::new();
    let time = SystemTime::UNIX_EPOCH + Duration::from_secs(12345);

    let hub_ok = Arc::clone(&hub);
    let ok_thread = std::thread::spawn(move || {
        hub_ok.schedule(
            "ns".to_owned(),
            "abc".to_owned(),
            Some(b"named".to_vec()),
            Some(time),
        )
    });
    let AlarmSchedule {
        unique_key,
        actor,
        name,
        time: received_time,
        reply,
    } = rx
        .schedule
        .blocking_recv()
        .unwrap_or_else(|| unreachable!("expected schedule update"));
    assert_eq!(unique_key, "ns");
    assert_eq!(actor, "abc");
    assert_eq!(name, Some(b"named".to_vec()));
    assert_eq!(received_time, Some(time));
    let _ = reply.send(Ok(()));
    assert!(ok_thread.join().unwrap_or_else(|_| unreachable!()).is_ok());

    let hub_err = Arc::clone(&hub);
    let err_thread =
        std::thread::spawn(move || hub_err.schedule("ns".to_owned(), "abc".to_owned(), None, None));
    let AlarmSchedule { reply, .. } = rx
        .schedule
        .blocking_recv()
        .unwrap_or_else(|| unreachable!("expected schedule update"));
    let _ = reply.send(Err(kj::failed!("disk full")));
    assert!(
        err_thread
            .join()
            .unwrap_or_else(|_| unreachable!())
            .is_err()
    );

    // Filling the async queue (e.g. loop port streams) must not block synchronous alarm schedules.
    for _ in 0..ALARM_CHANNEL_CAPACITY {
        let (_c, s) = LoopbackStream::pair();
        assert!(hub.open_loop_port(s).is_ok());
    }
    let hub_under_load = Arc::clone(&hub);
    let sched_thread = std::thread::spawn(move || {
        hub_under_load.schedule("ns".to_owned(), "abc".to_owned(), None, Some(time))
    });
    let AlarmSchedule { reply, .. } = rx
        .schedule
        .blocking_recv()
        .unwrap_or_else(|| unreachable!("expected schedule update while async queue is full"));
    let _ = reply.send(Ok(()));
    assert!(
        sched_thread
            .join()
            .unwrap_or_else(|_| unreachable!())
            .is_ok()
    );

    drop(rx);
    let err = hub.schedule("ns".to_owned(), "abc".to_owned(), None, None);
    assert!(err.is_err());
}

#[test]
fn pump_alarms_stop_serving_cancels_coordinator_loop_ports_and_closes_channels() {
    use std::collections::HashMap;

    use kj_hyper::client::Dialed;

    use crate::config::Factory;
    use crate::config::Overrides;
    use crate::config::Reporter;
    use crate::multithread::tests::ECHO_WORKER;
    use crate::multithread::tests::PROCESS;
    use crate::multithread::tests::config_words;
    use crate::multithread::tests::loop_get_status;
    use crate::multithread::tests::test_factory_options;

    let mut runtime = kj_rs_tokio::Runtime::new().expect("runtime");
    let io = ffi::loop_io_new(runtime.context()).expect("loop io");
    let words = config_words(|root| {
        let mut services = root.init_services(1);
        let mut svc = services.reborrow().get(0);
        svc.set_name("svc");
        let mut worker = svc.init_worker();
        worker.set_compatibility_date("2025-01-01");
        let mut modules = worker.init_modules(1);
        modules.reborrow().get(0).set_name("worker.js");
        modules.reborrow().get(0).set_es_module(ECHO_WORKER);
    });
    let raw =
        ffi::factory_new(&PROCESS, io.clone(), words, &test_factory_options()).expect("factory");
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
            &std::collections::HashSet::new(),
        )
        .await
        .expect("server start");

        let (hub, receivers) = AlarmHub::new();
        let (stop_tx, stop_rx) = watch::channel(false);
        let _pump = factory.spawn(pump_alarms(Rc::downgrade(&server), receivers, stop_rx));

        let (client_stream, server_stream) = LoopbackStream::pair();
        hub.open_loop_port(server_stream).expect("open_loop_port");
        let client = ffi::new_rpc_client(factory.raw(), Dialed::from(client_stream).into_kj());
        let entrypoint = ffi::rpc_client_debug_entrypoint(&client, "svc").expect("entrypoint");
        assert_eq!(
            loop_get_status(&factory, &entrypoint, "http://coord-test/").await,
            200
        );

        // Signaling `stop_serving` cancels already-accepted coordinator `LoopPortImpl` sessions
        // and exits `pump_alarms`, closing the alarm and loop-port channels promptly.
        let _ = stop_tx.send_replace(true);
        let _ = tokio::time::timeout(
            Duration::from_secs(2),
            ffi::rpc_client_on_disconnect(&client),
        )
        .await
        .expect("coordinator LoopPortImpl session should disconnect on stop_serving");
        factory.sleep(Duration::ZERO).await;

        assert!(
            hub.schedule.is_closed(),
            "schedule channel should close once pump_alarms stops"
        );
        let err = hub
            .schedule("missing".to_owned(), "actor".to_owned(), None, None)
            .expect_err("schedule should fail once pump_alarms stops");
        assert_eq!(err.exception_type(), cxx::KjExceptionType::Disconnected);

        let (_c, s) = LoopbackStream::pair();
        let err = hub
            .open_loop_port(s)
            .expect_err("open_loop_port should fail once pump_alarms stops");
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
