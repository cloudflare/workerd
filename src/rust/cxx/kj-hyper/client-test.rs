use std::future::pending;
use std::future::ready;
use std::io;
use std::sync::Mutex;
use std::sync::atomic::AtomicUsize;

use tokio::io::AsyncReadExt;
use tokio::io::AsyncWriteExt;
use tokio::io::DuplexStream;
use tokio::io::duplex;
use tokio::net::TcpListener;
use tokio::runtime::Builder;
use tokio::runtime::Runtime;
use tokio::sync::watch;
use tokio::time::Instant;
use tokio::time::sleep;
use tokio::time::timeout;

use super::*;

fn runtime() -> Runtime {
    Builder::new_current_thread().enable_all().build().unwrap()
}

/// One HTTP/1.1 exchange over a raw stream, answered with `response`; returns the request.
async fn peer(mut io: impl AsyncRead + AsyncWrite + Unpin, response: &str) -> String {
    let mut request = Vec::new();
    while !request.ends_with(b"\r\n\r\n") {
        let mut byte = [0];
        io.read_exact(&mut byte).await.unwrap();
        request.push(byte[0]);
    }
    io.write_all(response.as_bytes()).await.unwrap();
    String::from_utf8(request).unwrap()
}

/// A pool whose dialer hands out `io` once and fails on any later dial.
fn dial_once(settings: ClientSettings, io: DuplexStream) -> ClientPool {
    let dialed = Mutex::new(Some(io));
    ClientPool::new(settings, Peer::Origin, move || {
        let io = dialed.lock().unwrap().take();
        let io = io.map(|io| Dialed::with_hangup(io, Box::pin(pending())));
        async move { io.ok_or_else(|| io::Error::other("dialed twice")) }
    })
}

#[test]
fn a_fixed_client_dials_through_its_dialer_and_sends_the_url_as_given() {
    let table = HeaderTable::builtin();
    runtime().block_on(async {
        let (ours, theirs) = duplex(1 << 16);
        let pool = dial_once(ClientSettings::default(), ours);
        let client = pool.client(&table);
        let mut head = Head::empty();
        head.set(Builtin::Host, http::HeaderValue::from_static("example.com"));
        let (uri, host) = client.target(b"/path?q=1").unwrap();
        assert!(host.is_none());
        let request = Client::request_of(http::Method::GET, uri, head, ChannelBody::empty());
        let server = tokio::spawn(peer(
            theirs,
            "HTTP/1.1 204 No Content\r\nX-Reply: yes\r\n\r\n",
        ));
        let response = client.send(request).await.unwrap();
        let request = server.await.unwrap();
        assert!(
            request.starts_with("GET /path?q=1 HTTP/1.1\r\n"),
            "{request}"
        );
        assert!(request.contains("\r\nHost: example.com\r\n"), "{request}");
        assert_eq!(response.status(), http::StatusCode::NO_CONTENT);
        let headers = HeaderBlock::new(response.headers(), response.extensions())
            .to_kj(&table)
            .unwrap();
        assert_eq!(
            HeadersRef::from(&*headers).get_by_name("x-reply"),
            Some(&b"yes"[..])
        );
    });
}

#[test]
fn a_response_head_that_does_not_parse_fails_as_kj_does() {
    let table = HeaderTable::builtin();
    runtime().block_on(async {
        let (ours, theirs) = duplex(1 << 16);
        let pool = dial_once(ClientSettings::default(), ours);
        let client = pool.client(&table);
        let server = tokio::spawn(peer(theirs, "HTTP/1.1 200 OK\r\nX-Reply: x\0x\r\n\r\n"));
        let error = send(&client, http::Method::GET).await.unwrap_err();
        server.await.unwrap();
        assert_eq!(error.exception_type(), KjExceptionType::Failed);
        assert!(
            error.description().starts_with(INVALID_RESPONSE),
            "{}",
            error.description()
        );
        assert_eq!(
            detail(&error, INVALID_RESPONSE_DETAIL_ID),
            Some(error.description().as_bytes())
        );
    });
}

/// The payload of `error`'s detail of type `id`.
fn detail(error: &KjError, id: u64) -> Option<&[u8]> {
    let details = error.details()?;
    details
        .iter()
        .find(|(type_id, _)| *type_id == id)
        .map(|(_, payload)| payload.as_slice())
}

/// What a request fails with when its pool's dialer fails with `error`.
fn dial_failure(error: fn() -> io::Error) -> KjError {
    let table = HeaderTable::builtin();
    let pool = ClientPool::new(ClientSettings::default(), Peer::Origin, move || {
        let error = error();
        async move { Err::<Dialed, _>(error) }
    });
    runtime()
        .block_on(send(&pool.client(&table), http::Method::GET))
        .unwrap_err()
}

