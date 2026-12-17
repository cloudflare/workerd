// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

use super::*;

/// `path_segments(url)`, comparable with the expected segments written as string literals.
#[derive(Debug)]
struct Segments(Option<Vec<String>>);

impl PartialEq<Option<Vec<&str>>> for Segments {
    fn eq(&self, expected: &Option<Vec<&str>>) -> bool {
        let actual = self
            .0
            .as_ref()
            .map(|segments| segments.iter().map(String::as_str).collect::<Vec<_>>());
        actual == *expected
    }
}

fn segments(url: &str) -> Segments {
    Segments(path_segments(url))
}

#[test]
fn paths_are_split_decoded_and_checked() {
    assert_eq!(segments("http://h/"), Some(vec![]));
    assert_eq!(segments("http://h"), Some(vec![]));
    assert_eq!(segments("http://h/a/b.txt?x=1"), Some(vec!["a", "b.txt"]));
    assert_eq!(segments("http://h/dir/"), Some(vec!["dir"]));
    assert_eq!(segments("http://h/a%20b/c%2Fd"), None);
    assert_eq!(segments("http://h/sp%20ace"), Some(vec!["sp ace"]));
    assert_eq!(segments("http://h/../etc"), Some(vec!["etc"]));
    assert_eq!(segments("http://h/a/../b"), Some(vec!["b"]));
    assert_eq!(segments("http://h/a/%2e%2e/b"), Some(vec!["b"]));
    assert_eq!(segments("http://h/a//b"), None);
    assert_eq!(segments("http://h/./a"), Some(vec!["a"]));
    assert_eq!(segments("http://h/a%00"), None);
    assert_eq!(segments("http://h/.hidden"), Some(vec![".hidden"]));
}

#[test]
fn a_segment_is_one_entry_name() {
    assert!(is_entry_name("b.txt"));
    for segment in ["", ".", "..", "/", "a/b", "a\0"] {
        assert!(!is_entry_name(segment), "{segment:?}");
    }
    // What Windows reads as separators, drives and streams are ordinary characters elsewhere.
    for segment in [
        "x\\..\\..\\secret",
        "..\\secret",
        "C:\\Windows\\win.ini",
        "C:secret",
        "file:stream",
    ] {
        assert_eq!(is_entry_name(segment), cfg!(not(windows)), "{segment:?}");
    }
}

#[test]
fn one_range_is_served_and_several_get_everything() {
    assert_eq!(parse_range("bytes=0-99", 1000), Range::Bytes(0, 99));
    assert_eq!(parse_range("bytes=500-", 1000), Range::Bytes(500, 999));
    assert_eq!(parse_range("bytes=-100", 1000), Range::Bytes(900, 999));
    assert_eq!(parse_range("BYTES = 5-6", 1000), Range::Bytes(5, 6));
    assert_eq!(parse_range("bytes=-5000", 1000), Range::Everything);
    assert_eq!(parse_range("bytes=0-", 1000), Range::Everything);
    assert_eq!(parse_range("bytes=0-2000", 1000), Range::Everything);
    assert_eq!(parse_range("bytes=0-1, 5-6", 1000), Range::Everything);
    assert_eq!(parse_range("bytes=1000-", 1000), Range::Unsatisfiable);
    assert_eq!(parse_range("bytes=5-2", 1000), Range::Unsatisfiable);
    assert_eq!(parse_range("bytes=-", 1000), Range::Unsatisfiable);
    assert_eq!(parse_range("bytes=a-b", 1000), Range::Unsatisfiable);
    assert_eq!(parse_range("items=0-1", 1000), Range::Unsatisfiable);
    assert_eq!(parse_range("bytes=0-1", 0), Range::Unsatisfiable);
}

fn storage(root: &str) -> Option<String> {
    storage_root(Path::new(root)).map(|root| root.to_string_lossy().into_owned())
}

