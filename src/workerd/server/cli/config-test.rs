use super::*;

fn read(config: &Config) -> capnp::message::Reader<capnp::serialize::OwnedSegments> {
    capnp::serialize::read_message(bytes_from_words(&config.0).as_slice(), reader_options())
        .unwrap()
}

#[test]
fn isolate_memory_default_preserves_explicit_limits() {
    let mut message = capnp::message::Builder::new_default();
    let mut services = message.init_root::<config::Builder>().init_services(3);
    services.reborrow().get(0).init_worker();
    for (index, mb) in [(1, 0), (2, 64)] {
        let worker = services.reborrow().get(index).init_worker();
        worker.init_limits().set_memory_mb(mb);
    }
    let bytes = capnp::serialize::write_message_to_words(&message);
    for (value, default) in [(None, 0), (Some("0"), 0), (Some("3584"), 3584)] {
        let config = Config::from_message_bytes(&bytes)
            .unwrap()
            .with_environment(setting("WORKERD_ISOLATE_MEMORY_MB", value))
            .unwrap();
        let message = read(&config);
        let root = message.get_root::<config::Reader>().unwrap();
        let services = root.get_services().unwrap();
        for (service, expected) in services.iter().zip([default, 0, 64]) {
            let service::Which::Worker(worker) = service.which().unwrap() else {
                panic!()
            };
            assert_eq!(
                worker.unwrap().get_limits().unwrap().get_memory_mb(),
                expected
            );
        }
    }
}

#[test]
fn excessive_isolate_memory_default_fails_even_with_explicit_limits() {
    let mut message = capnp::message::Builder::new_default();
    let mut worker = message
        .init_root::<config::Builder>()
        .init_services(1)
        .get(0)
        .init_worker();
    worker.reborrow().init_limits().set_memory_mb(64);
    worker
        .init_bindings(1)
        .get(0)
        .init_worker_loader()
        .init_limits()
        .set_memory_mb(0);
    let config =
        Config::from_message_bytes(&capnp::serialize::write_message_to_words(&message)).unwrap();
    let Err(error) = config.with_environment(setting("WORKERD_ISOLATE_MEMORY_MB", Some("3585")))
    else {
        panic!()
    };
    assert_eq!(
        error,
        "WORKERD_ISOLATE_MEMORY_MB=3585: cannot exceed 3584 MiB."
    );
}

#[test]
fn loaders_use_the_process_default_not_the_host_limit() {
    use workerd_capnp::worker::binding::Which;

    let mut message = capnp::message::Builder::new_default();
    let mut host = message
        .init_root::<config::Builder>()
        .init_services(1)
        .get(0)
        .init_worker();
    host.reborrow().init_limits().set_memory_mb(512);
    let mut bindings = host.init_bindings(3);
    bindings.reborrow().get(0).init_worker_loader();
    bindings
        .reborrow()
        .get(1)
        .init_worker_loader()
        .init_limits()
        .set_memory_mb(0);
    bindings
        .get(2)
        .init_wrapped()
        .init_inner_bindings(1)
        .get(0)
        .init_worker_loader();

    let config = Config::from_message_bytes(&capnp::serialize::write_message_to_words(&message))
        .unwrap()
        .with_environment(setting("WORKERD_ISOLATE_MEMORY_MB", Some("256")))
        .unwrap();
    let message = read(&config);
    let root = message.get_root::<config::Reader>().unwrap();
    let service::Which::Worker(host) = root.get_services().unwrap().get(0).which().unwrap() else {
        panic!()
    };
    let host = host.unwrap();
    assert_eq!(host.get_limits().unwrap().get_memory_mb(), 512);
    let bindings = host.get_bindings().unwrap();
    let Which::Wrapped(wrapped) = bindings.get(2).which().unwrap() else {
        panic!()
    };
    let inner = wrapped.unwrap().get_inner_bindings().unwrap().get(0);
    for (binding, expected) in [(bindings.get(0), 256), (bindings.get(1), 0), (inner, 256)] {
        let Which::WorkerLoader(loader) = binding.which().unwrap() else {
            panic!()
        };
        assert_eq!(loader.get_limits().unwrap().get_memory_mb(), expected);
    }
}

/// A config with one service named "main".
fn one_service_config() -> Config {
    let mut message = capnp::message::Builder::new_default();
    let config = message.init_root::<config::Builder>();
    config.init_services(1).get(0).set_name("main");
    Config(words_from_bytes(&capnp::serialize::write_message_to_words(
        &message,
    )))
}

#[test]
fn config_bytes_are_checked() {
    let good = one_service_config();
    let round_trip = Config::from_words(&good.0).unwrap();
    assert_eq!(round_trip.0, good.0);

    assert!(Config::from_message_bytes(b"not a capnp message!").is_err());
    // A truncated message fails too.
    let bytes = bytes_from_words(&good.0);
    assert!(Config::from_message_bytes(&bytes[..bytes.len() - 8]).is_err());
}

/// A config with a cluster whose key and bucket are `key` and `bucket`, or with no cluster.
fn cluster_config(cluster: Option<(&str, &str)>) -> Config {
    let mut message = capnp::message::Builder::new_default();
    let mut root = message.init_root::<config::Builder>();
    root.reborrow().init_services(1).get(0).set_name("main");
    if let Some((key, bucket)) = cluster {
        let mut cluster = root.init_cluster();
        cluster.set_key(key);
        cluster.set_bucket(bucket);
        cluster.set_address("127.0.0.1:0");
    }
    Config(words_from_bytes(&capnp::serialize::write_message_to_words(
        &message,
    )))
}

