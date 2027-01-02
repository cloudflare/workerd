use clap::CommandFactory;

use super::*;

fn parse(args: &[&str]) -> Main {
    Main::try_parse_from(std::iter::once("workerd").chain(args.iter().copied())).unwrap()
}

#[test]
fn definitions_are_consistent() {
    Main::command().debug_assert();
    CompiledMain::command().debug_assert();
}

#[test]
fn wd_test_invocation() {
    let Command::Test {
        config,
        serve_or_test,
        test,
    } = parse(&[
        "test",
        "--predictable",
        "foo.wd-test",
        "--compat-date=2000-01-01",
        "-dTEST_TMPDIR=/tmp/x",
        "--socket-addr=tcp=127.0.0.1:1234",
    ])
    .command
    else {
        panic!("expected test")
    };
    assert_eq!(config.config_file, "foo.wd-test");
    assert!(test.predictable);
    assert_eq!(test.compat_date.as_deref(), Some("2000-01-01"));
    assert_eq!(test.filter, None);
    assert_eq!(
        test.socket_addr_overrides,
        [Override {
            name: "tcp".into(),
            value: "127.0.0.1:1234".into()
        }]
    );
    assert_eq!(
        serve_or_test.directory_overrides,
        [Override {
            name: "TEST_TMPDIR".into(),
            value: "/tmp/x".into()
        }]
    );
}

#[test]
fn serve_options() {
    let Command::Serve {
        config,
        const_name,
        serve_or_test,
        serve,
    } = parse(&[
        "serve",
        "--binary",
        "-",
        "-I",
        "inc",
        "-wb",
        "--experimental",
        "--socket-addr",
        "http=*:8080",
        "--control-fd=3",
        "--inspector-addr=127.0.0.1:9229",
        "--inspector-addr=127.0.0.1:9230",
        "--async-trace=trace.ndjson",
        "--async-trace-stacks=8",
        "--async-trace-promises",
        "--cluster-addr=0.0.0.0:7000",
        "--cluster-advertise=10.0.0.4:7000",
        "--data-dir=/var/lib/workerd",
        "--multithreaded",
    ])
    .command
    else {
        panic!("expected serve")
    };
    assert_eq!(config.config_file, "-");
    assert!(config.binary);
    assert_eq!(config.import_paths, ["inc"]);
    assert_eq!(const_name.const_name, None);
    assert!(serve_or_test.watch);
    assert!(serve_or_test.experimental);
    // Later occurrences override earlier ones, as with kj::MainBuilder.
    assert_eq!(
        serve_or_test.inspector_addr.as_deref(),
        Some("127.0.0.1:9230")
    );
    assert_eq!(serve_or_test.async_trace.as_deref(), Some("trace.ndjson"));
    assert_eq!(serve_or_test.async_trace_stacks, Some(8));
    assert!(serve_or_test.async_trace_promises);
    assert_eq!(serve.control_fd, Some(3));
    assert_eq!(serve.cluster_address.as_deref(), Some("0.0.0.0:7000"));
    assert_eq!(serve.cluster_advertise.as_deref(), Some("10.0.0.4:7000"));
    assert_eq!(serve.multithreaded, Some(Multithreaded::On { loops: None }));
    assert_eq!(serve_or_test.data_dir.as_deref(), Some("/var/lib/workerd"));
    assert_eq!(
        serve.socket_addr_overrides,
        [Override {
            name: "http".into(),
            value: "*:8080".into()
        }]
    );
}

#[test]
fn serve_const_name_and_verbose_after_subcommand() {
    let main = parse(&["serve", "config.capnp", "myConfig", "--verbose"]);
    assert!(main.global.verbose);
    let Command::Serve { const_name, .. } = main.command else {
        panic!("expected serve")
    };
    assert_eq!(const_name.const_name.as_deref(), Some("myConfig"));
}

