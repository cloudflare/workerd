// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

use tokio::io::AsyncReadExt;
use tokio::io::AsyncWriteExt;
use tokio::net::TcpListener;

use super::*;
use crate::fake_http::Answer;
use crate::fake_http::Server;
use crate::fake_http::reply;

#[test]
fn a_body_held_in_memory_is_capped() {
    let rt = tokio::runtime::Builder::new_current_thread()
        .enable_all()
        .build()
        .unwrap();
    rt.block_on(async {
        let listener = TcpListener::bind("127.0.0.1:0").await.unwrap();
        let port = listener.local_addr().unwrap().port();
        tokio::spawn(async move {
            let (mut stream, _) = listener.accept().await.unwrap();
            let _ = stream.read(&mut [0; 4096]).await;
            let size = MAX_BODY + 1;
            let head = format!("HTTP/1.1 200 OK\r\ncontent-length: {size}\r\n\r\n");
            stream.write_all(head.as_bytes()).await.unwrap();
            let _ = stream.write_all(&vec![0; size]).await;
        });
        let http = Http::new().unwrap();
        let wait = Duration::from_secs(10);
        let url = format!("http://127.0.0.1:{port}/");
        let payload = Payload::Bytes(bytes::Bytes::new());
        let sent = http.send("GET".into(), url, vec![], payload, None, (wait, wait));
        let message = sent.await.err().map(|e| e.message);
        assert_eq!(message.as_deref(), Some("response body too large"));
    });
}

#[test]
fn an_ipv6_address_is_connected_to() {
    let rt = tokio::runtime::Builder::new_current_thread()
        .enable_all()
        .build()
        .unwrap();
    rt.block_on(async {
        // A machine without IPv6 has nothing to test.
        let Ok(listener) = TcpListener::bind("[::1]:0").await else {
            return;
        };
        let port = listener.local_addr().unwrap().port();
        tokio::spawn(async move {
            let (mut stream, _) = listener.accept().await.unwrap();
            let _ = stream.read(&mut [0; 4096]).await;
            let answer = "HTTP/1.1 200 OK\r\ncontent-length: 2\r\n\r\nok";
            stream.write_all(answer.as_bytes()).await.unwrap();
        });
        let http = Http::new().unwrap();
        let wait = Duration::from_secs(10);
        let url = format!("http://[::1]:{port}/");
        let payload = Payload::Bytes(bytes::Bytes::new());
        let sent = http.send("GET".into(), url, vec![], payload, None, (wait, wait));
        let response = sent.await.unwrap();
        assert_eq!((response.status, &response.body[..]), (200, &b"ok"[..]));
    });
}

fn runtime() -> tokio::runtime::Runtime {
    tokio::runtime::Builder::new_current_thread()
        .enable_all()
        .build()
        .unwrap()
}

/// A server that answers each request as `answer` says, given its number,
/// from 1.
async fn serving(answer: impl Fn(usize) -> Answer + Send + Sync + 'static) -> Server {
    Server::serving(move |_, n| answer(n)).await
}

fn get(http: &Http, server: &Server) -> impl Future<Output = Result<HttpResponse, HttpError>> {
    let wait = Duration::from_secs(30);
    let url = format!("http://{}/k", server.host);
    let payload = Payload::Bytes(bytes::Bytes::new());
    http.send("GET".into(), url, vec![], payload, None, (wait, wait))
}

/// Waits for request `n` to be dropped unanswered, its connection closed.
async fn abandoned(server: &Server, n: usize) {
    let abandoned = tokio::time::timeout(Duration::from_secs(30), server.abandoned(n));
    abandoned.await.unwrap();
}

