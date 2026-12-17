//! Where the config comes from: a Cap'n Proto schema file (compiled by C++, the only compiler for
//! that format), an encoded config file (`--binary`), stdin, the config compiled into the
//! executable. Every source is checked to be a well-formed `Config` message here, and ends up as
//! a [`Config`] for the C++ driver.

use std::ffi::OsString;
use std::fmt;
use std::fs::File;
use std::io;
use std::io::Read;
use std::io::Write;
use std::path::Path;

use capnp::message::ReaderOptions;
use workerd_capnp::config;
use workerd_capnp::external_server;
use workerd_capnp::service;
use workerd_capnp::tracing_options;
use workerd_capnp::worker::binding;
use workerd_server::MAX_ISOLATE_MEMORY_MB;
use workerd_server::services::proxy_endpoint;
use workerd_server::telemetry;

use crate::bridge::ffi;
use crate::project::CLUSTER_STORAGE;

/// A `Config` message, checked: encoded as a Cap'n Proto stream (segment table, then segments),
/// in 8-byte words.
pub struct Config(Vec<u64>);

impl Config {
    /// Checks that `bytes` are one well-formed message whose root reads as a `Config`, and keeps
    /// it re-encoded.
    pub fn from_message_bytes(mut bytes: &[u8]) -> capnp::Result<Self> {
        let message = capnp::serialize::read_message(&mut bytes, reader_options())?;
        // total_size() visits every pointer, so a malformed message fails here rather than in the
        // server.
        message.get_root::<config::Reader>()?.total_size()?;
        Ok(Self(words_from_bytes(
            &capnp::serialize::write_message_segments_to_words(&message.into_segments()),
        )))
    }

    /// The same, for a message already in words (the config compiler's output, or the config
    /// compiled into the executable).
    pub fn from_words(words: &[u64]) -> capnp::Result<Self> {
        Self::from_message_bytes(&bytes_from_words(words))
    }

    /// Reads an encoded config file (`--binary <config-file>`).
    pub fn read_file(path: &str) -> Result<Self, String> {
        let mut file = File::open(path).map_err(|_| "No such file.".to_owned())?;
        // Check that we have a file, not a directory.
        if !file
            .metadata()
            .map_err(|error| error.to_string())?
            .is_file()
        {
            return Err("Config path is not a file.".to_owned());
        }
        let mut bytes = Vec::new();
        file.read_to_end(&mut bytes)
            .map_err(|error| error.to_string())?;
        Self::from_message_bytes(&bytes).map_err(|error| error.to_string())
    }

    /// Reads one encoded config message from stdin (`--binary -`). Unbuffered, so nothing after
    /// the message is consumed: the config may tell the server to read stdin itself.
    pub fn read_stdin() -> Result<Self, String> {
        let mut stdin = stdin_file().map_err(|error| error.to_string())?;
        let message = capnp::serialize::read_message(&mut stdin, reader_options())
            .map_err(|error| error.to_string())?;
        message
            .get_root::<config::Reader>()
            .and_then(|root| root.total_size())
            .map_err(|error| error.to_string())?;
        Ok(Self(words_from_bytes(
            &capnp::serialize::write_message_segments_to_words(&message.into_segments()),
        )))
    }

    pub fn into_words(self) -> Vec<u64> {
        self.0
    }

    /// The encoded config as bytes.
    pub fn to_bytes(&self) -> Vec<u8> {
        bytes_from_words(&self.0)
    }