#[test]
fn test_filters() {
    let filter = |param| parse_test_filter(param);
    assert_eq!(
        filter("svc"),
        Ok(TestFilter {
            service_pattern: Some("svc".into()),
            ..TestFilter::default()
        })
    );
    assert_eq!(
        filter("svc:ep"),
        Ok(TestFilter {
            service_pattern: Some("svc".into()),
            entrypoint_pattern: Some("ep".into()),
            ..TestFilter::default()
        })
    );
    assert_eq!(
        filter("cfg:svc:"),
        Ok(TestFilter {
            const_name: Some("cfg".into()),
            service_pattern: Some("svc".into()),
            entrypoint_pattern: Some(String::new()),
        })
    );
    assert_eq!(filter("a:b:c:d"), Err("Too many colons."));
}

#[test]
fn bench_filters() {
    let filter = |param| parse_bench_filter(param);
    assert_eq!(
        filter("svc:ep/encode*"),
        Ok(BenchFilter {
            test: TestFilter {
                service_pattern: Some("svc".into()),
                entrypoint_pattern: Some("ep".into()),
                ..TestFilter::default()
            },
            case_pattern: Some("encode*".into()),
        })
    );
    assert_eq!(
        filter("/a/b"),
        Ok(BenchFilter {
            case_pattern: Some("a/b".into()),
            ..BenchFilter::default()
        })
    );
    assert_eq!(
        filter("svc"),
        Ok(BenchFilter {
            test: TestFilter {
                service_pattern: Some("svc".into()),
                ..TestFilter::default()
            },
            case_pattern: None,
        })
    );
    assert_eq!(filter("a:b:c:d/x"), Err("Too many colons."));
}

#[test]
fn bench_invocation() {
    let Command::Bench { config, bench, .. } = parse(&[
        "bench",
        "foo.wd-test",
        "--quick",
        "--format=json",
        "--output=out.json",
        "--trace",
        "--no-startup",
        "svc/case",
    ])
    .command
    else {
        panic!("expected bench")
    };
    assert_eq!(config.config_file, "foo.wd-test");
    assert!(bench.quick);
    assert_eq!(bench.format, BenchFormat::Json);
    assert_eq!(bench.output.as_deref(), Some("out.json"));
    assert!(bench.trace);
    assert!(bench.no_startup);
    assert_eq!(
        bench.filter.map(|f| f.case_pattern),
        Some(Some("case".into()))
    );
}

#[test]
fn serve_defaults_to_the_current_directory() {
    let Command::Serve { config, .. } = parse(&["serve", "--watch"]).command else {
        unreachable!()
    };
    assert_eq!(config.config_file, ".");
}

#[test]
fn bad_values_are_usage_errors() {
    for args in [
        &["serve", "c.capnp", "--socket-addr=noequals"][..],
        &["serve", "c.capnp", "--socket-fd=http=abc"],
        &["serve", "c.capnp", "--control-fd=-1"],
        &["test"],
        &["bench"],
        &["compile"],
        &["test", "c.capnp", "a", "b"],
        &["unknown"],
        // A deploy needs the cluster's bucket, as s3://<bucket>[/<prefix>],
        // gs://<bucket>[/<prefix>] or az://<container>[/<prefix>].
        &["deploy"],
        &["deploy", "--bucket=abfs://cluster"],
        &["deploy", "--bucket=az://"],
        &["deploy", "--bucket=az:///prefix"],
        &["deploy", "--bucket=s3://"],
        &["deploy", "--bucket=s3:///prefix"],
        &["deploy", "--bucket=gs://"],
        &["deploy", "--bucket=gs:///prefix"],
        &["deploy", "--bucket=cluster"],
        &[
            "deploy",
            "--bucket=s3://cluster",
            "--endpoint=s3.example.com",
        ],
        &["deploy", "--bucket=s3://cluster", "--endpoint=https://"],
        &["deploy", "--bucket=s3://cluster", "--endpoint=http:///"],
        &[
            "deploy",
            "--bucket=s3://cluster",
            "--endpoint=http://host#base",
        ],
        &["deploy", "--bucket=s3://cluster", "--endpoint=ftp://host"],
        &[
            "deploy",
            "--bucket=s3://cluster",
            "--endpoint=http://host?x=1",
        ],
        &[
            "deploy",
            "--bucket=s3://cluster",
            "--endpoint=http://user@host",
        ],
        &[
            "deploy",
            "--bucket=s3://cluster",
            "app.capnp",
            "appConfig",
            "extra",
        ],
    ] {
        let argv = std::iter::once("workerd").chain(args.iter().copied());
        assert!(Main::try_parse_from(argv).is_err(), "{args:?}");
    }
}