#[test]
fn a_failed_connection_names_its_cause() {
    let error = dial_failure(|| io::Error::other("failed to lookup address information"));
    assert_eq!(error.exception_type(), KjExceptionType::Failed);
    assert_eq!(
        error.description(),
        format!("{CONNECT_FAILED} failed to lookup address information")
    );
    assert_eq!(
        detail(&error, CONNECT_FAILED_DETAIL_ID),
        Some(&b"failed to lookup address information"[..])
    );
}

#[test]
fn a_refused_connection_stays_disconnected() {
    let error = dial_failure(|| io::Error::from(io::ErrorKind::ConnectionRefused));
    assert_eq!(error.exception_type(), KjExceptionType::Disconnected);
    assert!(
        !error.description().starts_with(CONNECT_FAILED),
        "{}",
        error.description()
    );
    assert_eq!(detail(&error, CONNECT_FAILED_DETAIL_ID), None);
}

#[test]
fn an_idle_connection_is_closed_after_the_idle_timeout() {
    let table = HeaderTable::builtin();
    runtime().block_on(async {
        let (ours, mut theirs) = duplex(1 << 16);
        let idle_timeout = Duration::from_millis(100);
        let settings = ClientSettings {
            idle_timeout,
            ..ClientSettings::default()
        };
        let pool = dial_once(settings, ours);
        let client = pool.client(&table);
        let (uri, _) = client.target(b"/").unwrap();
        let request =
            Client::request_of(http::Method::GET, uri, Head::empty(), ChannelBody::empty());
        let (response, _) = futures::join!(
            client.send(request),
            peer(&mut theirs, "HTTP/1.1 204 No Content\r\n\r\n"),
        );
        assert_eq!(response.unwrap().status(), http::StatusCode::NO_CONTENT);
        let idle_since = Instant::now();
        let mut rest = Vec::new();
        timeout(idle_timeout * 10, theirs.read_to_end(&mut rest))
            .await
            .expect("the idle connection was never closed")
            .unwrap();
        assert!(rest.is_empty());
        assert!(idle_since.elapsed() >= idle_timeout);
    });
}

/// The head of the next request on `io`, or `None` once the client has closed it.
async fn read_head(io: &mut (impl AsyncRead + Unpin)) -> Option<String> {
    let mut head = Vec::new();
    while !head.ends_with(b"\r\n\r\n") {
        let mut byte = [0];
        if io.read(&mut byte).await.unwrap() == 0 {
            return None;
        }
        head.push(byte[0]);
    }
    Some(String::from_utf8(head).unwrap())
}

/// The request heads a [`closing_origin`] received, each with the index of the connection it
/// came on.
type Received = Arc<Mutex<Vec<(usize, String)>>>;

/// The connection indexes and request lines of `received`.
fn lines(received: &Received) -> Vec<(usize, String)> {
    let received = received.lock().unwrap().clone();
    received
        .into_iter()
        .map(|(index, head)| (index, head.lines().next().unwrap().to_owned()))
        .collect()
}

/// A peer whose first `stale` connections each answer `answered` requests and then close after
/// reading the next one, as a server does when it closes an idle connection that the client has
/// just reused. Later connections answer every request. They are dialed only once all the stale
/// ones have closed, so each request that finds a stale connection closed went out on it.
fn closing_origin(stale: usize, answered: usize) -> (ClientPool, Received) {
    let received = Received::default();
    let (closed, all_closed) = watch::channel(0);
    let closed = Arc::new(closed);
    let dials = AtomicUsize::new(0);
    let log = Arc::clone(&received);
    let pool = ClientPool::new(ClientSettings::default(), Peer::Origin, move || {
        let index = dials.fetch_add(1, Ordering::Relaxed);
        let (ours, mut theirs) = duplex(1 << 16);
        let log = Arc::clone(&log);
        let closed = Arc::clone(&closed);
        tokio::spawn(async move {
            let mut count = 0;
            while let Some(head) = read_head(&mut theirs).await {
                log.lock().unwrap().push((index, head));
                if index < stale && count == answered {
                    drop(theirs);
                    closed.send_modify(|closed| *closed += 1);
                    return;
                }
                count += 1;
                theirs
                    .write_all(b"HTTP/1.1 204 No Content\r\n\r\n")
                    .await
                    .unwrap();
            }
        });
        let mut all_closed = all_closed.clone();
        async move {
            if index >= stale {
                all_closed
                    .wait_for(|closed| *closed == stale)
                    .await
                    .unwrap();
            }
            Ok(Dialed::with_hangup(ours, Box::pin(pending())))
        }
    });
    (pool, received)
}