    /// The config as `serve` runs it in a cluster, decoded and encoded once.
    ///
    /// First, a config without `cluster` joins one at `flags.address`, the value of
    /// `--cluster-addr`, if it defines [`CLUSTER_STORAGE`] as a writable disk service: it gets a
    /// `cluster` with that address and every other setting at its default, so the key and bucket
    /// come from the environment and an `s3://` bucket's endpoint and credentials from the
    /// `AWS_*` variables. A config with a `cluster` keeps it, since
    /// `--cluster-addr` overrides its address. A config without either is unchanged, and then
    /// `flags.advertise`, the value of `--cluster-advertise`, is an error.
    ///
    /// Then, with `var`, the cluster's `key`, `bucket` and `stopTimeoutMs` are taken from the
    /// environment where it sets them, over the config's: the key and bucket from
    /// [`CLUSTER_KEY`] or [`CLUSTER_KEY_FILE`] and [`CLUSTER_BUCKET`], the stop timeout from
    /// [`CLUSTER_STOP_TIMEOUT_MS`]. See `ClusterConfig` in workerd.capnp. `var` reads an
    /// environment variable and returns `None` when it is unset or empty. A key or bucket that
    /// neither the environment nor the config sets, and a stop timeout variable that is not a
    /// whole number of milliseconds up to `MAX_STOP_TIMEOUT_MS`, is an error.
    pub fn with_cluster(
        self,
        flags: &ClusterFlags<'_>,
        var: Option<Env<'_>>,
    ) -> Result<Self, ClusterError> {
        let usage = |error: capnp::Error| ClusterError::Usage(error.to_string());
        let bytes = self.to_bytes();
        let message =
            capnp::serialize::read_message(bytes.as_slice(), reader_options()).map_err(usage)?;
        let root = message.get_root::<config::Reader>().map_err(usage)?;
        let join = if root.has_cluster() {
            None
        } else {
            match (flags.address, flags.advertise) {
                (Some(_), _) if !flags.can_join => {
                    return Err(ClusterError::Usage(
                        "--cluster-addr: the config compiled into this executable has no \
                         cluster, so it cannot join one. Serve the config with `workerd serve \
                         --cluster-addr` instead, or compile a config that has `cluster`."
                            .to_owned(),
                    ));
                }
                (Some(_), _) if !has_cluster_storage(root).map_err(usage)? => {
                    return Err(ClusterError::Usage(format!(
                        "--cluster-addr: the config has no writable disk service named \
                         `{CLUSTER_STORAGE}`, which holds the Durable Objects of the cluster's \
                         deployments on each instance, so it cannot join a cluster. Add one, or \
                         serve a project, which defines it when joined."
                    )));
                }
                (Some(address), _) => Some(address),
                (None, Some(_)) => {
                    return Err(ClusterError::Usage(
                        "--cluster-advertise: the config has no cluster. Pass --cluster-addr to \
                         join one."
                            .to_owned(),
                    ));
                }
                (None, None) => return Ok(self),
            }
        };
        let (key, bucket, stop_timeout) = match var {
            None => (None, None, None),
            Some(var) => {
                // A joined config's cluster is new, so its key and bucket are empty.
                let (key_empty, bucket_empty) = if join.is_some() {
                    (true, true)
                } else {
                    let cluster = root.get_cluster().map_err(usage)?;
                    let empty = |text: capnp::Result<capnp::text::Reader<'_>>| {
                        text.and_then(|text| Ok(text.to_str()?.is_empty()))
                            .map_err(usage)
                    };
                    (empty(cluster.get_key())?, empty(cluster.get_bucket())?)
                };
                let (key, bucket) = cluster_environment(var, key_empty, bucket_empty)
                    .map_err(ClusterError::Environment)?;
                let stop_timeout = milliseconds(
                    CLUSTER_STOP_TIMEOUT_MS,
                    var(CLUSTER_STOP_TIMEOUT_MS).map(OsString::from),
                    MAX_STOP_TIMEOUT_MS,
                )
                .map_err(ClusterError::Environment)?;
                (key, bucket, stop_timeout)
            }
        };
        if join.is_none() && key.is_none() && bucket.is_none() && stop_timeout.is_none() {
            return Ok(self);
        }
        let mut message = capnp::message::Builder::new_default();
        message.set_root(root).map_err(usage)?;
        let root = message.get_root::<config::Builder>().map_err(usage)?;
        let mut cluster = match join {
            Some(address) => {
                let mut cluster = root.init_cluster();
                cluster.set_address(address);
                cluster
            }
            None => root.get_cluster().map_err(usage)?,
        };
        if let Some(key) = key {
            cluster.set_key(key.as_str());
        }
        if let Some(bucket) = bucket {
            cluster.set_bucket(bucket.as_str());
        }
        if let Some(timeout) = stop_timeout {
            cluster.set_stop_timeout_ms(timeout);
        }
        Ok(Self(words_from_bytes(
            &capnp::serialize::write_message_to_words(&message),
        )))
    }

    /// Apply serve-time defaults in one copy of the config, which can include large bundles.
    pub fn with_environment(self, var: impl Fn(&str) -> Option<OsString>) -> Result<Self, String> {
        let bytes = self.to_bytes();
        let message = capnp::serialize::read_message(bytes.as_slice(), reader_options())
            .map_err(|error| error.to_string())?;
        let root = message
            .get_root::<config::Reader>()
            .map_err(|error| error.to_string())?;
        let configured = root.get_shutdown_delay_ms();
        let delay = milliseconds(
            SHUTDOWN_DELAY_MS,
            var(SHUTDOWN_DELAY_MS),
            MAX_SHUTDOWN_DELAY_MS,
        )?
        .unwrap_or(configured);
        if delay > MAX_SHUTDOWN_DELAY_MS {
            return Err(format!(
                "Config.shutdownDelayMs = {delay}: more than {MAX_SHUTDOWN_DELAY_MS} (an hour)."
            ));
        }
        let mb = isolate_memory(&var)?;
        let proxy = proxy_environment(root, &var)?;
        if delay == configured && mb.is_none() && proxy.is_none() {
            return Ok(self);
        }
        let mut message = capnp::message::Builder::new_default();
        message.set_root(root).map_err(|error| error.to_string())?;
        let mut root = message
            .get_root::<config::Builder>()
            .map_err(|error| error.to_string())?;
        root.set_shutdown_delay_ms(delay);
        if let Some(mb) = mb {
            set_isolate_memory(root.reborrow(), mb).map_err(|error| error.to_string())?;
        }
        if let Some([http, https, no_proxy]) = proxy {
            let mut proxy = root.init_internet_proxy();
            proxy.set_http(http.as_str());
            proxy.set_https(https.as_str());
            proxy.set_no_proxy(no_proxy.as_str());
        }
        Ok(Self(words_from_bytes(
            &capnp::serialize::write_message_to_words(&message),
        )))
    }

    /// With `WORKERD_OTEL=1` or `OTEL_EXPORTER_OTLP_ENDPOINT`, and no `tracing` in the config,
    /// points `tracing` at a collector for traces and logs, sampled at `OTEL_TRACES_SAMPLER_ARG`
    /// (see `TracingOptions` in workerd.capnp). `WORKERD_OTEL=1` adds the telemetry Worker,
    /// `workerd-telemetry` (`/workerd/telemetry.js`), and its store, `workerd-telemetry-store`:
    /// in a cluster, its bucket at `telemetry`; otherwise the writable disk `telemetry` in
    /// `state`, a project's state directory, as the bucket of its R2 bindings is `r2`
    /// there. It requires `experimental`. The endpoint adds the external server
    /// `workerd-telemetry-collector`. `var` reads an environment variable. Invalid values are
    /// errors; a config that sets `tracing` keeps it, with a warning.
    pub fn with_telemetry_environment(
        self,
        var: Env<'_>,
        state: Option<&Path>,
        experimental: bool,
    ) -> Result<Self, String> {
        let otel = telemetry::WORKERD_OTEL;
        let bundled = match var(otel).as_deref() {
            None | Some("0") => false,
            Some("1") => true,
            Some(v) => {
                return Err(format!(
                    "{otel}={v}: expected 0 or 1. For a collector, set {} instead.",
                    telemetry::ENDPOINT
                ));
            }
        };
        let collector = telemetry::Collector::read(var)?;
        let name = match (bundled, &collector) {
            (false, None) => return Ok(self),
            (true, Some(_)) => {
                return Err(format!(
                    "Set only one of {otel} and {}.",
                    telemetry::ENDPOINT
                ));
            }
            (true, None) => otel,
            (false, Some(_)) => telemetry::ENDPOINT,
        };
        let ratio = telemetry::sample_ratio(var)?;
        let bytes = self.to_bytes();
        let message = capnp::serialize::read_message(bytes.as_slice(), reader_options())
            .map_err(|error| error.to_string())?;
        let root = message
            .get_root::<config::Reader>()
            .map_err(|error| error.to_string())?;
        if root.has_tracing() {
            eprintln!("warning: {name} is ignored: the config sets `tracing`.");
            return Ok(self);
        }
        let old = root.get_services().map_err(|error| error.to_string())?;
        for service in old {
            let service = service.get_name().map_err(|error| error.to_string())?;
            if service.to_str().is_ok_and(|n| n.starts_with(TELEMETRY)) {
                return Err(format!(
                    "{name}: the config already has a service {service:?}."
                ));
            }
        }
        if bundled && !experimental {
            return Err(format!("{otel}=1 requires --experimental."));
        }
        // Without a cluster, the telemetry Worker's store is this directory.
        let dir = match (bundled && !root.has_cluster(), state) {
            (false, _) => None,
            (true, None) => {
                return Err(format!(
                    "{otel}=1 without a cluster keeps telemetry in a project's state directory. \
                     Serve a project or join a cluster."
                ));
            }
            (true, Some(state)) => Some(state.join("telemetry")),
        };
        let mut message_ = capnp::message::Builder::new_default();
        message_.set_root(root).map_err(|error| error.to_string())?;
        let mut root_ = message_
            .get_root::<config::Builder>()
            .map_err(|error| error.to_string())?;
        let added = if bundled { 2 } else { 1 };
        let mut services = root_.reborrow().init_services(old.len() + added);
        for (i, service) in (0u32..).zip(old) {
            services
                .set_with_caveats(i, service)
                .map_err(|error| error.to_string())?;
        }
        let collector_ = format!("{TELEMETRY}-collector");
        if let Some(collector) = &collector {
            let mut service = services.get(old.len());
            service.set_name(&collector_);
            external_server(service.init_external(), collector);
        } else {
            telemetry_worker(services, old.len(), dir.as_deref())?;
        }
        let mut tracing = root_.init_tracing();
        if let Some(collector) = &collector {
            tracing.reborrow().init_otlp().set_name(&collector_);
            tracing.set_otlp_path(collector.url.path().trim_end_matches('/'));
        } else {
            tracing.reborrow().init_otlp().set_name(TELEMETRY);
            tracing.set_batch_delay(1000);
        }
        if collector.as_ref().is_none_or(|c| c.json) {
            tracing.set_protocol(tracing_options::Protocol::HttpJson);
        }
        tracing.set_export_logs(true);
        tracing.set_sample_ratio(ratio);
        Ok(Self(words_from_bytes(
            &capnp::serialize::write_message_to_words(&message_),
        )))
    }

    /// Writes the encoded config to stdout (`compile --config-only`).
    pub fn write_to_stdout(&self) -> io::Result<()> {
        let mut out = io::stdout().lock();
        for word in &self.0 {
            out.write_all(&word.to_ne_bytes())?;
        }
        out.flush()
    }
}