/// A config without a cluster that can join one: it defines the disk service `do-storage`.
fn joinable_config() -> Config {
    let mut message = capnp::message::Builder::new_default();
    let mut services = message.init_root::<config::Builder>().init_services(2);
    services.reborrow().get(0).set_name("main");
    let mut storage = services.get(1);
    storage.set_name(CLUSTER_STORAGE);
    let mut disk = storage.init_disk();
    disk.set_path("/var/lib/workerd/do");
    disk.set_writable(true);
    Config(words_from_bytes(&capnp::serialize::write_message_to_words(
        &message,
    )))
}

/// The cluster's key and bucket in `config`.
fn cluster_of(config: &Config) -> (String, String) {
    let message = read(config);
    let cluster = message
        .get_root::<config::Reader>()
        .unwrap()
        .get_cluster()
        .unwrap();
    let text = |t: capnp::text::Reader<'_>| t.to_string().unwrap();
    (
        text(cluster.get_key().unwrap()),
        text(cluster.get_bucket().unwrap()),
    )
}

/// [`Config::with_cluster`] in its two halves, as most tests take them.
trait Halves: Sized {
    /// Fills the key and bucket from `var`, joining no cluster.
    fn fill(self, var: impl Fn(&str) -> Option<String>) -> Result<Config, String>;
    /// Joins a cluster at `address` as `serve` does, filling nothing.
    fn join(self, address: Option<&str>, advertise: Option<&str>) -> Result<Config, String>;
}

impl Halves for Config {
    fn fill(self, var: impl Fn(&str) -> Option<String>) -> Result<Config, String> {
        let var: Env<'_> = &var;
        (self.with_cluster(&ClusterFlags::default(), Some(var))).map_err(|e| e.to_string())
    }

    fn join(self, address: Option<&str>, advertise: Option<&str>) -> Result<Config, String> {
        let flags = ClusterFlags {
            address,
            advertise,
            can_join: true,
        };
        self.with_cluster(&flags, None).map_err(|e| e.to_string())
    }
}

/// An environment of `vars`.
fn env<'a>(vars: &'a [(&'a str, &'a str)]) -> impl Fn(&str) -> Option<String> + 'a {
    move |name| {
        vars.iter()
            .find(|(var, _)| *var == name)
            .map(|(_, value)| (*value).to_owned())
    }
}

/// A file of its own in the temporary directory, holding `contents`, removed when dropped.
struct TempFile(std::path::PathBuf);

impl TempFile {
    fn new(name: &str, contents: impl AsRef<[u8]>) -> Self {
        let path = std::env::temp_dir().join(format!("{name}-{}", std::process::id()));
        std::fs::write(&path, contents).unwrap();
        Self(path)
    }

    fn path(&self) -> &str {
        self.0.to_str().unwrap()
    }
}

impl Drop for TempFile {
    fn drop(&mut self) {
        let _ = std::fs::remove_file(&self.0);
    }
}

const KEY: &str = "0123456789abcdef0123456789abcdef";

#[test]
fn cluster_environment_fills_an_empty_key_and_bucket() {
    let vars = [(CLUSTER_KEY, KEY), (CLUSTER_BUCKET, "s3://bucket/prefix")];
    let config = cluster_config(Some(("", ""))).fill(env(&vars)).unwrap();
    assert_eq!(
        cluster_of(&config),
        (KEY.to_owned(), "s3://bucket/prefix".to_owned())
    );
}

#[test]
fn cluster_environment_overrides_config_values() {
    let other = "fedcba9876543210fedcba9876543210";
    let vars = [(CLUSTER_KEY, other), (CLUSTER_BUCKET, "s3://other/prefix")];
    let config = cluster_config(Some((KEY, "s3://bucket/prefix")))
        .fill(env(&vars))
        .unwrap();
    assert_eq!(
        cluster_of(&config),
        (other.to_owned(), "s3://other/prefix".to_owned())
    );

    // Each variable overrides only its own value.
    let file = TempFile::new("workerd-cluster-key-override-test", format!("{other}\n"));
    let vars = [(CLUSTER_KEY_FILE, file.path())];
    let config = cluster_config(Some((KEY, "s3://bucket/prefix")))
        .fill(env(&vars))
        .unwrap();
    assert_eq!(
        cluster_of(&config),
        (other.to_owned(), "s3://bucket/prefix".to_owned())
    );
    let vars = [(CLUSTER_BUCKET, "s3://other/prefix")];
    let config = cluster_config(Some((KEY, "s3://bucket/prefix")))
        .fill(env(&vars))
        .unwrap();
    assert_eq!(
        cluster_of(&config),
        (KEY.to_owned(), "s3://other/prefix".to_owned())
    );
}

#[test]
fn cluster_environment_unset_or_blank_keeps_config_values() {
    let blank = TempFile::new("workerd-cluster-key-blank-keep-test", "\n");
    for vars in [
        vec![],
        vec![(CLUSTER_KEY, " \n"), (CLUSTER_BUCKET, " \n")],
        vec![(CLUSTER_KEY_FILE, blank.path())],
    ] {
        let config = cluster_config(Some((KEY, "s3://bucket/prefix")));
        let before = config.0.clone();
        let config = config.fill(env(&vars)).unwrap();
        assert_eq!(config.0, before, "{vars:?}");
    }
}