async fn send_with(
    client: &Client<'_>,
    method: http::Method,
    body: ChannelBody,
) -> Result<http::Response<Incoming>> {
    let (uri, _) = client.target(b"/").unwrap();
    let request = Client::request_of(method, uri, Head::empty(), body);
    client.send(request).await
}

async fn send(client: &Client<'_>, method: http::Method) -> Result<http::Response<Incoming>> {
    send_with(client, method, ChannelBody::empty()).await
}

const GET: &str = "GET / HTTP/1.1";

#[test]
fn a_request_on_a_pooled_connection_the_peer_closed_is_sent_on_a_new_one() {
    let table = HeaderTable::builtin();
    runtime().block_on(async {
        let (pool, received) = closing_origin(1, 1);
        let client = pool.client(&table);
        drop(send(&client, http::Method::GET).await.unwrap());
        let second = send(&client, http::Method::GET).await.unwrap();
        assert_eq!(second.status(), http::StatusCode::NO_CONTENT);
        // The retry's connection may be the one hyper dialed in the background when the second
        // request asked for a connection, or one dialed for the retry itself.
        let received = lines(&received);
        assert_eq!(received.len(), 3, "{received:?}");
        assert_eq!(received[..2], [(0, GET.to_owned()), (0, GET.to_owned())]);
        assert!(received[2].0 > 0 && received[2].1 == GET, "{received:?}");
    });
}

#[test]
fn a_request_is_sent_again_until_it_reaches_a_connection_that_was_not_stale() {
    let table = HeaderTable::builtin();
    runtime().block_on(async {
        let (pool, received) = closing_origin(2, 1);
        let client = pool.client(&table);
        // Two requests at once leave two connections in the pool.
        let (first, second) = futures::join!(
            send(&client, http::Method::GET),
            send(&client, http::Method::GET),
        );
        drop((first.unwrap(), second.unwrap()));
        let third = send(&client, http::Method::GET).await.unwrap();
        assert_eq!(third.status(), http::StatusCode::NO_CONTENT);
        let received = lines(&received);
        assert_eq!(received.len(), 5, "{received:?}");
        for stale in 0..2 {
            let on = received.iter().filter(|(index, _)| *index == stale).count();
            assert_eq!(on, 2, "{received:?}");
        }
        assert!(received[4].0 > 1 && received[4].1 == GET, "{received:?}");
    });
}

#[test]
fn a_get_of_unknown_length_is_sent_again_without_a_body() {
    let table = HeaderTable::builtin();
    runtime().block_on(async {
        let (pool, received) = closing_origin(1, 1);
        let client = pool.client(&table);
        drop(send(&client, http::Method::GET).await.unwrap());
        // The body of a GET whose kj body has no known length and turned out empty.
        let (sink, abort, body) = channel(None);
        drop((sink, abort));
        let second = send_with(&client, http::Method::GET, body).await.unwrap();
        assert_eq!(second.status(), http::StatusCode::NO_CONTENT);
        let received = received.lock().unwrap().clone();
        assert_eq!(received.len(), 3, "{received:?}");
        let (index, head) = &received[2];
        assert!(*index > 0 && head.starts_with(GET), "{received:?}");
        let head = head.to_ascii_lowercase();
        assert!(
            !head.contains("content-length") && !head.contains("transfer-encoding"),
            "{head}"
        );
    });
}

#[test]
fn a_non_idempotent_request_is_not_sent_again() {
    let table = HeaderTable::builtin();
    runtime().block_on(async {
        let (pool, received) = closing_origin(1, 1);
        let client = pool.client(&table);
        drop(send(&client, http::Method::GET).await.unwrap());
        let error = send(&client, http::Method::POST).await.unwrap_err();
        assert!(
            error
                .description()
                .contains("connection closed before message completed"),
            "{}",
            error.description()
        );
        assert_eq!(received.lock().unwrap().len(), 2);
    });
}

#[test]
fn a_request_that_fails_on_a_new_connection_is_not_sent_again() {
    let table = HeaderTable::builtin();
    runtime().block_on(async {
        let (pool, received) = closing_origin(1, 0);
        let client = pool.client(&table);
        assert!(send(&client, http::Method::GET).await.is_err());
        assert_eq!(lines(&received), [(0, GET.to_owned())]);
    });
}