fn isolate_memory(var: impl Fn(&str) -> Option<OsString>) -> Result<Option<u32>, String> {
    let name = "WORKERD_ISOLATE_MEMORY_MB";
    let Some(value) = var(name).filter(|s| !s.is_empty()) else {
        return Ok(None);
    };
    let mb = value
        .to_str()
        .ok_or_else(|| format!("{name}: not UTF-8 text."))?
        .trim()
        .parse::<u32>()
        .map_err(|_| format!("{name}: expected a nonnegative integer"))?;
    if mb > MAX_ISOLATE_MEMORY_MB {
        return Err(format!(
            "{name}={mb}: cannot exceed {MAX_ISOLATE_MEMORY_MB} MiB."
        ));
    }
    Ok(Some(mb))
}

fn set_isolate_memory(root: config::Builder<'_>, mb: u32) -> capnp::Result<()> {
    let mut services = root.get_services()?;
    for index in 0..services.len() {
        if let service::Which::Worker(worker) = services.reborrow().get(index).which()? {
            let mut worker = worker?;
            set_loader_defaults(worker.reborrow().get_bindings()?, mb)?;
            if !worker.has_limits() {
                worker.init_limits().set_memory_mb(mb);
            }
        }
    }
    Ok(())
}

fn proxy_environment(
    root: config::Reader<'_>,
    var: impl Fn(&str) -> Option<OsString>,
) -> Result<Option<[String; 3]>, String> {
    if root.has_internet_proxy() {
        return Ok(None);
    }
    let read = |name: &str| {
        let get = |key: &str| {
            var(key)
                .filter(|s| !s.is_empty())
                .map(|s| (key.to_owned(), s))
        };
        get(name).or_else(|| get(&name.to_ascii_lowercase()))
    };
    let http = read("HTTP_PROXY");
    let https = read("HTTPS_PROXY");
    if http.is_none() && https.is_none() {
        return Ok(None);
    }
    for service in root.get_services().map_err(|error| error.to_string())? {
        if service.get_name().is_ok_and(|name| name == "internet") {
            return Ok(None);
        }
    }
    // Validate while we still know which variable supplied each endpoint. Never echo its value.
    let value = |var: Option<(String, OsString)>| -> Result<String, String> {
        let Some((name, raw)) = var else {
            return Ok(String::new());
        };
        let hint = || format!("Unset {name} or set internetProxy = () to ignore proxy variables.");
        let value = raw
            .into_string()
            .map_err(|_| format!("{name}: not UTF-8 text. {}", hint()))?;
        if !name.eq_ignore_ascii_case("NO_PROXY") {
            proxy_endpoint(&name, &value)
                .map_err(|error| format!("{}. {}", error.description(), hint()))?;
        }
        Ok(value)
    };
    Ok(Some([
        value(http)?,
        value(https)?,
        value(read("NO_PROXY"))?,
    ]))
}

