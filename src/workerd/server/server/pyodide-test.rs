// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

use std::cell::RefCell;
use std::convert::Infallible;
use std::ops::Deref;
use std::path::PathBuf;
use std::rc::Rc;
use std::sync::Arc;
use std::sync::atomic::AtomicBool;
use std::sync::atomic::AtomicUsize;
use std::sync::atomic::Ordering;
use std::time::Duration;
use std::time::Instant;

use hyper::service::service_fn;
use kj_hyper::tls::Keypair;

use super::*;

const VERSION: &str = "0.28.2";
const BUNDLE: &str = "hello pyodide";

fn run<F: Future>(f: F) -> F::Output {
    tokio::runtime::Builder::new_current_thread()
        .enable_all()
        .build()
        .unwrap()
        .block_on(f)
}

/// An empty directory of its own for each test, removed when dropped.
struct TempDir(PathBuf);

impl Deref for TempDir {
    type Target = Path;
    fn deref(&self) -> &Path {
        &self.0
    }
}

impl Drop for TempDir {
    fn drop(&mut self) {
        let _ = fs::remove_dir_all(&self.0);
    }
}

fn temp_dir(test: &str) -> TempDir {
    let root = std::env::var_os("TEST_TMPDIR").map_or_else(std::env::temp_dir, PathBuf::from);
    let dir = root.join(format!("pyodide-{test}-{}", std::process::id()));
    let _ = fs::remove_dir_all(&dir);
    fs::create_dir_all(&dir).unwrap();
    TempDir(dir)
}

/// TLS that trusts nothing: plain-HTTP tests never use it.
fn no_tls() -> TlsOptions {
    TlsOptions::default()
}

fn files(dir: &Path) -> Vec<String> {
    let mut names: Vec<String> = fs::read_dir(dir)
        .unwrap()
        .map(|entry| entry.unwrap().file_name().into_string().unwrap())
        .collect();
    names.sort();
    names
}

/// A request the test server received: its path, `Host` header and TLS server name (SNI).
type Seen = Rc<RefCell<Vec<(String, String, Option<String>)>>>;

/// An HTTP server on a local port answering every request with `status` and `body`, one
/// connection at a time: the URL prefix to download from, and the requests it has seen.
async fn serve(status: u16, body: &'static str) -> (String, Seen) {
    serve_on(None, status, body).await
}

/// As [`serve`], over TLS with `config`, at `https://localhost:<port>/`.
async fn serve_tls(config: Arc<rustls::ServerConfig>, body: &'static str) -> (String, Seen) {
    serve_on(Some(config), 200, body).await
}

async fn serve_on(
    tls: Option<Arc<rustls::ServerConfig>>,
    status: u16,
    body: &'static str,
) -> (String, Seen) {
    let listener = tokio::net::TcpListener::bind("127.0.0.1:0").await.unwrap();
    let port = listener.local_addr().unwrap().port();
    let url = match tls {
        Some(_) => format!("https://localhost:{port}/"),
        None => format!("http://127.0.0.1:{port}/"),
    };
    let seen = Seen::default();
    let log = Rc::clone(&seen);
    tokio::task::spawn_local(async move {
        loop {
            let (stream, _) = listener.accept().await.unwrap();
            let log = Rc::clone(&log);
            match &tls {
                Some(config) => {
                    // A client that refuses the certificate fails the handshake.
                    let Ok(stream) = kj_hyper::tls::accept(stream, Arc::clone(config)).await else {
                        continue;
                    };
                    let sni = stream.get_ref().1.server_name().map(str::to_owned);
                    respond(stream, log, sni, status, body).await;
                }
                None => respond(stream, log, None, status, body).await,
            }
        }
    });
    (url, seen)
}

