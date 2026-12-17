//! A pooled HTTP/1.1 client as a `kj::http::Service`, so C++ (a `WorkerInterface` for an
//! external service, say) makes outbound requests through it.
//!
//! The pool, keep-alive, idle eviction and upgrades come from `hyper-util`'s legacy client. This
//! module supplies the connector and the kj adaptation: request bodies are pumped from kj
//! streams, and responses (bodies, `WebSocket`s, tunnels) are written back into the kj
//! `Response`. Connection tasks run on the current tokio runtime, so the transports a dialer
//! produces must be `Send`.
//!
//! A peer may close a pooled connection while it sits idle, and hyper may not notice before it
//! hands that connection to the next request. `hyper-util` sends the request again only if it
//! had not yet been written. Once it was written, the failure comes back to us, and
//! [`Client::send`] resends it, on a connection not yet tried, when that is safe (see
//! [`replayable`]).
//!
//! Dropping a client request drops its connection (hyper's rule); the request body pump ends
//! with the exchange, as kj's adapter's does.

use std::error::Error;
use std::fmt::Display;
use std::future::Future;
use std::future::poll_fn;
use std::io;
use std::net::SocketAddr;
use std::pin::Pin;
use std::rc::Rc;
use std::str::from_utf8;
use std::sync::Arc;
use std::sync::atomic::AtomicBool;
use std::sync::atomic::Ordering;
use std::task::Context;
use std::task::Poll;
use std::time::Duration;

use cxx::KjError;
use cxx::KjExceptionType;
use futures::FutureExt;
use futures::StreamExt;
use futures::TryFutureExt;
use futures::future::Either;
use futures::future::Shared;
use futures::future::select;
use futures::stream::FuturesUnordered;
use http::header::PROXY_AUTHORIZATION;
use http::header::SEC_WEBSOCKET_ACCEPT;
use http::header::UPGRADE;
use http::request::Parts as RequestParts;
use http::response::Parts;
use http::uri::Authority;
use http::uri::Scheme;
use hyper::body::Incoming;
use hyper::ext::ReasonPhrase;
use hyper::upgrade;
use hyper::upgrade::OnUpgrade;
use hyper_util::client::legacy;
use hyper_util::client::legacy::connect::Connected;
use hyper_util::client::legacy::connect::Connection;
use hyper_util::client::legacy::connect::proxy::Tunnel;
use hyper_util::rt::TokioExecutor;
use hyper_util::rt::TokioIo;
use hyper_util::rt::TokioTimer;
use kj::http::ConnectResponse;
use kj::http::ConnectSettings;
use kj::http::HeaderId;
use kj::http::HeaderTable;
use kj::http::Headers;
use kj::http::HeadersRef;
use kj::http::Method;
use kj::http::Service;
use kj::http::ServiceResponse;
use kj::http::ServiceResult;
use kj::io::AsyncInputStream;
use kj::io::AsyncIoStream;
use kj_rs::KjMaybe;
use kj_rs::KjOwn;
use tokio::io::AsyncRead;
use tokio::io::AsyncWrite;
use tokio::io::ReadBuf;
use tokio::net::TcpStream;
#[cfg(unix)]
use tokio::net::UnixStream;
use tokio::net::lookup_host;
use tokio::time::timeout;

use crate::Result;
use crate::body::BodyAbort;
use crate::body::BodySink;
use crate::body::Builtin;
use crate::body::ChannelBody;
use crate::body::Head;
use crate::body::HeaderBlock;
use crate::body::MAX_HEADERS;
use crate::body::Protocol;
use crate::body::channel;
use crate::ffi::TlsStarterCallback;
use crate::ffi::WebSocketCompression;
use crate::ffi::WebSocketErrorHandler;
use crate::ffi::new_client_websocket;
use crate::ffi::pump_tunnel;
use crate::ffi::pump_websockets;
use crate::ffi::tls_starter_set;
use crate::ffi::websocket_agreement;
use crate::ffi::websocket_offer;
use crate::handshake::accept_key;
use crate::handshake::client_key;
use crate::io::Hangup;
use crate::io::into_kj_stream_with;
use crate::io::io_kj_error;
use crate::starttls::StartTlsIo;
use crate::tls;

fn failed(what: impl Display) -> KjError {
    KjError::new(KjExceptionType::Failed, what.to_string())
}

fn disconnected(what: impl Display) -> KjError {
    KjError::new(KjExceptionType::Disconnected, what.to_string())
}

/// What kj's `HttpClient` fails with when a response head doesn't parse.
const INVALID_RESPONSE: &str = "The headers sent by the server are not valid.";

/// The `kj::Exception` detail on a request's failure when the response head didn't parse.
///
/// The payload is the reason, as UTF-8. The same ID as `INVALID_RESPONSE_DETAIL_ID` in
/// `workerd/jsg/exception.h`, which `fetch()` reads to report an invalid response.
pub const INVALID_RESPONSE_DETAIL_ID: u64 = 0xb1fc_1336_36df_86e3;

/// What a request fails with, followed by the cause, when the connection for it couldn't be made
/// and the I/O error behind that is FAILED, as a failed DNS lookup or TLS handshake is.
const CONNECT_FAILED: &str = "Could not connect to the server:";

/// The `kj::Exception` detail on a request's failure when the connection couldn't be made.
///
/// Set with [`CONNECT_FAILED`], when the I/O error behind the failure is FAILED. The payload is
/// the cause, as UTF-8. The same ID as `CONNECT_FAILED_DETAIL_ID` in `workerd/jsg/exception.h`,
/// which `fetch()` reads to report a network error.
pub const CONNECT_FAILED_DETAIL_ID: u64 = 0x4356_f673_7342_b412;

/// `error` with a detail of type `id` whose payload is `reason`.
fn with_reason(error: KjError, id: u64, reason: String) -> KjError {
    error.with_details(vec![(id, reason.into_bytes())])
}