fn set_loader_defaults(
    mut bindings: capnp::struct_list::Builder<'_, binding::Owned>,
    mb: u32,
) -> capnp::Result<()> {
    for index in 0..bindings.len() {
        match bindings.reborrow().get(index).which()? {
            binding::Which::WorkerLoader(loader) if !loader.has_limits() => {
                loader.init_limits().set_memory_mb(mb);
            }
            binding::Which::Wrapped(wrapped) => {
                set_loader_defaults(wrapped?.get_inner_bindings()?, mb)?;
            }
            _ => {}
        }
    }
    Ok(())
}

/// The telemetry Worker that `WORKERD_OTEL=1` adds, and the prefix of its services' names.
const TELEMETRY: &str = "workerd-telemetry";

/// The telemetry Worker at `services[at]` and its store after it: the cluster's bucket at
/// `telemetry`, or the writable disk `dir`, created here.
fn telemetry_worker(
    mut services: capnp::struct_list::Builder<'_, service::Owned>,
    at: u32,
    dir: Option<&Path>,
) -> Result<(), String> {
    let store_ = format!("{TELEMETRY}-store");
    let mut service = services.reborrow().get(at);
    service.set_name(TELEMETRY);
    let mut worker = service.init_worker();
    let mut module = worker.reborrow().init_modules(1).get(0);
    module.set_name("telemetry.js");
    module.set_bundled("/workerd/telemetry.js");
    worker.set_compatibility_date("2026-01-01");
    let mut binding = worker.init_bindings(1).get(0);
    binding.set_name("STORE");
    binding.init_service().set_name(&store_);
    let mut store = services.get(at + 1);
    store.set_name(&store_);
    let Some(dir) = dir else {
        store.init_bucket().set_path("telemetry");
        return Ok(());
    };
    std::fs::create_dir_all(dir).map_err(|error| format!("{}: {error}", dir.display()))?;
    let mut disk = store.init_disk();
    disk.set_path(&*dir.to_string_lossy());
    disk.set_writable(true);
    Ok(())
}