#[test]
fn cluster_environment_refuses_an_unusable_key_over_a_config_key() {
    let Err(error) = cluster_config(Some((KEY, "s3://bucket/prefix")))
        .fill(env(&[(CLUSTER_KEY, "0123456789ab")]))
    else {
        panic!("accepted");
    };
    assert_eq!(
        error,
        "cluster: WORKERD_CLUSTER_KEY: the key is 12 bytes, and must be at least 32."
    );
}

#[test]
fn cluster_environment_leaves_a_config_without_cluster_unchanged() {
    let vars = [(CLUSTER_KEY, KEY), (CLUSTER_BUCKET, "s3://bucket/prefix")];
    let config = cluster_config(None);
    let before = config.0.clone();
    let config = config.fill(env(&vars)).unwrap();
    assert_eq!(config.0, before);
}

#[test]
fn cluster_environment_reads_the_key_file_without_trailing_whitespace() {
    let file = TempFile::new("workerd-cluster-key-test", format!("{KEY}\n"));
    let vars = [(CLUSTER_KEY_FILE, file.path())];
    let config = cluster_config(Some(("", "s3://bucket/prefix")))
        .fill(env(&vars))
        .unwrap();
    assert_eq!(cluster_of(&config).0, KEY);
}

#[test]
fn cluster_environment_trims_the_key_variable() {
    let key = format!("{KEY} \n");
    let vars = [(CLUSTER_KEY, key.as_str())];
    let config = cluster_config(Some(("", "s3://bucket/prefix")))
        .fill(env(&vars))
        .unwrap();
    assert_eq!(cluster_of(&config).0, KEY);
}

#[test]
fn cluster_environment_trims_the_bucket_variable() {
    let vars = [(CLUSTER_BUCKET, "s3://bucket/prefix\n")];
    let config = cluster_config(Some((KEY, ""))).fill(env(&vars)).unwrap();
    assert_eq!(cluster_of(&config).1, "s3://bucket/prefix");
}

#[test]
fn cluster_environment_refuses_a_short_key_naming_its_source() {
    let file = TempFile::new("workerd-cluster-key-short-test", "0123456789ab\n");
    for (vars, expected) in [
        (
            vec![(CLUSTER_KEY, "0123456789ab")],
            "cluster: WORKERD_CLUSTER_KEY: the key is 12 bytes, and must be at least 32."
                .to_owned(),
        ),
        (
            vec![(CLUSTER_KEY_FILE, file.path())],
            format!(
                "cluster: WORKERD_CLUSTER_KEY_FILE={}: the key is 12 bytes, and must be at least \
                 32.",
                file.path()
            ),
        ),
    ] {
        let Err(error) = cluster_config(Some(("", "s3://bucket/prefix"))).fill(env(&vars)) else {
            panic!("expected an error for {vars:?}");
        };
        assert_eq!(error, expected);
    }
}

#[test]
fn cluster_environment_requires_a_key_and_bucket() {
    let missing_key = "cluster.key is not set. Set it in WORKERD_CLUSTER_KEY, in a file named by \
                       WORKERD_CLUSTER_KEY_FILE, or in the config.";
    let missing_bucket =
        "cluster.bucket is not set. Set it in WORKERD_CLUSTER_BUCKET or in the config.";
    let blank = TempFile::new("workerd-cluster-key-blank-test", "\n");
    for (cluster, vars, expected) in [
        (("", ""), vec![], format!("{missing_key}\n{missing_bucket}")),
        (
            ("", "s3://bucket/prefix"),
            vec![(CLUSTER_KEY, " \n")],
            missing_key.to_owned(),
        ),
        (
            ("", "s3://bucket/prefix"),
            vec![(CLUSTER_KEY_FILE, blank.path())],
            missing_key.to_owned(),
        ),
        ((KEY, ""), vec![], missing_bucket.to_owned()),
        (
            (KEY, ""),
            vec![(CLUSTER_BUCKET, " \n")],
            missing_bucket.to_owned(),
        ),
    ] {
        let Err(error) = cluster_config(Some(cluster)).fill(env(&vars)) else {
            panic!("expected an error for {cluster:?} and {vars:?}");
        };
        assert_eq!(error, expected);
    }
}

#[test]
fn cluster_environment_refuses_a_key_file_that_is_not_text() {
    let file = TempFile::new("workerd-cluster-key-binary-test", [0xff, 0xfe, 0x00, 0x80]);
    let vars = [(CLUSTER_KEY_FILE, file.path())];
    let Err(error) = cluster_config(Some(("", ""))).fill(env(&vars)) else {
        panic!("expected an error");
    };
    assert_eq!(
        error,
        format!(
            "cluster: WORKERD_CLUSTER_KEY_FILE={}: not UTF-8 text. The key must be text.",
            file.path()
        )
    );
}

#[test]
fn cluster_environment_refuses_both_key_variables() {
    let file = TempFile::new("workerd-cluster-key-both-test", KEY);
    let vars = [(CLUSTER_KEY, KEY), (CLUSTER_KEY_FILE, file.path())];
    let Err(error) = cluster_config(Some(("", ""))).fill(env(&vars)) else {
        panic!("expected an error");
    };
    assert_eq!(
        error,
        "cluster: set only one of WORKERD_CLUSTER_KEY and WORKERD_CLUSTER_KEY_FILE."
    );
}