/// A request's failure as a kj exception.
///
/// FAILED with kj's message for a response head that doesn't parse (and an
/// [`INVALID_RESPONSE_DETAIL_ID`] detail), the I/O error behind it when there is one (FAILED ones
/// while connecting after [`CONNECT_FAILED`], with a [`CONNECT_FAILED_DETAIL_ID`] detail), else
/// DISCONNECTED (hyper reports a connection that went away in several shapes). A DISCONNECTED
/// message names every cause: on its own, `hyper-util`'s error says only
/// `client error (SendRequest)`.
fn client_error(error: &(dyn Error + 'static)) -> KjError {
    let connecting = error
        .downcast_ref::<legacy::Error>()
        .is_some_and(legacy::Error::is_connect);
    let mut source = Some(error);
    while let Some(e) = source {
        if let Some(io) = e.downcast_ref::<io::Error>() {
            if connecting && kj_rs_io::exception_type(io) == KjExceptionType::Failed {
                let cause = io.to_string();
                let error = failed(format_args!("{CONNECT_FAILED} {cause}"));
                return with_reason(error, CONNECT_FAILED_DETAIL_ID, cause);
            }
            return io_kj_error(io);
        }
        if e.downcast_ref::<hyper::Error>()
            .is_some_and(hyper::Error::is_parse)
        {
            let reason = format!("{INVALID_RESPONSE} ({})", causes(error));
            return with_reason(failed(&reason), INVALID_RESPONSE_DETAIL_ID, reason);
        }
        source = e.source();
    }
    disconnected(causes(error))
}

/// `error` and each of its sources, separated by colons.
fn causes(error: &(dyn Error + 'static)) -> String {
    let mut message = error.to_string();
    let mut source = error.source();
    while let Some(e) = source {
        message.push_str(": ");
        message.push_str(&e.to_string());
        source = e.source();
    }
    message
}

/// Select an HTTP forward proxy for a request URI, or return None to dial directly.
pub type Proxy = Box<dyn Fn(&http::Uri) -> io::Result<Option<http::Uri>> + Send + Sync>;

/// What every request is made with.
pub struct ClientSettings {
    /// How long an idle connection stays in the pool (kj's `idleTimeout`).
    pub idle_timeout: Duration,
    /// How a WebSocket request's permessage-deflate is offered and agreed.
    pub websocket_compression: WebSocketCompression,
    /// Turns a WebSocket protocol error into the exception `receive()` fails with; kj's default
    /// when `None`.
    pub websocket_errors: Option<KjOwn<WebSocketErrorHandler>>,
}

impl Default for ClientSettings {
    fn default() -> Self {
        Self {
            idle_timeout: Duration::from_secs(5),
            websocket_compression: WebSocketCompression::NONE,
            websocket_errors: None,
        }
    }
}

// =======================================================================================
// Connector

/// What a connection's peer is asked for: a path (origin-form request targets), or, of an HTTP
/// proxy, a whole URL (absolute-form).
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Peer {
    Origin,
    Proxy,
}

/// A dialed transport: any `Send` tokio stream, and the signal of its peer going away.
///
/// The kj streams made of the connection (an upgrade, a tunnel) resolve
/// `whenWriteDisconnected()` from the signal. A socket's comes with it (`Dialed::from`).
pub struct Dialed {
    io: Box<dyn Io + Send>,
    peer: Peer,
    hangup: Shared<Hangup>,
    served: Served,
}

/// Set once a connection has delivered a response head. A request that fails on a connection
/// with this set went out on one that waited in the pool, which its peer may have closed in the
/// meantime.
#[derive(Clone, Default)]
struct Served(Arc<AtomicBool>);

impl Served {
    fn mark(&self) {
        self.0.store(true, Ordering::Relaxed);
    }

    fn get(&self) -> bool {
        self.0.load(Ordering::Relaxed)
    }
}

trait Io: AsyncRead + AsyncWrite + Unpin {}
impl<T: AsyncRead + AsyncWrite + Unpin + ?Sized> Io for T {}

impl Dialed {
    /// A transport and the signal of its peer going away.
    pub fn with_hangup(
        io: impl AsyncRead + AsyncWrite + Unpin + Send + 'static,
        hangup: Hangup,
    ) -> Self {
        Self {
            io: Box::new(io),
            peer: Peer::Origin,
            hangup: hangup.shared(),
            served: Served::default(),
        }
    }

    /// TLS over the connection, which keeps its hang-up signal.
    ///
    /// # Errors
    ///
    /// A failed handshake.
    pub async fn tls(
        self,
        config: Arc<rustls::ClientConfig>,
        server_name: &str,
    ) -> io::Result<Self> {
        let (peer, hangup, served) = (self.peer, self.hangup.clone(), self.served.clone());
        let stream = tls::connect(self, config, server_name)
            .await
            .map_err(|e| io::Error::other(e.description().to_owned()))?;
        Ok(Self {
            io: Box::new(stream),
            peer,
            hangup,
            served,
        })
    }

    /// The connection itself as a `kj::AsyncIoStream`.
    #[must_use]
    pub fn into_kj(self) -> KjOwn<AsyncIoStream> {
        let hangup = self.hangup.clone();
        into_kj_stream_with(self, Some(hangup))
    }
}

impl From<TcpStream> for Dialed {
    fn from(socket: TcpStream) -> Self {
        let hangup = kj_rs_io::when_write_disconnected(&socket);
        Self::with_hangup(socket, hangup.err_into().boxed())
    }
}

#[cfg(unix)]
impl From<UnixStream> for Dialed {
    fn from(socket: UnixStream) -> Self {
        let hangup = kj_rs_io::when_write_disconnected(&socket);
        Self::with_hangup(socket, hangup.err_into().boxed())
    }
}

impl AsyncRead for Dialed {
    fn poll_read(
        self: Pin<&mut Self>,
        cx: &mut Context<'_>,
        buf: &mut ReadBuf<'_>,
    ) -> Poll<io::Result<()>> {
        Pin::new(&mut *self.get_mut().io).poll_read(cx, buf)
    }
}

impl AsyncWrite for Dialed {
    fn poll_write(
        self: Pin<&mut Self>,
        cx: &mut Context<'_>,
        buf: &[u8],
    ) -> Poll<io::Result<usize>> {
        Pin::new(&mut *self.get_mut().io).poll_write(cx, buf)
    }

    fn poll_flush(self: Pin<&mut Self>, cx: &mut Context<'_>) -> Poll<io::Result<()>> {
        Pin::new(&mut *self.get_mut().io).poll_flush(cx)
    }

    fn poll_shutdown(self: Pin<&mut Self>, cx: &mut Context<'_>) -> Poll<io::Result<()>> {
        Pin::new(&mut *self.get_mut().io).poll_shutdown(cx)
    }
}

impl Connection for Dialed {
    fn connected(&self) -> Connected {
        // hyper-util sends absolute-form request targets on a connection to a proxy, and puts
        // the extras (the hang-up signal, and whether the connection has served a response) in
        // the extensions of every response the connection carries.
        Connected::new()
            .proxy(self.peer == Peer::Proxy)
            .extra(self.hangup.clone())
            .extra(self.served.clone())
    }
}

type DialFuture = Pin<Box<dyn Future<Output = io::Result<Dialed>> + Send>>;
type Dialer = dyn Fn() -> DialFuture + Send + Sync;
type Connect = dyn Fn(String, u16) -> DialFuture + Send + Sync;

/// Where the pool's connections come from.
#[derive(Clone)]
enum Connector {
    /// One peer, however its dialer reaches it; the request URL is sent as given.
    Fixed(Arc<Dialer>, Peer),
    /// The authority each request's URL names, over TCP, with TLS for `https`.
    Internet(Arc<Internet>),
}

struct Internet {
    proxy: Option<Proxy>,
    tls: Option<Arc<rustls::ClientConfig>>,
    /// A connection to a host and port.
    connect: Box<Connect>,
}

/// The operator's proxy may be on a private network. Use the usual TCP dialer,
/// applying the destination filter to the request, not to the proxy itself.
struct ProxyConnector;

impl tower_service::Service<http::Uri> for ProxyConnector {
    type Response = TokioIo<TcpStream>;
    type Error = io::Error;
    type Future = Pin<Box<dyn Future<Output = io::Result<Self::Response>> + Send>>;

    fn poll_ready(&mut self, _cx: &mut Context<'_>) -> Poll<io::Result<()>> {
        Poll::Ready(Ok(()))
    }

    fn call(&mut self, proxy: http::Uri) -> Self::Future {
        Box::pin(async move {
            let host = proxy
                .host()
                .ok_or_else(|| io::Error::other("proxy URL has no host"))?;
            connect_allowed(
                host.trim_matches(['[', ']']),
                proxy.port_u16().unwrap_or(80),
                |_| true,
            )
            .await
            .map(TokioIo::new)
        })
    }
}

/// Bound both dialing the proxy and waiting for its CONNECT response.
const PROXY_CONNECT_TIMEOUT: Duration = Duration::from_secs(30);

async fn await_tunnel<T, E: Error + 'static>(
    connecting: impl Future<Output = Result<T, E>>,
    limit: Duration,
) -> io::Result<T> {
    timeout(limit, connecting)
        .await
        .map_err(|_| io::Error::new(io::ErrorKind::TimedOut, "proxy CONNECT timed out"))?
        .map_err(|error| {
            // hyper-util's tunnel error omits the transport error from its display string.
            let kind = error
                .source()
                .and_then(|e| e.downcast_ref::<io::Error>())
                .map_or(io::ErrorKind::Other, io::Error::kind);
            io::Error::new(kind, causes(&error))
        })
}

impl Internet {
    async fn request_stream(&self, uri: &http::Uri) -> io::Result<Dialed> {
        use tower_service::Service;
        let tls = uri.scheme() == Some(&Scheme::HTTPS);
        let host = uri
            .host()
            .ok_or_else(|| io::Error::other("the request URL names no host"))?
            .trim_matches(['[', ']']);
        if let Some(select) = &self.proxy
            && let Some(proxy) = select(uri)?
        {
            if tls || uri.scheme_str() == Some("ws") {
                let connecting = Tunnel::new(proxy, ProxyConnector).call(uri.clone());
                let tunnel = await_tunnel(connecting, PROXY_CONNECT_TIMEOUT).await?;
                let stream = tunnel.into_inner().into();
                return if tls {
                    self.secure(stream, host).await
                } else {
                    Ok(stream)
                };
            }
            let stream = ProxyConnector.call(proxy).await?;
            return Ok(Dialed {
                peer: Peer::Proxy,
                ..stream.into_inner().into()
            });
        }
        let port = uri.port_u16().unwrap_or(if tls { 443 } else { 80 });
        self.dial(host, port, tls).await
    }

    /// A connection to `host`, with a TLS handshake when `tls`.
    async fn dial(&self, host: &str, port: u16, tls: bool) -> io::Result<Dialed> {
        let stream = (self.connect)(host.to_owned(), port).await?;
        if !tls {
            return Ok(stream);
        }
        self.secure(stream, host).await
    }

    async fn secure(&self, stream: Dialed, host: &str) -> io::Result<Dialed> {
        let config = self
            .tls
            .clone()
            .ok_or_else(|| io::Error::other("this client has no TLS configuration"))?;
        stream.tls(config, host).await
    }
}

/// How long a connection attempt runs before the next address is tried too: RFC 8305's
/// recommended Connection Attempt Delay.
const CONNECTION_ATTEMPT_DELAY: Duration = Duration::from_millis(250);

/// The usual `connect` of [`ClientPool::internet`]: resolves `host` and connects to the first address
/// that `allow` admits and that accepts.
///
/// IPv4 addresses are tried first, matching KJ's `lookupHost` rather than RFC 8305's interleaving,
/// and the attempts are raced: a refused connect can take seconds (about two on Windows).
///
/// When none accepts, the error is the last connection failure, else `PermissionDenied` if
/// `allow` refused an address, else `NotFound`.
pub async fn connect_allowed(
    host: &str,
    port: u16,
    allow: impl Fn(&SocketAddr) -> bool,
) -> io::Result<TcpStream> {
    let (addrs, denied): (Vec<_>, Vec<_>) = lookup_host((host, port)).await?.partition(&allow);
    let denied = !denied.is_empty();
    let last = match race(addrs, CONNECTION_ATTEMPT_DELAY, TcpStream::connect).await {
        Ok(stream) => {
            let _ = stream.set_nodelay(true);
            return Ok(stream);
        }
        Err(last) => last,
    };
    Err(last.unwrap_or_else(|| {
        if denied {
            io::Error::new(
                io::ErrorKind::PermissionDenied,
                format!("connecting to {host}:{port} is not allowed"),
            )
        } else {
            io::Error::new(
                io::ErrorKind::NotFound,
                format!("{host} did not resolve to any address"),
            )
        }
    }))
}

/// Connects to the first of `addrs` that accepts, IPv4 first, starting the next attempt when any
/// running one fails or after `delay` (RFC 8305), and fails with the last failure (`None` when
/// `addrs` is empty).
async fn race<S, F>(
    mut addrs: Vec<SocketAddr>,
    delay: Duration,
    connect: impl Fn(SocketAddr) -> F,
) -> Result<S, Option<io::Error>>
where
    F: Future<Output = io::Result<S>>,
{
    addrs.sort_by_key(SocketAddr::is_ipv6);
    let mut attempts = FuturesUnordered::new();
    let mut last = None;
    for addr in addrs {
        attempts.push(connect(addr));
        match timeout(delay, attempts.next()).await {
            Ok(Some(Ok(stream))) => return Ok(stream),
            Ok(Some(Err(e))) => last = Some(e),
            Ok(None) | Err(_) => {}
        }
    }
    while let Some(attempt) = attempts.next().await {
        match attempt {
            Ok(stream) => return Ok(stream),
            Err(e) => last = Some(e),
        }
    }
    Err(last)
}

impl tower_service::Service<http::Uri> for Connector {
    type Response = TokioIo<Dialed>;
    type Error = io::Error;
    type Future = Pin<Box<dyn Future<Output = io::Result<TokioIo<Dialed>>> + Send>>;

    fn poll_ready(&mut self, _cx: &mut Context<'_>) -> Poll<io::Result<()>> {
        Poll::Ready(Ok(()))
    }

    fn call(&mut self, uri: http::Uri) -> Self::Future {
        match self {
            Self::Fixed(dial, peer) => {
                let dialing = dial();
                let peer = *peer;
                Box::pin(async move {
                    let dialed = dialing.await?;
                    Ok(TokioIo::new(Dialed { peer, ..dialed }))
                })
            }
            Self::Internet(internet) => {
                let internet = Arc::clone(internet);
                Box::pin(async move { internet.request_stream(&uri).await.map(TokioIo::new) })
            }
        }
    }
}

// =======================================================================================
// Client

/// The authority an origin peer's requests are pooled under; it never goes on the wire.
const FIXED_AUTHORITY: &str = "fixed.invalid";

/// The connections a [`Client`] makes, kept alive between requests.
///
/// One pool and the peer it dials. A pool owns no header table, so a service can keep one for its
/// whole life and lend it to a [`Client`] per call ([`Self::client`]); clones share the pool.
#[derive(Clone)]
pub struct ClientPool {
    inner: legacy::Client<Connector, ChannelBody>,
    connector: Connector,
    settings: Rc<ClientSettings>,
}

impl ClientPool {
    fn build(settings: ClientSettings, connector: Connector) -> Self {
        let inner = legacy::Client::builder(TokioExecutor::new())
            .pool_idle_timeout(settings.idle_timeout)
            // Without a timer, idle connections are evicted only when their host is next asked for.
            .pool_timer(TokioTimer::new())
            .http1_title_case_headers(true)
            .http1_preserve_header_case(true)
            .http1_max_headers(MAX_HEADERS)
            // The `Host` header is the application's (kj sends what it is given); the "internet"
            // client sets it from the URL itself, as kj's does.
            .set_host(false)
            .build(connector.clone());
        Self {
            inner,
            connector,
            settings: Rc::new(settings),
        }
    }

    /// A pool of one peer, every connection dialed by `dial` (a socket, or a [`Dialed`]: TLS, an
    /// in-process pipe...). An origin is asked for paths, sent as given; an HTTP proxy for
    /// absolute URLs, sent whole.
    pub fn new<F, Fut, IO>(settings: ClientSettings, peer: Peer, dial: F) -> Self
    where
        F: Fn() -> Fut + Send + Sync + 'static,
        Fut: Future<Output = io::Result<IO>> + Send + 'static,
        IO: Into<Dialed>,
    {
        let dialer: Arc<Dialer> = Arc::new(move || {
            let dialing = dial();
            Box::pin(async move { dialing.await.map(Into::into) })
        });
        Self::build(settings, Connector::Fixed(dialer, peer))
    }

    /// A pool of whatever authority a request's (absolute) URL names, over the connection
    /// `connect` makes to its host and port (TCP through [`connect_allowed`], usually), with
    /// `tls` for `https` URLs. Only HTTP requests use `proxy`. Raw sockets always use `connect`.
    pub fn internet<F, Fut, IO>(
        settings: ClientSettings,
        tls: Option<Arc<rustls::ClientConfig>>,
        proxy: Option<Proxy>,
        connect: F,
    ) -> Self
    where
        F: Fn(String, u16) -> Fut + Send + Sync + 'static,
        Fut: Future<Output = io::Result<IO>> + Send + 'static,
        IO: Into<Dialed>,
    {
        let connect: Box<Connect> = Box::new(move |host, port| {
            let connecting = connect(host, port);
            Box::pin(async move { connecting.await.map(Into::into) })
        });
        let internet = Arc::new(Internet {
            proxy,
            tls,
            connect,
        });
        Self::build(settings, Connector::Internet(internet))
    }

    /// A client over this pool; `table` builds the response headers.
    pub fn client<'t>(&self, table: &'t HeaderTable) -> Client<'t> {
        Client {
            pool: self.clone(),
            table,
        }
    }
}