/// `server`, the collector `OTEL_EXPORTER_OTLP_ENDPOINT` names, sending its headers.
fn external_server(mut server: external_server::Builder<'_>, collector: &telemetry::Collector) {
    let url = &collector.url;
    let host = url.host_str().unwrap_or_default();
    let port = url.port_or_known_default().unwrap_or(80);
    server.set_address(format!("{host}:{port}"));
    let options = if url.scheme() == "https" {
        let mut https = server.init_https();
        https
            .reborrow()
            .init_tls_options()
            .set_trust_browser_cas(true);
        https.init_options()
    } else {
        server.init_http()
    };
    let len = u32::try_from(collector.headers.len()).unwrap_or(u32::MAX);
    let mut inject = options.init_inject_request_headers(len);
    for (i, (name, value)) in (0..len).zip(&collector.headers) {
        let mut header = inject.reborrow().get(i);
        header.set_name(name);
        header.set_value(value);
    }
}

/// Reads an environment variable: `None` when it is unset or empty.
pub type Env<'a> = &'a dyn Fn(&str) -> Option<String>;

/// What `serve` was told about the cluster: `--cluster-addr` and `--cluster-advertise`, and
/// whether a config without `cluster` may join one.
#[derive(Default)]
pub struct ClusterFlags<'a> {
    pub address: Option<&'a str>,
    pub advertise: Option<&'a str>,
    /// False for the config compiled into an executable: `compile` translates a project's config
    /// for a server that joins no cluster, so the binary has no way to become a node of one.
    pub can_join: bool,
}

