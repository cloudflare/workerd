// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

use super::*;

#[test]
fn test_overrides_require_control_fd() {
    let host_cpus = available_cpus_from(false, None);
    assert!(available_cpus(false).is_none_or(|n| n >= 1));
    assert_eq!(available_cpus_from(false, Some("777")), host_cpus);
    assert_eq!(available_cpus_from(true, Some("4")), Some(4));
    assert_eq!(available_cpus_from(true, Some("2000")), Some(1024));
    for invalid in ["", "0", "-1", "abc"] {
        assert_eq!(available_cpus_from(true, Some(invalid)), host_cpus);
    }

    let host_mem = memory_limit_from(false, None);
    assert_eq!(memory_limit_from(false, Some("536870912")), host_mem);
    assert_eq!(memory_limit_from(false, Some("none")), host_mem);
    assert_eq!(memory_limit_from(true, Some("none")), None);
    assert_eq!(
        memory_limit_from(true, Some("536870912")),
        Some(536_870_912)
    );
    assert_eq!(memory_limit_from(true, Some("0")), Some(0));
    for invalid in ["", "-1", "abc"] {
        assert_eq!(memory_limit_from(true, Some(invalid)), host_mem);
    }
}

#[test]
fn resolve_serve_mode_auto() {
    const MIB: u64 = 1024 * 1024;
    const GIB: u64 = 1024 * MIB;

    let no_obstacle = || Ok(None);
    let resolve = |auto_eligible, cpus, mem, fallback| {
        resolve_serve_mode(
            Multithreaded::Auto,
            auto_eligible,
            cpus,
            mem,
            fallback,
            no_obstacle,
        )
        .unwrap()
    };

    // Auto requires experimental + cluster and at least 2 CPUs; otherwise single-threaded silently.
    assert_eq!(
        resolve(false, Some(4), None, None),
        (ServeMode::SingleThreaded, None)
    );
    assert_eq!(
        resolve(true, None, None, None),
        (ServeMode::SingleThreaded, None)
    );
    assert_eq!(
        resolve(true, Some(1), None, None),
        (ServeMode::SingleThreaded, None)
    );

    // Multi-CPU eligible auto scales to min(cpus, mem / 256 MiB) clamped to 64 with an INFO log.
    for (cpus, mem, expected_loops) in [
        (2, None, 2),
        (4, None, 4),
        (96, None, 64),
        (16, Some(GIB), 4),
    ] {
        let (mode, log) = resolve(true, Some(cpus), mem, None);
        assert_eq!(
            mode,
            ServeMode::Multithreaded {
                loops: expected_loops
            }
        );
        let (severity, msg) = log.expect("expected info log");
        assert_eq!(severity, Severity::Info);
        assert!(
            msg.contains(&format!("{expected_loops} worker threads")),
            "{msg}"
        );
    }

    // Tight cgroup memory (< 512 MiB) on multi-CPU falls back to single-threaded with INFO log.
    let (mode, log) = resolve(true, Some(4), Some(256 * MIB), None);
    assert_eq!(mode, ServeMode::SingleThreaded);
    assert_eq!(
        log,
        Some((
            Severity::Info,
            "Serving single-threaded: cgroup memory limit (256 MiB) is below 512 MiB.".to_owned(),
        ))
    );

    // Build / CLI fallback reason falls back with an INFO log.
    let (mode, log) = resolve(
        true,
        Some(4),
        None,
        Some("Automatic multithreading is disabled on Windows."),
    );
    assert_eq!(mode, ServeMode::SingleThreaded);
    assert_eq!(
        log,
        Some((
            Severity::Info,
            "Serving single-threaded: Automatic multithreading is disabled on Windows.".to_owned(),
        ))
    );

    // Node-owned obstacle falls back to single-threaded with a WARNING log.
    let (mode, log) = resolve_serve_mode(Multithreaded::Auto, true, Some(4), None, None, || {
        Ok(Some(
            "service router: enable_nodejs_inspector_local_dev is not supported with --multithreaded."
                .to_owned(),
        ))
    })
    .unwrap();
    assert_eq!(mode, ServeMode::SingleThreaded);
    assert_eq!(
        log,
        Some((
            Severity::Warning,
            "Serving single-threaded: service router: enable_nodejs_inspector_local_dev is not supported with --multithreaded."
                .to_owned(),
        ))
    );
}