/// See the module docs. Requests are made through `kj::http::Service`, over the connections of
/// a [`ClientPool`]; clone it to share the pool.
#[derive(Clone)]
pub struct Client<'t> {
    pool: ClientPool,
    table: &'t HeaderTable,
}

impl Client<'_> {
    fn websocket_errors(&self) -> KjMaybe<&WebSocketErrorHandler> {
        self.pool.settings.websocket_errors.as_deref().into()
    }

    /// The request URI and, for the "internet" client, the `Host` kj's client sets from it.
    fn target(&self, url: &[u8]) -> Result<(http::Uri, Option<http::HeaderValue>)> {
        let url = from_utf8(url).map_err(failed)?;
        match self.pool.connector {
            Connector::Fixed(_, Peer::Origin) => {
                let uri = format!("http://{FIXED_AUTHORITY}{url}")
                    .parse()
                    .map_err(failed)?;
                Ok((uri, None))
            }
            Connector::Fixed(_, Peer::Proxy) => {
                let uri: http::Uri = url.parse().map_err(failed)?;
                if uri.scheme().is_none() || uri.authority().is_none() {
                    return Err(failed(format!("a proxy is asked for absolute URLs: {url}")));
                }
                Ok((uri, None))
            }
            Connector::Internet(_) => {
                let mut uri: http::Uri = url.parse().map_err(failed)?;
                // Legacy fetch() treats other schemes as HTTP. A proxy sees the full URL.
                if uri.scheme().is_some_and(|s| s != "http" && s != "https") {
                    let mut parts = uri.into_parts();
                    parts.scheme = Some(Scheme::HTTP);
                    uri = http::Uri::from_parts(parts).map_err(failed)?;
                }
                let host = uri
                    .authority()
                    .ok_or_else(|| failed("the request URL names no host"))?
                    .as_str();
                let host = http::HeaderValue::from_str(host).map_err(failed)?;
                Ok((uri, Some(host)))
            }
        }
    }

    fn request_of(
        method: http::Method,
        uri: http::Uri,
        head: Head,
        body: ChannelBody,
    ) -> http::Request<ChannelBody> {
        let mut parts = http::Request::new(()).into_parts().0;
        parts.method = method;
        parts.uri = uri;
        head.apply(&mut parts.headers, &mut parts.extensions);
        http::Request::from_parts(parts, body)
    }

    fn prepare_proxy_request(&self, parts: &mut RequestParts) -> Result<()> {
        let Connector::Internet(internet) = &self.pool.connector else {
            return Ok(());
        };
        let Some(select) = &internet.proxy else {
            return Ok(());
        };
        if parts.uri.scheme() != Some(&Scheme::HTTP) {
            return Ok(());
        }
        // Only the operator controls the forward proxy. Leave direct requests alone.
        let headers = &mut parts.headers;
        if (headers.contains_key(PROXY_AUTHORIZATION) || headers.contains_key("proxy-connection"))
            && select(&parts.uri).map_err(|e| io_kj_error(&e))?.is_some()
        {
            headers.remove(PROXY_AUTHORIZATION);
            headers.remove("proxy-connection");
        }
        if headers.contains_key(UPGRADE) {
            // Hyper pools by scheme and authority. A plain WebSocket needs its own CONNECT
            // tunnel even if an HTTP connection to the same authority is idle. Tunnel defaults
            // to 443, so supply port 80 explicitly.
            let mut uri = parts.uri.clone().into_parts();
            uri.scheme = Some("ws".parse().map_err(failed)?);
            if parts.uri.port().is_none() {
                let host = parts
                    .uri
                    .host()
                    .ok_or_else(|| failed("the request URL names no host"))?;
                uri.authority = Some(format!("{host}:80").parse().map_err(failed)?);
            }
            parts.uri = http::Uri::from_parts(uri).map_err(failed)?;
        }
        Ok(())
    }

    /// Sends `request` and waits for the response head. While a [`replayable`] request fails on
    /// a pooled connection that its peer had closed, it is sent again.
    async fn send(&self, request: http::Request<ChannelBody>) -> Result<http::Response<Incoming>> {
        let (mut parts, body) = request.into_parts();
        self.prepare_proxy_request(&mut parts)?;
        let replay = replayable(&parts, &body).then(|| (parts.clone(), body.ended()));
        let mut sent = self
            .pool
            .inner
            .request(http::Request::from_parts(parts, body))
            .await;
        if let Some((parts, body)) = replay {
            // A failed connection leaves the pool, so each resend gets a connection not yet
            // tried: another pooled one or a new one. A new connection never counts as closed
            // while idle, so the loop ends by the time the stale pooled connections run out.
            while sent.as_ref().is_err_and(closed_while_idle) {
                let again = http::Request::from_parts(parts.clone(), body.ended());
                sent = self.pool.inner.request(again).await;
            }
        }
        let response = sent.map_err(|e| client_error(&e))?;
        if let Some(served) = response.extensions().get::<Served>() {
            served.mark();
        }
        Ok(response)
    }

    /// Writes a response's head and body into the kj response.
    async fn relay(
        &self,
        response: http::Response<Incoming>,
        into: ServiceResponse<'_>,
    ) -> Result<()> {
        let (parts, mut body) = response.into_parts();
        let headers = HeaderBlock::new(&parts.headers, &parts.extensions).to_kj(self.table)?;
        let length = http_body::Body::size_hint(&body).exact();
        let mut out = into.send(
            u32::from(parts.status.as_u16()),
            &reason(&parts),
            HeadersRef::from(&*headers),
            length,
        )?;
        while let Some(frame) = next_frame(&mut body).await {
            let frame = frame.map_err(|e| disconnected(format!("HTTP body: {e}")))?;
            if let Ok(data) = frame.into_data() {
                out.write(&data).await?;
            }
        }
        Ok(())
    }

    /// A plain-text response the client answers with itself (a failed WebSocket handshake, as
    /// kj's default `HttpClientErrorHandler` answers it).
    async fn answer(
        &self,
        into: ServiceResponse<'_>,
        status: u32,
        status_text: &str,
        message: &str,
    ) -> Result<()> {
        let headers = Headers::new(self.table);
        let mut out = into.send(status, status_text, &headers, Some(message.len() as u64))?;
        out.write(message.as_bytes()).await
    }

    /// A WebSocket request: kj's client handshake and checks, then the two sockets pumped into
    /// each other (kj's client adapter).
    async fn websocket(
        &self,
        uri: http::Uri,
        mut head: Head,
        headers: HeadersRef<'_>,
        into: ServiceResponse<'_>,
    ) -> Result<()> {
        let mode = self.pool.settings.websocket_compression;
        let offer = websocket_offer(headers.as_ffi(), mode);
        let key = client_key();
        // As kj: the handshake's connection-level headers are the client's own, so no framing
        // of a body goes with it, whatever the application's headers said.
        head.claim(Protocol::WebSocket);
        head.set(
            Builtin::Connection,
            http::HeaderValue::from_static("Upgrade"),
        );
        head.set(
            Builtin::Upgrade,
            http::HeaderValue::from_static("websocket"),
        );
        head.set(
            Builtin::SecWebSocketKey,
            http::HeaderValue::from_str(&key).map_err(failed)?,
        );
        head.set(
            Builtin::SecWebSocketVersion,
            http::HeaderValue::from_static("13"),
        );
        if !offer.extensions.is_empty() {
            head.set(
                Builtin::SecWebSocketExtensions,
                http::HeaderValue::from_str(&offer.extensions).map_err(failed)?,
            );
        }
        let request = Self::request_of(http::Method::GET, uri, head, ChannelBody::empty());
        let response = self.send(request).await?;
        if response.status() != http::StatusCode::SWITCHING_PROTOCOLS {
            return self.relay(response, into).await;
        }
        if let Some(what) = handshake_error(response.headers(), &key) {
            return self.answer(into, 502, "Bad Gateway", &what).await;
        }
        let (parts, _) = response.into_parts();
        let hangup = parts.extensions.get::<Shared<Hangup>>().cloned();
        let response_headers =
            HeaderBlock::new(&parts.headers, &parts.extensions).to_kj(self.table)?;
        let upgrade = parts
            .extensions
            .get::<OnUpgrade>()
            .is_some()
            .then(|| upgrade::on(http::Response::from_parts(parts, ())));
        let Some(upgrade) = upgrade else {
            return self
                .answer(into, 502, "Bad Gateway", "the connection was not upgraded")
                .await;
        };
        let agreed = match websocket_agreement(&offer, &response_headers, mode) {
            Ok(agreed) => agreed,
            Err(e) => return self.answer(into, 502, "Bad Gateway", &e.to_string()).await,
        };
        let upgraded = upgrade.await.map_err(|e| client_error(&e))?;
        let stream = into_kj_stream_with(TokioIo::new(upgraded), hangup);
        let ours = new_client_websocket(stream, &agreed, self.websocket_errors());
        let theirs = into.accept_websocket(HeadersRef::from(&*response_headers))?;
        pump_websockets(ours, theirs).await
    }
}