#[test]
fn cluster_environment_refuses_a_key_file_that_is_not_a_regular_file_or_too_large() {
    let large = TempFile::new("workerd-cluster-key-large-test", "k".repeat(4097));
    let directory = std::env::temp_dir();
    for (path, reason) in [
        (directory.to_str().unwrap(), "not a regular file"),
        (large.path(), "larger than 4096 bytes"),
    ] {
        let vars = [(CLUSTER_KEY_FILE, path)];
        let Err(error) = cluster_config(Some(("", ""))).fill(env(&vars)) else {
            panic!("expected an error for {path}");
        };
        assert_eq!(
            error,
            format!("cluster: WORKERD_CLUSTER_KEY_FILE={path}: {reason}")
        );
    }
}

#[cfg(unix)]
#[test]
fn cluster_environment_refuses_a_fifo_as_the_key_file_without_blocking() {
    let path =
        std::env::temp_dir().join(format!("workerd-cluster-key-fifo-{}", std::process::id()));
    let c_path = std::ffi::CString::new(path.to_str().unwrap()).unwrap();
    // SAFETY: `c_path` is a valid NUL-terminated path.
    assert_eq!(unsafe { libc::mkfifo(c_path.as_ptr(), 0o600) }, 0);
    let vars = [(CLUSTER_KEY_FILE, path.to_str().unwrap())];
    let result = cluster_config(Some(("", ""))).fill(env(&vars));
    let _ = std::fs::remove_file(&path);
    let Err(error) = result else {
        panic!("expected an error");
    };
    assert!(error.ends_with(": not a regular file"), "{error}");
}

#[test]
fn cluster_environment_reports_an_unreadable_key_file() {
    let vars = [(CLUSTER_KEY_FILE, "/nonexistent/workerd-cluster-key")];
    let Err(error) = cluster_config(Some(("", ""))).fill(env(&vars)) else {
        panic!("expected an error");
    };
    assert!(
        error.starts_with("cluster: WORKERD_CLUSTER_KEY_FILE=/nonexistent/workerd-cluster-key: "),
        "{error}"
    );
}

#[test]
fn cluster_address_joins_a_config_without_cluster_with_defaults() {
    let config = joinable_config().join(Some("10.0.0.4:7000"), None).unwrap();
    let message = read(&config);
    let cluster = message
        .get_root::<config::Reader>()
        .unwrap()
        .get_cluster()
        .unwrap();
    assert_eq!(cluster.get_address().unwrap(), "10.0.0.4:7000");
    assert!(!cluster.has_advertise());
    assert!(!cluster.has_bucket_options());
    assert_eq!(cluster.get_stop_timeout_ms(), 8000);
    assert!(!cluster.get_unsafe_public_address());
    // The key and bucket are left to the environment.
    let vars = [(CLUSTER_KEY, KEY), (CLUSTER_BUCKET, "s3://bucket/prefix")];
    let config = config.fill(env(&vars)).unwrap();
    assert_eq!(
        cluster_of(&config),
        (KEY.to_owned(), "s3://bucket/prefix".to_owned())
    );
}

#[test]
fn cluster_address_leaves_a_config_with_cluster_unchanged() {
    let config = cluster_config(Some((KEY, "s3://bucket/prefix")));
    let before = config.0.clone();
    let config = config
        .join(Some("10.0.0.4:7000"), Some("10.0.0.4:7000"))
        .unwrap();
    assert_eq!(config.0, before);
}

#[test]
fn without_cluster_address_a_config_without_cluster_is_unchanged() {
    let config = cluster_config(None);
    let before = config.0.clone();
    let config = config.join(None, None).unwrap();
    assert_eq!(config.0, before);
    assert!(
        !read(&config)
            .get_root::<config::Reader>()
            .unwrap()
            .has_cluster()
    );
}

#[test]
fn cluster_advertise_without_a_cluster_is_an_error() {
    let Err(error) = cluster_config(None).join(None, Some("10.0.0.4:7000")) else {
        panic!("expected an error");
    };
    assert_eq!(
        error,
        "--cluster-advertise: the config has no cluster. Pass --cluster-addr to join one."
    );
}

#[test]
fn a_config_joins_and_takes_the_environment_in_one_pass() {
    let key = "test-cluster-shared-secret-of-32-bytes";
    let vars = [(CLUSTER_KEY, key), (CLUSTER_BUCKET, "s3://bucket/prefix")];
    let var = env(&vars);
    let flags = ClusterFlags {
        address: Some("10.0.0.4:7000"),
        advertise: None,
        can_join: true,
    };
    let config = joinable_config().with_cluster(&flags, Some(&var)).unwrap();
    assert_eq!(
        cluster_of(&config),
        (key.to_owned(), "s3://bucket/prefix".to_owned())
    );
    // Without the environment, the joined cluster's key is missing.
    let Err(ClusterError::Environment(error)) =
        joinable_config().with_cluster(&flags, Some(&env(&[])))
    else {
        panic!("expected an environment error");
    };
    assert!(error.starts_with("cluster.key is not set."), "{error}");
}