/// Why [`Config::with_cluster`] refused a config.
#[derive(Debug)]
pub enum ClusterError {
    /// The command line does not fit the config.
    Usage(String),
    /// A key or bucket is missing, or the environment variable for one is unusable.
    Environment(String),
}

impl fmt::Display for ClusterError {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        match self {
            Self::Usage(error) | Self::Environment(error) => f.write_str(error),
        }
    }
}

/// Whether `root` defines [`CLUSTER_STORAGE`] as a writable disk service, which a config that
/// joins a cluster needs for the Durable Objects of the cluster's deployments.
fn has_cluster_storage(root: config::Reader<'_>) -> capnp::Result<bool> {
    for service in root.get_services()? {
        if service.get_name()?.to_str()? == CLUSTER_STORAGE {
            return Ok(match service.which()? {
                service::Which::Disk(disk) => disk?.get_writable(),
                _ => false,
            });
        }
    }
    Ok(false)
}

/// The key and bucket that the environment sets, for a cluster whose key and bucket in the config
/// are empty as `key_empty` and `bucket_empty` say. `None` for one the environment leaves to the
/// config. A key or bucket that neither sets is an error.
fn cluster_environment(
    var: Env<'_>,
    key_empty: bool,
    bucket_empty: bool,
) -> Result<(Option<String>, Option<String>), String> {
    let key = cluster_key(var)?;
    let bucket = var(CLUSTER_BUCKET).and_then(|bucket| non_blank(&bucket));
    let mut missing = Vec::new();
    if key_empty && key.is_none() {
        missing.push(format!(
            "cluster.key is not set. Set it in {CLUSTER_KEY}, in a file named by {CLUSTER_KEY_FILE}, \
             or in the config."
        ));
    }
    if bucket_empty && bucket.is_none() {
        missing.push(format!(
            "cluster.bucket is not set. Set it in {CLUSTER_BUCKET} or in the config."
        ));
    }
    if missing.is_empty() {
        Ok((key, bucket))
    } else {
        Err(missing.join("\n"))
    }
}