#[test]
fn socket_overridden_twice_finds_the_conflict() {
    let Command::Serve { serve, .. } =
        parse(&["serve", "c.capnp", "-shttp=*:8080", "-Sadmin=3", "-Shttp=4"]).command
    else {
        panic!("expected serve")
    };
    assert_eq!(socket_overridden_twice(&serve), Some("http"));
    let Command::Serve { serve, .. } =
        parse(&["serve", "c.capnp", "-shttp=*:8080", "-Sadmin=3"]).command
    else {
        panic!("expected serve")
    };
    assert_eq!(socket_overridden_twice(&serve), None);
}

#[test]
fn deploy_invocation() {
    let Command::Deploy {
        project,
        const_name,
        deploy,
    } = parse(&[
        "deploy",
        "--experimental",
        "-I",
        "inc",
        "app.capnp",
        "appConfig",
        "--name=app",
        "--bucket",
        "s3://cluster/prefix",
        "--endpoint=http://127.0.0.1:9000",
        "--region=auto",
    ])
    .command
    else {
        panic!("expected deploy")
    };
    assert_eq!(project, "app.capnp");
    assert_eq!(const_name.as_deref(), Some("appConfig"));
    assert_eq!(deploy.name.as_deref(), Some("app"));
    assert_eq!(deploy.import_paths, ["inc"]);
    assert_eq!(deploy.bucket, "s3://cluster/prefix");
    assert_eq!(
        deploy.bucket_options().unwrap(),
        ["aws_endpoint=http://127.0.0.1:9000", "aws_region=auto"]
    );
    assert!(deploy.experimental);
    assert!(!deploy.binary);

    // The project defaults to the working directory, and the endpoint, region and credentials
    // to the environment.
    let Command::Deploy {
        project,
        const_name,
        deploy,
    } = parse(&["deploy", "--bucket=s3://cluster"]).command
    else {
        panic!("expected deploy")
    };
    assert_eq!(project, ".");
    assert_eq!(const_name, None);
    assert_eq!(deploy.name, None);
    assert!(deploy.bucket_options().unwrap().is_empty());
}

#[test]
fn gs_and_az_buckets_refuse_s3_flags() {
    let options = |args: &[&str]| {
        let Command::Deploy { deploy, .. } = parse(args).command else {
            panic!("expected deploy")
        };
        deploy.bucket_options()
    };
    for scheme in ["gs://", "az://"] {
        let bucket = format!("--bucket={scheme}cluster/prefix");
        assert_eq!(options(&["deploy", &bucket]), Ok(Vec::new()));
        for (flag, name) in [
            ("--endpoint=http://127.0.0.1:9000", "--endpoint"),
            ("--region=auto", "--region"),
        ] {
            assert_eq!(
                options(&["deploy", &bucket, flag]),
                Err(format!(
                    "{name} is for an s3:// bucket. Remove it for the {scheme} bucket."
                ))
            );
        }
    }
}