async fn next_frame(
    body: &mut Incoming,
) -> Option<Result<http_body::Frame<bytes::Bytes>, hyper::Error>> {
    poll_fn(|cx| http_body::Body::poll_frame(Pin::new(&mut *body), cx)).await
}

/// The reason phrase a response came with, or the status's canonical one.
fn reason(parts: &Parts) -> String {
    parts
        .extensions
        .get::<ReasonPhrase>()
        .map(|r| String::from_utf8_lossy(r.as_bytes()).into_owned())
        .or_else(|| parts.status.canonical_reason().map(str::to_owned))
        .unwrap_or_default()
}

/// kj's checks of a server's WebSocket handshake, with kj's messages.
fn handshake_error(headers: &http::HeaderMap, key: &str) -> Option<String> {
    let upgrade = headers.get(UPGRADE).map(http::HeaderValue::as_bytes);
    if !upgrade.is_some_and(|u| u.eq_ignore_ascii_case(b"websocket")) {
        return Some(match upgrade {
            Some(actual) => format!(
                "Server failed WebSocket handshake: incorrect Upgrade header: expected \
                 'websocket', got '{}'.",
                String::from_utf8_lossy(actual)
            ),
            None => "Server failed WebSocket handshake: missing Upgrade header.".to_owned(),
        });
    }
    let expected = accept_key(key.as_bytes());
    match headers.get(SEC_WEBSOCKET_ACCEPT) {
        Some(actual) if actual.as_bytes() == expected.as_bytes() => None,
        Some(actual) => Some(format!(
            "Server failed WebSocket handshake: incorrect Sec-WebSocket-Accept header: expected \
             '{expected}', got '{}'.",
            String::from_utf8_lossy(actual.as_bytes())
        )),
        None => Some(
            "Server failed WebSocket handshake: missing Sec-WebSocket-Accept header.".to_owned(),
        ),
    }
}