/// The environment variable that holds the cluster key, over the config's.
pub const CLUSTER_KEY: &str = "WORKERD_CLUSTER_KEY";
/// The environment variable that names a file holding the cluster key, such as a mounted secret.
pub const CLUSTER_KEY_FILE: &str = "WORKERD_CLUSTER_KEY_FILE";
/// The environment variable that holds the cluster bucket, over the config's.
pub const CLUSTER_BUCKET: &str = "WORKERD_CLUSTER_BUCKET";

/// The shortest cluster key. The server refuses a shorter one in the config; one from the
/// environment is refused here, where the error can name its source.
const MIN_KEY: usize = 32;

/// The cluster key from `CLUSTER_KEY` or the file `CLUSTER_KEY_FILE` names, without trailing
/// whitespace, such as a file's final newline. `None` when neither is set or the key is blank.
fn cluster_key(var: Env<'_>) -> Result<Option<String>, String> {
    let (key, source) = match (var(CLUSTER_KEY), var(CLUSTER_KEY_FILE)) {
        (Some(_), Some(_)) => {
            return Err(format!(
                "cluster: set only one of {CLUSTER_KEY} and {CLUSTER_KEY_FILE}."
            ));
        }
        (Some(key), None) => (non_blank(&key), CLUSTER_KEY.to_owned()),
        (None, Some(path)) => {
            let source = format!("{CLUSTER_KEY_FILE}={path}");
            let key =
                read_key_file(&path).map_err(|error| format!("cluster: {source}: {error}"))?;
            (non_blank(&key), source)
        }
        (None, None) => return Ok(None),
    };
    match key {
        Some(key) if key.len() < MIN_KEY => Err(format!(
            "cluster: {source}: the key is {} bytes, and must be at least {MIN_KEY}.",
            key.len()
        )),
        key => Ok(key),
    }
}

/// `value` without trailing whitespace, or `None` if nothing is left.
fn non_blank(value: &str) -> Option<String> {
    Some(value.trim_end())
        .filter(|value| !value.is_empty())
        .map(str::to_owned)
}

/// The largest key file read. A key is a few dozen bytes; the limit keeps a mistaken path, such
/// as a device, from being read without end.
const MAX_KEY_FILE: u64 = 4096;

/// The text in the regular file at `path`.
fn read_key_file(path: &str) -> Result<String, String> {
    // Checked before opening: opening a FIFO blocks, and a device may never end. The check
    // follows symlinks, as Kubernetes mounts a Secret's files through them.
    if !std::fs::metadata(path)
        .map_err(|error| error.to_string())?
        .is_file()
    {
        return Err("not a regular file".to_owned());
    }
    let file = File::open(path).map_err(|error| error.to_string())?;
    let mut key = Vec::new();
    file.take(MAX_KEY_FILE + 1)
        .read_to_end(&mut key)
        .map_err(|error| error.to_string())?;
    if key.len() as u64 > MAX_KEY_FILE {
        return Err(format!("larger than {MAX_KEY_FILE} bytes"));
    }
    String::from_utf8(key).map_err(|_| "not UTF-8 text. The key must be text.".to_owned())
}

/// The environment variable that holds the shutdown delay, over the config's.
pub const SHUTDOWN_DELAY_MS: &str = "WORKERD_SHUTDOWN_DELAY_MS";