#[test]
fn a_failed_request_says_whether_it_may_have_reached_the_server() {
    runtime().block_on(async {
        let http = Http::new().unwrap();
        let wait = Duration::from_secs(30);
        let send = |url: String, head: Duration| {
            http.send("GET".into(), url, vec![], EMPTY, None, (head, wait))
        };
        // The server reads the request, then closes the connection.
        let server = serving(|n| {
            if n == 1 {
                Answer::Close
            } else {
                reply(200, "ok")
            }
        })
        .await;
        let error = get(&http, &server).await.err().unwrap();
        assert_eq!(error.failure, Failure::Lost, "{}", error.message);
        assert_eq!(
            error.message,
            "client error (SendRequest): connection closed before message completed"
        );
        // A new connection closed before the request went out on it.
        server.hang_up(1);
        let error = get(&http, &server).await.err().unwrap();
        assert_eq!(error.failure, Failure::Unsent, "{}", error.message);
        assert_eq!(server.requests(), 1);
        assert_eq!(get(&http, &server).await.unwrap().body, b"ok");
        // No connection at all: nothing listens on port 0.
        let error = send("http://127.0.0.1:0/k".into(), wait)
            .await
            .err()
            .unwrap();
        assert_eq!(error.failure, Failure::Other, "{}", error.message);
        assert!(
            error.message.starts_with("client error (Connect): "),
            "{}",
            error.message
        );
        // No answer in time.
        let stalled = serving(|_| Answer::Stall).await;
        let url = format!("http://{}/k", stalled.host);
        let error = send(url, Duration::from_millis(50)).await.err().unwrap();
        assert_eq!(error.failure, Failure::Other, "{}", error.message);
        assert_eq!(error.message, "timed out");
    });
}

const EMPTY: Payload = Payload::Bytes(bytes::Bytes::new());

/// What a scope that sends anything twice names.
const ANY: &[Repeat] = &[Repeat::Read, Repeat::Delete, Repeat::GuardedWrite];

fn get_call(empty: &Payload) -> Call<'_> {
    Call {
        method: "GET",
        guarded: false,
        body: empty,
        to: None,
        stream: false,
    }
}

fn what() -> String {
    "GET k".to_owned()
}

/// Every answer settles.
fn settles(_: &HttpResponse) -> bool {
    true
}

/// A failed guard waits for the other copy's answer.
fn not_refused(response: &HttpResponse) -> bool {
    response.status != 412
}

#[test]
fn a_request_with_no_answer_is_sent_again_on_another_connection() {
    runtime().block_on(async {
        let server = serving(|n| {
            if n == 1 {
                Answer::Stall
            } else {
                reply(200, "ok")
            }
        })
        .await;
        let http = Http::new().unwrap();
        let empty = EMPTY;
        let call = get_call(&empty);
        let answer = prompt(
            Duration::from_millis(100),
            ANY,
            attempt(&call, what, settles, || get(&http, &server)),
        );
        let answer = answer.await;
        assert!(answer.sent_twice);
        assert_eq!(answer.answer.unwrap().body, b"ok");
        assert_eq!(server.connections(), 2);
        // The stalled request's connection is closed, not pooled.
        abandoned(&server, 1).await;
    });
}

#[test]
fn a_request_that_answers_in_time_goes_once() {
    runtime().block_on(async {
        let server = serving(|_| reply(412, "")).await;
        let http = Http::new().unwrap();
        let empty = EMPTY;
        let call = get_call(&empty);
        // Longer than a stall of a busy machine, which a request answered
        // at once never waits out.
        let answer = prompt(
            Duration::from_millis(600),
            ANY,
            attempt(&call, what, not_refused, || get(&http, &server)),
        );
        let answer = answer.await;
        assert_eq!(answer.answer.unwrap().status, 412);
        assert!(!answer.sent_twice);
        assert_eq!(server.requests(), 1);
    });
}

#[test]
fn a_request_that_answers_late_is_not_abandoned() {
    runtime().block_on(async {
        // The first answers once the copy sent again has arrived.
        let server = serving(|n| {
            if n == 1 {
                Answer::WithNext(Box::new(reply(201, "")))
            } else {
                Answer::Stall
            }
        })
        .await;
        let http = Http::new().unwrap();
        let empty = EMPTY;
        let call = get_call(&empty);
        let answer = prompt(
            Duration::from_millis(50),
            ANY,
            attempt(&call, what, settles, || get(&http, &server)),
        );
        let answer = answer.await;
        assert!(answer.sent_twice);
        assert_eq!(answer.answer.unwrap().status, 201);
        assert_eq!(server.connections(), 2);
        // The copy sent again lost, and its connection is closed.
        abandoned(&server, 2).await;
    });
}