#[test]
fn an_internet_client_sets_the_host_from_the_url() {
    let table = HeaderTable::builtin();
    let connect = |host: String, port| async move { connect_allowed(&host, port, |_| true).await };
    let client =
        ClientPool::internet(ClientSettings::default(), None, None, connect).client(&table);
    let (uri, host) = client.target(b"https://example.com:8443/p").unwrap();
    assert_eq!(uri.scheme_str(), Some("https"));
    assert_eq!(host.unwrap(), "example.com:8443");
    assert!(client.target(b"/relative").is_err());
}

#[test]
fn an_internet_client_connects_to_the_urls_host_through_its_connect() {
    let table = HeaderTable::builtin();
    runtime().block_on(async {
        let listener = TcpListener::bind("127.0.0.1:0").await.unwrap();
        let address = listener.local_addr().unwrap();
        let asked = Arc::new(Mutex::new(Vec::new()));
        let connect = {
            let asked = Arc::clone(&asked);
            move |host, port| {
                asked.lock().unwrap().push((host, port));
                TcpStream::connect(address)
            }
        };
        let client =
            ClientPool::internet(ClientSettings::default(), None, None, connect).client(&table);
        let (uri, _) = client.target(b"http://example.com:8080/p").unwrap();
        let request =
            Client::request_of(http::Method::GET, uri, Head::empty(), ChannelBody::empty());
        let server = tokio::spawn(async move {
            let (io, _) = listener.accept().await.unwrap();
            peer(io, "HTTP/1.1 204 No Content\r\n\r\n").await
        });
        let response = client.send(request).await.unwrap();
        assert!(server.await.unwrap().starts_with("GET /p HTTP/1.1\r\n"));
        assert_eq!(response.status(), http::StatusCode::NO_CONTENT);
        assert_eq!(*asked.lock().unwrap(), [("example.com".to_owned(), 8080)]);
    });
}

#[test]
fn a_denied_peer_is_not_connected() {
    runtime().block_on(async {
        let Err(error) = connect_allowed("127.0.0.1", 9, |_| false).await else {
            panic!("a denied peer was connected");
        };
        assert_eq!(error.kind(), io::ErrorKind::PermissionDenied);
    });
}

fn addr(ip: &str, port: u16) -> SocketAddr {
    SocketAddr::new(ip.parse().unwrap(), port)
}

#[test]
fn ipv4_addresses_are_tried_first_and_the_last_failure_is_returned() {
    runtime().block_on(async {
        let addrs = vec![
            addr("::1", 1),
            addr("127.0.0.1", 2),
            addr("::1", 3),
            addr("127.0.0.1", 4),
        ];
        let tried = Mutex::new(Vec::new());
        let connect = |a: SocketAddr| {
            tried.lock().unwrap().push(a.port());
            async move { Err::<(), _>(io::Error::other(a.port().to_string())) }
        };
        let last = race(addrs, Duration::ZERO, connect)
            .await
            .unwrap_err()
            .unwrap();
        assert_eq!(tried.into_inner().unwrap(), [2, 4, 1, 3]);
        assert_eq!(last.to_string(), "3");
    });
}

#[test]
fn no_addresses_fail_without_an_error() {
    runtime().block_on(async {
        let connect = |a: SocketAddr| async move { Ok(a.port()) };
        let raced = race(Vec::new(), Duration::ZERO, connect).await;
        assert!(raced.unwrap_err().is_none());
    });
}

#[test]
fn a_hanging_attempt_does_not_block_the_next() {
    runtime().block_on(async {
        let connect = |a: SocketAddr| async move {
            if a.port() == 0 {
                pending::<()>().await;
            }
            Ok(a.port())
        };
        let addrs = vec![addr("127.0.0.1", 0), addr("127.0.0.1", 1)];
        assert_eq!(race(addrs, Duration::ZERO, connect).await.unwrap(), 1);
    });
}

#[test]
fn a_failed_attempt_starts_the_next_without_the_delay() {
    runtime().block_on(async {
        let connect = |a: SocketAddr| async move {
            if a.port() == 0 {
                return Err(io::Error::other("refused"));
            }
            Ok(a.port())
        };
        let addrs = vec![addr("127.0.0.1", 0), addr("127.0.0.1", 1)];
        let raced = timeout(
            Duration::from_secs(10),
            race(addrs, Duration::from_hours(1), connect),
        );
        assert_eq!(raced.await.expect("waited for the delay").unwrap(), 1);
    });
}

#[test]
fn an_attempt_keeps_running_after_the_next_starts() {
    runtime().block_on(async {
        let connect = |a: SocketAddr| async move {
            if a.port() == 0 {
                sleep(Duration::from_millis(10)).await;
            } else {
                pending::<()>().await;
            }
            Ok(a.port())
        };
        let addrs = vec![addr("127.0.0.1", 0), addr("127.0.0.1", 1)];
        let raced = timeout(
            Duration::from_secs(10),
            race(addrs, Duration::ZERO, connect),
        );
        assert_eq!(
            raced.await.expect("the first attempt was dropped").unwrap(),
            0
        );
    });
}