/// The largest shutdown delay, set in the config or in `SHUTDOWN_DELAY_MS`. The delay waits out
/// load balancers that still send connections, which takes seconds, so a larger value is a
/// mistake, such as a value in microseconds, that would leave a stopping process serving for days
/// and a cluster node killed by its supervisor before it hands its Durable Objects off.
const MAX_SHUTDOWN_DELAY_MS: u32 = 3_600_000;

/// The environment variable that holds the cluster's stop timeout, over the config's.
pub const CLUSTER_STOP_TIMEOUT_MS: &str = "WORKERD_CLUSTER_STOP_TIMEOUT_MS";

/// The largest stop timeout in `CLUSTER_STOP_TIMEOUT_MS`. A stop takes seconds, so a larger value
/// is a mistake, such as a value in microseconds, that would leave a stopping node waiting for
/// days on a request that does not end.
const MAX_STOP_TIMEOUT_MS: u32 = 3_600_000;

/// The milliseconds in `value`, the value of the environment variable `name`, without trailing
/// whitespace such as a final newline: digits only, up to `max`, an hour for each caller, as the
/// error says. `None` when it is unset or blank.
fn milliseconds(name: &str, value: Option<OsString>, max: u32) -> Result<Option<u32>, String> {
    let Some(value) = value else {
        return Ok(None);
    };
    let value = value
        .into_string()
        .map_err(|value| format!("{name}={}: not UTF-8 text.", value.to_string_lossy()))?;
    let digits = value.trim_end();
    if digits.is_empty() {
        return Ok(None);
    }
    digits
        .bytes()
        .all(|byte| byte.is_ascii_digit())
        .then(|| digits.parse::<u32>().ok())
        .flatten()
        .filter(|ms| *ms <= max)
        .map(Some)
        .ok_or_else(|| {
            format!("{name}={value}: not a whole number of milliseconds from 0 to {max} (an hour).")
        })
}

/// Configs can legitimately be very large and are not malicious, so use an effectively-infinite
/// traversal limit.
fn reader_options() -> ReaderOptions {
    *ReaderOptions::new().traversal_limit_in_words(None)
}

impl fmt::Display for ffi::ConfigParseError {
    /// `file:line:col-endcol: message`, the way compilers print it.
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        write!(f, "{}:{}:{}", self.file, self.line, self.column)?;
        if self.end_column != 0 {
            write!(f, "-{}", self.end_column)?;
        }
        write!(f, ": {}", self.message)
    }
}

/// Converts bytes to native-endian words, ignoring a trailing partial word.
pub fn words_from_bytes(bytes: &[u8]) -> Vec<u64> {
    bytes
        .as_chunks::<8>()
        .0
        .iter()
        .map(|&word| u64::from_ne_bytes(word))
        .collect()
}

fn bytes_from_words(words: &[u64]) -> Vec<u8> {
    words.iter().flat_map(|word| word.to_ne_bytes()).collect()
}

/// An unbuffered handle to stdin, sharing the process's descriptor.
#[cfg(unix)]
fn stdin_file() -> io::Result<File> {
    use std::os::fd::AsFd;
    Ok(File::from(io::stdin().as_fd().try_clone_to_owned()?))
}

#[cfg(windows)]
fn stdin_file() -> io::Result<File> {
    use std::os::windows::io::AsHandle;
    Ok(File::from(io::stdin().as_handle().try_clone_to_owned()?))
}

/// An unbuffered handle to stdout, so a whole executable can be copied into it efficiently.
#[cfg(unix)]
pub fn stdout_file() -> io::Result<File> {
    use std::os::fd::AsFd;
    Ok(File::from(io::stdout().as_fd().try_clone_to_owned()?))
}

#[cfg(windows)]
pub fn stdout_file() -> io::Result<File> {
    use std::os::windows::io::AsHandle;
    Ok(File::from(io::stdout().as_handle().try_clone_to_owned()?))
}

#[cfg(test)]
#[path = "config-test.rs"]
mod tests;