#[test]
fn an_answer_that_does_not_settle_waits_for_the_other_copy() {
    runtime().block_on(async {
        // Sent again at the bound and refused at once; the first answers
        // once the refusal has gone out, well within the bound more the
        // refusal waits, which is longer than a stall of a busy machine.
        let server = serving(|n| match n {
            1 => Answer::AfterNextAnswered(Box::new(reply(201, ""))),
            _ => reply(412, ""),
        })
        .await;
        let http = Http::new().unwrap();
        let empty = EMPTY;
        let call = get_call(&empty);
        let answer = prompt(
            Duration::from_millis(600),
            ANY,
            attempt(&call, what, not_refused, || get(&http, &server)),
        );
        assert_eq!(answer.await.answer.unwrap().status, 201);
    });
}

#[test]
fn an_answer_that_does_not_settle_waits_for_the_other_copy_one_bound() {
    runtime().block_on(async {
        let server = serving(|n| match n {
            1 => Answer::Stall,
            _ => reply(412, ""),
        })
        .await;
        let http = Http::new().unwrap();
        let empty = EMPTY;
        let call = get_call(&empty);
        let answer = prompt(
            Duration::from_millis(100),
            ANY,
            attempt(&call, what, not_refused, || get(&http, &server)),
        );
        // Well before the stalled request's own 30 s are up.
        let answer = tokio::time::timeout(Duration::from_secs(10), answer);
        let answer = answer.await.unwrap();
        assert_eq!(answer.answer.unwrap().status, 412);
        // The refusal answers the copy sent again, and the first, whose
        // answer never came, may yet take effect.
        assert!(answer.sent_twice);
        abandoned(&server, 1).await;
    });
}

#[test]
fn a_request_is_sent_again_only_once() {
    runtime().block_on(async {
        let server = serving(|_| Answer::Stall).await;
        let http = Http::new().unwrap();
        let empty = EMPTY;
        let call = get_call(&empty);
        let answer = prompt(
            Duration::from_millis(50),
            ANY,
            attempt(&call, what, settles, || get(&http, &server)),
        );
        // No third copy follows within three bounds of the second's
        // arrival; the caller's deadline ends it, as it ends a request sent
        // once.
        let window = Duration::from_millis(150);
        let (sent, answer) = server.requests_during(2, window, answer).await;
        assert!(answer.is_none());
        assert_eq!(sent, 2);
    });
}

#[test]
fn a_request_outside_prompt_waits_for_its_answer() {
    runtime().block_on(async {
        let server = serving(|n| {
            if n == 1 {
                Answer::Stall
            } else {
                reply(200, "ok")
            }
        })
        .await;
        let http = Http::new().unwrap();
        let empty = EMPTY;
        let call = get_call(&empty);
        let answer = attempt(&call, what, settles, || get(&http, &server));
        let window = Duration::from_millis(150);
        let (sent, answer) = server.requests_during(1, window, answer).await;
        assert!(answer.is_none());
        assert_eq!(sent, 1);
    });
}