/// A config with a cluster with `KEY` and a bucket, and with `stopTimeoutMs` set to `timeout`, if
/// any.
fn stop_timeout_config(timeout: Option<u32>) -> Config {
    let mut message = capnp::message::Builder::new_default();
    let mut root = message.init_root::<config::Builder>();
    root.reborrow().init_services(1).get(0).set_name("main");
    let mut cluster = root.init_cluster();
    cluster.set_key(KEY);
    cluster.set_bucket("s3://bucket/prefix");
    cluster.set_address("127.0.0.1:0");
    if let Some(timeout) = timeout {
        cluster.set_stop_timeout_ms(timeout);
    }
    Config(words_from_bytes(&capnp::serialize::write_message_to_words(
        &message,
    )))
}

/// The cluster's `stopTimeoutMs` in `config`.
fn stop_timeout_of(config: &Config) -> u32 {
    read(config)
        .get_root::<config::Reader>()
        .unwrap()
        .get_cluster()
        .unwrap()
        .get_stop_timeout_ms()
}

#[test]
fn cluster_stop_timeout_in_environment_overrides_config() {
    for configured in [None, Some(20_000)] {
        for (value, timeout) in [
            ("30000", 30_000),
            ("8000", 8000),
            ("0", 0),
            ("3600000", 3_600_000),
            // Trailing whitespace, such as a file's final newline, is trimmed.
            ("30000\n", 30_000),
        ] {
            let config = stop_timeout_config(configured)
                .fill(env(&[(CLUSTER_STOP_TIMEOUT_MS, value)]))
                .unwrap();
            assert_eq!(
                stop_timeout_of(&config),
                timeout,
                "{configured:?} {value:?}"
            );
            // The rest of the cluster is kept.
            assert_eq!(
                cluster_of(&config),
                (KEY.to_owned(), "s3://bucket/prefix".to_owned())
            );
        }
    }
}

#[test]
fn cluster_stop_timeout_unset_or_blank_in_environment_keeps_config() {
    for configured in [None, Some(20_000)] {
        for vars in [vec![], vec![(CLUSTER_STOP_TIMEOUT_MS, " \n")]] {
            let config = stop_timeout_config(configured);
            let before = config.0.clone();
            let config = config.fill(env(&vars)).unwrap();
            assert_eq!(config.0, before, "{configured:?} {vars:?}");
        }
    }
}

#[test]
fn unusable_cluster_stop_timeout_in_environment_is_an_error() {
    for value in [
        "abc",
        "-1",
        "+20",
        "1.5",
        "8s",
        " 20",
        "3600001",
        "99999999999",
    ] {
        for configured in [None, Some(20_000)] {
            let Err(error) =
                stop_timeout_config(configured).fill(env(&[(CLUSTER_STOP_TIMEOUT_MS, value)]))
            else {
                panic!("{value:?} accepted over {configured:?}");
            };
            assert_eq!(
                error,
                format!(
                    "WORKERD_CLUSTER_STOP_TIMEOUT_MS={value}: not a whole number of milliseconds \
                     from 0 to 3600000 (an hour)."
                )
            );
        }
    }
}

#[test]
fn cluster_stop_timeout_applies_to_a_joined_cluster_only_with_a_cluster() {
    let vars = [
        (CLUSTER_KEY, KEY),
        (CLUSTER_BUCKET, "s3://bucket/prefix"),
        (CLUSTER_STOP_TIMEOUT_MS, "30000"),
    ];
    let var = env(&vars);
    let flags = ClusterFlags {
        address: Some("10.0.0.4:7000"),
        advertise: None,
        can_join: true,
    };
    let config = joinable_config().with_cluster(&flags, Some(&var)).unwrap();
    assert_eq!(stop_timeout_of(&config), 30_000);

    // A config that joins no cluster is unchanged.
    let config = cluster_config(None);
    let before = config.0.clone();
    let config = config.fill(env(&vars)).unwrap();
    assert_eq!(config.0, before);
}

#[test]
fn a_config_without_cluster_storage_cannot_join_a_cluster() {
    let expected = "--cluster-addr: the config has no writable disk service named `do-storage`, \
                    which holds the Durable Objects of the cluster's deployments on each \
                    instance, so it cannot join a cluster. Add one, or serve a project, which \
                    defines it when joined.";
    // None at all, as in `cluster_config`, or one by that name that is not a disk or is read-only.
    let storage = |disk: bool| {
        let mut message = capnp::message::Builder::new_default();
        let mut services = message.init_root::<config::Builder>().init_services(1);
        let mut service = services.reborrow().get(0);
        service.set_name(CLUSTER_STORAGE);
        if disk {
            service.init_disk().set_path("/var/lib/workerd/do");
        } else {
            service.init_external().set_address("10.0.0.5:80");
        }
        Config(words_from_bytes(&capnp::serialize::write_message_to_words(
            &message,
        )))
    };
    for config in [cluster_config(None), storage(false), storage(true)] {
        let Err(error) = config.join(Some("10.0.0.4:7000"), None) else {
            panic!("expected an error");
        };
        assert_eq!(error, expected);
    }
    // A config with a cluster is not checked: it is joined as written.
    let config = cluster_config(Some((KEY, "s3://bucket/prefix")));
    assert!(config.join(Some("10.0.0.4:7000"), None).is_ok());
}