/// Answers the requests on `io` with `status` and `body`, logging each to `log`.
async fn respond<IO>(io: IO, log: Seen, sni: Option<String>, status: u16, body: &'static str)
where
    IO: AsyncRead + AsyncWrite + Unpin + Send + 'static,
{
    let service = service_fn(move |request: http::Request<hyper::body::Incoming>| {
        let host = request.headers()[http::header::HOST].to_str().unwrap();
        log.borrow_mut().push((
            request.uri().path().to_owned(),
            host.to_owned(),
            sni.clone(),
        ));
        let response = http::Response::builder()
            .status(status)
            .body(body.to_owned())
            .unwrap();
        async move { Ok::<_, Infallible>(response) }
    });
    let _ = hyper::server::conn::http1::Builder::new()
        .serve_connection(TokioIo::new(io), service)
        .await;
}

fn local<F: Future>(f: F) -> F::Output {
    run(tokio::task::LocalSet::new().run_until(f))
}

#[test]
fn integrity_is_a_sha256_subresource_integrity_string() {
    assert_eq!(
        bundle_integrity(b""),
        "sha256-47DEQpj8HBSa+/TImW+5JCeuQeRkm5NMpJWZG3hSuFU="
    );
    assert_eq!(
        bundle_integrity(b"abc"),
        "sha256-ungWv48Bz+pBQUDeXa4iI7ADYaOWF3qctBD/YfIAFa0="
    );
}

#[test]
fn integrity_accepts_a_matching_checksum() {
    let integrity = bundle_integrity(BUNDLE.as_bytes());
    verify_bundle_integrity(VERSION, &integrity, BUNDLE.as_bytes()).unwrap();
}

#[test]
fn integrity_rejects_a_mismatching_checksum() {
    let integrity = bundle_integrity(BUNDLE.as_bytes());
    let error = verify_bundle_integrity(VERSION, &integrity, b"hello pyodide!").unwrap_err();
    assert!(
        error.description().contains("integrity check failed"),
        "{error:?}"
    );
}

#[test]
fn integrity_rejects_a_missing_checksum() {
    let error = verify_bundle_integrity(VERSION, "", BUNDLE.as_bytes()).unwrap_err();
    assert!(
        error
            .description()
            .contains("missing an integrity checksum"),
        "{error:?}"
    );
}

#[test]
fn integrity_is_not_checked_for_dev() {
    let integrity = bundle_integrity(BUNDLE.as_bytes());
    verify_bundle_integrity(DEV, &integrity, b"hello pyodide!").unwrap();
    verify_bundle_integrity(DEV, "", b"hello pyodide!").unwrap();
}

#[test]
fn a_cached_bundle_is_not_downloaded() {
    let dir = temp_dir("cache-hit");
    fs::write(dir.join(bundle_file_name(VERSION)), BUNDLE).unwrap();
    local(async {
        let (url, seen) = serve(200, "downloaded").await;
        let integrity = bundle_integrity(BUNDLE.as_bytes());
        let bytes = load_bundle(Some(&*dir), &url, &no_tls(), VERSION, &integrity)
            .await
            .unwrap();
        assert_eq!(bytes.as_deref(), Some(BUNDLE.as_bytes()));
        assert!(seen.borrow().is_empty());
    });
}

#[test]
fn a_cached_bundle_is_verified() {
    let dir = temp_dir("cache-tampered");
    fs::write(dir.join(bundle_file_name(VERSION)), "tampered").unwrap();
    local(async {
        let (url, seen) = serve(200, BUNDLE).await;
        let integrity = bundle_integrity(BUNDLE.as_bytes());
        let error = load_bundle(Some(&*dir), &url, &no_tls(), VERSION, &integrity)
            .await
            .unwrap_err();
        assert!(
            error.description().contains("integrity check failed"),
            "{error:?}"
        );
        assert!(seen.borrow().is_empty());
    });
}

#[test]
fn a_bundle_is_downloaded_from_its_url() {
    local(async {
        let (url, seen) = serve(200, BUNDLE).await;
        let integrity = bundle_integrity(BUNDLE.as_bytes());
        let bytes = load_bundle(None, &url, &no_tls(), VERSION, &integrity)
            .await
            .unwrap();
        assert_eq!(bytes.as_deref(), Some(BUNDLE.as_bytes()));
        let authority = url.trim_start_matches("http://").trim_end_matches('/');
        assert_eq!(
            *seen.borrow(),
            [(
                "/pyodide_0.28.2.capnp.bin".to_owned(),
                authority.to_owned(),
                None
            )]
        );
    });
}

#[test]
fn a_downloaded_bundle_is_cached() {
    let dir = temp_dir("cache-write");
    local(async {
        let (url, seen) = serve(200, BUNDLE).await;
        let integrity = bundle_integrity(BUNDLE.as_bytes());
        let bytes = load_bundle(Some(&*dir), &url, &no_tls(), VERSION, &integrity)
            .await
            .unwrap();
        assert_eq!(bytes.as_deref(), Some(BUNDLE.as_bytes()));
        assert_eq!(seen.borrow().len(), 1);
    });
    assert_eq!(files(&dir), ["pyodide_0.28.2.capnp.bin"]);
    assert_eq!(
        fs::read(dir.join("pyodide_0.28.2.capnp.bin")).unwrap(),
        BUNDLE.as_bytes()
    );
}

#[test]
fn a_cached_bundle_is_replaced_whole() {
    let dir = temp_dir("cache-replace");
    let name = bundle_file_name(VERSION);
    fs::write(dir.join(&name), "old").unwrap();
    write_cached(&dir, &name, BUNDLE.as_bytes()).unwrap();
    assert_eq!(files(&dir), std::slice::from_ref(&name));
    assert_eq!(fs::read(dir.join(&name)).unwrap(), BUNDLE.as_bytes());
}

#[test]
fn a_missing_cache_directory_is_no_cache() {
    let root = temp_dir("cache-missing");
    let dir = root.join("absent");
    local(async {
        let (url, _) = serve(200, BUNDLE).await;
        let integrity = bundle_integrity(BUNDLE.as_bytes());
        let bytes = load_bundle(Some(&*dir), &url, &no_tls(), VERSION, &integrity)
            .await
            .unwrap();
        assert_eq!(bytes.as_deref(), Some(BUNDLE.as_bytes()));
    });
    assert!(!dir.exists());
}

#[test]
fn a_status_other_than_200_fails() {
    let dir = temp_dir("not-found");
    local(async {
        let (url, seen) = serve(404, BUNDLE).await;
        let integrity = bundle_integrity(BUNDLE.as_bytes());
        let error = load_bundle(Some(&*dir), &url, &no_tls(), VERSION, &integrity)
            .await
            .unwrap_err();
        assert!(
            error
                .description()
                .contains("Request for Pyodide bundle failed"),
            "{error:?}"
        );
        assert!(
            error.description().contains("statusCode = 404"),
            "{error:?}"
        );
        assert_eq!(seen.borrow().len(), 1);
    });
    assert!(files(&dir).is_empty());
}

#[test]
fn a_downloaded_bundle_that_fails_the_check_is_not_cached() {
    let dir = temp_dir("download-tampered");
    local(async {
        let (url, _) = serve(200, "tampered").await;
        let integrity = bundle_integrity(BUNDLE.as_bytes());
        let error = load_bundle(Some(&*dir), &url, &no_tls(), VERSION, &integrity)
            .await
            .unwrap_err();
        assert!(
            error.description().contains("integrity check failed"),
            "{error:?}"
        );
    });
    assert!(files(&dir).is_empty());
}

#[test]
fn dev_is_never_downloaded() {
    let dir = temp_dir("dev-missing");
    local(async {
        let (url, seen) = serve(200, BUNDLE).await;
        assert_eq!(
            load_bundle(Some(&*dir), &url, &no_tls(), DEV, "")
                .await
                .unwrap(),
            None
        );
        assert_eq!(
            load_bundle(None, &url, &no_tls(), DEV, "").await.unwrap(),
            None
        );
        assert!(seen.borrow().is_empty());
    });
    assert!(files(&dir).is_empty());
}

#[test]
fn dev_is_read_from_the_cache_unchecked() {
    let dir = temp_dir("dev-cached");
    fs::write(dir.join(bundle_file_name(DEV)), BUNDLE).unwrap();
    local(async {
        let (url, seen) = serve(200, "downloaded").await;
        let bytes = load_bundle(Some(&*dir), &url, &no_tls(), DEV, "")
            .await
            .unwrap();
        assert_eq!(bytes.as_deref(), Some(BUNDLE.as_bytes()));
        assert!(seen.borrow().is_empty());
    });
}

#[test]
fn bundles_are_downloaded_from_the_release_host() {
    assert_eq!(
        format!("{BUNDLE_URL_PREFIX}{}", bundle_file_name(VERSION)),
        "https://pyodide-capnp-bin.edgeworker.net/pyodide_0.28.2.capnp.bin"
    );
}

#[test]
fn the_bridge_registers_a_cached_bundle() {
    let dir = temp_dir("bridge-cached");
    fs::write(dir.join(bundle_file_name(VERSION)), BUNDLE).unwrap();
    let integrity = bundle_integrity(BUNDLE.as_bytes());
    let tls = no_tls();
    let source = BundleSource {
        cache_dir: Some(&*dir),
        url_prefix: BUNDLE_URL_PREFIX,
        tls: &tls,
        version: VERSION,
        integrity: &integrity,
    };
    let flights = SingleFlight::default();
    let mut registered = None;
    run(load_bundle_into(
        &flights,
        1,
        &source,
        || false,
        |bytes| {
            registered = Some(bytes.to_vec());
            Ok(())
        },
    ))
    .unwrap();
    assert_eq!(registered.as_deref(), Some(BUNDLE.as_bytes()));
}

#[test]
fn the_bridge_skips_registration_for_an_uncached_dev_bundle() {
    let dir = temp_dir("bridge-dev");
    let tls = no_tls();
    let flights = SingleFlight::default();
    let mut registered = false;
    for cache_dir in [Some(&*dir), None] {
        let source = BundleSource {
            cache_dir,
            url_prefix: BUNDLE_URL_PREFIX,
            tls: &tls,
            version: DEV,
            integrity: "",
        };
        run(load_bundle_into(
            &flights,
            1,
            &source,
            || false,
            |_| {
                registered = true;
                Ok(())
            },
        ))
        .unwrap();
        assert!(!registered);
    }
}

#[test]
fn the_bridge_refuses_an_empty_bundle() {
    // An empty `dev` file passes the (skipped) check, but empty bytes mean no bundle.
    let dir = temp_dir("bridge-empty");
    fs::write(dir.join(bundle_file_name(DEV)), "").unwrap();
    let tls = no_tls();
    let source = BundleSource {
        cache_dir: Some(&*dir),
        url_prefix: BUNDLE_URL_PREFIX,
        tls: &tls,
        version: DEV,
        integrity: "",
    };
    let flights = SingleFlight::default();
    let mut registered = false;
    let error = run(load_bundle_into(
        &flights,
        1,
        &source,
        || false,
        |_| {
            registered = true;
            Ok(())
        },
    ))
    .unwrap_err();
    assert!(!registered);
    assert!(
        error.description().contains("Pyodide bundle is empty"),
        "{error:?}"
    );
}

#[test]
fn a_refused_connection_names_the_request() {
    local(async {
        let listener = tokio::net::TcpListener::bind("127.0.0.1:0").await.unwrap();
        let url = format!("http://{}/", listener.local_addr().unwrap());
        drop(listener);
        let error = load_bundle(None, &url, &no_tls(), VERSION, "")
            .await
            .unwrap_err();
        let description = error.description();
        assert!(description.contains("Pyodide"), "{error:?}");
        assert!(
            description.contains(&format!("{url}{}", bundle_file_name(VERSION))),
            "{error:?}"
        );
        assert_eq!(
            error.exception_type(),
            cxx::KjExceptionType::Disconnected,
            "{error:?}"
        );
    });
}

// An EC P-256 CA and a `localhost` certificate it signed, with the certificate's key. Valid
// from 2026 on.
const TEST_CA: &str = "-----BEGIN CERTIFICATE-----
MIIBXjCCAQSgAwIBAgIJALfB2Y2IEYBBMAoGCCqGSM49BAMCMCExHzAdBgNVBAMM
FlB5b2RpZGUgYnVuZGxlIHRlc3QgQ0EwIBcNMjYxMTA1MDA0NjQyWhgPMjEyNjEw
MTIwMDQ2NDJaMCExHzAdBgNVBAMMFlB5b2RpZGUgYnVuZGxlIHRlc3QgQ0EwWTAT
BgcqhkjOPQIBBggqhkjOPQMBBwNCAATLAPDIaTlWHLq5kIWru3N6WlY2+zEKznEa
VujxrlN6dI5ZiBkgPI5sbRrc4/g62zIT6tejhGKzvJEE2Qvpf/ySoyMwITAPBgNV
HRMBAf8EBTADAQH/MA4GA1UdDwEB/wQEAwICBDAKBggqhkjOPQQDAgNIADBFAiEA
qFogCAhrDaPCoZRqi+Xr69xn/EoUSJkgCfsba6Z+py4CIEdP3VBZeaEk3luQIQcK
FJQcLzUqG4WY/UE1r6xcxyKy
-----END CERTIFICATE-----
";

const LOCALHOST_CERT: &str = "-----BEGIN CERTIFICATE-----
MIIBeTCCAR+gAwIBAgIJAKlwPv3xjGl2MAoGCCqGSM49BAMCMCExHzAdBgNVBAMM
FlB5b2RpZGUgYnVuZGxlIHRlc3QgQ0EwIBcNMjYxMTA1MDA0NjQyWhgPMjEyNjEw
MTIwMDQ2NDJaMBQxEjAQBgNVBAMMCWxvY2FsaG9zdDBZMBMGByqGSM49AgEGCCqG
SM49AwEHA0IABG58wLDTo3FAqVmjQ3ZRs45H0SneCXv9kh4XG+gfwI/a3JB3Hxew
7nCIOZjgqCNq4Sqzn/qIrz8SSgKLwujXFl6jSzBJMAwGA1UdEwEB/wQCMAAwDgYD
VR0PAQH/BAQDAgeAMBMGA1UdJQQMMAoGCCsGAQUFBwMBMBQGA1UdEQQNMAuCCWxv
Y2FsaG9zdDAKBggqhkjOPQQDAgNIADBFAiEAh7lz9obzdUc/XTfP8Yl7NK55n1rE
kK78/3/JViRseMMCIHFYLIKnM6Hq4ZscnigHWGnFfykY+8grl27aiTnmNbTl
-----END CERTIFICATE-----
";

const LOCALHOST_KEY: &str = "-----BEGIN PRIVATE KEY-----
MIGHAgEAMBMGByqGSM49AgEGCCqGSM49AwEHBG0wawIBAQQgoZf44o8W5ubq25qx
lnRiV9vthUhPruynP37aIRDyBLOhRANCAARufMCw06NxQKlZo0N2UbOOR9Ep3gl7
/ZIeFxvoH8CP2tyQdx8XsO5wiDmY4KgjauEqs5/6iK8/EkoCi8Lo1xZe
-----END PRIVATE KEY-----
";

fn localhost_server() -> Arc<rustls::ServerConfig> {
    kj_hyper::tls::server_config(&TlsOptions {
        keypair: Some(Keypair {
            certificate_chain: LOCALHOST_CERT.to_owned(),
            private_key: LOCALHOST_KEY.to_owned(),
        }),
        ..TlsOptions::default()
    })
    .unwrap()
}

#[test]
fn a_bundle_is_downloaded_over_tls() {
    let dir = temp_dir("tls");
    local(async {
        let (url, seen) = serve_tls(localhost_server(), BUNDLE).await;
        let tls = TlsOptions {
            trusted_certificates: vec![TEST_CA.to_owned()],
            ..TlsOptions::default()
        };
        let integrity = bundle_integrity(BUNDLE.as_bytes());
        let bytes = load_bundle(Some(&*dir), &url, &tls, VERSION, &integrity)
            .await
            .unwrap();
        assert_eq!(bytes.as_deref(), Some(BUNDLE.as_bytes()));
        let authority = url.trim_start_matches("https://").trim_end_matches('/');
        assert_eq!(
            *seen.borrow(),
            [(
                "/pyodide_0.28.2.capnp.bin".to_owned(),
                authority.to_owned(),
                Some("localhost".to_owned())
            )]
        );
    });
    assert_eq!(files(&dir), ["pyodide_0.28.2.capnp.bin"]);
}

#[test]
fn an_untrusted_certificate_fails_the_request() {
    let dir = temp_dir("tls-untrusted");
    local(async {
        let (url, seen) = serve_tls(localhost_server(), BUNDLE).await;
        let integrity = bundle_integrity(BUNDLE.as_bytes());
        let error = load_bundle(Some(&*dir), &url, &no_tls(), VERSION, &integrity)
            .await
            .unwrap_err();
        let description = error.description();
        assert!(description.contains("TLS handshake failed"), "{error:?}");
        assert!(
            description.contains(&format!("{url}{}", bundle_file_name(VERSION))),
            "{error:?}"
        );
        assert!(seen.borrow().is_empty());
    });
    assert!(files(&dir).is_empty());
}

#[test]
fn a_failed_rename_names_the_cache_file() {
    let dir = temp_dir("rename-fails");
    let name = bundle_file_name(VERSION);
    // A non-empty directory where the file goes: the temporary file is written, the rename fails.
    fs::create_dir_all(dir.join(&name).join("occupied")).unwrap();
    let error = write_cached(&dir, &name, BUNDLE.as_bytes()).unwrap_err();
    assert!(
        error
            .description()
            .contains(&format!("{}:", dir.join(&name).display())),
        "{error:?}"
    );
    assert_eq!(files(&dir), std::slice::from_ref(&name));
}

fn wait_for_followers_blocking(
    flights: &SingleFlight,
    key: &FetchKey,
    count: usize,
    timeout: Duration,
) {
    let deadline = Instant::now() + timeout;
    loop {
        if flights
            .in_flight
            .lock()
            .unwrap()
            .get(key)
            .is_some_and(|tx| tx.receiver_count() >= count)
        {
            return;
        }
        assert!(
            Instant::now() < deadline,
            "timed out waiting for {count} follower(s) to subscribe to {key:?}"
        );
        std::thread::sleep(Duration::from_millis(1));
    }
}

async fn wait_for_followers_async(
    flights: &SingleFlight,
    key: &FetchKey,
    count: usize,
    timeout: Duration,
) {
    let deadline = Instant::now() + timeout;
    loop {
        if flights
            .in_flight
            .lock()
            .unwrap()
            .get(key)
            .is_some_and(|tx| tx.receiver_count() >= count)
        {
            return;
        }
        assert!(
            Instant::now() < deadline,
            "timed out waiting for {count} follower(s) to subscribe to {key:?}"
        );
        tokio::task::yield_now().await;
    }
}

fn start_gated_server(
    requests: Arc<AtomicUsize>,
    started_tx: std::sync::mpsc::Sender<()>,
    release_rx: tokio::sync::watch::Receiver<bool>,
) -> (String, std::thread::JoinHandle<()>) {
    let (addr_tx, addr_rx) = std::sync::mpsc::channel();
    let handle = std::thread::spawn(move || {
        run(async move {
            let listener = tokio::net::TcpListener::bind("127.0.0.1:0").await.unwrap();
            addr_tx.send(listener.local_addr().unwrap()).unwrap();
            let (stream, _) = listener.accept().await.unwrap();
            let service = service_fn(move |_req: http::Request<hyper::body::Incoming>| {
                if requests.fetch_add(1, Ordering::SeqCst) == 0 {
                    let _ = started_tx.send(());
                }
                let mut rx = release_rx.clone();
                async move {
                    let _ = rx.wait_for(|ready| *ready).await;
                    Ok::<_, Infallible>(
                        http::Response::builder()
                            .status(200)
                            .body(BUNDLE.to_owned())
                            .unwrap(),
                    )
                }
            });
            let _ = hyper::server::conn::http1::Builder::new()
                .serve_connection(TokioIo::new(stream), service)
                .await;
        });
    });
    let url = format!("http://{}/", addr_rx.recv().unwrap());
    (url, handle)
}

#[test]
fn concurrent_downloads_across_threads_share_one_flight() {
    let dir = temp_dir("singleflight-threads");
    let integrity = bundle_integrity(BUNDLE.as_bytes());
    let flights = Arc::new(SingleFlight::default());
    let requests = Arc::new(AtomicUsize::new(0));
    let registered = Arc::new(AtomicBool::new(false));
    let register_calls = Arc::new(AtomicUsize::new(0));
    let stored = Arc::new(Mutex::new(None::<Vec<u8>>));
    let (started_tx, started_rx) = std::sync::mpsc::channel();
    let (release_tx, release_rx) = tokio::sync::watch::channel(false);

    let (url, server_thread) = start_gated_server(Arc::clone(&requests), started_tx, release_rx);
    let dir_path = dir.to_path_buf();
    let manager_id = 42;

    let spawn_loader = || {
        let flights = Arc::clone(&flights);
        let dir_path = dir_path.clone();
        let url = url.clone();
        let integrity = integrity.clone();
        let registered = Arc::clone(&registered);
        let register_calls = Arc::clone(&register_calls);
        let stored = Arc::clone(&stored);
        std::thread::spawn(move || {
            let tls = no_tls();
            let source = BundleSource {
                cache_dir: Some(&dir_path),
                url_prefix: &url,
                tls: &tls,
                version: VERSION,
                integrity: &integrity,
            };
            let res = run(load_bundle_into(
                &flights,
                manager_id,
                &source,
                || registered.load(Ordering::Acquire),
                |bytes| {
                    register_calls.fetch_add(1, Ordering::SeqCst);
                    *stored.lock().unwrap() = Some(bytes.to_vec());
                    registered.store(true, Ordering::Release);
                    Ok(())
                },
            ));
            // Both leader and follower must observe the bundle already registered upon return.
            assert!(registered.load(Ordering::Acquire));
            res
        })
    };

    let t1 = spawn_loader();
    // Wait until the first thread's HTTP request reaches the server so the second thread is
    // guaranteed to join the in-flight entry from a separate OS thread and tokio runtime.
    started_rx.recv_timeout(Duration::from_secs(30)).unwrap();
    let t2 = spawn_loader();

    let key = FetchKey {
        manager_id,
        cache_dir: Some(dir_path.clone()),
        url_prefix: url.clone(),
        version: VERSION.to_owned(),
        integrity: integrity.clone(),
    };
    wait_for_followers_blocking(&flights, &key, 1, Duration::from_secs(30));
    let _ = release_tx.send(true);

    t1.join().unwrap().unwrap();
    t2.join().unwrap().unwrap();
    server_thread.join().unwrap();

    assert_eq!(requests.load(Ordering::SeqCst), 1);
    assert_eq!(register_calls.load(Ordering::SeqCst), 1);
    assert_eq!(stored.lock().unwrap().as_deref(), Some(BUNDLE.as_bytes()));
    assert_eq!(files(&dir), [bundle_file_name(VERSION)]);

    // A subsequent call targeting the same manager observes `has_bundle() == true` and does not
    // re-fetch or re-register; an independent manager_id still registers from the disk cache.
    let tls = no_tls();
    let source = BundleSource {
        cache_dir: Some(&dir_path),
        url_prefix: &url,
        tls: &tls,
        version: VERSION,
        integrity: &integrity,
    };
    run(load_bundle_into(
        &flights,
        manager_id,
        &source,
        || registered.load(Ordering::Acquire),
        |_| {
            register_calls.fetch_add(1, Ordering::SeqCst);
            Ok(())
        },
    ))
    .unwrap();
    assert_eq!(register_calls.load(Ordering::SeqCst), 1);

    let mut other_registered = None;
    run(load_bundle_into(
        &flights,
        manager_id + 1,
        &source,
        || false,
        |bytes| {
            other_registered = Some(bytes.to_vec());
            Ok(())
        },
    ))
    .unwrap();
    assert_eq!(other_registered.as_deref(), Some(BUNDLE.as_bytes()));
}

#[test]
fn follower_waits_for_leader_registration_without_copying() {
    let flights = Arc::new(SingleFlight::default());
    let fetch_calls = Arc::new(AtomicUsize::new(0));
    let register_calls = Arc::new(AtomicUsize::new(0));
    let registered = Arc::new(AtomicBool::new(false));
    let key = FetchKey {
        manager_id: 7,
        cache_dir: None,
        url_prefix: "http://example/".to_owned(),
        version: VERSION.to_owned(),
        integrity: String::new(),
    };

    let (in_register_tx, in_register_rx) = std::sync::mpsc::channel();
    let (finish_register_tx, finish_register_rx) = std::sync::mpsc::channel();
    let (follower_done_tx, follower_done_rx) = std::sync::mpsc::channel();

    // Leader fetches and then blocks inside `register` so we can prove followers do not wake
    // until registration completes.
    let leader = {
        let flights = Arc::clone(&flights);
        let key = key.clone();
        let fetch_calls = Arc::clone(&fetch_calls);
        let register_calls = Arc::clone(&register_calls);
        let registered = Arc::clone(&registered);
        std::thread::spawn(move || {
            run(flights.run(
                key,
                || registered.load(Ordering::Acquire),
                || {
                    fetch_calls.fetch_add(1, Ordering::SeqCst);
                    async { Ok(Some(BUNDLE.as_bytes().to_vec())) }
                },
                |bytes| {
                    assert_eq!(bytes, BUNDLE.as_bytes());
                    in_register_tx.send(()).unwrap();
                    finish_register_rx
                        .recv_timeout(Duration::from_secs(10))
                        .unwrap();
                    register_calls.fetch_add(1, Ordering::SeqCst);
                    registered.store(true, Ordering::Release);
                    Ok(())
                },
            ))
        })
    };

    in_register_rx
        .recv_timeout(Duration::from_secs(10))
        .unwrap();

    let follower = {
        let flights = Arc::clone(&flights);
        let key = key.clone();
        let fetch_calls = Arc::clone(&fetch_calls);
        let register_calls = Arc::clone(&register_calls);
        let registered = Arc::clone(&registered);
        std::thread::spawn(move || {
            let res = run(flights.run(
                key,
                || registered.load(Ordering::Acquire),
                || {
                    fetch_calls.fetch_add(1, Ordering::SeqCst);
                    async { Ok(Some(b"unexpected-follower-fetch".to_vec())) }
                },
                |_| {
                    register_calls.fetch_add(1, Ordering::SeqCst);
                    Ok(())
                },
            ));
            let saw_registered = registered.load(Ordering::Acquire);
            let _ = follower_done_tx.send(saw_registered);
            assert!(
                saw_registered,
                "follower returned before leader completed registration"
            );
            res
        })
    };

    wait_for_followers_blocking(&flights, &key, 1, Duration::from_secs(10));
    // While the leader is blocked inside `register()`, registration has not completed and the
    // follower must not have resolved.
    assert!(!registered.load(Ordering::Acquire));
    assert!(
        follower_done_rx.try_recv().is_err(),
        "follower resolved before leader finished registration"
    );

    finish_register_tx.send(()).unwrap();
    leader.join().unwrap().unwrap();
    follower.join().unwrap().unwrap();

    assert!(
        follower_done_rx
            .recv_timeout(Duration::from_secs(10))
            .unwrap()
    );
    assert_eq!(fetch_calls.load(Ordering::SeqCst), 1);
    assert_eq!(register_calls.load(Ordering::SeqCst), 1);
}

#[test]
fn canceled_leader_hands_off_to_waiting_follower() {
    local(async {
        let flights = Rc::new(SingleFlight::default());
        let calls = Rc::new(AtomicUsize::new(0));
        let registered = Rc::new(RefCell::new(None::<Vec<u8>>));
        let key = FetchKey {
            manager_id: 9,
            cache_dir: None,
            url_prefix: "http://example/".to_owned(),
            version: VERSION.to_owned(),
            integrity: String::new(),
        };

        let (entered_tx, entered_rx) = tokio::sync::oneshot::channel();
        let leader = {
            let flights = Rc::clone(&flights);
            let calls = Rc::clone(&calls);
            let key = key.clone();
            let mut entered_tx = Some(entered_tx);
            tokio::task::spawn_local(async move {
                flights
                    .run(
                        key,
                        || false,
                        move || {
                            calls.fetch_add(1, Ordering::SeqCst);
                            if let Some(tx) = entered_tx.take() {
                                let _ = tx.send(());
                            }
                            std::future::pending()
                        },
                        |_| Ok(()),
                    )
                    .await
            })
        };
        entered_rx.await.unwrap();

        let follower = {
            let flights = Rc::clone(&flights);
            let calls = Rc::clone(&calls);
            let registered = Rc::clone(&registered);
            let key = key.clone();
            tokio::task::spawn_local(async move {
                flights
                    .run(
                        key,
                        || false,
                        move || {
                            let attempt = calls.fetch_add(1, Ordering::SeqCst);
                            async move { Ok(Some(format!("attempt-{attempt}").into_bytes())) }
                        },
                        move |bytes| {
                            *registered.borrow_mut() = Some(bytes.to_vec());
                            Ok(())
                        },
                    )
                    .await
            })
        };

        wait_for_followers_async(&flights, &key, 1, Duration::from_secs(10)).await;
        leader.abort();
        let _ = leader.await;

        follower.await.unwrap().unwrap();
        assert_eq!(
            registered.borrow().as_deref(),
            Some(b"attempt-1".as_slice())
        );
        assert_eq!(calls.load(Ordering::SeqCst), 2);
    });
}

#[test]
fn failed_flight_propagates_error_and_allows_retry() {
    local(async {
        let flights = Rc::new(SingleFlight::default());
        let calls = Rc::new(AtomicUsize::new(0));
        let register_calls = Rc::new(AtomicUsize::new(0));
        let key = FetchKey {
            manager_id: 11,
            cache_dir: None,
            url_prefix: "http://example/".to_owned(),
            version: VERSION.to_owned(),
            integrity: String::new(),
        };

        let (entered_tx, entered_rx) = tokio::sync::oneshot::channel();
        let (release_tx, release_rx) = tokio::sync::oneshot::channel();
        let leader = {
            let flights = Rc::clone(&flights);
            let calls = Rc::clone(&calls);
            let register_calls = Rc::clone(&register_calls);
            let key = key.clone();
            let mut entered_tx = Some(entered_tx);
            let mut release_rx = Some(release_rx);
            tokio::task::spawn_local(async move {
                flights
                    .run(
                        key,
                        || false,
                        move || {
                            calls.fetch_add(1, Ordering::SeqCst);
                            if let Some(tx) = entered_tx.take() {
                                let _ = tx.send(());
                            }
                            let rx = release_rx.take().unwrap();
                            async move {
                                rx.await.unwrap();
                                Err(kj::failed!("transient download error"))
                            }
                        },
                        move |_| {
                            register_calls.fetch_add(1, Ordering::SeqCst);
                            Ok(())
                        },
                    )
                    .await
            })
        };
        entered_rx.await.unwrap();

        let follower = {
            let flights = Rc::clone(&flights);
            let calls = Rc::clone(&calls);
            let register_calls = Rc::clone(&register_calls);
            let key = key.clone();
            tokio::task::spawn_local(async move {
                flights
                    .run(
                        key,
                        || false,
                        move || {
                            calls.fetch_add(1, Ordering::SeqCst);
                            async { Ok(Some(b"unexpected".to_vec())) }
                        },
                        move |_| {
                            register_calls.fetch_add(1, Ordering::SeqCst);
                            Ok(())
                        },
                    )
                    .await
            })
        };

        wait_for_followers_async(&flights, &key, 1, Duration::from_secs(10)).await;
        release_tx.send(()).unwrap();

        let err1 = leader.await.unwrap().unwrap_err();
        let err2 = follower.await.unwrap().unwrap_err();
        assert!(err1.description().contains("transient download error"));
        assert!(err2.description().contains("transient download error"));
        assert_eq!(calls.load(Ordering::SeqCst), 1);
        assert_eq!(register_calls.load(Ordering::SeqCst), 0);

        // Once the failed flight finishes, a new caller retries cleanly.
        let mut retried = None;
        flights
            .run(
                key,
                || false,
                || {
                    calls.fetch_add(1, Ordering::SeqCst);
                    async { Ok(Some(BUNDLE.as_bytes().to_vec())) }
                },
                |bytes| {
                    retried = Some(bytes.to_vec());
                    Ok(())
                },
            )
            .await
            .unwrap();
        assert_eq!(retried.as_deref(), Some(BUNDLE.as_bytes()));
        assert_eq!(calls.load(Ordering::SeqCst), 2);
    });
}