#[test]
fn only_a_request_safe_to_send_twice_is_sent_again() {
    let empty = EMPTY;
    let small = Payload::Bytes(vec![0; 100].into());
    let large = Payload::Bytes(vec![0; 1 << 20].into());
    let file = Payload::File("record".into());
    let to = Some(Path::new("record"));
    let call = |method, guarded, body, to| Call {
        method,
        guarded,
        body,
        to,
        stream: false,
    };
    let cases = [
        (call("GET", false, &empty, None), Some(Repeat::Read)),
        (call("HEAD", false, &empty, None), Some(Repeat::Read)),
        (call("POST", false, &small, None), None),
        (call("DELETE", false, &empty, None), Some(Repeat::Delete)),
        (call("PUT", true, &small, None), Some(Repeat::GuardedWrite)),
        // A download into a file.
        (call("GET", false, &empty, to), None),
        (call("PUT", false, &small, None), None),
        // Uploads, whose own bound grows with their size.
        (call("PUT", true, &large, None), None),
        (call("PUT", true, &file, None), None),
        (call("POST", true, &small, None), None),
    ];
    for (call, repeat) in cases {
        assert_eq!(call.repeat(), repeat, "{} {}", call.method, call.guarded);
    }
    // One that is not, or that the scope does not name, waits for its
    // answer, whatever `prompt` bounds.
    let delete = call("DELETE", false, &empty, None);
    let unguarded = call("PUT", false, &small, None);
    for (call, repeat) in [(&unguarded, ANY), (&delete, &[Repeat::Read][..])] {
        runtime().block_on(async {
            let server = serving(|n| {
                if n == 1 {
                    Answer::Stall
                } else {
                    reply(200, "ok")
                }
            })
            .await;
            let http = Http::new().unwrap();
            let answer = prompt(
                Duration::from_millis(50),
                repeat,
                attempt(call, what, settles, || get(&http, &server)),
            );
            // No copy within three bounds of the request's arrival.
            let window = Duration::from_millis(150);
            let (sent, answer) = server.requests_during(1, window, answer).await;
            assert!(answer.is_none(), "{}", call.method);
            assert_eq!(sent, 1, "{}", call.method);
        });
    }
}

#[test]
fn a_credentials_url_is_https_or_local_and_holds_no_password() {
    let hosts = ["169.254.170.2"];
    let check = |url| check_credential_url("u", url, &hosts, " or the metadata server");
    for allowed in [
        "https://login.example/t",
        "HTTPS://Login.EXAMPLE/t",
        "http://127.0.0.1:9/t",
        "http://127.8.0.1/t",
        "http://localhost",
        "HTTP://LOCALHOST/t",
        "http://[::1]:9/t",
        "http://169.254.170.2/v2",
        // A query is the endpoint's to read, and a fragment is not sent.
        "https://login.example/t?tenant=x",
        "http://127.0.0.1:9/t?a=b#f",
    ] {
        assert_eq!(check(allowed), Ok(()), "{allowed}");
    }
    let cleartext = "must be https, or http on a loopback address or the metadata server";
    let userinfo = "must not hold a user name or password";
    let relative = "is not an absolute URL";
    for (refused, why) in [
        ("http://169.254.170.3/v2", cleartext),
        ("http://login.example/t?tenant=x", cleartext),
        ("http://localhost.evil.example/t", cleartext),
        ("http://127.0.0.1.evil.example/t", cleartext),
        ("http://localhost./t", cleartext),
        ("http://[::2]/t", cleartext),
        ("http://[::ffff:127.0.0.1]/t", cleartext),
        ("ftp://localhost/t", cleartext),
        // The host is attacker.example: what precedes `@` is userinfo.
        ("http://localhost:80@attacker.example/t", userinfo),
        ("https://user:secret@login.example/t", userinfo),
        // A path's `@` may be a password's too, and is not repeated.
        ("http://login.example/t@secret", cleartext),
        ("login.example/t", relative),
        ("", relative),
    ] {
        let shown = if refused.contains('@') {
            "(a URL with a user name or password)".to_owned()
        } else {
            format!("{refused:?}")
        };
        assert_eq!(check(refused), Err(format!("u {shown} {why}")), "{refused}");
    }
}