#[test]
fn deploy_bucket_and_endpoint_forms() {
    let deploy = |args: &[&str]| {
        let Command::Deploy { deploy, .. } = parse(args).command else {
            panic!("expected deploy")
        };
        deploy
    };
    for bucket in [
        "s3://cluster",
        "s3://cluster/",
        "s3://cluster/a/b",
        "gs://cluster",
        "gs://cluster/a/b",
        "az://cluster",
        "az://cluster/a/b",
    ] {
        let flag = format!("--bucket={bucket}");
        assert_eq!(deploy(&["deploy", &flag]).bucket, bucket);
    }
    for endpoint in [
        "http://127.0.0.1:9000",
        "https://s3.example.com/",
        "https://[::1]:9000",
        // A path comes before the bucket's, as for `aws_endpoint`.
        "http://127.0.0.1:9000/base",
    ] {
        let flag = format!("--endpoint={endpoint}");
        let parsed = deploy(&["deploy", "--bucket=s3://cluster", &flag]);
        assert_eq!(parsed.endpoint.as_deref(), Some(endpoint));
    }
}

#[test]
fn compiled_binary_has_no_config_arguments() {
    let main = CompiledMain::try_parse_from(["workerd", "-s", "http=*:8080"]).unwrap();
    assert_eq!(main.serve.socket_addr_overrides.len(), 1);
    assert!(CompiledMain::try_parse_from(["workerd", "config.capnp"]).is_err());
}

/// Every help page fits 80 columns and lists each of its command's options, and `workerd -h`
/// names every command, so the hand-written pages in help.rs cannot drift from the parser.
#[test]
fn help_pages_are_complete() {
    // `flag` as a whole word, so that `-d` is not found in `--directory-path`.
    fn has(page: &str, flag: &str) -> bool {
        page.split([' ', ',', '\n']).any(|word| word == flag)
    }
    fn check(cmd: &mut clap::Command, path: &str) {
        let page = cmd.render_help().to_string();
        for line in page.lines() {
            assert!(
                line.chars().count() <= 80,
                "{path}: over 80 columns: {line}"
            );
            assert!(
                !(line.len() > 37 && line[..37].trim().is_empty()),
                "{path}: a row wraps: {line}"
            );
            assert!(!line.starts_with('-'), "{path}: unindented: {line}");
        }
        for arg in cmd.get_arguments() {
            if arg.is_hide_set() {
                continue;
            }
            let long = arg.get_long().map(|l| format!("--{l}"));
            let short = arg.get_short().map(|s| format!("-{s}"));
            for flag in long.iter().chain(short.iter()) {
                let shared =
                    page.contains(crate::help::SHARED_NOTE) && has(crate::help::SHARED, flag);
                assert!(shared || has(&page, flag), "{path}: no {flag}");
            }
        }
    }
    let mut main = Main::command();
    main.build();
    let page = main.render_help().to_string();
    check(&mut main, "workerd");
    for sub in main.get_subcommands_mut() {
        let name = sub.get_name().to_owned();
        if !sub.is_hide_set() && name != "help" {
            assert!(
                page.contains(&format!("workerd {name} ")),
                "workerd -h: no {name}"
            );
        }
        if name != "help" {
            check(sub, &format!("workerd {name}"));
        }
    }
    let mut compiled = CompiledMain::command();
    compiled.build();
    check(&mut compiled, "compiled");
}

#[test]
fn repl_config_to_load() {
    let repl = |args: &[&str]| {
        let Command::Repl { repl } = parse(args).command else {
            panic!("not repl: {args:?}");
        };
        repl
    };
    let none = repl(&["repl", "--experimental"]);
    assert_eq!(none.config_file, None);
    let config = repl(&["repl", "--experimental", "config.capnp", "dev"]);
    assert_eq!(config.config_file.as_deref(), Some("config.capnp"));
    assert_eq!(config.const_name.as_deref(), Some("dev"));
}

#[test]
fn repl_input_timeout() {
    let timeout = |args: &[&str]| {
        let Command::Repl { repl } = parse(args).command else {
            panic!("not repl: {args:?}");
        };
        repl.input_timeout
    };
    assert_eq!(timeout(&["repl", "--experimental"]), None);
    assert_eq!(
        timeout(&["repl", "--experimental", "--input-timeout=30"]),
        Some(Duration::from_secs(30))
    );
    assert_eq!(
        timeout(&["repl", "--experimental", "--input-timeout", "0.5"]),
        Some(Duration::from_millis(500))
    );
    for seconds in ["0", "-1", "NaN", "inf", "soon"] {
        let arg = format!("--input-timeout={seconds}");
        assert!(
            Main::try_parse_from(["workerd", "repl", "--experimental", &arg]).is_err(),
            "{arg}"
        );
    }
}