fn proxy_pool(
    listener: &TcpListener,
    tls: Arc<rustls::ClientConfig>,
) -> (ClientPool, Arc<AtomicUsize>) {
    let proxy: http::Uri = format!("http://{}", listener.local_addr().unwrap())
        .parse()
        .unwrap();
    let select: Proxy = Box::new(move |_| Ok(Some(proxy.clone())));
    let dials = Arc::new(AtomicUsize::new(0));
    let dials_ = Arc::clone(&dials);
    let pool = ClientPool::internet(
        ClientSettings::default(),
        Some(tls),
        Some(select),
        move |_, _| {
            dials_.fetch_add(1, Ordering::Relaxed);
            async { Err::<TcpStream, _>(io::Error::other("unexpected direct connection")) }
        },
    );
    (pool, dials)
}

#[test]
fn refused_connect_does_not_retry_directly() {
    let table = HeaderTable::builtin();
    runtime().block_on(async {
        let listener = TcpListener::bind("127.0.0.1:0").await.unwrap();
        let (pool, dials) = proxy_pool(&listener, tls::tests::example_configs().0);
        let server = tokio::spawn(async move {
            let (socket, _) = listener.accept().await.unwrap();
            peer(socket, "HTTP/1.1 403 Forbidden\r\n\r\n").await
        });
        let client = pool.client(&table);
        let (uri, _) = client.target(b"https://example.com/").unwrap();
        let request =
            Client::request_of(http::Method::GET, uri, Head::empty(), ChannelBody::empty());
        assert!(client.send(request).await.is_err());
        assert_eq!(dials.load(Ordering::Relaxed), 0);
        assert!(
            server
                .await
                .unwrap()
                .starts_with("CONNECT example.com:443 HTTP/1.1\r\n")
        );
    });
}

#[test]
fn https_through_a_proxy_negotiates_tls_with_the_origin() {
    let table = HeaderTable::builtin();
    runtime().block_on(async {
        let listener = TcpListener::bind("127.0.0.1:0").await.unwrap();
        let (tls, origin) = tls::tests::example_configs();
        let (pool, dials) = proxy_pool(&listener, tls);
        let server = tokio::spawn(async move {
            let (mut socket, _) = listener.accept().await.unwrap();
            let connect = peer(&mut socket, "HTTP/1.1 200 OK\r\n\r\n").await;
            assert!(connect.starts_with("CONNECT example.com:8443 HTTP/1.1\r\n"));
            let stream = tls::accept(socket, origin).await.unwrap();
            peer(stream, "HTTP/1.1 204 No Content\r\n\r\n").await
        });
        let client = pool.client(&table);
        let (uri, _) = client.target(b"https://example.com:8443/path?q=1").unwrap();
        let request =
            Client::request_of(http::Method::GET, uri, Head::empty(), ChannelBody::empty());
        let response = client.send(request).await.unwrap();
        assert_eq!(response.status(), http::StatusCode::NO_CONTENT);
        assert_eq!(dials.load(Ordering::Relaxed), 0);
        assert!(
            server
                .await
                .unwrap()
                .starts_with("GET /path?q=1 HTTP/1.1\r\n")
        );
    });
}

#[test]
fn proxy_connect_has_a_deadline() {
    let error = runtime()
        .block_on(await_tunnel(pending::<io::Result<()>>(), Duration::ZERO))
        .unwrap_err();
    assert_eq!(
        io_kj_error(&error).exception_type(),
        KjExceptionType::Overloaded
    );
    assert!(error.to_string().contains("CONNECT timed out"));
}

#[test]
fn proxy_connect_preserves_transport_errors() {
    use tower_service::Service;
    let dial = || -> DialFuture {
        let error = io::Error::new(io::ErrorKind::ConnectionRefused, "proxy refused");
        ready(Err(error)).boxed()
    };
    let proxy = "http://proxy.example/".parse().unwrap();
    let target = "https://example.com/".parse().unwrap();
    let connector = Connector::Fixed(Arc::new(dial), Peer::Origin);
    let connecting = Tunnel::new(proxy, connector).call(target);
    let error = runtime()
        .block_on(await_tunnel(connecting, PROXY_CONNECT_TIMEOUT))
        .err()
        .unwrap();
    assert_eq!(
        io_kj_error(&error).exception_type(),
        KjExceptionType::Disconnected
    );
    assert!(error.to_string().contains("proxy refused"));
}