/// Whether kj considers the request a WebSocket handshake (`kj::HttpHeaders::isWebSocket()`).
fn is_websocket(headers: HeadersRef<'_>) -> bool {
    headers
        .get(HeaderId::UPGRADE)
        .is_some_and(|u| u.eq_ignore_ascii_case(b"websocket"))
}

/// Whether a request can be sent again exactly as it was. Its method must be idempotent, since
/// RFC 9110 §9.2.2 permits automatic retries only of those, and its body must have put nothing
/// on the wire. That covers an empty body, and a GET or HEAD body of unknown length with no
/// framing headers, which hyper sends as no body at all.
fn replayable(parts: &RequestParts, body: &ChannelBody) -> bool {
    use http::Method;
    use http::header::CONTENT_LENGTH;
    use http::header::TRANSFER_ENCODING;
    let idempotent = matches!(
        parts.method,
        Method::GET | Method::HEAD | Method::OPTIONS | Method::TRACE | Method::PUT | Method::DELETE
    );
    let unsent = match http_body::Body::size_hint(body).exact() {
        Some(length) => length == 0,
        None => {
            matches!(parts.method, Method::GET | Method::HEAD)
                && !parts.headers.contains_key(CONTENT_LENGTH)
                && !parts.headers.contains_key(TRANSFER_ENCODING)
        }
    };
    idempotent && unsent
}