#[test]
fn a_compiled_config_without_cluster_cannot_join_one() {
    let flags = ClusterFlags {
        address: Some("10.0.0.4:7000"),
        advertise: None,
        can_join: false,
    };
    let Err(ClusterError::Usage(error)) = cluster_config(None).with_cluster(&flags, None) else {
        panic!("expected a usage error");
    };
    assert!(
        error.starts_with(
            "--cluster-addr: the config compiled into this executable has no cluster, so it \
             cannot join one."
        ),
        "{error}"
    );
    // One with a cluster keeps it: --cluster-addr overrides its address.
    let config = cluster_config(Some(("k", "s3://b")));
    let before = config.0.clone();
    assert_eq!(config.with_cluster(&flags, None).unwrap().0, before);
}

/// A config with `shutdownDelayMs` set to `delay`.
fn shutdown_delay_config(delay: u32) -> Config {
    let mut message = capnp::message::Builder::new_default();
    let mut root = message.init_root::<config::Builder>();
    root.reborrow().init_services(1).get(0).set_name("main");
    root.set_shutdown_delay_ms(delay);
    Config(words_from_bytes(&capnp::serialize::write_message_to_words(
        &message,
    )))
}

/// The `shutdownDelayMs` of `config`.
fn shutdown_delay_of(config: &Config) -> u32 {
    let message = read(config);
    let root = message.get_root::<config::Reader>().unwrap();
    // The rest of the config is kept.
    assert_eq!(
        root.get_services().unwrap().get(0).get_name().unwrap(),
        "main"
    );
    root.get_shutdown_delay_ms()
}

fn setting<'a>(name: &'a str, value: Option<&'a str>) -> impl Fn(&str) -> Option<OsString> + 'a {
    move |key| value.filter(|_| key == name).map(OsString::from)
}

#[test]
fn shutdown_delay_unset_or_blank_in_environment_keeps_the_config_delay() {
    for configured in [0, 5000] {
        for value in [None, Some(""), Some(" \n")] {
            let config = shutdown_delay_config(configured)
                .with_environment(setting(SHUTDOWN_DELAY_MS, value))
                .unwrap();
            assert_eq!(shutdown_delay_of(&config), configured, "{value:?}");
        }
    }
}

#[test]
fn shutdown_delay_comes_from_environment() {
    for (value, delay) in [
        ("20000", 20_000),
        ("0", 0),
        ("3600000", 3_600_000),
        // Trailing whitespace, such as a file's final newline, is trimmed.
        ("20000\n", 20_000),
        ("20000 \t", 20_000),
    ] {
        let config = shutdown_delay_config(0)
            .with_environment(setting(SHUTDOWN_DELAY_MS, Some(value)))
            .unwrap();
        assert_eq!(shutdown_delay_of(&config), delay, "{value:?}");
    }
}

#[test]
fn shutdown_delay_in_environment_overrides_config() {
    for (configured, value, delay) in [
        (5000, "20000", 20_000),
        (5000, "5000", 5000),
        (5000, "0", 0),
        // A delay the config cannot have is no error when the variable overrides it.
        (20_000_000, "5000", 5000),
    ] {
        let config = shutdown_delay_config(configured)
            .with_environment(setting(SHUTDOWN_DELAY_MS, Some(value)))
            .unwrap();
        assert_eq!(shutdown_delay_of(&config), delay, "{configured} {value:?}");
    }
}

#[test]
fn unusable_shutdown_delay_in_environment_is_an_error() {
    for value in [
        "abc",
        "-1",
        "+20",
        "1.5",
        "20s",
        " 20",
        "2 0",
        "3600001",
        "99999999999",
    ] {
        // Even where the config sets a delay, which the variable would override.
        for configured in [0, 5000] {
            let Err(error) = shutdown_delay_config(configured)
                .with_environment(setting(SHUTDOWN_DELAY_MS, Some(value)))
            else {
                panic!("{value:?} accepted over {configured}");
            };
            assert_eq!(
                error,
                format!(
                    "WORKERD_SHUTDOWN_DELAY_MS={value}: not a whole number of milliseconds \
                     from 0 to 3600000 (an hour)."
                )
            );
        }
    }
}

#[cfg(unix)]
#[test]
fn shutdown_delay_in_environment_that_is_not_utf8_is_an_error() {
    use std::os::unix::ffi::OsStringExt;

    let var = |name: &str| {
        assert_eq!(name, SHUTDOWN_DELAY_MS);
        Some(OsString::from_vec(b"20\xff".to_vec()))
    };
    let Err(error) = shutdown_delay_config(0).with_environment(var) else {
        panic!("accepted");
    };
    assert_eq!(
        error,
        "WORKERD_SHUTDOWN_DELAY_MS=20\u{fffd}: not UTF-8 text."
    );
}

#[test]
fn shutdown_delay_above_an_hour_in_config_is_an_error() {
    let config = shutdown_delay_config(3_600_000)
        .with_environment(setting(SHUTDOWN_DELAY_MS, None))
        .unwrap();
    assert_eq!(shutdown_delay_of(&config), 3_600_000);

    let Err(error) =
        shutdown_delay_config(20_000_000).with_environment(setting(SHUTDOWN_DELAY_MS, None))
    else {
        panic!("accepted");
    };
    assert_eq!(
        error,
        "Config.shutdownDelayMs = 20000000: more than 3600000 (an hour)."
    );
}