#[test]
fn a_storage_endpoint_holds_no_query_and_is_not_repeated_with_one() {
    assert!(parse_endpoint("http://127.0.0.1:10000/devstoreaccount1").is_ok());
    let hidden = "(a URL with a user name, a password, a query or a fragment)";
    for (refused, why) in [
        (
            "https://a.example/?sv=1&sig=secret",
            "must not hold a query or a fragment",
        ),
        (
            "https://a.example/#sig=secret",
            "must not hold a query or a fragment",
        ),
        (
            "https://u:secret@a.example/",
            "must not hold a user name or password",
        ),
    ] {
        assert_eq!(
            parse_endpoint(refused),
            Err(format!("{hidden} {why}")),
            "{refused}"
        );
    }
    assert_eq!(
        parse_endpoint("a.example"),
        Err("\"a.example\" is not an absolute URL".to_owned())
    );
    // The client would send any other scheme as plain HTTP.
    assert!(parse_endpoint("https://a.example/").is_ok());
    assert_eq!(
        parse_endpoint("ftp://a.example/"),
        Err("\"ftp://a.example/\" is not an http or https URL".to_owned())
    );
}

/// Test HTTP server handling PUT uploads, GET downloads, and a stalled GET `/stalled` that pauses
/// mid-body until a fresh `/ping` request arrives.
fn spawn_blob_server(
    listener: TcpListener,
    server_bytes: Arc<Vec<u8>>,
    count: usize,
) -> (
    tokio::task::JoinHandle<()>,
    tokio::sync::watch::Receiver<bool>,
) {
    let expected_len = server_bytes.len();
    let (stalled_tx, stalled_rx) = tokio::sync::watch::channel(false);
    let (ping_tx, ping_rx) = tokio::sync::watch::channel(false);
    let handle = tokio::spawn(async move {
        for _ in 0..count {
            let (mut stream, _) = listener.accept().await.unwrap();
            let server_bytes = Arc::clone(&server_bytes);
            let stalled_tx = stalled_tx.clone();
            let ping_tx = ping_tx.clone();
            let mut ping_rx = ping_rx.clone();
            tokio::spawn(async move {
                let mut req = Vec::new();
                let mut buf = [0u8; 8192];
                let header_end = loop {
                    let n = stream.read(&mut buf).await.unwrap();
                    assert!(n > 0);
                    req.extend_from_slice(&buf[..n]);
                    if let Some(pos) = req.windows(4).position(|w| w == b"\r\n\r\n") {
                        break pos + 4;
                    }
                };
                if req[..header_end].starts_with(b"PUT ") {
                    let mut received = req.len() - header_end;
                    while received < expected_len {
                        let n = stream.read(&mut buf).await.unwrap();
                        assert!(n > 0);
                        received += n;
                    }
                    stream
                        .write_all(b"HTTP/1.1 200 OK\r\ncontent-length: 2\r\n\r\nok")
                        .await
                        .unwrap();
                } else if req[..header_end].starts_with(b"GET /ping ") {
                    let _ = ping_tx.send(true);
                    stream
                        .write_all(b"HTTP/1.1 200 OK\r\ncontent-length: 4\r\n\r\npong")
                        .await
                        .unwrap();
                } else {
                    let stalled = req[..header_end].starts_with(b"GET /stalled ");
                    let resp = format!(
                        "HTTP/1.1 200 OK\r\ncontent-length: {}\r\n\r\n",
                        server_bytes.len()
                    );
                    stream.write_all(resp.as_bytes()).await.unwrap();
                    if stalled {
                        let mid = server_bytes.len() / 2;
                        stream.write_all(&server_bytes[..mid]).await.unwrap();
                        let _ = stalled_tx.send(true);
                        let _ = ping_rx.wait_for(|&seen| seen).await;
                        stream.write_all(&server_bytes[mid..]).await.unwrap();
                    } else {
                        stream.write_all(&server_bytes).await.unwrap();
                    }
                }
            });
        }
    });
    (handle, stalled_rx)
}