/// Whether `error` means the request went out on a connection the peer had already closed.
/// That is, the connection had served a response before this request (so the pool had kept it),
/// and it then closed or reset without answering. A connection that fails on its first request
/// is not treated this way: there the failure is the peer's answer.
fn closed_while_idle(error: &legacy::Error) -> bool {
    let mut extras = http::Extensions::new();
    if let Some(connected) = error.connect_info() {
        connected.get_extras(&mut extras);
    }
    if !extras.get::<Served>().is_some_and(Served::get) {
        return false;
    }
    let mut source = error.source();
    while let Some(e) = source {
        if e.downcast_ref::<hyper::Error>()
            .is_some_and(hyper::Error::is_incomplete_message)
        {
            return true;
        }
        if let Some(io) = e.downcast_ref::<io::Error>() {
            return matches!(
                io.kind(),
                io::ErrorKind::ConnectionReset
                    | io::ErrorKind::ConnectionAborted
                    | io::ErrorKind::BrokenPipe
                    | io::ErrorKind::UnexpectedEof
            );
        }
        source = e.source();
    }
    false
}

/// Pumps a kj request body into a hyper body until it ends; a failed read fails the request.
async fn pump_body(mut body: Pin<&mut AsyncInputStream>, sink: BodySink, abort: BodyAbort) {
    let mut buf = vec![0; 8192];
    loop {
        match body.as_mut().try_read(&mut buf, 1).await {
            Ok(0) => return,
            Ok(n) => {
                if sink.write(&buf[..n]).await.is_err() {
                    return;
                }
            }
            Err(_) => {
                abort.abort();
                return;
            }
        }
    }
}