/// A config with services `names`, the first traced to `main` if `traced`.
fn telemetry_config(names: &[&str], cluster: bool, traced: bool) -> Config {
    let mut message = capnp::message::Builder::new_default();
    let mut root = message.init_root::<config::Builder>();
    let mut services = root
        .reborrow()
        .init_services(u32::try_from(names.len()).unwrap());
    for (i, name) in (0u32..).zip(names) {
        services.reborrow().get(i).set_name(name);
    }
    if cluster {
        let mut cluster = root.reborrow().init_cluster();
        cluster.set_key("key");
        cluster.set_bucket("s3://bucket");
    }
    if traced {
        root.init_tracing().init_otlp().set_name("main");
    }
    Config(words_from_bytes(&capnp::serialize::write_message_to_words(
        &message,
    )))
}

fn names_of(root: config::Reader<'_>) -> Vec<String> {
    root.get_services()
        .unwrap()
        .iter()
        .map(|s| s.get_name().unwrap().to_string().unwrap())
        .collect()
}

#[test]
fn telemetry_environment_unset_or_off_leaves_the_config_unchanged() {
    // A sampler argument for another SDK is no error while telemetry is off.
    let sampler = ("OTEL_TRACES_SAMPLER_ARG", "parentbased_always_on");
    for vars in [&[][..], &[("WORKERD_OTEL", "0")], &[sampler]] {
        let config = telemetry_config(&["main"], true, false);
        let words = config.0.clone();
        let config = config
            .with_telemetry_environment(&env(vars), Some(Path::new("state")), true)
            .unwrap();
        assert_eq!(config.0, words, "{vars:?}");
    }
}

#[test]
fn workerd_otel_adds_the_telemetry_worker_and_its_bucket() {
    let vars = [("WORKERD_OTEL", "1"), ("OTEL_TRACES_SAMPLER_ARG", "0.25")];
    let config = telemetry_config(&["main"], true, false)
        .with_telemetry_environment(&env(&vars), Some(Path::new("state")), true)
        .unwrap();
    let message = read(&config);
    let root = message.get_root::<config::Reader>().unwrap();
    assert_eq!(
        names_of(root),
        ["main", "workerd-telemetry", "workerd-telemetry-store"]
    );
    let services = root.get_services().unwrap();
    let service::Which::Worker(worker) = services.get(1).which().unwrap() else {
        panic!("not a worker");
    };
    let worker = worker.unwrap();
    let binding = worker.get_bindings().unwrap().get(0);
    assert_eq!(binding.get_name().unwrap(), "STORE");
    let service::Which::Bucket(bucket) = services.get(2).which().unwrap() else {
        panic!("not a bucket");
    };
    assert_eq!(bucket.unwrap().get_path().unwrap(), "telemetry");
    let tracing = root.get_tracing().unwrap();
    assert_eq!(
        tracing.get_otlp().unwrap().get_name().unwrap(),
        "workerd-telemetry"
    );
    assert!(tracing.get_export_logs());
    assert!(matches!(
        tracing.get_protocol(),
        Ok(tracing_options::Protocol::HttpJson)
    ));
    assert!((tracing.get_sample_ratio() - 0.25).abs() < f64::EPSILON);
    assert_eq!(tracing.get_batch_delay(), 1000);
}

#[test]
fn workerd_otel_without_a_cluster_stores_to_a_writable_disk() {
    let config = telemetry_config(&["main"], false, false)
        .with_telemetry_environment(
            &env(&[("WORKERD_OTEL", "1")]),
            Some(Path::new("state")),
            true,
        )
        .unwrap();
    let message = read(&config);
    let root = message.get_root::<config::Reader>().unwrap();
    let store = root.get_services().unwrap().get(2);
    let service::Which::Disk(disk) = store.which().unwrap() else {
        panic!("not a disk");
    };
    let disk = disk.unwrap();
    // The path is the platform's: `state\telemetry` on Windows.
    let dir = Path::new("state").join("telemetry");
    assert_eq!(disk.get_path().unwrap(), dir.to_str().unwrap());
    assert!(disk.get_writable());
    assert!(dir.is_dir());
}

#[test]
fn otlp_endpoint_adds_an_external_collector() {
    let vars = [
        (
            "OTEL_EXPORTER_OTLP_ENDPOINT",
            "https://otel.example.com/base/",
        ),
        ("OTEL_EXPORTER_OTLP_HEADERS", "authorization=Bearer%20t"),
    ];
    let config = telemetry_config(&["main"], false, false)
        .with_telemetry_environment(&env(&vars), Some(Path::new("state")), true)
        .unwrap();
    let message = read(&config);
    let root = message.get_root::<config::Reader>().unwrap();
    assert_eq!(names_of(root), ["main", "workerd-telemetry-collector"]);
    let service = root.get_services().unwrap().get(1);
    let service::Which::External(external) = service.which().unwrap() else {
        panic!("not an external server");
    };
    let external = external.unwrap();
    assert_eq!(external.get_address().unwrap(), "otel.example.com:443");
    let external_server::Which::Https(https) = external.which().unwrap() else {
        panic!("not https");
    };
    let header = https
        .get_options()
        .unwrap()
        .get_inject_request_headers()
        .unwrap()
        .get(0);
    assert_eq!(header.get_name().unwrap(), "authorization");
    assert_eq!(header.get_value().unwrap(), "Bearer t");
    let tracing = root.get_tracing().unwrap();
    assert_eq!(
        tracing.get_otlp().unwrap().get_name().unwrap(),
        "workerd-telemetry-collector"
    );
    assert_eq!(tracing.get_otlp_path().unwrap(), "/base");
    assert!(tracing.get_export_logs());
    assert!(matches!(
        tracing.get_protocol(),
        Ok(tracing_options::Protocol::HttpProtobuf)
    ));
    assert_eq!(tracing.get_batch_delay(), 0);
}