#[test]
fn resolve_serve_mode_explicit() {
    const MIB: u64 = 1024 * 1024;
    const GIB: u64 = 1024 * MIB;

    let no_obstacle = || Ok(None);
    let resolve = |setting, cpus, mem, fallback| {
        resolve_serve_mode(setting, false, cpus, mem, fallback, no_obstacle).unwrap()
    };

    assert_eq!(
        resolve(Multithreaded::Off, Some(4), None, None),
        (ServeMode::SingleThreaded, None)
    );

    // Explicit On without --loops scales down to SingleThreadedAuto with a WARNING on 1 CPU or
    // < 512 MiB, defaults unknown CPUs to 4, clamps to 64, and ignores auto fallbacks.
    let (mode, log) = resolve(
        Multithreaded::On { loops: None },
        Some(1),
        None,
        Some("ignored"),
    );
    assert_eq!(mode, ServeMode::SingleThreadedAuto);
    assert_eq!(log.as_ref().map(|(s, _)| *s), Some(Severity::Warning));

    let (mode, log) = resolve(
        Multithreaded::On { loops: None },
        Some(4),
        Some(256 * MIB),
        None,
    );
    assert_eq!(mode, ServeMode::SingleThreadedAuto);
    let (severity, msg) = log.expect("expected warning log");
    assert_eq!(severity, Severity::Warning);
    assert!(msg.contains("256 MiB"), "{msg}");

    for (cpus, mem, expected_loops) in [
        (Some(4), None, 4),
        (Some(96), None, 64),
        (None, None, 4),
        (Some(16), Some(GIB), 4),
    ] {
        assert_eq!(
            resolve(
                Multithreaded::On { loops: None },
                cpus,
                mem,
                Some("ignored"),
            ),
            (
                ServeMode::Multithreaded {
                    loops: expected_loops
                },
                None
            )
        );
    }

    // Explicit --loops overrides CPU/memory limits.
    assert_eq!(
        resolve(
            Multithreaded::On { loops: Some(8) },
            Some(1),
            Some(128 * MIB),
            Some("ignored"),
        ),
        (ServeMode::Multithreaded { loops: 8 }, None)
    );
}

#[test]
fn auto_fallback_reason_checks_build_and_flags() {
    let base = ServeOrTestOptions::default();
    assert_eq!(auto_fallback_reason(&base, false, false, None), None);
    assert_eq!(
        auto_fallback_reason(&base, true, true, Some("build")),
        Some("build")
    );
    assert!(
        auto_fallback_reason(&base, true, false, None)
            .unwrap()
            .contains("--inspector-addr")
    );
    assert!(
        auto_fallback_reason(&base, false, true, None)
            .unwrap()
            .contains("--watch")
    );

    let mut opts = ServeOrTestOptions {
        python_save_snapshot: true,
        ..ServeOrTestOptions::default()
    };
    assert!(
        auto_fallback_reason(&opts, false, false, None)
            .unwrap()
            .contains("--python-save-snapshot")
    );

    opts = ServeOrTestOptions {
        python_save_baseline_snapshot: true,
        ..ServeOrTestOptions::default()
    };
    assert!(
        auto_fallback_reason(&opts, false, false, None)
            .unwrap()
            .contains("--python-save-baseline-snapshot")
    );

    for opts in [
        ServeOrTestOptions {
            async_trace_path: Some("trace".into()),
            ..ServeOrTestOptions::default()
        },
        ServeOrTestOptions {
            async_trace_stacks: Some(1),
            ..ServeOrTestOptions::default()
        },
        ServeOrTestOptions {
            async_trace_promises: true,
            ..ServeOrTestOptions::default()
        },
    ] {
        assert!(
            auto_fallback_reason(&opts, false, false, None)
                .unwrap()
                .contains("--async-trace")
        );
    }

    let perfetto = ServeOrTestOptions {
        perfetto_trace_path: Some("path".into()),
        ..ServeOrTestOptions::default()
    };
    assert!(
        auto_fallback_reason(&perfetto, false, false, None)
            .unwrap()
            .contains("--perfetto-trace")
    );
}