impl Client<'_> {
    /// The request [`Service::request`] makes, failing with a [`KjError`].
    async fn exchange<'a>(
        &'a self,
        method: Method,
        url: &'a [u8],
        headers: HeadersRef<'a>,
        mut request_body: Pin<&'a mut AsyncInputStream>,
        response: ServiceResponse<'a>,
    ) -> Result<()> {
        // This compares the variant, which a `Method::Other` built by hand with the name
        // "CONNECT" would get past. The conversion from the bridge never builds one; for a
        // stricter check that doesn't rely on that, compare the name too.
        if method == Method::CONNECT {
            return Err(failed("use connect() for CONNECT requests"));
        }
        let (uri, host) = self.target(url)?;
        let mut head = Head::new(headers.as_ffi());
        if let Some(host) = host {
            head.set(Builtin::Host, host);
        }
        if is_websocket(headers) {
            return self.websocket(uri, head, headers, response).await;
        }
        head.claim(Protocol::Message);
        // A variant is named as its method is on the wire.
        let name = match method {
            Method::Other(name) => name,
            listed => format!("{listed:?}"),
        };
        let method = http::Method::from_bytes(name.as_bytes()).map_err(failed)?;
        let length = request_body.as_mut().try_get_length();
        // As kj: an empty GET or HEAD carries no Content-Length. One of unknown length is not
        // framed either: hyper sends it without a body.
        let framed = !(matches!(method, http::Method::GET | http::Method::HEAD)
            && matches!(length, None | Some(0)));
        if framed {
            head.frame(length);
        }
        let (sink, abort, body) = channel(length.filter(|_| framed));
        let request = Self::request_of(method, uri, head, body);
        // The body is pumped for as long as the exchange lasts: a server that answers before
        // reading all of it ends the pump with the exchange, as kj's client adapter does.
        let exchange = std::pin::pin!(async {
            let received = self.send(request).await?;
            self.relay(received, response).await
        });
        let pump = std::pin::pin!(pump_body(request_body, sink, abort));
        match select(exchange, pump).await {
            Either::Left((result, _)) => result,
            Either::Right(((), exchange)) => exchange.await,
        }
    }
}

#[async_trait::async_trait(?Send)]
impl Service for Client<'_> {
    async fn request<'a>(
        &'a mut self,
        method: Method,
        url: &'a [u8],
        headers: HeadersRef<'a>,
        request_body: Pin<&'a mut AsyncInputStream>,
        response: ServiceResponse<'a>,
    ) -> ServiceResult {
        Ok(self
            .exchange(method, url, headers, request_body, response)
            .await?)
    }

    fn connect<'a, 'b>(
        &'a mut self,
        host: &'a [u8],
        headers: HeadersRef<'a>,
        connection: Pin<&'a mut AsyncIoStream>,
        response: ConnectResponse<'a>,
        settings: ConnectSettings<'a>,
    ) -> Pin<Box<dyn Future<Output = ServiceResult> + 'b>>
    where
        'a: 'b,
        Self: 'b,
    {
        // The starter is an output of the call itself (kj fills it before returning), so it is
        // installed here rather than when the future first runs.
        let use_tls = settings.use_tls;
        let starter: Option<Pin<&mut TlsStarterCallback>> = settings.tls_starter.into();
        let upgrade = match (&self.pool.connector, starter) {
            (Connector::Internet(internet), Some(starter)) if !use_tls => {
                internet.tls.clone().and_then(|config| {
                    let (host, _) = host_port(from_utf8(host).ok()?).ok()?;
                    let io = StartTlsIo::new(config, host);
                    tls_starter_set(starter, Box::new(io.starter()));
                    Some(io)
                })
            }
            _ => None,
        };
        let connection = self.connect_with(host, headers, connection, response, use_tls, upgrade);
        Box::pin(async move { Ok(connection.await?) })
    }
}