#[test]
fn a_disk_root_is_its_path_from_the_working_directory() {
    let current = std::env::current_dir().expect("the working directory");
    assert_eq!(disk_root("store").expect("a root"), current.join("store"));
    assert_eq!(
        disk_root("../store").expect("a root"),
        current.join("../store")
    );
    let absolute = current.join("elsewhere");
    assert_eq!(
        disk_root(&absolute.to_string_lossy()).expect("a root"),
        absolute
    );
}

#[cfg(unix)]
#[test]
fn a_storage_root_takes_dots_lexically() {
    assert_eq!(storage("/a/b"), Some("/a/b".to_owned()));
    assert_eq!(storage("/"), Some("/".to_owned()));
    assert_eq!(storage("/a/./b/"), Some("/a/b".to_owned()));
    assert_eq!(storage("/a//b"), Some("/a/b".to_owned()));
    assert_eq!(storage("/a/b/../c"), Some("/a/c".to_owned()));
    assert_eq!(storage("/a/b/../../c/."), Some("/c".to_owned()));
    // As KJ does, without asking the filesystem whether `b` is a symlink.
    assert_eq!(storage("/a/b/.."), Some("/a".to_owned()));
    // KJ refuses a `..` above the root.
    assert_eq!(storage("/.."), None);
    assert_eq!(storage("/a/../.."), None);
}

#[cfg(unix)]
#[test]
fn a_storage_root_does_not_follow_symlinks() {
    let base = std::path::PathBuf::from(
        std::env::var_os("TEST_TMPDIR").unwrap_or_else(|| std::env::temp_dir().into()),
    )
    .join("disk-storage-root");
    let _ = std::fs::remove_dir_all(&base);
    std::fs::create_dir_all(base.join("real/inner")).expect("creating the directories");
    std::os::unix::fs::symlink(base.join("real/inner"), base.join("link"))
        .expect("creating the symlink");
    // Through the symlink, `link/..` is `real`; lexically, it's `base`.
    assert_eq!(
        storage_root(&base.join("link/../store")),
        Some(base.join("store"))
    );
    std::fs::remove_dir_all(&base).expect("removing the directories");
}