async fn assert_stalled_download_allows_dns(
    http: &Arc<Http>,
    port: u16,
    dst: &std::path::Path,
    expected: &[u8],
    mut stalled_rx: tokio::sync::watch::Receiver<bool>,
    wait: Duration,
) {
    let stalled_http = Arc::clone(http);
    let stalled_path = dst.to_owned();
    let stalled_url = format!("http://localhost:{port}/stalled");
    let stalled = tokio::spawn(async move {
        let r = stalled_http
            .send(
                "GET".into(),
                stalled_url,
                vec![],
                Payload::Bytes(bytes::Bytes::new()),
                Some(stalled_path.as_path()),
                (wait, wait),
            )
            .await
            .unwrap();
        assert_eq!(r.status, 200);
    });
    stalled_rx.wait_for(|&paused| paused).await.unwrap();
    let ping = Http::new()
        .unwrap()
        .send(
            "GET".into(),
            format!("http://localhost:{port}/ping"),
            vec![],
            Payload::Bytes(bytes::Bytes::new()),
            None,
            (wait, wait),
        )
        .await
        .unwrap();
    assert_eq!(
        (ping.status, ping.body.as_slice()),
        (200, b"pong".as_slice())
    );
    stalled.await.unwrap();
    assert_eq!(std::fs::read(dst).unwrap(), expected);
}

#[test]
fn concurrent_large_file_uploads_and_downloads_do_not_deadlock_one_blocking_thread() {
    let rt = tokio::runtime::Builder::new_current_thread()
        .enable_all()
        .max_blocking_threads(1)
        .build()
        .unwrap();
    rt.block_on(async {
        let dir = std::env::temp_dir().join(format!(
            "workerd-cluster-http-blocking-cap-{}",
            std::process::id()
        ));
        std::fs::create_dir_all(&dir).unwrap();
        let src = dir.join("upload.bin");
        // > 4 * CHUNK (1 MiB) so a naive channel-backed blocking reader would block before DNS.
        let payload_bytes: Vec<u8> = (0..(CHUNK * 6 + 123)).map(|i| (i % 251) as u8).collect();
        std::fs::write(&src, &payload_bytes).unwrap();

        let listener = TcpListener::bind("127.0.0.1:0").await.unwrap();
        let port = listener.local_addr().unwrap().port();
        let (server, stalled_rx) = spawn_blob_server(listener, Arc::new(payload_bytes.clone()), 10);

        let http = Arc::new(Http::new().unwrap());
        let wait = Duration::from_secs(10);
        // Use hostname `localhost` so TCP connect exercises DNS resolution on the single-thread
        // blocking pool concurrently with file uploads and downloads.
        let url = format!("http://localhost:{port}/blob");

        let uploads: Vec<_> = (0..4)
            .map(|_| {
                let (http, url, src) = (Arc::clone(&http), url.clone(), src.clone());
                tokio::spawn(async move {
                    let r = http
                        .send(
                            "PUT".into(),
                            url,
                            vec![],
                            Payload::File(src),
                            None,
                            (wait, wait),
                        )
                        .await
                        .unwrap();
                    assert_eq!(r.status, 200);
                })
            })
            .collect();
        for h in uploads {
            h.await.unwrap();
        }

        // Stall a download mid-stream, then resolve `localhost` on a fresh client to unblock it,
        // proving a stalled download never pins the sole blocking thread.
        assert_stalled_download_allows_dns(
            &http,
            port,
            &dir.join("download-stalled.bin"),
            &payload_bytes,
            stalled_rx,
            wait,
        )
        .await;

        let downloads: Vec<_> = (0..4)
            .map(|i| {
                let (http, url) = (Arc::clone(&http), url.clone());
                let dst = dir.join(format!("download-{i}.bin"));
                tokio::spawn(async move {
                    let r = http
                        .send(
                            "GET".into(),
                            url,
                            vec![],
                            Payload::Bytes(bytes::Bytes::new()),
                            Some(dst.as_path()),
                            (wait, wait),
                        )
                        .await
                        .unwrap();
                    assert_eq!(r.status, 200);
                    dst
                })
            })
            .collect();
        for h in downloads {
            assert_eq!(std::fs::read(h.await.unwrap()).unwrap(), payload_bytes);
        }

        server.await.unwrap();
        let _ = std::fs::remove_dir_all(&dir);
    });
}