#[test]
fn repl_process_wide_settings() {
    let main = parse(&[
        "repl",
        "--experimental",
        "--autogate=ts-web-streams",
        "--autogate",
        "startup-snapshot",
        "--v8-flag=--expose-gc",
        // A V8 flag looks like an option of its own.
        "--v8-flag",
        "--jitless",
        "config.capnp",
    ]);
    let Command::Repl { repl } = main.command else {
        panic!("not repl");
    };
    assert_eq!(repl.autogates, ["ts-web-streams", "startup-snapshot"]);
    assert_eq!(repl.v8_flags, ["--expose-gc", "--jitless"]);
    assert_eq!(repl.config_file.as_deref(), Some("config.capnp"));
}

fn serve_args(flags: &[&str]) -> (ServeArgs, ServeOrTestArgs) {
    let args = [&["serve"][..], flags, &["config.capnp"]].concat();
    let Command::Serve {
        config,
        serve,
        serve_or_test,
        ..
    } = parse(&args).command
    else {
        panic!("expected serve");
    };
    assert_eq!(config.config_file, "config.capnp");
    (serve, serve_or_test)
}

#[test]
fn multithreaded_with_optional_value() {
    let on = Multithreaded::On { loops: None };
    for (flags, raw, effective) in [
        (vec![], None, Multithreaded::Auto),
        (vec!["--multithreaded"], Some(on), on),
        (vec!["--multithreaded=on"], Some(on), on),
        (
            vec!["--multithreaded=off"],
            Some(Multithreaded::Off),
            Multithreaded::Off,
        ),
        (
            vec!["--multithreaded=auto"],
            Some(Multithreaded::Auto),
            Multithreaded::Auto,
        ),
        (vec!["--multithreaded=off", "--multithreaded"], Some(on), on),
        (
            vec!["--multithreaded", "--multithreaded=off"],
            Some(Multithreaded::Off),
            Multithreaded::Off,
        ),
        (
            vec!["--multithreaded=on", "--multithreaded=auto"],
            Some(Multithreaded::Auto),
            Multithreaded::Auto,
        ),
    ] {
        let (serve, args) = serve_args(&flags);
        assert_eq!(serve.multithreaded, raw);
        assert_eq!(serve.multithreaded(&args), Ok(effective));
        let compiled = CompiledMain::try_parse_from(std::iter::once("app").chain(flags)).unwrap();
        assert_eq!(compiled.serve.multithreaded, raw);
        assert_eq!(
            compiled.serve.multithreaded(&compiled.serve_or_test),
            Ok(effective)
        );
    }
    for flag in [
        "--multithreaded=",
        "--multithreaded=4",
        "--multithreaded=true",
    ] {
        assert!(Main::try_parse_from(["workerd", "serve", flag, "config.capnp"]).is_err());
        assert!(CompiledMain::try_parse_from(["app", flag]).is_err());
    }

    // Bare `--multithreaded` must not swallow the following flag or positional argument.
    let Command::Serve {
        config,
        serve_or_test,
        serve,
        ..
    } = parse(&["serve", "--multithreaded", "--experimental", "config.capnp"]).command
    else {
        panic!("expected serve")
    };
    assert_eq!(serve.multithreaded(&serve_or_test), Ok(on));
    assert!(serve_or_test.experimental);
    assert_eq!(config.config_file, "config.capnp");

    let Command::Serve {
        config,
        serve_or_test,
        serve,
        ..
    } = parse(&["serve", "config.capnp", "--multithreaded"]).command
    else {
        panic!("expected serve")
    };
    assert_eq!(serve.multithreaded(&serve_or_test), Ok(on));
    assert_eq!(config.config_file, "config.capnp");

    // Works with the default `.` project path too.
    let Command::Serve {
        config,
        serve_or_test,
        serve,
        ..
    } = parse(&["serve", "--multithreaded"]).command
    else {
        panic!("expected serve")
    };
    assert_eq!(serve.multithreaded(&serve_or_test), Ok(on));
    assert_eq!(config.config_file, ".");

    assert!(
        Main::try_parse_from(["workerd", "compile", "--multithreaded", "config.capnp"]).is_err()
    );
}