#[cfg(windows)]
#[test]
fn a_storage_root_takes_dots_lexically() {
    assert_eq!(storage(r"C:\a\b"), Some(r"C:\a\b".to_owned()));
    assert_eq!(storage("C:/a/b"), Some(r"C:\a\b".to_owned()));
    assert_eq!(storage(r"C:\"), Some(r"C:\".to_owned()));
    assert_eq!(storage(r"C:\a\.\b\"), Some(r"C:\a\b".to_owned()));
    assert_eq!(storage(r"C:\a\b\..\c"), Some(r"C:\a\c".to_owned()));
    assert_eq!(
        storage(r"\\server\share\a\..\b"),
        Some(r"\\server\share\b".to_owned())
    );
    // KJ refuses a `..` above the drive or the share.
    assert_eq!(storage(r"C:\.."), None);
    assert_eq!(storage(r"\\server\share\.."), None);
}

struct TempDir(PathBuf);

impl TempDir {
    fn new(name: &str) -> Self {
        static NEXT: AtomicU64 = AtomicU64::new(0);
        let dir = PathBuf::from(
            std::env::var_os("TEST_TMPDIR").unwrap_or_else(|| std::env::temp_dir().into()),
        )
        .join(format!(
            "disk-test-{name}-{}-{}",
            std::process::id(),
            NEXT.fetch_add(1, Ordering::Relaxed)
        ));
        let _ = std::fs::remove_dir_all(&dir);
        std::fs::create_dir_all(&dir).expect("creating test dir");
        Self(dir)
    }

    fn path(&self) -> &Path {
        &self.0
    }
}

impl Drop for TempDir {
    fn drop(&mut self) {
        let _ = std::fs::remove_dir_all(&self.0);
    }
}

#[test]
fn open_missing_race_preserves_existing_permission_denied() {
    let tmp = TempDir::new("open-missing-race");
    let existing_file = tmp.path().join("existing.bin");
    std::fs::write(&existing_file, b"keep").expect("writing file");
    let missing_path = tmp.path().join("missing.bin");

    assert!(!is_open_missing_race(
        &existing_file,
        &std::io::Error::new(std::io::ErrorKind::PermissionDenied, "denied"),
    ));
    assert!(is_open_missing_race(
        &missing_path,
        &std::io::Error::new(std::io::ErrorKind::NotFound, "gone"),
    ));
    assert_eq!(
        is_open_missing_race(
            &missing_path,
            &std::io::Error::new(std::io::ErrorKind::PermissionDenied, "race"),
        ),
        cfg!(windows)
    );
}

#[test]
fn remove_missing_race_preserves_existing_permission_denied() {
    let tmp = TempDir::new("remove-missing-race");
    let existing_file = tmp.path().join("existing.bin");
    std::fs::write(&existing_file, b"keep").expect("writing file");
    let missing_path = tmp.path().join("missing.bin");

    assert!(!is_remove_missing_race(
        &existing_file,
        &std::io::Error::new(std::io::ErrorKind::PermissionDenied, "denied"),
    ));
    assert!(is_remove_missing_race(
        &missing_path,
        &std::io::Error::new(std::io::ErrorKind::NotFound, "gone"),
    ));
    assert_eq!(
        is_remove_missing_race(
            &missing_path,
            &std::io::Error::new(std::io::ErrorKind::PermissionDenied, "race"),
        ),
        cfg!(windows)
    );
}

#[test]
fn remove_maps_missing_path_to_false() {
    let tmp = TempDir::new("remove");
    let missing = tmp.path().join("nope");
    assert!(!remove(&missing).expect("missing path"));

    let file = tmp.path().join("file.bin");
    std::fs::write(&file, b"hello").expect("writing file");
    assert!(remove(&file).expect("removing existing file"));
    assert!(!file.exists());
    assert!(!remove(&file).expect("removing already-removed file"));

    let nested = tmp.path().join("dir/sub");
    std::fs::create_dir_all(&nested).expect("creating nested dir");
    std::fs::write(nested.join("x"), b"1").expect("writing nested file");
    assert!(remove(&tmp.path().join("dir")).expect("removing dir"));
    assert!(!tmp.path().join("dir").exists());
    assert!(!remove(&tmp.path().join("dir")).expect("removing missing dir"));
}

async fn send_interface_request(
    interface: KjOwn<WorkerInterface>,
    factory: &Factory,
    method: Method,
    url: &str,
    range: Option<&str>,
    inspect_header: &str,
) -> (u32, String, Vec<u8>) {
    use crate::bridge::ffi;

    let mut map = http::HeaderMap::new();
    if let Some(range) = range {
        map.insert(http::header::RANGE, header_value(range).expect("range"));
    }
    let headers = kj_headers(header_table(factory), &map).expect("kj_headers");
    let call = ffi::http_call(interface, method.into(), url, &headers, 0).expect("http_call");
    let mut answer = ffi::http_call_response(call, inspect_header)
        .await
        .expect("http_call_response");
    let mut body = Vec::new();
    let mut buf = [0u8; 256];
    loop {
        let n = answer
            .body
            .as_mut()
            .try_read(&mut buf, 1)
            .await
            .expect("reading response body");
        if n == 0 {
            break;
        }
        body.extend_from_slice(&buf[..n]);
    }
    (answer.status, answer.header, body)
}

async fn send_disk_request(
    disk: &DiskDirectoryService,
    factory: &Factory,
    method: Method,
    url: &str,
    range: Option<&str>,
    inspect_header: &str,
) -> (u32, String, Vec<u8>) {
    use kj_rs::KjMaybe;

    use crate::bridge::ffi;

    let metadata = ffi::new_request_metadata(KjMaybe::None, KjMaybe::None);
    let interface = disk.start_request(metadata).expect("start_request");
    send_interface_request(interface, factory, method, url, range, inspect_header).await
}

/// Calls [`DiskRequest::file`] directly with caller-supplied (possibly stale) `Metadata` to
/// exercise the stat-to-open TOCTOU window deterministically.
struct StaleFileRequest {
    disk: Rc<Disk>,
    path: PathBuf,
    metadata: std::fs::Metadata,
}

#[async_trait::async_trait(?Send)]
impl Service for StaleFileRequest {
    async fn request<'a>(
        &'a mut self,
        method: Method,
        _url: &'a [u8],
        headers: HeadersRef<'a>,
        _request_body: Pin<&'a mut AsyncInputStream>,
        response: ServiceResponse<'a>,
    ) -> ServiceResult {
        Ok(DiskRequest(Rc::clone(&self.disk))
            .file(method, &self.path, &self.metadata, headers, response)
            .await?)
    }

    async fn connect<'a>(
        &'a mut self,
        _host: &'a [u8],
        _headers: HeadersRef<'a>,
        _connection: Pin<&'a mut AsyncIoStream>,
        _response: ConnectResponse<'a>,
        _settings: ConnectSettings<'a>,
    ) -> ServiceResult {
        Err(unsupported("StaleFileRequest").into())
    }
}

#[async_trait::async_trait(?Send)]
impl Interface for StaleFileRequest {
    async fn run_scheduled(
        &mut self,
        _time: &SystemTime,
        _cron: &str,
    ) -> worker::Result<ScheduledResult> {
        Err(unsupported("StaleFileRequest").into())
    }

    async fn run_alarm(
        &mut self,
        _time: &SystemTime,
        _retry_count: u32,
    ) -> worker::Result<AlarmResult> {
        Err(unsupported("StaleFileRequest").into())
    }
}

fn with_disk_service<F, Fut>(tag: &str, setup: impl FnOnce(&Path), test: F)
where
    F: FnOnce(Rc<DiskDirectoryService>, Rc<Factory>, PathBuf) -> Fut + 'static,
    Fut: std::future::Future<Output = ()> + 'static,
{
    use kj_rs::KjMaybe;

    use crate::bridge::ffi;
    use crate::config::tests::PROCESS;

    let tmp = TempDir::new(tag);
    setup(tmp.path());

    let mut message = capnp::message::Builder::new_default();
    {
        let config = message.init_root::<workerd_capnp::config::Builder>();
        let mut service = config.init_services(1).get(0);
        service.set_name("disk");
        let mut disk = service.init_disk();
        disk.set_path(tmp.path().to_str().expect("utf-8 temp path"));
        disk.set_writable(true);
    }
    let words = crate::config::to_words(&message);

    let mut runtime = kj_rs_tokio::Runtime::new().expect("runtime");
    let io = ffi::loop_io_new(runtime.context()).expect("loop_io");
    let options = ffi::FactoryOptions {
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
        multithreaded: false,
    };
    let raw = ffi::factory_new(
        &PROCESS,
        io.clone(),
        ffi::encoded_config_new(words),
        &options,
    )
    .expect("factory");
    let factory = Rc::new(Factory::new(raw));
    let disk_path = tmp.path().to_path_buf();

    let result = runtime.block_on(async move {
        let message = factory.config().expect("config");
        let config = message
            .get_root::<workerd_capnp::config::Reader>()
            .expect("root");
        let svc_conf = config.get_services().expect("services").get(0);
        let Ok(workerd_capnp::service::Which::Disk(Ok(disk_conf))) = svc_conf.which() else {
            panic!("expected disk service");
        };
        let disk = make_disk_directory_service("disk", disk_conf, None, &factory).expect("disk");
        test(disk, Rc::clone(&factory), disk_path).await;
        crate::entry::shutdown(factory).await.expect("shutdown");
        drop(io);
    });
    drop(runtime);
    result.expect("runtime result");
}

#[test]
fn disk_service_serves_get_head_and_delete() {
    let payload = b"disk-service-regular-file-body";
    with_disk_service(
        "http-get",
        |root| {
            std::fs::write(root.join("hello.bin"), payload).expect("writing test file");
        },
        move |disk, factory, disk_path| async move {
            assert_eq!(disk.writable_root(), Some(disk_path.as_path()));

            let (status, len, body) = send_disk_request(
                &disk,
                &factory,
                Method::GET,
                "http://disk/hello.bin",
                None,
                "Content-Length",
            )
            .await;
            assert_eq!(status, 200);
            assert_eq!(len, payload.len().to_string());
            assert_eq!(body, payload);

            let (status, content_range, body) = send_disk_request(
                &disk,
                &factory,
                Method::GET,
                "http://disk/hello.bin",
                Some("bytes=0-3"),
                "Content-Range",
            )
            .await;
            assert_eq!(status, 206);
            assert_eq!(content_range, format!("bytes 0-3/{}", payload.len()));
            assert_eq!(body, &payload[0..=3]);

            let (status, content_range, _) = send_disk_request(
                &disk,
                &factory,
                Method::GET,
                "http://disk/hello.bin",
                Some("bytes=999-1000"),
                "Content-Range",
            )
            .await;
            assert_eq!(status, 416);
            assert_eq!(content_range, format!("bytes */{}", payload.len()));

            let (status, len, body) = send_disk_request(
                &disk,
                &factory,
                Method::HEAD,
                "http://disk/hello.bin",
                None,
                "Content-Length",
            )
            .await;
            assert_eq!(status, 200);
            assert_eq!(len, payload.len().to_string());
            assert!(body.is_empty());

            let (status, _, _) = send_disk_request(
                &disk,
                &factory,
                Method::GET,
                "http://disk/missing.bin",
                None,
                "Content-Length",
            )
            .await;
            assert_eq!(status, 404);

            let (status, _, _) = send_disk_request(
                &disk,
                &factory,
                Method::DELETE,
                "http://disk/hello.bin",
                None,
                "Content-Length",
            )
            .await;
            assert_eq!(status, 204);
            assert!(!disk_path.join("hello.bin").exists());
            let (status, _, _) = send_disk_request(
                &disk,
                &factory,
                Method::DELETE,
                "http://disk/hello.bin",
                None,
                "Content-Length",
            )
            .await;
            assert_eq!(status, 404);
        },
    );
}

#[test]
fn disk_file_get_with_stale_metadata_returns_404_when_unlinked() {
    with_disk_service(
        "stale-meta",
        |root| {
            std::fs::write(root.join("gone.bin"), b"initial-content").expect("writing gone.bin");
            std::fs::write(root.join("replaced.bin"), b"short").expect("writing replaced.bin");
        },
        move |disk, factory, disk_path| async move {
            // Capture metadata before unlinking, then invoke `DiskRequest::file` directly:
            // opening before sending headers must turn the missing file into a clean 404.
            let gone_path = disk_path.join("gone.bin");
            let stale_meta = std::fs::metadata(&gone_path).expect("stat gone.bin");
            std::fs::remove_file(&gone_path).expect("unlinking gone.bin");

            let req = StaleFileRequest {
                disk: Rc::clone(&disk.0),
                path: gone_path,
                metadata: stale_meta,
            };
            let (status, _, _) = send_interface_request(
                req.into_kj(),
                &factory,
                Method::GET,
                "http://disk/gone.bin",
                None,
                "Content-Length",
            )
            .await;
            assert_eq!(status, 404);

            // When the file is atomically replaced with a different size between `stat` and
            // `open`, `Content-Length` and body must come from the opened handle's metadata.
            let replaced_path = disk_path.join("replaced.bin");
            let old_meta = std::fs::metadata(&replaced_path).expect("stat replaced.bin");
            let updated = b"much-longer-replacement-body";
            std::fs::write(&replaced_path, updated).expect("replacing replaced.bin");

            let req = StaleFileRequest {
                disk: Rc::clone(&disk.0),
                path: replaced_path,
                metadata: old_meta,
            };
            let (status, len, body) = send_interface_request(
                req.into_kj(),
                &factory,
                Method::GET,
                "http://disk/replaced.bin",
                None,
                "Content-Length",
            )
            .await;
            assert_eq!(status, 200);
            assert_eq!(len, updated.len().to_string());
            assert_eq!(body, updated);
        },
    );
}