#[test]
fn telemetry_environment_keeps_a_config_that_sets_tracing() {
    for vars in [
        &[("WORKERD_OTEL", "1")][..],
        &[("OTEL_EXPORTER_OTLP_ENDPOINT", "http://c:4318")],
    ] {
        let config = telemetry_config(&["main"], true, true);
        let words = config.0.clone();
        let config = config
            .with_telemetry_environment(&env(vars), Some(Path::new("state")), true)
            .unwrap();
        assert_eq!(config.0, words, "{vars:?}");
    }
}

#[test]
fn unusable_telemetry_environment_is_an_error() {
    let endpoint = ("OTEL_EXPORTER_OTLP_ENDPOINT", "http://c:4318");
    for (names, traced, vars, error) in [
        (
            &["main"][..],
            false,
            &[("WORKERD_OTEL", "http://c:4318")][..],
            "WORKERD_OTEL=http://c:4318: expected 0 or 1. For a collector, set \
             OTEL_EXPORTER_OTLP_ENDPOINT instead.",
        ),
        (
            &["main"],
            false,
            &[("WORKERD_OTEL", "1"), endpoint],
            "Set only one of WORKERD_OTEL and OTEL_EXPORTER_OTLP_ENDPOINT.",
        ),
        (
            &["main"],
            false,
            &[endpoint, ("OTEL_TRACES_SAMPLER_ARG", "2")],
            "OTEL_TRACES_SAMPLER_ARG=2: expected a ratio from 0 to 1",
        ),
        (
            &["main"],
            false,
            &[("OTEL_EXPORTER_OTLP_ENDPOINT", "ftp://c")],
            "OTEL_EXPORTER_OTLP_ENDPOINT=ftp://c: expected an http(s) URL with no query or \
             fragment",
        ),
        (
            &["main", "workerd-telemetry-store"],
            false,
            &[("WORKERD_OTEL", "1")],
            "WORKERD_OTEL: the config already has a service \"workerd-telemetry-store\".",
        ),
        // A config that sets `tracing` keeps it, but invalid values are still errors.
        (
            &["main"],
            true,
            &[("WORKERD_OTEL", "1"), ("OTEL_TRACES_SAMPLER_ARG", "x")],
            "OTEL_TRACES_SAMPLER_ARG=x: expected a ratio from 0 to 1",
        ),
    ] {
        let Err(e) = telemetry_config(names, false, traced).with_telemetry_environment(
            &env(vars),
            Some(Path::new("state")),
            true,
        ) else {
            panic!("{vars:?}: no error");
        };
        assert_eq!(e, error, "{vars:?}");
    }
}

#[test]
fn workerd_otel_needs_experimental_and_a_state_directory() {
    let otel = env(&[("WORKERD_OTEL", "1")]);
    let state = Some(Path::new("state"));
    let Err(e) =
        telemetry_config(&["main"], true, false).with_telemetry_environment(&otel, state, false)
    else {
        panic!("no error without --experimental");
    };
    assert_eq!(e, "WORKERD_OTEL=1 requires --experimental.");
    let Err(e) =
        telemetry_config(&["main"], false, false).with_telemetry_environment(&otel, None, true)
    else {
        panic!("no error without a state directory");
    };
    assert_eq!(
        e,
        "WORKERD_OTEL=1 without a cluster keeps telemetry in a project's state directory. Serve a \
         project or join a cluster."
    );
}

#[test]
fn proxy_environment_leaves_explicit_settings_alone() {
    let config = one_service_config()
        .with_environment(|key| match key {
            SHUTDOWN_DELAY_MS => Some("250".into()),
            "https_proxy" => Some("http://proxy:8080".into()),
            "NO_PROXY" => Some("example.org".into()),
            _ => None,
        })
        .unwrap()
        .with_environment(setting("HTTPS_PROXY", Some("http://other")))
        .unwrap();
    let message = read(&config);
    let root = message.get_root::<config::Reader>().unwrap();
    assert_eq!(root.get_shutdown_delay_ms(), 250);
    let proxy = root.get_internet_proxy().unwrap();
    assert_eq!(proxy.get_http().unwrap(), "");
    assert_eq!(proxy.get_https().unwrap(), "http://proxy:8080");
    assert_eq!(proxy.get_no_proxy().unwrap(), "example.org");
}

#[test]
fn proxy_errors_name_the_variable_without_printing_its_value() {
    let Err(error) =
        one_service_config().with_environment(setting("https_proxy", Some("http://secret@proxy")))
    else {
        panic!()
    };
    assert!(error.contains("https_proxy:"));
    assert!(error.contains("internetProxy = ()"));
    assert!(!error.contains("secret"));
}

#[test]
fn explicit_internet_settings_ignore_invalid_proxy_variables() {
    for explicit_service in [true, false] {
        let mut message = capnp::message::Builder::new_default();
        let root = message.init_root::<config::Builder>();
        if explicit_service {
            root.init_services(1).get(0).set_name("internet");
        } else {
            root.init_internet_proxy();
        }
        let bytes = capnp::serialize::write_message_to_words(&message);
        let config = Config::from_message_bytes(&bytes)
            .unwrap()
            .with_environment(setting("HTTP_PROXY", Some("invalid")))
            .unwrap();
        assert_eq!(config.to_bytes(), bytes);
    }
}