#[test]
fn multithreaded_flag_validation_and_loops() {
    // Options refused by explicit `--multithreaded` (unless `--loops=1`), allowed with `auto`/`off`.
    for (flag, expected) in [
        ("--inspector-addr=localhost:0", "--inspector-addr"),
        ("--python-save-snapshot", "--python-save-snapshot"),
        (
            "--python-save-baseline-snapshot",
            "--python-save-baseline-snapshot",
        ),
    ] {
        let (mut serve, args) = serve_args(&[flag]);
        assert_eq!(serve.multithreaded(&args), Ok(Multithreaded::Auto));
        serve.multithreaded = Some(Multithreaded::On { loops: None });
        let err = serve.multithreaded(&args).unwrap_err();
        assert!(err.contains(expected), "{flag}: {err}");
        // Explicit `--loops=1` collapses to `Off` and allows these flags.
        serve.loops = Some(1);
        assert_eq!(serve.multithreaded(&args), Ok(Multithreaded::Off));
        serve.loops = Some(2);
        assert!(serve.multithreaded(&args).is_err());
        serve.loops = None;
        serve.multithreaded = Some(Multithreaded::Off);
        assert_eq!(serve.multithreaded(&args), Ok(Multithreaded::Off));
    }

    // `--watch` and tracing remain allowed with explicit `--multithreaded`.
    for flag in [
        "--watch",
        "--async-trace=trace",
        "--async-trace-stacks=1",
        "--async-trace-promises",
        "--perfetto-trace=path=all",
    ] {
        let (serve, args) = serve_args(&["--multithreaded", flag]);
        assert_eq!(
            serve.multithreaded(&args),
            Ok(Multithreaded::On { loops: None })
        );
    }

    // `--loops` requires `--multithreaded[=on]` and rejects out-of-range values.
    let (serve, args) = serve_args(&["--multithreaded", "--loops=1"]);
    assert_eq!(serve.multithreaded(&args), Ok(Multithreaded::Off));

    for loops in [2u32, 4, 256] {
        let flag = format!("--loops={loops}");
        let (serve, args) = serve_args(&["--multithreaded", &flag]);
        assert_eq!(
            serve.multithreaded(&args),
            Ok(Multithreaded::On {
                loops: Some(loops as usize),
            })
        );
    }

    assert!(Main::try_parse_from(["workerd", "serve", "--loops=4", "config.capnp"]).is_err());
    for mode in ["--multithreaded=off", "--multithreaded=auto"] {
        let (serve, args) = serve_args(&[mode, "--loops=4"]);
        assert!(serve.multithreaded(&args).is_err());
    }
    for bad in ["--loops=0", "--loops=257"] {
        assert!(
            Main::try_parse_from(["workerd", "serve", "--multithreaded", bad, "config.capnp"])
                .is_err()
        );
    }

    // Compiled binary accepts `--multithreaded` and `--loops` too.
    assert!(CompiledMain::try_parse_from(["workerd", "--loops=2"]).is_err());
    let compiled =
        CompiledMain::try_parse_from(["workerd", "--multithreaded", "--loops=2"]).unwrap();
    assert_eq!(
        compiled.serve.multithreaded(&compiled.serve_or_test),
        Ok(Multithreaded::On { loops: Some(2) })
    );
    let compiled_one =
        CompiledMain::try_parse_from(["workerd", "--multithreaded", "--loops=1"]).unwrap();
    assert_eq!(
        compiled_one
            .serve
            .multithreaded(&compiled_one.serve_or_test),
        Ok(Multithreaded::Off)
    );
}