impl Client<'_> {
    async fn connect_with(
        &self,
        host: &[u8],
        headers: HeadersRef<'_>,
        mut connection: Pin<&mut AsyncIoStream>,
        response: ConnectResponse<'_>,
        use_tls: bool,
        upgrade: Option<StartTlsIo>,
    ) -> Result<()> {
        if is_websocket(headers) {
            return Err(failed(
                "WebSocket upgrade headers are not permitted in a connect.",
            ));
        }
        let host_str = from_utf8(host).map_err(failed)?;
        match &self.pool.connector {
            // As kj's network client: a plain connection to the host is the tunnel, TLS from the
            // start or from when the starter says.
            Connector::Internet(internet) => {
                let (host, port) = host_port(host_str)?;
                let io = |e: io::Error| io_kj_error(&e);
                let tunnel = if use_tls {
                    let dialed = internet.dial(&host, port, true).await.map_err(io)?;
                    dialed.into_kj()
                } else {
                    let stream = (internet.connect)(host, port).await.map_err(io)?;
                    match upgrade {
                        Some(upgradable) => {
                            let hangup = stream.hangup.clone();
                            upgradable.dialed(stream);
                            into_kj_stream_with(upgradable, Some(hangup))
                        }
                        None => stream.into_kj(),
                    }
                };
                response.accept(200, "OK", &Headers::new(self.table))?;
                Ok(pump_tunnel(connection.as_mut(), tunnel).await?)
            }
            // As kj's client over one address: an HTTP CONNECT to the peer.
            Connector::Fixed(..) => {
                if use_tls {
                    return Err(KjError::new(
                        KjExceptionType::Unimplemented,
                        "This HttpClient does not support TLS.".to_owned(),
                    ));
                }
                let uri: http::Uri = host_str.parse().map_err(failed)?;
                let mut head = Head::new(headers.as_ffi());
                head.claim(Protocol::Message);
                let request =
                    Self::request_of(http::Method::CONNECT, uri, head, ChannelBody::empty());
                let received = self.send(request).await?;
                if !received.status().is_success() {
                    let (parts, mut body) = received.into_parts();
                    let headers =
                        HeaderBlock::new(&parts.headers, &parts.extensions).to_kj(self.table)?;
                    let mut out = response.reject(
                        u32::from(parts.status.as_u16()),
                        &reason(&parts),
                        HeadersRef::from(&*headers),
                        http_body::Body::size_hint(&body).exact(),
                    )?;
                    while let Some(frame) = next_frame(&mut body).await {
                        let frame = frame.map_err(|e| disconnected(format!("HTTP body: {e}")))?;
                        if let Ok(data) = frame.into_data() {
                            out.write(&data).await?;
                        }
                    }
                    return Ok(());
                }
                let (parts, _) = received.into_parts();
                let hangup = parts.extensions.get::<Shared<Hangup>>().cloned();
                let headers =
                    HeaderBlock::new(&parts.headers, &parts.extensions).to_kj(self.table)?;
                response.accept(
                    u32::from(parts.status.as_u16()),
                    &reason(&parts),
                    HeadersRef::from(&*headers),
                )?;
                let upgraded = upgrade::on(http::Response::from_parts(parts, ()))
                    .await
                    .map_err(|e| client_error(&e))?;
                let tunnel = into_kj_stream_with(TokioIo::new(upgraded), hangup);
                Ok(pump_tunnel(connection.as_mut(), tunnel).await?)
            }
        }
    }

    /// A tunnel to `host` through the peer of a client of one peer ([`ClientPool::new`]): an HTTP
    /// CONNECT, which the peer must accept.
    ///
    /// # Errors
    ///
    /// A peer that cannot be reached or that refuses, and a client of no one peer.
    pub async fn tunnel(&self, host: &str) -> Result<KjOwn<AsyncIoStream>> {
        let Connector::Fixed(..) = self.pool.connector else {
            return Err(failed("this client has no peer to tunnel through"));
        };
        let uri: http::Uri = host.parse().map_err(failed)?;
        let request = Self::request_of(
            http::Method::CONNECT,
            uri,
            Head::empty(),
            ChannelBody::empty(),
        );
        let received = self.send(request).await?;
        if !received.status().is_success() {
            let status = received.status();
            return Err(failed(format!("CONNECT to {host} failed: {status}")));
        }
        let hangup = received.extensions().get::<Shared<Hangup>>().cloned();
        let upgraded = upgrade::on(received).await.map_err(|e| client_error(&e))?;
        Ok(into_kj_stream_with(TokioIo::new(upgraded), hangup))
    }
}

/// The host and port a CONNECT names (`host:port`, brackets around an IPv6 host removed).
fn host_port(host: &str) -> Result<(String, u16)> {
    let authority: Authority = host.parse().map_err(failed)?;
    let port = authority
        .port_u16()
        .ok_or_else(|| failed(format!("CONNECT host has no port: {host}")))?;
    Ok((authority.host().trim_matches(['[', ']']).to_owned(), port))
}

#[cfg(test)]
#[path = "client-test.rs"]
mod tests;
